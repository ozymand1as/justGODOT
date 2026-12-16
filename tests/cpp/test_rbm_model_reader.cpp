// RBMDL (".rbm") geometry reader tests: synthetic byte fixtures only, so the
// suite is CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md sections 2.1/2.2/2.4; every implemented material
// family pins exact decoded values from exact bytes.
//
// The optional full-corpus check (reference: 92,761/93,292 entries parse at
// baseline, 531 entries/67 names are *Skinned*) is a separate opt-in step and
// is not part of this file.

#include "assets/rbm_model_reader.hpp"

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using Catch::Approx;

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

void put_str(Bytes &out, std::string_view text) {
    put_u32(out, text.size());
    out.insert(out.end(), text.begin(), text.end());
}

void patch_u32(Bytes &out, std::size_t offset, std::uint32_t value) {
    for (std::size_t byte = 0; byte < 4; ++byte)
        out[offset + byte] = static_cast<std::uint8_t>((value >> (byte * 8)) & 0xffu);
}

void patch_f32_at(Bytes &out, std::size_t offset, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    patch_u32(out, offset, bits);
}

std::uint32_t read_u32_le(const Bytes &bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

// --- shared fixture constants ------------------------------------------------

// Unit-quad positions used across the interleaved/SoA fixtures.
constexpr std::array<std::array<float, 3>, 4> kQuad = {{
    {0.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 0.0f},
    {1.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f},
}};

// D3DCOLOR memory B,G,R,A. Encoded normal with exact endpoints where
// possible: B=255 -> z = 1.0, R=0 -> x = -1.0, G=128 -> y = 2*128/255-1.
constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};
// Raw vertex colour word: memory B=30, G=60, R=90, A=255 -> (90,60,30)/255.
constexpr std::array<std::uint8_t, 4> kRawColor = {30, 60, 90, 255};
// Legacy i8 normal bytes: signed (0, 64, -128)/127.
constexpr std::array<std::int8_t, 3> kLegacyNormal = {0, 64, -128};

constexpr std::uint32_t kTailWord = 0xdeadbeefu;
constexpr std::uint32_t kSentinel = 0x89abcdefu;

// Approximate equality for one encoded-normal channel: 2c/255-1.
Approx encoded_channel(std::uint8_t channel) {
    return Approx(static_cast<float>(channel) * 2.0f / 255.0f - 1.0f).epsilon(1e-6f);
}

// Corruption switches shared by the fixture builders.
struct Corrupt {
    std::uint32_t version = 5;
    bool bad_magic = false;
    bool bad_sentinel = false;
    bool bad_index_count = false;                // index count 7 (not a multiple of 3)
    bool bad_index = false;                      // one index = 99 (>= vertex count)
    std::optional<std::uint32_t> material_count; // header override (nullopt = keep 1)
    std::uint32_t vertex_count = 0;              // vertex count override (0 = keep 4)
    std::uint32_t repeated_count = 0;            // SoA count word override (0 = keep 4)
};

// 49-byte header + one material's name/textures/constants/opacity prefix.
// constant_value != 0 overrides the shipped twelve-1.0/four-0.0 invariant.
void put_prologue(Bytes &out, std::string_view material_name, const Corrupt &corrupt = {},
                  float constant_value = 0.0f, float opacity = 1.0f,
                  std::array<float, 3> bounds_min = {-1.0f, -1.0f, -1.0f},
                  std::array<float, 3> bounds_max = {1.0f, 1.0f, 1.0f}) {
    put_u32(out, corrupt.version);
    if (corrupt.bad_magic) {
        out.insert(out.end(), {'X', 'B', 'M', 'D', 'L'});
    } else {
        out.insert(out.end(), {'R', 'B', 'M', 'D', 'L'});
    }
    put_u32(out, 1); // lod
    put_u32(out, 3); // flags
    put_u32(out, 1); // unknown_11
    for (float value : bounds_min)
        put_f32(out, value);
    for (float value : bounds_max)
        put_f32(out, value);
    put_u32(out, corrupt.material_count.value_or(1u));
    put_str(out, material_name);
    put_str(out, "a.dds");
    put_str(out, "");
    put_str(out, "");
    put_str(out, "");
    if (constant_value != 0.0f) {
        for (int i = 0; i < 16; ++i)
            put_f32(out, constant_value);
    } else {
        for (int i = 0; i < 12; ++i)
            put_f32(out, 1.0f);
        for (int i = 0; i < 4; ++i)
            put_f32(out, 0.0f);
    }
    put_f32(out, opacity);
}

// Index block: count u32, u16 indices, sentinel u32.
void put_index_block(Bytes &out, const Corrupt &corrupt, std::span<const std::uint16_t> indices) {
    std::uint32_t count = static_cast<std::uint32_t>(indices.size());
    if (corrupt.bad_index_count)
        count = 7;
    put_u32(out, count);
    for (std::size_t i = 0; i < indices.size(); ++i) {
        std::uint32_t value = indices[i];
        if (corrupt.bad_index && i == 1)
            value = 99;
        put_u16(out, value);
    }
    put_u32(out, corrupt.bad_sentinel ? 0x12345678u : kSentinel);
}

std::uint32_t fixture_vertex_count(const Corrupt &corrupt) {
    return corrupt.vertex_count != 0 ? corrupt.vertex_count : 4u;
}

// --- interleaved family builders ---------------------------------------------

// Generic 24-byte family: pos@0, encoded normal@12, uv@16.
Bytes make_rbm_interleaved24(std::string_view name = "Diffuse", const Corrupt &corrupt = {},
                             std::array<float, 3> first_position = {0.0f, 0.0f, 0.0f},
                             bool write_tail = true, float constant_value = 0.0f,
                             float opacity = 1.0f) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name, corrupt, constant_value, opacity);
    put_u32(bytes, 3); // primitive
    put_u32(bytes, fixture_vertex_count(corrupt));
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        const auto &position = i == 0 ? first_position : kQuad[i];
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
    }
    if (write_tail)
        put_u32(bytes, kTailWord);
    put_index_block(bytes, corrupt, kIndices);
    return bytes;
}

// Legacy interleaved records (other-cased names and VegetationTex1Legacy):
// i8 normal@12, uv at uv_offset (16 for *Bump legacy, 24 for vegetation).
Bytes make_rbm_legacy_interleaved(std::string_view name, std::uint32_t stride,
                                  std::uint32_t uv_offset = 16) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        const std::size_t record_begin = bytes.size();
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        for (std::int8_t value : kLegacyNormal)
            put_u8(bytes, static_cast<std::uint8_t>(value));
        put_u8(bytes, 0); // padding
        while (bytes.size() < record_begin + uv_offset)
            put_u8(bytes, 0);
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        while (bytes.size() < record_begin + stride)
            put_u8(bytes, 0);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// SoA positions + count word + 12-byte attributes (uv@0, encoded normal@8).
Bytes make_rbm_soa12(std::string_view name = "CarPaint", const Corrupt &corrupt = {}) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name, corrupt);
    put_u32(bytes, 3);
    put_u32(bytes, fixture_vertex_count(corrupt));
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    put_u32(bytes, corrupt.repeated_count != 0 ? corrupt.repeated_count : 4u);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, corrupt, kIndices);
    return bytes;
}

// SoA 16-byte attributes: uv@0, colour word@8, encoded normal@12. The exact
// DiffuseVertexColors/WaterSurface branch decodes colour@8 + normal@12.
Bytes make_rbm_soa16(std::string_view name) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        bytes.insert(bytes.end(), kRawColor.begin(), kRawColor.end());
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// Legacy SoA16 (other-cased names): uv@0, i8 normal@8, raw colour@12.
Bytes make_rbm_soa16_legacy(std::string_view name) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        for (std::int8_t value : kLegacyNormal)
            put_u8(bytes, static_cast<std::uint8_t>(value));
        put_u8(bytes, 0);                              // padding
        bytes.insert(bytes.end(), {10, 20, 200, 255}); // raw colour word@12
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// 32-byte basis bump: pos@0, COLOR0/1/2@12/16/20, uv@24.
Bytes make_rbm_basis32(std::string_view name) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    static constexpr std::array<std::array<std::uint8_t, 4>, 3> kBasis = {{
        {255, 128, 0, 0},   // COLOR0 -> (-1, ~1/255, 1)
        {0, 128, 255, 0},   // COLOR1 -> (1, ~1/255, -1)
        {128, 255, 128, 0}, // COLOR2 -> (~1/255, 1, ~1/255)
    }};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        for (const auto &word : kBasis)
            bytes.insert(bytes.end(), word.begin(), word.end());
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// 36-byte basis bump: basis@12/16/20, raw COLOR3@24, uv@28.
Bytes make_rbm_basis36(std::string_view name) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    static constexpr std::array<std::array<std::uint8_t, 4>, 3> kBasis = {{
        {255, 128, 0, 0},
        {0, 128, 255, 0},
        {128, 255, 128, 0},
    }};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        for (const auto &word : kBasis)
            bytes.insert(bytes.end(), word.begin(), word.end());
        bytes.insert(bytes.end(), kRawColor.begin(), kRawColor.end());
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// FacadeVertexColors 28-byte record: raw COLOR0@12, encoded COLOR1@16, uv@20.
Bytes make_rbm_facade_vertex_colors(std::string_view name = "FacadeVertexColors") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        bytes.insert(bytes.end(), kRawColor.begin(), kRawColor.end());
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// Exact VegetationTex1: FLOAT3 normal@12 stored verbatim, uv@24.
Bytes make_rbm_vegetation_tex1(std::string_view name = "VegetationTex1") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        put_f32(bytes, 0.5f);
        put_f32(bytes, -0.25f);
        put_f32(bytes, 1.0f);
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// VegetationDetailVertexColors 44-byte record: FLOAT3 normal@12, raw
// colour@24, uv@28, deferred second UV@36 (sentinel floats 9.0/8.0 here).
Bytes make_rbm_vegetation_detail(std::string_view name = "VegetationDetailVertexColors") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        put_f32(bytes, 0.0f);
        put_f32(bytes, 0.0f);
        put_f32(bytes, 1.0f);
        bytes.insert(bytes.end(), kRawColor.begin(), kRawColor.end());
        put_f32(bytes, 0.125f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f - static_cast<float>(i) * 0.25f);
        put_f32(bytes, 9.0f); // deferred detail pair@36
        put_f32(bytes, 8.0f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// VegetationFoliageBillboard 40-byte record: pos@0, packed words@12/16/20,
// uv@24, card data@32/36.
Bytes make_rbm_foliage_billboard(std::string_view name = "VegetationFoliageBillboard") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 1, 3, 2};
    static constexpr std::array<std::array<float, 3>, 4> kCentres = {{
        {0.0f, 0.5f, 0.0f},
        {0.5f, 0.5f, 0.0f},
        {1.0f, 0.5f, 0.0f},
        {0.5f, 1.0f, 0.0f},
    }};
    static constexpr std::array<std::array<float, 2>, 4> kCornerUvs = {{
        {0.0f, 1.0f},
        {1.0f, 1.0f},
        {0.0f, 0.0f},
        {1.0f, 0.0f},
    }};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < 4; ++i) {
        put_f32(bytes, kCentres[i][0]);
        put_f32(bytes, kCentres[i][1]);
        put_f32(bytes, kCentres[i][2]);
        put_u32(bytes, 1);           // flag word@12
        put_u32(bytes, 0x007f0000u); // packed axis@16
        put_u32(bytes, 0x00007f00u); // packed axis@20
        put_f32(bytes, kCornerUvs[i][0]);
        put_f32(bytes, kCornerUvs[i][1]);
        put_f32(bytes, 0.1f); // card scale@32
        put_f32(bytes, 0.1f); // card data@36
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// EmissiveAlpha/AdditiveAlpha/Movie 20-byte record: pos@0, float uv@12.
Bytes make_rbm_emissive(std::string_view name) {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.75f - static_cast<float>(i) * 0.125f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// Halo 20-byte record: pos@0, COLOR0 corner@12 (uv = {byte14,byte13}/255),
// COLOR1 tint@16.
Bytes make_rbm_halo(std::string_view name = "Halo") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    static constexpr std::array<std::array<std::uint8_t, 4>, 4> kCorners = {{
        {0, 64, 128, 0}, // uv = (128, 64)/255
        {0, 128, 255, 0},
        {0, 0, 0, 0},
        {0, 0, 255, 0},
    }};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        bytes.insert(bytes.end(), kCorners[i].begin(), kCorners[i].end());
        bytes.insert(bytes.end(), kRawColor.begin(), kRawColor.end()); // tint@16
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// Closed unit cube in the Generic24 family for the signed-volume sign test.
// `reversed` swaps each triangle's winding.
Bytes make_rbm_cube(bool reversed = false) {
    static constexpr std::array<std::array<float, 3>, 8> kCube = {{
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 1.0f},
        {1.0f, 0.0f, 1.0f},
        {1.0f, 1.0f, 1.0f},
        {0.0f, 1.0f, 1.0f},
    }};
    // Outward CCW in right-handed space (docs/decoding-reference.md 2.4).
    static constexpr std::array<std::uint16_t, 36> kOutward = {
        0, 3, 2, 0, 2, 1, 4, 5, 6, 4, 6, 7, 0, 4, 7, 0, 7, 3,
        1, 2, 6, 1, 6, 5, 0, 1, 5, 0, 5, 4, 3, 7, 6, 3, 6, 2,
    };
    Bytes bytes;
    put_prologue(bytes, "Diffuse", {}, 0.0f, 1.0f, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
    put_u32(bytes, 3);
    put_u32(bytes, 8);
    for (const auto &position : kCube) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(bytes, 0.0f);
        put_f32(bytes, 0.0f);
    }
    put_u32(bytes, kTailWord);
    put_u32(bytes, 36);
    for (std::size_t i = 0; i < kOutward.size(); i += 3) {
        if (reversed) {
            put_u16(bytes, kOutward[i]);
            put_u16(bytes, kOutward[i + 2]);
            put_u16(bytes, kOutward[i + 1]);
        } else {
            put_u16(bytes, kOutward[i]);
            put_u16(bytes, kOutward[i + 1]);
            put_u16(bytes, kOutward[i + 2]);
        }
    }
    put_u32(bytes, kSentinel);
    return bytes;
}

// Open sheet: a flat quad in the z=0 plane (zero signed volume).
Bytes make_rbm_open_sheet() {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, "EmissiveAlpha");
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
        put_f32(bytes, 0.0f);
        put_f32(bytes, 0.0f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// SoA material where BOTH the 12-byte and the 16-byte attribute interpretation
// validate structurally: the parser must reject the ambiguity instead of
// guessing. CarPaint (Soa12) with 4 vertices; after the 48-byte attribute
// stream a first index block (count 3) is placed, then a second one 16 bytes
// later so both candidates see a valid count/indices/sentinel.
Bytes make_rbm_soa_ambiguous() {
    Bytes bytes;
    put_prologue(bytes, "CarPaint");
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    put_u32(bytes, 4); // repeated count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
    }
    // 12-byte candidate: tail (4 don't-care), count 3, indices, sentinel.
    put_u32(bytes, 0);
    put_u32(bytes, 3);
    put_u16(bytes, 0);
    put_u16(bytes, 1);
    put_u16(bytes, 2);
    put_u32(bytes, kSentinel);
    // 16-byte candidate: its tail overlaps the first sentinel's last two
    // bytes; two don't-care bytes, then count 3, indices, sentinel.
    put_u8(bytes, 0);
    put_u8(bytes, 0);
    put_u32(bytes, 3);
    put_u16(bytes, 0);
    put_u16(bytes, 1);
    put_u16(bytes, 2);
    put_u32(bytes, kSentinel);
    return bytes;
}

// --- skinned fixture ----------------------------------------------------------

struct SkinnedSpec {
    std::vector<std::uint32_t> palette = {11};
    std::array<std::array<std::uint8_t, 4>, 4> weights = {
        {{0, 0, 255, 0}, {0, 0, 255, 0}, {0, 0, 255, 0}, {0, 0, 255, 0}}};
    std::array<std::array<std::uint8_t, 4>, 4> palette_indices = {
        {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}};
    std::uint32_t palette_flag = 1;
    std::uint32_t palette_count = 0; // 0 = vertex count
    bool bad_filler = false;         // real value after the 0xffffffff terminator
};

// 28-byte attribute records (encoded normal, tangent, bitangent, uv0, uv1)
// plus the bone stream: repeated count, N x 8 bytes, 21-word palette.
Bytes make_rbm_skinned(const SkinnedSpec &spec, std::string_view name = "ShirtSkinnedBump") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, name);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    put_u32(bytes, 4); // repeated count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        bytes.insert(bytes.end(), {255, 127, 127, 128}); // encoded normal (alpha 128)
        bytes.insert(bytes.end(), {127, 127, 255, 128}); // tangent
        bytes.insert(bytes.end(), {127, 255, 127, 128}); // bitangent
        put_f32(bytes, static_cast<float>(i) * 0.25f);   // uv0@12
        put_f32(bytes, 0.5f);
        put_f32(bytes, static_cast<float>(i) * 0.25f); // uv1@20
        put_f32(bytes, 0.5f);
    }
    // Bone stream: repeated count, per-vertex weights + palette indices, then
    // the 21-word palette block (3 header words + 18 palette/filler words).
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < 4; ++i) {
        for (std::size_t slot = 0; slot < 4; ++slot)
            put_u8(bytes, spec.weights[i][slot]);
        for (std::size_t slot = 0; slot < 4; ++slot)
            put_u8(bytes, spec.palette_indices[i][slot]);
    }
    put_u32(bytes, spec.palette_flag);
    put_u32(bytes, spec.palette_count != 0 ? spec.palette_count : 4u);
    put_u32(bytes, 0);
    for (std::size_t entry = 0; entry < 18; ++entry) {
        if (entry < spec.palette.size()) {
            put_u32(bytes, spec.palette[entry]);
        } else if (spec.bad_filler && entry == spec.palette.size() + 1) {
            put_u32(bytes, 12); // invalid: real value after the terminator
        } else {
            put_u32(bytes, 0xffffffffu);
        }
    }
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

// Two-material file: Generic24 then SoA12.
Bytes make_rbm_two_materials() {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    put_prologue(bytes, "Diffuse");
    patch_u32(bytes, 0x2d, 2); // material_count = 2
    // First material: Generic24 quad.
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, kQuad[i][0]);
        put_f32(bytes, kQuad[i][1]);
        put_f32(bytes, kQuad[i][2]);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        put_f32(bytes, 0.25f + static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    // Second material: CarPaint SoA12 quad with a distinct texture name.
    put_str(bytes, "CarPaint");
    put_str(bytes, "");
    put_str(bytes, "b.dds");
    put_str(bytes, "");
    put_str(bytes, "");
    for (int i = 0; i < 12; ++i)
        put_f32(bytes, 1.0f);
    for (int i = 0; i < 4; ++i)
        put_f32(bytes, 0.0f);
    put_f32(bytes, 1.0f);
    put_u32(bytes, 3);
    put_u32(bytes, 4);
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        bytes.insert(bytes.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
    }
    put_u32(bytes, kTailWord);
    put_index_block(bytes, {}, kIndices);
    return bytes;
}

} // namespace

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------

TEST_CASE("rbm header: valid header fields are preserved") {
    Bytes bytes = make_rbm_interleaved24();
    patch_u32(bytes, 0x09, 2);          // lod (arbitrary, preserved)
    patch_u32(bytes, 0x0d, 7);          // flags
    patch_u32(bytes, 0x11, 0x11223344); // unknown_11 preserved, not coerced
    auto result = jc_parse_rbm(bytes, "fixture");
    REQUIRE(result);
    const RbmModel &model = result.value();
    REQUIRE(model.header.format_version == 5);
    REQUIRE(model.header.lod == 2);
    REQUIRE(model.header.flags == 7);
    REQUIRE(model.header.unknown_11 == 0x11223344u);
    REQUIRE(model.header.bounds.min == (std::array<float, 3>{-1.0f, -1.0f, -1.0f}));
    REQUIRE(model.header.bounds.max == (std::array<float, 3>{1.0f, 1.0f, 1.0f}));
    REQUIRE(model.header.material_count == 1);
    REQUIRE(model.materials.size() == 1);
    REQUIRE(model.provenance == JCProvenance::decoded);
    REQUIRE_FALSE(model.skinned);
}

TEST_CASE("rbm header: bad magic and bad version fail with source and offset") {
    Corrupt corrupt;
    corrupt.bad_magic = true;
    auto bad_magic = jc_parse_rbm(make_rbm_interleaved24("Diffuse", corrupt), "fixture");
    REQUIRE_FALSE(bad_magic);
    REQUIRE(bad_magic.error().code == JCErrorCode::malformed);
    REQUIRE(bad_magic.error().source == "fixture");
    REQUIRE(bad_magic.error().offset == 4);

    Corrupt wrong_version;
    wrong_version.version = 4;
    auto bad_version = jc_parse_rbm(make_rbm_interleaved24("Diffuse", wrong_version), "fixture");
    REQUIRE_FALSE(bad_version);
    REQUIRE(bad_version.error().code == JCErrorCode::malformed);
    REQUIRE(bad_version.error().offset == 0);
}

TEST_CASE("rbm header: short input and implausible counts fail") {
    const Bytes full = make_rbm_interleaved24();
    auto short_input =
        jc_parse_rbm(std::span<const std::uint8_t>(full.data(), full.size() - 1), "fixture");
    REQUIRE_FALSE(short_input);
    REQUIRE(short_input.error().code == JCErrorCode::malformed);

    Corrupt zero_materials;
    zero_materials.material_count = 0;
    REQUIRE_FALSE(jc_parse_rbm(make_rbm_interleaved24("Diffuse", zero_materials), "fixture"));

    Corrupt many_materials;
    many_materials.material_count = 129; // above the 128 cap
    REQUIRE_FALSE(jc_parse_rbm(make_rbm_interleaved24("Diffuse", many_materials), "fixture"));

    // Vertex count above the 1,000,000 cap must fail before any allocation.
    Corrupt huge_vertices;
    huge_vertices.vertex_count = 1000001;
    auto huge = jc_parse_rbm(make_rbm_interleaved24("Diffuse", huge_vertices), "fixture");
    REQUIRE_FALSE(huge);
    REQUIRE(huge.error().code == JCErrorCode::malformed);
}

TEST_CASE("rbm bounds: inverted and non-finite bounds fail") {
    Bytes bad_bounds = make_rbm_interleaved24("Diffuse");
    patch_f32_at(bad_bounds, 0x15, 2.0f); // bounds_min.x = 2.0 > max.x = 1.0
    auto inverted_result = jc_parse_rbm(bad_bounds, "fixture");
    REQUIRE_FALSE(inverted_result);
    REQUIRE(inverted_result.error().code == JCErrorCode::malformed);

    Bytes nan_bounds = make_rbm_interleaved24("Diffuse");
    patch_f32_at(nan_bounds, 0x21, std::numeric_limits<float>::quiet_NaN()); // bounds_max.x
    auto nan_result = jc_parse_rbm(nan_bounds, "fixture");
    REQUIRE_FALSE(nan_result);
    REQUIRE(nan_result.error().code == JCErrorCode::malformed);
}

TEST_CASE("rbm positions: finite and within declared bounds within 0.01") {
    // 1.05 is 0.05 outside the declared bound -> fail.
    auto outside =
        jc_parse_rbm(make_rbm_interleaved24("Diffuse", {}, {1.05f, 0.0f, 0.0f}), "fixture");
    REQUIRE_FALSE(outside);
    REQUIRE(outside.error().code == JCErrorCode::malformed);

    // 1.005 is 0.005 outside -> inside the 0.01 tolerance -> pass.
    auto inside =
        jc_parse_rbm(make_rbm_interleaved24("Diffuse", {}, {1.005f, 0.0f, 0.0f}), "fixture");
    REQUIRE(inside);

    // Non-finite position fails.
    auto nan =
        jc_parse_rbm(make_rbm_interleaved24("Diffuse", {},
                                            {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f}),
                     "fixture");
    REQUIRE_FALSE(nan);
    REQUIRE(nan.error().code == JCErrorCode::malformed);

    // Positions exactly on the declared bound pass.
    auto on_bound = jc_parse_rbm(make_rbm_cube(false), "fixture");
    REQUIRE(on_bound);
}

// ---------------------------------------------------------------------------
// Material stream, sentinels, indices, tails, trailing bytes
// ---------------------------------------------------------------------------

TEST_CASE("rbm material stream: two materials, sentinels and source ranges") {
    const Bytes bytes = make_rbm_two_materials();
    auto result = jc_parse_rbm(bytes, "fixture");
    REQUIRE(result);
    const RbmModel &model = result.value();
    REQUIRE(model.header.material_count == 2);
    REQUIRE(model.materials.size() == 2);

    const RbmMaterial &first = model.materials[0];
    const RbmMaterial &second = model.materials[1];
    REQUIRE(first.name == "Diffuse");
    REQUIRE(second.name == "CarPaint");
    REQUIRE(first.textures[0] == "a.dds");
    REQUIRE(first.textures[1].empty());
    REQUIRE(second.textures[1] == "b.dds");

    // Blocks are contiguous and the first begins right after the 49-byte header.
    REQUIRE(first.source.block.begin == 0x31);
    REQUIRE(second.source.block.begin == first.source.block.end);
    REQUIRE(second.source.block.end == bytes.size());

    // The sentinel word sits exactly at the recorded range; the name range
    // holds the name characters; the index range holds index_count u16 values.
    for (const RbmMaterial *material : {&first, &second}) {
        REQUIRE(material->source.sentinel.end - material->source.sentinel.begin == 4);
        REQUIRE(read_u32_le(bytes, static_cast<std::size_t>(material->source.sentinel.begin)) ==
                kSentinel);
        const std::string_view name_from_source(
            reinterpret_cast<const char *>(bytes.data() + material->source.name.begin),
            material->source.name.end - material->source.name.begin);
        REQUIRE(name_from_source == material->name);
        REQUIRE(material->source.indices.end - material->source.indices.begin ==
                static_cast<JCOffset>(material->index_count) * 2);
        REQUIRE(material->index_count == 6);
        REQUIRE(material->index_count % 3 == 0);
    }

    // Tail words are preserved as stored.
    REQUIRE(first.tail == (std::vector<std::uint8_t>{0xef, 0xbe, 0xad, 0xde}));
    REQUIRE(first.source.tail.end - first.source.tail.begin == 4);
    REQUIRE(first.layout.tail_bytes == 4);
}

TEST_CASE("rbm material stream: DecalPoster has no tail word") {
    auto result =
        jc_parse_rbm(make_rbm_interleaved24("DecalPoster", {}, {0, 0, 0}, false), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::GenericInterleaved24);
    REQUIRE(material.layout.tail_bytes == 0);
    REQUIRE(material.tail.empty());
    REQUIRE(material.source.tail.begin == 0);
    REQUIRE(material.index_count == 6);
}

TEST_CASE("rbm indices: sentinel mismatch, bad count and out-of-range indices fail") {
    Corrupt bad_sentinel;
    bad_sentinel.bad_sentinel = true;
    auto sentinel = jc_parse_rbm(make_rbm_interleaved24("Diffuse", bad_sentinel), "fixture");
    REQUIRE_FALSE(sentinel);
    REQUIRE(sentinel.error().code == JCErrorCode::malformed);

    Corrupt bad_count;
    bad_count.bad_index_count = true;
    auto count = jc_parse_rbm(make_rbm_interleaved24("Diffuse", bad_count), "fixture");
    REQUIRE_FALSE(count);
    REQUIRE(count.error().code == JCErrorCode::malformed);

    Corrupt bad_index;
    bad_index.bad_index = true;
    auto index = jc_parse_rbm(make_rbm_interleaved24("Diffuse", bad_index), "fixture");
    REQUIRE_FALSE(index);
    REQUIRE(index.error().code == JCErrorCode::malformed);
}

TEST_CASE("rbm SoA: count word mismatch and structural ambiguity fail") {
    Corrupt mismatch;
    mismatch.repeated_count = 5;
    auto bad_count = jc_parse_rbm(make_rbm_soa12("CarPaint", mismatch), "fixture");
    REQUIRE_FALSE(bad_count);
    REQUIRE(bad_count.error().reason.find("count word") != std::string::npos);

    auto ambiguous = jc_parse_rbm(make_rbm_soa_ambiguous(), "fixture");
    REQUIRE_FALSE(ambiguous);
    REQUIRE(ambiguous.error().code == JCErrorCode::malformed);
    REQUIRE(ambiguous.error().reason.find("ambiguous") != std::string::npos);
}

TEST_CASE("rbm trailing: up to 3 NUL bytes accepted, garbage rejected") {
    Bytes padded = make_rbm_interleaved24();
    padded.insert(padded.end(), 3, 0);
    REQUIRE(jc_parse_rbm(padded, "fixture"));

    Bytes over = make_rbm_interleaved24();
    over.insert(over.end(), 4, 0);
    REQUIRE_FALSE(jc_parse_rbm(over, "fixture"));

    Bytes non_zero = make_rbm_interleaved24();
    non_zero.insert(non_zero.end(), 2, 0);
    non_zero.push_back(1);
    REQUIRE_FALSE(jc_parse_rbm(non_zero, "fixture"));
}

TEST_CASE("rbm truncation: every proper prefix of a valid entry fails") {
    const Bytes valid = make_rbm_interleaved24();
    REQUIRE(jc_parse_rbm(valid, "fixture"));
    for (std::size_t length = 0; length < valid.size(); ++length) {
        auto result = jc_parse_rbm(std::span<const std::uint8_t>(valid.data(), length), "fixture");
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("rbm constants and opacity: preserved as stored, not coerced") {
    auto result =
        jc_parse_rbm(make_rbm_interleaved24("Diffuse", {}, {0, 0, 0}, true, 2.0f, 0.5f), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    for (float constant : material.constants)
        REQUIRE(constant == Approx(2.0f));
    REQUIRE(material.opacity == Approx(0.5f));
    REQUIRE(material.primitive == 3);

    // Shipped invariant: twelve 1.0 then four 0.0.
    auto shipped = jc_parse_rbm(make_rbm_interleaved24(), "fixture");
    REQUIRE(shipped);
    const RbmMaterial &shipped_material = shipped.value().materials[0];
    for (int i = 0; i < 12; ++i)
        REQUIRE(shipped_material.constants[i] == Approx(1.0f));
    for (int i = 12; i < 16; ++i)
        REQUIRE(shipped_material.constants[i] == Approx(0.0f));
    REQUIRE(shipped_material.opacity == Approx(1.0f));
}

TEST_CASE("rbm unknown material name fails with unsupported") {
    auto result = jc_parse_rbm(make_rbm_interleaved24("NoSuchMaterial"), "fixture");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::unsupported);
    REQUIRE(result.error().reason.find("unsupported material layout") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Per-family decode (exact bytes pinned)
// ---------------------------------------------------------------------------

TEST_CASE("rbm family: generic interleaved 24 (Diffuse)") {
    auto result = jc_parse_rbm(make_rbm_interleaved24("Diffuse"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::GenericInterleaved24);
    REQUIRE(material.layout.record_stride == 24);
    REQUIRE(material.layout.has_normals);
    REQUIRE(material.layout.has_uvs);
    REQUIRE_FALSE(material.layout.has_basis);
    REQUIRE(material.vertex_count == 4);

    // Positions: source-local, Y-up, metres, no conversion.
    REQUIRE(material.positions.size() == 12);
    for (std::size_t i = 0; i < 4; ++i) {
        REQUIRE(material.positions[i * 3 + 0] == Approx(kQuad[i][0]));
        REQUIRE(material.positions[i * 3 + 1] == Approx(kQuad[i][1]));
        REQUIRE(material.positions[i * 3 + 2] == Approx(kQuad[i][2]));
    }

    // Encoded normal rule: D3DCOLOR memory B,G,R,A -> (2R/255-1, 2G/255-1,
    // 2B/255-1). Word {255,128,0,0} -> (-1, ~1/255, 1).
    REQUIRE(material.normals.size() == 12);
    REQUIRE(material.normals[0] == Approx(-1.0f));
    REQUIRE(material.normals[1] == encoded_channel(128));
    REQUIRE(material.normals[2] == Approx(1.0f));

    // UV@16.
    REQUIRE(material.uvs.size() == 8);
    REQUIRE(material.uvs[0] == Approx(0.25f));
    REQUIRE(material.uvs[1] == Approx(0.5f));
    REQUIRE(material.uvs[7] == Approx(0.5f));

    REQUIRE(material.indices == (std::vector<std::uint16_t>{0, 1, 2, 0, 2, 3}));
    REQUIRE(material.vertex_colors.empty());
    REQUIRE(material.color_words.empty());
    REQUIRE(material.basis0.empty());
}

TEST_CASE("rbm family: SoA12 (CarPaint)") {
    auto result = jc_parse_rbm(make_rbm_soa12("CarPaint"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::Soa12);
    REQUIRE(material.layout.record_stride == 12);
    REQUIRE(material.layout.attribute_stride == 12);
    REQUIRE(material.source.count_word.end - material.source.count_word.begin == 4);
    REQUIRE(material.source.attribute_stream.begin == material.source.count_word.end);

    for (std::size_t i = 0; i < 4; ++i) {
        REQUIRE(material.positions[i * 3 + 0] == Approx(kQuad[i][0]));
        REQUIRE(material.uvs[i * 2 + 0] == Approx(static_cast<float>(i) * 0.25f));
        REQUIRE(material.uvs[i * 2 + 1] == Approx(0.5f));
        // Encoded normal@8.
        REQUIRE(material.normals[i * 3 + 0] == Approx(-1.0f));
        REQUIRE(material.normals[i * 3 + 1] == encoded_channel(128));
        REQUIRE(material.normals[i * 3 + 2] == Approx(1.0f));
    }
    REQUIRE(material.color_words.empty());
    REQUIRE(material.tail == (std::vector<std::uint8_t>{0xef, 0xbe, 0xad, 0xde}));
}

TEST_CASE("rbm family: SoA16 exact DiffuseVertexColors (colour@8, normal@12)") {
    auto result = jc_parse_rbm(make_rbm_soa16("DiffuseVertexColors"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::Soa16VertexColors);
    REQUIRE(material.layout.attribute_stride == 16);

    // Raw colour word@8 preserved as stored and decoded (R,G,B)/255.
    REQUIRE(material.color_words.size() == 4);
    REQUIRE(material.color_words[0] == kRawColor);
    REQUIRE(material.vertex_colors[0] == Approx(90.0f / 255.0f));
    REQUIRE(material.vertex_colors[1] == Approx(60.0f / 255.0f));
    REQUIRE(material.vertex_colors[2] == Approx(30.0f / 255.0f));

    // Encoded normal@12.
    REQUIRE(material.normals[0] == Approx(-1.0f));
    REQUIRE(material.normals[2] == Approx(1.0f));
    REQUIRE(material.uvs[1] == Approx(0.5f));
}

TEST_CASE("rbm family: legacy SoA16 other-cased (i8 normal@8, raw colour@12)") {
    auto result = jc_parse_rbm(make_rbm_soa16_legacy("diffusevertexcolors"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::Soa16Legacy);
    REQUIRE(material.layout.attribute_stride == 16);

    // Legacy packed normal: signed i8 / 127. Bytes (0, 64, -128).
    REQUIRE(material.normals[0] == Approx(0.0f));
    REQUIRE(material.normals[1] == Approx(64.0f / 127.0f));
    REQUIRE(material.normals[2] == Approx(-128.0f / 127.0f));

    // Raw colour word@12 preserved and decoded.
    REQUIRE(material.color_words[0] == (std::array<std::uint8_t, 4>{10, 20, 200, 255}));
    REQUIRE(material.vertex_colors[0] == Approx(200.0f / 255.0f));
    REQUIRE(material.vertex_colors[2] == Approx(10.0f / 255.0f));
}

TEST_CASE("rbm family: 32-byte basis bump (FacadeBump)") {
    auto result = jc_parse_rbm(make_rbm_basis32("FacadeBump"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::BumpBasis32);
    REQUIRE(material.layout.record_stride == 32);
    REQUIRE(material.layout.has_basis);
    // No i8 normal stream is invented for basis families.
    REQUIRE(material.normals.empty());

    // COLOR0 = world normal/Z basis: {255,128,0,0} -> (-1, ~1/255, 1).
    REQUIRE(material.basis0[0][0] == Approx(-1.0f));
    REQUIRE(material.basis0[0][1] == encoded_channel(128));
    REQUIRE(material.basis0[0][2] == Approx(1.0f));
    // COLOR1 = X basis: {0,128,255,0} -> (1, ~1/255, -1).
    REQUIRE(material.basis1[0][0] == Approx(1.0f));
    REQUIRE(material.basis1[0][2] == Approx(-1.0f));
    // COLOR2 = Y basis: {128,255,128,0} -> (~1/255, 1, ~1/255).
    REQUIRE(material.basis2[0][0] == encoded_channel(128));
    REQUIRE(material.basis2[0][1] == Approx(1.0f));

    // UV@24.
    REQUIRE(material.uvs[0] == Approx(0.25f));
    REQUIRE(material.uvs[1] == Approx(0.75f));
}

TEST_CASE("rbm family: 36-byte basis bump (FacadeVertexColorsBump)") {
    auto result = jc_parse_rbm(make_rbm_basis36("FacadeVertexColorsBump"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::BumpBasis36);
    REQUIRE(material.layout.record_stride == 36);
    REQUIRE(material.layout.has_basis);
    REQUIRE(material.normals.empty());
    REQUIRE(material.basis0.size() == 4);

    // Raw COLOR3@24 -> (R,G,B)/255.
    REQUIRE(material.vertex_colors[0] == Approx(90.0f / 255.0f));
    REQUIRE(material.vertex_colors[2] == Approx(30.0f / 255.0f));
    // UV@28.
    REQUIRE(material.uvs[0] == Approx(0.25f));
}

TEST_CASE("rbm family: FacadeVertexColors 28 (raw COLOR0@12, encoded COLOR1@16)") {
    auto result = jc_parse_rbm(make_rbm_facade_vertex_colors(), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::FacadeVertexColors28);
    REQUIRE(material.layout.record_stride == 28);
    REQUIRE(material.vertex_colors[0] == Approx(90.0f / 255.0f));
    REQUIRE(material.normals[0] == Approx(-1.0f));
    REQUIRE(material.normals[2] == Approx(1.0f));
    REQUIRE(material.uvs[0] == Approx(0.0f));
    REQUIRE(material.uvs[1] == Approx(0.5f));
}

TEST_CASE("rbm family: exact VegetationTex1 FLOAT3 normal@12 verbatim") {
    auto result = jc_parse_rbm(make_rbm_vegetation_tex1("VegetationTex1"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::VegetationTex1Float32);
    // Stored verbatim: no 2c-1 step.
    REQUIRE(material.normals[0] == Approx(0.5f));
    REQUIRE(material.normals[1] == Approx(-0.25f));
    REQUIRE(material.normals[2] == Approx(1.0f));
    REQUIRE(material.uvs[0] == Approx(0.25f));
    REQUIRE(material.uvs[1] == Approx(0.75f));
}

TEST_CASE("rbm family: VegetationTex1A legacy packed normal@12, uv@24") {
    auto result = jc_parse_rbm(make_rbm_legacy_interleaved("VegetationTex1A", 32, 24), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::VegetationTex1Legacy);
    // i8/127 decode of (0, 64, -128).
    REQUIRE(material.normals[0] == Approx(0.0f));
    REQUIRE(material.normals[1] == Approx(64.0f / 127.0f));
    REQUIRE(material.normals[2] == Approx(-128.0f / 127.0f));
    REQUIRE(material.uvs[0] == Approx(0.0f));
    REQUIRE(material.uvs[1] == Approx(0.5f));
}

TEST_CASE("rbm family: VegetationDetailVertexColors 44 (second UV preserved raw)") {
    auto result =
        jc_parse_rbm(make_rbm_vegetation_detail("VegetationDetailVertexColors"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::VegetationDetail44);
    REQUIRE(material.layout.record_stride == 44);
    REQUIRE(material.normals[0] == Approx(0.0f));
    REQUIRE(material.normals[2] == Approx(1.0f));
    REQUIRE(material.vertex_colors[0] == Approx(90.0f / 255.0f));
    REQUIRE(material.uvs[0] == Approx(0.125f));
    REQUIRE(material.uvs[1] == Approx(0.75f));

    // The deferred second UV@36 is preserved as stored: 9.0f and 8.0f.
    REQUIRE(material.second_uv_words.size() == 4);
    const std::array<std::uint8_t, 8> expected_second = {0x00, 0x00, 0x10, 0x41,
                                                         0x00, 0x00, 0x00, 0x41};
    REQUIRE(material.second_uv_words[0] == expected_second);
}

TEST_CASE("rbm family: VegetationFoliageBillboard 40 (words preserved raw)") {
    auto result = jc_parse_rbm(make_rbm_foliage_billboard("VegetationFoliageBillboard"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::VegetationFoliageBillboard40);
    REQUIRE(material.layout.record_stride == 40);
    REQUIRE(material.layout.has_uvs);
    // No normal is invented from the packed card words.
    REQUIRE(material.normals.empty());

    // Positions are the stored card centres: (0,0.5,0), (0.5,0.5,0), (1,0.5,0), (0.5,1,0).
    REQUIRE(material.positions[0] == Approx(0.0f));
    REQUIRE(material.positions[1] == Approx(0.5f));
    REQUIRE(material.positions[4] == Approx(0.5f));
    REQUIRE(material.positions[6] == Approx(1.0f));
    REQUIRE(material.positions[10] == Approx(1.0f));

    // UV@24 corner pairs.
    REQUIRE(material.uvs[0] == Approx(0.0f));
    REQUIRE(material.uvs[1] == Approx(1.0f));
    REQUIRE(material.uvs[6] == Approx(1.0f));
    REQUIRE(material.uvs[7] == Approx(0.0f));

    // Packed words@12..24 and card data@32..40 preserved as stored.
    REQUIRE(material.packed_words[0] ==
            (std::array<std::uint8_t, 12>{0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7f, 0x00, 0x00,
                                          0x7f, 0x00, 0x00}));
    const std::array<std::uint8_t, 8> expected_card = {0xcd, 0xcc, 0xcc, 0x3d,
                                                       0xcd, 0xcc, 0xcc, 0x3d};
    REQUIRE(material.card_data_words[0] == expected_card);
}

TEST_CASE("rbm family: EmissiveAlpha/AdditiveAlpha/Movie 20 (uv@12, no normal)") {
    for (const char *name : {"EmissiveAlpha", "AdditiveAlpha", "Movie"}) {
        auto result = jc_parse_rbm(make_rbm_emissive(name), "fixture");
        REQUIRE(result);
        const RbmMaterial &material = result.value().materials[0];
        REQUIRE(material.layout.family == RbmMaterialFamily::EmissiveAlpha20);
        REQUIRE(material.layout.record_stride == 20);
        REQUIRE(material.normals.empty());
        REQUIRE(material.uvs[0] == Approx(0.25f));
        REQUIRE(material.uvs[1] == Approx(0.75f));
        REQUIRE(material.uvs[6] == Approx(1.0f));
        REQUIRE(material.uvs[7] == Approx(0.375f));
    }
}

TEST_CASE("rbm family: Halo 20 (corner UV {byte14,byte13}/255, tint@16)") {
    auto result = jc_parse_rbm(make_rbm_halo("Halo"), "fixture");
    REQUIRE(result);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.family == RbmMaterialFamily::Halo20);
    REQUIRE(material.layout.record_stride == 20);
    REQUIRE(material.normals.empty());

    // Corner word memory B,G,R,A = {0,64,128,0}: uv = (R,G)/255 = (128,64)/255.
    REQUIRE(material.uvs[0] == Approx(128.0f / 255.0f));
    REQUIRE(material.uvs[1] == Approx(64.0f / 255.0f));
    // Vertex 1 corner {0,128,255,0}: uv = (255,128)/255.
    REQUIRE(material.uvs[2] == Approx(1.0f));
    REQUIRE(material.uvs[3] == Approx(128.0f / 255.0f));

    // Tint COLOR1@16 raw (R,G,B)/255.
    REQUIRE(material.vertex_colors[0] == Approx(90.0f / 255.0f));
    REQUIRE(material.vertex_colors[2] == Approx(30.0f / 255.0f));
}

TEST_CASE("rbm family: other-cased legacy records keep legacy decode") {
    // Other-cased *Bump names: i8 normal@12, uv@16.
    auto bump32 = jc_parse_rbm(make_rbm_legacy_interleaved("facadebump", 32), "fixture");
    REQUIRE(bump32);
    REQUIRE(bump32.value().materials[0].layout.family == RbmMaterialFamily::LegacyBump32);
    REQUIRE(bump32.value().materials[0].normals[1] == Approx(64.0f / 127.0f));
    REQUIRE(bump32.value().materials[0].uvs[0] == Approx(0.0f));
    REQUIRE(bump32.value().materials[0].uvs[1] == Approx(0.5f));

    auto bump36 =
        jc_parse_rbm(make_rbm_legacy_interleaved("diffusevertexcolorsbump", 36), "fixture");
    REQUIRE(bump36);
    REQUIRE(bump36.value().materials[0].layout.family == RbmMaterialFamily::LegacyBump36);
    REQUIRE(bump36.value().materials[0].layout.record_stride == 36);

    auto detail44 =
        jc_parse_rbm(make_rbm_legacy_interleaved("vegetationdetailvertexcolors", 44), "fixture");
    REQUIRE(detail44);
    REQUIRE(detail44.value().materials[0].layout.family ==
            RbmMaterialFamily::VegetationDetail44Legacy);
    REQUIRE(detail44.value().materials[0].layout.record_stride == 44);
    REQUIRE(detail44.value().materials[0].second_uv_words.empty());
}

TEST_CASE("rbm family names: exact-name branches win over other-cased legacy") {
    struct NameCase {
        std::string_view name;
        RbmMaterialFamily family;
        int builder; // selects the fixture builder with the family's record shape
    };
    const std::array<NameCase, 39> kCases = {{
        {"Diffuse", RbmMaterialFamily::GenericInterleaved24, 0},
        {"Window", RbmMaterialFamily::GenericInterleaved24, 0},
        {"Specular", RbmMaterialFamily::GenericInterleaved24, 0},
        {"Facade", RbmMaterialFamily::GenericInterleaved24, 0},
        {"DiffuseAlpha", RbmMaterialFamily::GenericInterleaved24, 0},
        {"DecalPoster", RbmMaterialFamily::GenericInterleaved24, 0},
        {"CarPaint", RbmMaterialFamily::Soa12, 1},
        {"Chrome", RbmMaterialFamily::Soa12, 1},
        {"Road", RbmMaterialFamily::Soa12, 1},
        {"DecalAlpha", RbmMaterialFamily::Soa12, 1},
        {"DecalOverlay", RbmMaterialFamily::Soa12, 1},
        {"DecalFaction", RbmMaterialFamily::Soa12, 1},
        {"FactionDecal", RbmMaterialFamily::Soa12, 1},
        {"DiffuseVertexColors", RbmMaterialFamily::Soa16VertexColors, 2},
        {"WaterSurface", RbmMaterialFamily::Soa16VertexColors, 2},
        {"diffusevertexcolors", RbmMaterialFamily::Soa16Legacy, 3},
        {"WATERSURFACE", RbmMaterialFamily::Soa16Legacy, 3},
        {"FacadeBump", RbmMaterialFamily::BumpBasis32, 4},
        {"DiffuseBump", RbmMaterialFamily::BumpBasis32, 4},
        {"VegetationBump", RbmMaterialFamily::BumpBasis32, 4},
        {"FacadeVertexColorsBump", RbmMaterialFamily::BumpBasis36, 5},
        {"DiffuseVertexColorsBump", RbmMaterialFamily::BumpBasis36, 5},
        {"FacadeVertexColors", RbmMaterialFamily::FacadeVertexColors28, 6},
        {"facadevertexcolors", RbmMaterialFamily::FacadeVertexColors28, 6},
        {"VegetationTex1", RbmMaterialFamily::VegetationTex1Float32, 7},
        {"VegetationTex1A", RbmMaterialFamily::VegetationTex1Legacy, 8},
        {"vegetationtex1", RbmMaterialFamily::VegetationTex1Legacy, 8},
        {"vegetationbump", RbmMaterialFamily::VegetationTex1Legacy, 8},
        {"VegetationDetailVertexColors", RbmMaterialFamily::VegetationDetail44, 9},
        {"vegetationdetailvertexcolors", RbmMaterialFamily::VegetationDetail44Legacy, 10},
        {"VegetationFoliageBillboard", RbmMaterialFamily::VegetationFoliageBillboard40, 11},
        {"vegetationfoliagebillboard", RbmMaterialFamily::VegetationFoliageBillboard40, 11},
        {"EmissiveAlpha", RbmMaterialFamily::EmissiveAlpha20, 12},
        {"AdditiveAlpha", RbmMaterialFamily::EmissiveAlpha20, 12},
        {"Movie", RbmMaterialFamily::EmissiveAlpha20, 12},
        {"Halo", RbmMaterialFamily::Halo20, 13},
        {"halo", RbmMaterialFamily::Halo20, 13},
        {"facadebump", RbmMaterialFamily::LegacyBump32, 14},
        {"facadevertexcolorsbump", RbmMaterialFamily::LegacyBump36, 14},
    }};
    for (const NameCase &test_case : kCases) {
        Bytes bytes;
        switch (test_case.builder) {
        case 0:
            bytes = make_rbm_interleaved24(test_case.name, {}, {0, 0, 0},
                                           test_case.name != "DecalPoster");
            break;
        case 1:
            bytes = make_rbm_soa12(test_case.name);
            break;
        case 2:
            bytes = make_rbm_soa16(test_case.name);
            break;
        case 3:
            bytes = make_rbm_soa16_legacy(test_case.name);
            break;
        case 4:
            bytes = make_rbm_basis32(test_case.name);
            break;
        case 5:
            bytes = make_rbm_basis36(test_case.name);
            break;
        case 6:
            bytes = make_rbm_facade_vertex_colors(test_case.name);
            break;
        case 7:
            bytes = make_rbm_vegetation_tex1(test_case.name);
            break;
        case 8:
            bytes = make_rbm_legacy_interleaved(test_case.name, 32, 24);
            break;
        case 9:
            bytes = make_rbm_vegetation_detail(test_case.name);
            break;
        case 10:
            bytes = make_rbm_legacy_interleaved(test_case.name, 44);
            break;
        case 11:
            bytes = make_rbm_foliage_billboard(test_case.name);
            break;
        case 12:
            bytes = make_rbm_emissive(test_case.name);
            break;
        case 13:
            bytes = make_rbm_halo(test_case.name);
            break;
        case 14:
            bytes = make_rbm_legacy_interleaved(
                test_case.name, test_case.family == RbmMaterialFamily::LegacyBump36 ? 36 : 32);
            break;
        }
        CAPTURE(test_case.name);
        auto result = jc_parse_rbm(bytes, "fixture");
        REQUIRE(result);
        REQUIRE(result.value().materials[0].layout.family == test_case.family);
    }
}

// ---------------------------------------------------------------------------
// Skin stream (opt-in)
// ---------------------------------------------------------------------------

TEST_CASE("rbm skinned: gated by default, decoded with allow_skinned_bind_pose") {
    const Bytes bytes = make_rbm_skinned({});
    auto gated = jc_parse_rbm(bytes, "fixture");
    REQUIRE_FALSE(gated);
    REQUIRE(gated.error().code == JCErrorCode::unsupported);
    REQUIRE(gated.error().reason.find("allow_skinned_bind_pose") != std::string::npos);

    RbmParseOptions options;
    options.allow_skinned_bind_pose = true;
    auto result = jc_parse_rbm(bytes, "fixture", options);
    REQUIRE(result);
    REQUIRE(result.value().skinned);
    const RbmMaterial &material = result.value().materials[0];
    REQUIRE(material.layout.skinned);
    REQUIRE(material.layout.family == RbmMaterialFamily::Skinned);
    REQUIRE(material.layout.attribute_stride == 28);
    REQUIRE(material.skin.size() == 4);
    REQUIRE(material.skin_palette == (std::vector<std::int32_t>{11}));

    // Default fixture: every vertex has weight 255 in slot 2, palette index 0.
    for (std::size_t vertex = 0; vertex < 4; ++vertex) {
        const RbmSkinInfluence &influence = material.skin[vertex];
        REQUIRE(influence.weight == (std::array<std::uint8_t, 4>{0, 0, 255, 0}));
        REQUIRE(influence.bone == (std::array<std::uint32_t, 4>{0, 0, 11, 0}));
        REQUIRE(influence.total_weight() == 255);
        REQUIRE(influence.normalized_weight[0] == Approx(0.0f));
        REQUIRE(influence.normalized_weight[2] == Approx(1.0f));
    }

    // Attribute records are preserved raw; word0 is the encoded normal.
    REQUIRE(material.raw_attribute_records.size() == 28 * 4);
    const std::array<std::uint8_t, 28> expected_record = {
        255,  127,  127,  128,  127,  127,  255,  128,  127,  255,  127,  128,  0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3f};
    std::array<std::uint8_t, 28> first_record;
    for (std::size_t i = 0; i < 28; ++i)
        first_record[i] = material.raw_attribute_records[i];
    REQUIRE(first_record == expected_record);

    // Encoded normal from word0 (alpha byte ignored); UV@12 for >= 20 B records.
    REQUIRE(material.normals[0] == Approx(2.0f * 127.0f / 255.0f - 1.0f));
    REQUIRE(material.normals[2] == Approx(1.0f));
    REQUIRE(material.uvs[0] == Approx(0.0f));
    REQUIRE(material.uvs[1] == Approx(0.5f));
    REQUIRE(material.source.skin_stream.end - material.source.skin_stream.begin ==
            4 + 4 * 8 + 21 * 4);
}

TEST_CASE("rbm skinned: weight normalisation, 18-entry palette, zero-weight slots") {
    RbmParseOptions options;
    options.allow_skinned_bind_pose = true;

    // Shipped weight sums are 252..255, so weights are normalised. Palette
    // indices resolve to global skeleton indices; zero-weight slots are
    // ignored even when their palette index is out of range.
    SkinnedSpec spec;
    spec.palette = {11, 12, 13, 14};
    spec.weights[0] = {100, 100, 52, 0};
    spec.palette_indices[0] = {0, 1, 2, 3};
    auto result = jc_parse_rbm(make_rbm_skinned(spec), "fixture", options);
    REQUIRE(result);
    const RbmSkinInfluence &influence = result.value().materials[0].skin[0];
    REQUIRE(influence.total_weight() == 252);
    REQUIRE(influence.bone == (std::array<std::uint32_t, 4>{11, 12, 13, 0}));
    REQUIRE(influence.normalized_weight[0] == Approx(100.0f / 252.0f));
    REQUIRE(influence.normalized_weight[1] == Approx(100.0f / 252.0f));
    REQUIRE(influence.normalized_weight[2] == Approx(52.0f / 252.0f));
    REQUIRE(influence.normalized_weight[3] == Approx(0.0f));

    // The newest code allows 18 real palette entries: all 21 words carry data.
    SkinnedSpec full;
    full.palette.clear();
    for (std::uint32_t entry = 0; entry < 18; ++entry)
        full.palette.push_back(11 + entry); // 11..28
    full.weights[0] = {255, 0, 0, 0};
    full.palette_indices[0] = {17, 0, 0, 0}; // last real entry
    auto full_result = jc_parse_rbm(make_rbm_skinned(full), "fixture", options);
    REQUIRE(full_result);
    REQUIRE(full_result.value().materials[0].skin_palette.size() == 18);
    REQUIRE(full_result.value().materials[0].skin[0].bone[0] == 28);

    // Zero-weight slot with an out-of-range palette index is ignored.
    SkinnedSpec zero_slot;
    zero_slot.palette = {11};
    zero_slot.weights[0] = {0, 255, 0, 0};
    zero_slot.palette_indices[0] = {3, 0, 0, 0}; // slot 0 weight 0, index 3 invalid
    auto zero_result = jc_parse_rbm(make_rbm_skinned(zero_slot), "fixture", options);
    REQUIRE(zero_result);
    const RbmSkinInfluence &zero_influence = zero_result.value().materials[0].skin[0];
    REQUIRE(zero_influence.bone == (std::array<std::uint32_t, 4>{0, 11, 0, 0}));
    REQUIRE(zero_influence.palette_index[0] == 3); // raw index preserved
}

TEST_CASE("rbm skinned: malformed palette and weight streams fail") {
    RbmParseOptions options;
    options.allow_skinned_bind_pose = true;

    SkinnedSpec bad_flag;
    bad_flag.palette_flag = 2;
    auto flag_result = jc_parse_rbm(make_rbm_skinned(bad_flag), "fixture", options);
    REQUIRE_FALSE(flag_result);
    REQUIRE(flag_result.error().reason.find("palette flags") != std::string::npos);

    SkinnedSpec huge_bone;
    huge_bone.palette = {5000};
    auto bone_result = jc_parse_rbm(make_rbm_skinned(huge_bone), "fixture", options);
    REQUIRE_FALSE(bone_result);
    REQUIRE(bone_result.error().reason.find("implausible global bone index") != std::string::npos);

    SkinnedSpec out_of_range;
    out_of_range.palette = {11};
    out_of_range.palette_indices[0] = {0, 0, 1, 0}; // weight 255 at slot 2, palette has 1 entry
    auto range_result = jc_parse_rbm(make_rbm_skinned(out_of_range), "fixture", options);
    REQUIRE_FALSE(range_result);
    REQUIRE(range_result.error().reason.find("outside the") != std::string::npos);

    SkinnedSpec zero_weight;
    zero_weight.weights[0] = {0, 0, 0, 0};
    auto zero_result = jc_parse_rbm(make_rbm_skinned(zero_weight), "fixture", options);
    REQUIRE_FALSE(zero_result);
    REQUIRE(zero_result.error().reason.find("zero total bone weight") != std::string::npos);

    SkinnedSpec bad_filler;
    bad_filler.bad_filler = true;
    auto filler_result = jc_parse_rbm(make_rbm_skinned(bad_filler), "fixture", options);
    REQUIRE_FALSE(filler_result);
    REQUIRE(filler_result.error().reason.find("filler") != std::string::npos);

    SkinnedSpec bad_count;
    bad_count.palette_count = 7;
    auto count_result = jc_parse_rbm(make_rbm_skinned(bad_count), "fixture", options);
    REQUIRE_FALSE(count_result);

    // Truncation inside the palette fails.
    const Bytes full = make_rbm_skinned({});
    auto truncated = jc_parse_rbm(std::span<const std::uint8_t>(full.data(), full.size() - 10),
                                  "fixture", options);
    REQUIRE_FALSE(truncated);
    REQUIRE(truncated.error().code == JCErrorCode::malformed);

    // Any name containing "skinned" is gated the same way.
    for (const char *name : {"ShirtSkinnedBump", "SkinnedSpecular", "Rico_ClothSkinned"}) {
        auto gated = jc_parse_rbm(make_rbm_skinned({}, name), "fixture");
        REQUIRE_FALSE(gated);
        REQUIRE(gated.error().code == JCErrorCode::unsupported);
        auto decoded = jc_parse_rbm(make_rbm_skinned({}, name), "fixture", options);
        REQUIRE(decoded);
    }
}

// ---------------------------------------------------------------------------
// Signed volume (docs/decoding-reference.md section 2.4)
// ---------------------------------------------------------------------------

TEST_CASE("rbm signed volume: closed cube sign, open sheet zero, degenerate zero") {
    auto outward = jc_parse_rbm(make_rbm_cube(false), "fixture");
    REQUIRE(outward);
    // Outward CCW in right-handed space -> positive volume (+1 for the unit cube).
    REQUIRE(jc_rbm_signed_volume(outward.value().materials[0]) == Approx(1.0).epsilon(1e-4));

    auto flipped = jc_parse_rbm(make_rbm_cube(true), "fixture");
    REQUIRE(flipped);
    REQUIRE(jc_rbm_signed_volume(flipped.value().materials[0]) == Approx(-1.0).epsilon(1e-4));

    // The reader preserves source indices; it never swaps winding.
    REQUIRE(outward.value().materials[0].indices.size() == 36);
    REQUIRE_FALSE(outward.value().materials[0].indices == flipped.value().materials[0].indices);

    auto sheet = jc_parse_rbm(make_rbm_open_sheet(), "fixture");
    REQUIRE(sheet);
    // An open flat sheet through the origin has zero signed volume; the world
    // loader skips such meshes instead of normalising them.
    REQUIRE(std::abs(jc_rbm_signed_volume(sheet.value().materials[0])) < 1e-12);

    // Hand-built guards: empty, partial triangle and out-of-range indices.
    RbmMaterial empty;
    REQUIRE(jc_rbm_signed_volume(empty) == 0.0);
    RbmMaterial hand_built;
    hand_built.positions = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    hand_built.indices = {0, 1};
    REQUIRE(jc_rbm_signed_volume(hand_built) == 0.0);
    hand_built.indices = {0, 1, 7};
    REQUIRE(jc_rbm_signed_volume(hand_built) == 0.0);
}

// ---------------------------------------------------------------------------
// Family disposition table (M3 acceptance)
// ---------------------------------------------------------------------------

TEST_CASE("rbm family dispositions: one row per family, stable names") {
    const std::span<const RbmFamilyInfo> table = jc_rbm_family_dispositions();
    const std::array<RbmMaterialFamily, 18> kAllFamilies = {
        RbmMaterialFamily::Unknown,
        RbmMaterialFamily::GenericInterleaved24,
        RbmMaterialFamily::Soa12,
        RbmMaterialFamily::Soa16VertexColors,
        RbmMaterialFamily::Soa16Legacy,
        RbmMaterialFamily::BumpBasis32,
        RbmMaterialFamily::BumpBasis36,
        RbmMaterialFamily::FacadeVertexColors28,
        RbmMaterialFamily::VegetationTex1Float32,
        RbmMaterialFamily::VegetationTex1Legacy,
        RbmMaterialFamily::VegetationDetail44,
        RbmMaterialFamily::VegetationDetail44Legacy,
        RbmMaterialFamily::VegetationFoliageBillboard40,
        RbmMaterialFamily::EmissiveAlpha20,
        RbmMaterialFamily::Halo20,
        RbmMaterialFamily::LegacyBump32,
        RbmMaterialFamily::LegacyBump36,
        RbmMaterialFamily::Skinned,
    };
    REQUIRE(table.size() == kAllFamilies.size());
    for (std::size_t i = 0; i < table.size(); ++i) {
        CAPTURE(i);
        REQUIRE(table[i].family == kAllFamilies[i]);
        REQUIRE(std::string_view(table[i].name) == jc_rbm_material_family_name(kAllFamilies[i]));
        REQUIRE_FALSE(table[i].name.empty());
        REQUIRE_FALSE(table[i].note.empty());
        // Every known family decodes; only the Unknown row is not implemented.
        if (kAllFamilies[i] == RbmMaterialFamily::Unknown)
            REQUIRE(table[i].disposition == RbmFamilyDisposition::Unknown);
        else
            REQUIRE(table[i].disposition == RbmFamilyDisposition::Implemented);
    }
    REQUIRE(std::string_view(jc_rbm_family_disposition_name(RbmFamilyDisposition::Implemented)) ==
            "implemented");
    REQUIRE(std::string_view(jc_rbm_family_disposition_name(RbmFamilyDisposition::Deferred)) ==
            "deferred");
    REQUIRE(std::string_view(jc_rbm_family_disposition_name(RbmFamilyDisposition::Unknown)) ==
            "unknown");
    REQUIRE(std::string_view(jc_rbm_material_family_name(RbmMaterialFamily::Skinned)) == "skinned");
    REQUIRE(std::string_view(jc_rbm_material_family_name(RbmMaterialFamily::Unknown)) == "unknown");
}