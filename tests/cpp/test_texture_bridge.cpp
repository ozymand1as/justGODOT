// Texture bridge planning-seam tests (M2 texture resolution): texture-name
// normalization, the deterministic asset index, the first-non-empty-slot
// resolution of docs/decoding-reference.md section 4.3, the jc_decode_image
// -backed assignment decision (decoded / missing / decode_failed / no_slot,
// with reasons) and the diagnostic missing-texture bytes. Synthetic DDS bytes
// only — no original installation, no running Godot.
//
// texture_bridge.cpp also contains the Godot-facing JCTextureBridge class;
// these tests link godot-cpp but only call the pure planning functions. Any
// Godot Variant call without a running engine would crash, so none is made
// here. The Godot-facing behavior (ImageTexture assignment, the world scene
// integration) is covered by the extension smoke test.

#include "assets/lod_reader.hpp"
#include "extension/texture_bridge.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

void put_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

// A synthetic single-level uncompressed A8R8G8B8 DDS: "DDS " magic, 124-byte
// DDS_HEADER (DDPF_RGB | DDPF_ALPHAPIXELS, 32 bpp, BGRA masks) and
// width * height * 4 stored BGRA bytes. Stored texel (x, y) = (B = 16*x,
// G = 16*y, R = 128, A = 255); the decoder swizzles BGRA to RGBA, so decoded
// pixel (x, y) = (128, 16*y, 16*x, 255). Layout follows
// docs/decoding-reference.md section 4.1 and the header offsets of
// texture_decoder.cpp.
Bytes make_dds_a8r8g8b8(std::uint32_t width, std::uint32_t height,
                        std::uint32_t mip_count_field = 0, bool mip_flag = false) {
    Bytes bytes;
    bytes.push_back('D');
    bytes.push_back('D');
    bytes.push_back('S');
    bytes.push_back(' ');                        // kDdsMagic 0x20534444 little-endian
    put_u32(bytes, 124);                         // dwSize
    put_u32(bytes, mip_flag ? 0x00020000u : 0u); // dwFlags
    put_u32(bytes, height);
    put_u32(bytes, width);
    put_u32(bytes, 0); // pitch
    put_u32(bytes, 0); // depth
    put_u32(bytes, mip_count_field);
    for (int i = 0; i < 11; ++i) {
        put_u32(bytes, 0); // reserved1
    }
    put_u32(bytes, 32);         // DDS_PIXELFORMAT dwSize
    put_u32(bytes, 0x41);       // DDPF_RGB | DDPF_ALPHAPIXELS
    put_u32(bytes, 0);          // fourCC
    put_u32(bytes, 32);         // bit count
    put_u32(bytes, 0x00ff0000); // R mask
    put_u32(bytes, 0x0000ff00); // G mask
    put_u32(bytes, 0x000000ff); // B mask
    put_u32(bytes, 0xff000000); // A mask
    put_u32(bytes, 0);          // caps
    put_u32(bytes, 0);          // caps2
    put_u32(bytes, 0);          // caps3
    put_u32(bytes, 0);          // caps4
    put_u32(bytes, 0);          // reserved2
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            bytes.push_back(static_cast<std::uint8_t>((16u * x) & 0xffu)); // B
            bytes.push_back(static_cast<std::uint8_t>((16u * y) & 0xffu)); // G
            bytes.push_back(128);                                          // R
            bytes.push_back(255);                                          // A
        }
    }
    return bytes;
}

// A synthetic 4x4 DXT1 DDS with one all-zero 8-byte block: c0 == c1 == 0, so
// the three-colour palette is all black and every texel decodes to opaque
// black. Exercises the FourCC path of jc_decode_dds through the seam.
Bytes make_dds_dxt1_4x4() {
    Bytes bytes;
    bytes.push_back('D');
    bytes.push_back('D');
    bytes.push_back('S');
    bytes.push_back(' ');
    put_u32(bytes, 124);
    put_u32(bytes, 0);
    put_u32(bytes, 4); // height
    put_u32(bytes, 4); // width
    put_u32(bytes, 0);
    put_u32(bytes, 0);
    put_u32(bytes, 0);
    for (int i = 0; i < 11; ++i) {
        put_u32(bytes, 0);
    }
    put_u32(bytes, 32);          // DDS_PIXELFORMAT dwSize
    put_u32(bytes, 0x04);        // DDPF_FOURCC
    put_u32(bytes, 0x31545844u); // "DXT1"
    put_u32(bytes, 0);           // bit count (FourCC overrides)
    put_u32(bytes, 0);           // masks unused
    put_u32(bytes, 0);
    put_u32(bytes, 0);
    put_u32(bytes, 0);
    put_u32(bytes, 0);               // caps
    put_u32(bytes, 0);               // caps2
    put_u32(bytes, 0);               // caps3
    put_u32(bytes, 0);               // caps4
    put_u32(bytes, 0);               // reserved2
    bytes.insert(bytes.end(), 8, 0); // one all-zero DXT1 block (8 bytes)
    return bytes;
}

// A byte provider over a small name -> bytes table. Missing keys yield
// nullopt; present keys yield their span (the seam decodes immediately). The
// table is captured BY VALUE so the provider stays valid after the call.
JcTextureBytesLookup make_lookup(std::vector<std::pair<std::string, Bytes>> table) {
    return [table = std::move(table)](
               std::string_view key) -> std::optional<std::span<const std::uint8_t>> {
        for (const auto &entry : table) {
            if (entry.first == key) {
                return std::span<const std::uint8_t>(entry.second);
            }
        }
        return std::nullopt;
    };
}

std::array<std::string, 4> slots(std::initializer_list<std::string> values) {
    std::array<std::string, 4> result{};
    std::size_t i = 0;
    for (const std::string &value : values) {
        if (i < result.size()) {
            result[i] = value;
        }
        ++i;
    }
    return result;
}

} // namespace

TEST_CASE("texture seam: normalization lowercases and equates backslashes") {
    CHECK(jc_normalize_texture_name("Models\\Crate_A.DDS") == "models/crate_a.dds");
    CHECK(jc_normalize_texture_name("a/b") == "a/b");
    CHECK(jc_normalize_texture_name("A\\B/C") == "a/b/c");
    CHECK(jc_normalize_texture_name("") == "");
    // Non-ASCII bytes pass through unchanged (byte-wise ASCII folding only).
    CHECK(jc_normalize_texture_name("\xc3\x84.dds") == "\xc3\x84.dds");
}

TEST_CASE("texture seam: the basename rule matches the archive lookup") {
    // docs section 4.3: '\' and '/' compare equal; a bare basename matches
    // full build paths. The seam rule must stay in parity with the shipped
    // archive lookup (jc_lod_basename).
    const std::vector<std::string_view> samples = {
        "a.dds",
        "models\\a.dds",
        "models/a.dds",
        "models\\sub\\b.tga",
        "/x/y/c.bmp",
        "\\\\server\\d",
        "",
        "trail\\",
    };
    for (const std::string_view sample : samples) {
        CHECK(jc_texture_basename(sample) == jc_lod_basename(sample));
    }
    CHECK(jc_texture_basename("models\\crate_a.dds") == "crate_a.dds");
    CHECK(jc_texture_basename("bare.dds") == "bare.dds");
}

TEST_CASE("texture seam: the index resolves case-insensitively with slash and basename matching") {
    const JcTextureAssetIndex index =
        jc_build_texture_index({"Models\\Crate_A.DDS", "dd_b.tga", "", "empty_key.dds"});
    REQUIRE(index.entries.size() == 3); // the empty key is skipped

    // Exact normalized full name wins, case-insensitively.
    CHECK(jc_texture_index_lookup(index, "models/crate_a.dds").has_value());
    CHECK(*jc_texture_index_lookup(index, "MODELS\\CRATE_A.DDS") == "Models\\Crate_A.DDS");
    // A bare slot basename matches the full build-path key.
    CHECK(*jc_texture_index_lookup(index, "crate_a.dds") == "Models\\Crate_A.DDS");
    // A full slot path matches a bare key by basename.
    CHECK(*jc_texture_index_lookup(index, "models\\sub\\dd_b.tga") == "dd_b.tga");
    // No match, empty slot and empty index never match.
    CHECK_FALSE(jc_texture_index_lookup(index, "nope.dds").has_value());
    CHECK_FALSE(jc_texture_index_lookup(index, "").has_value());
    CHECK_FALSE(jc_texture_index_lookup(JcTextureAssetIndex{}, "a.dds").has_value());

    // Duplicate normalized keys: the first in insertion order wins.
    const JcTextureAssetIndex duplicate = jc_build_texture_index({"a.dds", "A.dds"});
    REQUIRE(duplicate.entries.size() == 2);
    CHECK(*jc_texture_index_lookup(duplicate, "a.dds") == "a.dds");
}

TEST_CASE("texture seam: a material with no non-empty slot gets no_slot") {
    const JcMaterialTextureAssignment assignment =
        jc_plan_material_texture(slots({"", "", "", ""}), JcTextureAssetIndex{}, make_lookup({}));
    CHECK(assignment.disposition == JcTextureDisposition::NoSlot);
    CHECK(assignment.slot_index == -1);
    CHECK(assignment.slot_name.empty());
    CHECK_FALSE(assignment.decoded.has_value());
    CHECK_FALSE(assignment.reason.empty());
    CHECK(std::string_view(jc_texture_disposition_name(assignment.disposition)) == "no_slot");
}

TEST_CASE("texture seam: the first non-empty slot wins without fall-through") {
    // Slot 1 is non-empty but unresolvable; slot 2 resolves. docs 4.3: the
    // first non-empty slot is the diffuse authority, so slot 2 is NOT tried.
    const JcTextureAssetIndex index = jc_build_texture_index({"present.dds"});
    const JcMaterialTextureAssignment assignment = jc_plan_material_texture(
        slots({"", "missing.dds", "present.dds", ""}), index, make_lookup({{"present.dds", {}}}));
    CHECK(assignment.disposition == JcTextureDisposition::Missing);
    CHECK(assignment.slot_index == 1);
    CHECK(assignment.slot_name == "missing.dds");
    CHECK(assignment.reason.find("missing.dds") != std::string::npos);
    CHECK_FALSE(assignment.decoded.has_value());
}

TEST_CASE("texture seam: a resolvable slot decodes through jc_decode_image") {
    const Bytes dds = make_dds_a8r8g8b8(4, 4);
    const JcTextureAssetIndex index = jc_build_texture_index({"a.dds"});
    const JcMaterialTextureAssignment assignment = jc_plan_material_texture(
        slots({"a.dds", "", "", ""}), index, make_lookup({{"a.dds", dds}}));

    CHECK(assignment.disposition == JcTextureDisposition::Decoded);
    CHECK(assignment.slot_index == 0);
    CHECK(assignment.slot_name == "a.dds");
    CHECK(assignment.matched_key == "a.dds");
    CHECK(assignment.reason.empty());
    CHECK(assignment.width == 4);
    CHECK(assignment.height == 4);
    CHECK(assignment.mip_count == 1);
    CHECK(assignment.face_count == 1);
    CHECK_FALSE(assignment.cube);
    CHECK(assignment.format_name == "A8R8G8B8");
    REQUIRE(assignment.decoded.has_value());
    REQUIRE(assignment.decoded->levels.size() == 1);
    const TextureLevel &level = assignment.decoded->levels[0];
    REQUIRE(level.rgba.size() == 64);
    // Stored BGRA (B = 16x, G = 16y, R = 128, A = 255) swizzles to RGBA.
    const std::size_t at = (static_cast<std::size_t>(2) * 4u + 1u) * 4u; // pixel (1, 2)
    CHECK(level.rgba[at + 0] == 128);
    CHECK(level.rgba[at + 1] == 32);
    CHECK(level.rgba[at + 2] == 16);
    CHECK(level.rgba[at + 3] == 255);
    CHECK(std::string_view(jc_texture_disposition_name(assignment.disposition)) == "decoded");
}

TEST_CASE("texture seam: a full slot path resolves a bare key by basename") {
    const Bytes dds = make_dds_a8r8g8b8(4, 4);
    const JcTextureAssetIndex index = jc_build_texture_index({"dd_a.dds"});
    const JcMaterialTextureAssignment assignment = jc_plan_material_texture(
        slots({"models\\sub\\DD_A.dds", "", "", ""}), index, make_lookup({{"dd_a.dds", dds}}));
    CHECK(assignment.disposition == JcTextureDisposition::Decoded);
    CHECK(assignment.matched_key == "dd_a.dds");
}

TEST_CASE("texture seam: missing bytes report missing with a reason") {
    const JcTextureAssetIndex index = jc_build_texture_index({"a.dds"});
    // The key resolves but the provider has no bytes for it.
    const JcMaterialTextureAssignment no_bytes =
        jc_plan_material_texture(slots({"a.dds", "", "", ""}), index, make_lookup({}));
    CHECK(no_bytes.disposition == JcTextureDisposition::Missing);
    CHECK(no_bytes.matched_key == "a.dds");
    CHECK(no_bytes.reason.find("carries no bytes") != std::string::npos);
    CHECK_FALSE(no_bytes.decoded.has_value());
}

TEST_CASE("texture seam: malformed bytes yield decode_failed with the decoder reason") {
    const JcTextureAssetIndex index = jc_build_texture_index({"a.dds"});
    const Bytes garbage{'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e'};
    const JcMaterialTextureAssignment assignment = jc_plan_material_texture(
        slots({"a.dds", "", "", ""}), index, make_lookup({{"a.dds", garbage}}));
    CHECK(assignment.disposition == JcTextureDisposition::DecodeFailed);
    CHECK(assignment.matched_key == "a.dds");
    CHECK(assignment.reason.find("decode failed") != std::string::npos);
    CHECK_FALSE(assignment.decoded.has_value());
    CHECK(assignment.width == 0);
    CHECK(std::string_view(jc_texture_disposition_name(assignment.disposition)) == "decode_failed");

    // A valid header with truncated pixel data is a decode failure too.
    Bytes truncated = make_dds_a8r8g8b8(4, 4);
    truncated.resize(132); // header span + 4 of the 64 pixel bytes
    const JcMaterialTextureAssignment short_final = jc_plan_material_texture(
        slots({"a.dds", "", "", ""}), index, make_lookup({{"a.dds", truncated}}));
    // The short FINAL mip is zero-filled by the decoder, not an error: the
    // assignment decodes with the truncated level intact.
    CHECK(short_final.disposition == JcTextureDisposition::Decoded);
    REQUIRE(short_final.decoded.has_value());
    CHECK(short_final.decoded->levels[0].rgba.size() == 64);

    // Truncation BEFORE the final level is an error (docs 4.1). A 3-level
    // chain cut inside level 1 fails.
    Bytes multi_mip = make_dds_a8r8g8b8(4, 4, 3, true);
    multi_mip.resize(128 + 64 + 4); // level 0 intact, level 1 cut, no final mip
    const JcMaterialTextureAssignment cut = jc_plan_material_texture(
        slots({"a.dds", "", "", ""}), index, make_lookup({{"a.dds", multi_mip}}));
    CHECK(cut.disposition == JcTextureDisposition::DecodeFailed);
    CHECK_FALSE(cut.decoded.has_value());
}

TEST_CASE("texture seam: DXT1 FourCC decodes through the same path") {
    const JcTextureAssetIndex index = jc_build_texture_index({"block.dds"});
    const JcMaterialTextureAssignment assignment = jc_plan_material_texture(
        slots({"block.dds", "", "", ""}), index, make_lookup({{"block.dds", make_dds_dxt1_4x4()}}));
    CHECK(assignment.disposition == JcTextureDisposition::Decoded);
    CHECK(assignment.format_name == "DXT1");
    CHECK(assignment.width == 4);
    CHECK(assignment.height == 4);
    REQUIRE(assignment.decoded.has_value());
    REQUIRE(assignment.decoded->levels.size() == 1);
    // One all-zero block: c0 == c1 == 0, three-colour palette, selector 0 is
    // opaque black.
    const TextureLevel &level = assignment.decoded->levels[0];
    REQUIRE(level.rgba.size() == 64);
    for (std::size_t at = 0; at < 64; at += 4) {
        CHECK(level.rgba[at + 0] == 0);
        CHECK(level.rgba[at + 1] == 0);
        CHECK(level.rgba[at + 2] == 0);
        CHECK(level.rgba[at + 3] == 255);
    }
}

TEST_CASE("texture seam: mips clamp to the extent chain and 15 levels") {
    // A header claiming 99 mips on a 4x4 image clamps to the 3-level extent
    // chain (4 -> 2 -> 1, docs section 4.1). Level 0 and 1 are supplied whole;
    // the final 1x1 level gets one zero byte and is zero-filled by the
    // decoder (the short-final-mip rule).
    Bytes dds = make_dds_a8r8g8b8(4, 4, 99, true);
    dds.insert(dds.end(), 16 + 1, 0); // level 1 (2x2x4 = 16 B) + 1 byte of level 2
    const JcTextureAssetIndex index = jc_build_texture_index({"a.dds"});
    const JcMaterialTextureAssignment assignment = jc_plan_material_texture(
        slots({"a.dds", "", "", ""}), index, make_lookup({{"a.dds", dds}}));
    CHECK(assignment.disposition == JcTextureDisposition::Decoded);
    CHECK(assignment.mip_count == 3);
    REQUIRE(assignment.decoded.has_value());
    REQUIRE(assignment.decoded->levels.size() == 3);
    CHECK(assignment.decoded->levels[0].width == 4);
    CHECK(assignment.decoded->levels[1].width == 2);
    CHECK(assignment.decoded->levels[1].height == 2);
    CHECK(assignment.decoded->levels[2].width == 1);
    CHECK(assignment.decoded->levels[2].height == 1);
    CHECK(assignment.decoded->levels[2].rgba.size() == 4);
}

TEST_CASE("texture seam: assignments are deterministic for identical inputs") {
    const Bytes dds = make_dds_a8r8g8b8(4, 4);
    const JcTextureAssetIndex index = jc_build_texture_index({"a.dds"});
    const auto lookup = make_lookup({{"a.dds", dds}});
    const auto material_slots = slots({"a.dds", "", "", ""});
    const JcMaterialTextureAssignment first =
        jc_plan_material_texture(material_slots, index, lookup);
    const JcMaterialTextureAssignment second =
        jc_plan_material_texture(material_slots, index, lookup);
    CHECK(first.disposition == second.disposition);
    CHECK(first.slot_index == second.slot_index);
    CHECK(first.slot_name == second.slot_name);
    CHECK(first.matched_key == second.matched_key);
    CHECK(first.reason == second.reason);
    CHECK(first.width == second.width);
    CHECK(first.height == second.height);
    CHECK(first.mip_count == second.mip_count);
    CHECK(first.face_count == second.face_count);
    CHECK(first.cube == second.cube);
    CHECK(first.format_name == second.format_name);
    REQUIRE(first.decoded.has_value());
    REQUIRE(second.decoded.has_value());
    CHECK(first.decoded->levels[0].rgba == second.decoded->levels[0].rgba);
}

TEST_CASE("texture seam: the missing-texture bytes are the 8x8 magenta checker") {
    // docs section 4.3 + godot/scripts/texture_material.gd parity: pixel is
    // magenta when (x / 4 + y / 4) is even, black otherwise.
    const std::vector<std::uint8_t> rgba = jc_missing_texture_rgba8();
    REQUIRE(rgba.size() == 256);
    for (std::uint32_t y = 0; y < 8; ++y) {
        for (std::uint32_t x = 0; x < 8; ++x) {
            const std::size_t at = (static_cast<std::size_t>(y) * 8u + x) * 4u;
            const bool magenta = ((x / 4u) + (y / 4u)) % 2u == 0u;
            CHECK(rgba[at + 0] == (magenta ? 255 : 0));
            CHECK(rgba[at + 1] == 0);
            CHECK(rgba[at + 2] == (magenta ? 255 : 0));
            CHECK(rgba[at + 3] == 255);
        }
    }
    // Spot checks pin the documented corners.
    CHECK(rgba[0] == 255);                   // (0, 0) magenta
    CHECK(rgba[(0 * 8 + 4) * 4 + 0] == 0);   // (4, 0) black
    CHECK(rgba[(4 * 8 + 0) * 4 + 0] == 0);   // (0, 4) black
    CHECK(rgba[(4 * 8 + 4) * 4 + 0] == 255); // (4, 4) magenta
}
