#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace just_godot {

// Texture decoder core (PR3/M2): decodes shipped DDS/BMP/TGA image payloads
// into top-down, tightly packed RGBA8 levels. Engine-independent; the Godot
// image/texture conversion happens in the extension layer, never here.
//
// Contract (docs/decoding-reference.md section 4.1):
// - Output is top-down, row-major, tightly packed RGBA8 (byte 0 R, byte 1 G,
//   byte 2 B, byte 3 A); no BGRA leakage. Formats without alpha decode
//   A = 255.
// - Levels are face-major, then mip: levels[face * mip_count + mip]. Cube
//   faces use the D3D/DDS order +X, -X, +Y, -Y, +Z, -Z.
// - Mips clamp to the extent chain and to 15 levels.
// - Compressed mip generation is not implemented; shipped mip chains are
//   decoded as stored.
// - All inputs are little-endian; every read goes through explicit LE
//   helpers, so the host byte order is never assumed.
// - sRGB/linear policy is an explicit open choice: the decoder applies no
//   gamma transfer and returns raw decoded bytes. Whether a level is
//   interpreted as sRGB or linear is deferred to the import/render layer.
// - Provenance (docs/implementation-plan.md section 1.3): successful results
//   are `decoded`. The decoder never fabricates replacement content; the
//   missing-texture checker belongs to the diagnostics layer, not here.
//
// Every decoder returns JCResult<Texture>. Failures are structured
// JCError{source, offset, reason, code}, where offset is the byte position
// within the input span. Caps (8192 pixels per side, 15 mips, 6 faces) bound
// allocations before level bytes are inspected.

// One RGBA8 pixel. Byte order in memory is R, G, B, A.
struct Rgba8 {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 0;
};

// Pixel format of a decoded texture. DDS formats follow the shipped corpus
// census (docs/decoding-reference.md section 4.2); BGRA32 is the TGA 32-bit
// true-colour shape.
enum class TextureFormat : std::uint8_t {
    Unknown = 0,
    Dxt1,
    Dxt3,
    Dxt5,
    A8R8G8B8,
    X8R8G8B8,
    L8,
    A8L8,
    R5G6B5,
    A1R5G5B5,
    X1R5G5B5,
    A4R4G4B4,
    Bgr24,
    Bgra32,
    Palette8,
};

// Returns the stable uppercase name of a format ("DXT1", "A8R8G8B8", ...).
const char *jc_texture_format_name(TextureFormat format) noexcept;

// One decoded mip level: top-down, tightly packed RGBA8 with no row padding.
// rgba.size() == width * height * 4.
struct TextureLevel {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;

    std::size_t byte_size() const noexcept { return rgba.size(); }
};

// A decoded image: a DDS (mip chain and optional cube faces), BMP or TGA.
// levels is face-major, then mip: levels[face * mip_count + mip].
struct Texture {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    TextureFormat format = TextureFormat::Unknown;
    std::uint32_t mip_count = 0;
    std::uint32_t face_count = 0;
    bool cube = false;
    // True when the source stored rows bottom-up (BMP positive height, TGA
    // without descriptor bit 0x20) and the levels were flipped to top-down.
    bool source_bottom_up = false;
    std::vector<TextureLevel> levels;

    // Level for one (mip, face). Precondition: mip < mip_count and
    // face < face_count (unchecked, like JCResult::value()).
    const TextureLevel &level(std::uint32_t mip = 0, std::uint32_t face = 0) const;

    // Sum of level.rgba.size() over every level.
    std::uint64_t decoded_bytes() const noexcept;
};

// Decodes one complete DDS container: "DDS " magic, 124-byte DDS_HEADER and
// pixel payload. FourCC overrides stray bit counts/masks. Mips clamp to the
// extent chain and 15 levels; a short final mip of the final face is
// zero-filled, any earlier truncation is an error.
// Errors (malformed): short/oversized header, bad magic, zero or oversized
// dimensions, non-square cube, truncated palette or mip data. Errors
// (unsupported): volume textures, paletted cubes, DXT2/DXT4, DX10, unknown
// FourCC, unknown pixel format or masks.
JCResult<Texture> jc_decode_dds(std::span<const std::uint8_t> bytes,
                                std::string_view source = "dds");

// Decodes one 24-bit BI_RGB BMP: 4-byte row padding, bottom-up for positive
// height, top-down for negative height. BGR maps to RGBA with A = 255.
// Errors (malformed): short payload, bad magic, overlapping or truncated
// pixel data, zero/negative width, zero height. Errors (unsupported): plane
// count != 1, bit count != 24, any compression other than BI_RGB.
JCResult<Texture> jc_decode_bmp(std::span<const std::uint8_t> bytes,
                                std::string_view source = "bmp");

// Decodes one uncompressed true-colour (type 2) TGA, 24 or 32 bpp, with an
// optional id string and up to 26 trailing bytes (TRUEVISION-XFILE footer).
// Descriptor bit 0x20 selects top-down; a 32-bit image uses the stored
// fourth byte as alpha only when the descriptor's alpha-bit count is
// nonzero, otherwise A = 255. Errors mirror jc_decode_bmp; colour-mapped,
// RLE and other bit depths are unsupported.
JCResult<Texture> jc_decode_tga(std::span<const std::uint8_t> bytes,
                                std::string_view source = "tga");

// Magic dispatch: "DDS " -> jc_decode_dds, "BM" -> jc_decode_bmp, a
// TRUEVISION-XFILE footer -> jc_decode_tga. Anything else is an
// unsupported-container error at offset 0.
JCResult<Texture> jc_decode_image(std::span<const std::uint8_t> bytes,
                                  std::string_view source = "image");

// Expands one 16-bit 5:6:5 endpoint (0xF800 is pure red) to RGBA with
// A = 255: R = (v<<3)|(v>>2), G = (v<<2)|(v>>4), B = (v<<3)|(v>>2)
// (docs/decoding-reference.md section 4.1).
Rgba8 jc_expand_565(std::uint16_t value) noexcept;

// Expands one 16-bit 1:5:5:5 word. When use_alpha_bit is true, bit 15 is
// alpha (0 or 255); otherwise the format carries no alpha and A = 255.
// Each 5-bit channel expands as (v<<3)|(v>>2).
Rgba8 jc_expand_1555(std::uint16_t value, bool use_alpha_bit) noexcept;

// Expands one 16-bit 4:4:4:4 word (alpha is the top nibble); every nibble
// scales by 17.
Rgba8 jc_expand_4444(std::uint16_t value) noexcept;

// The four-entry colour palette of a DXT1/DXT3/DXT5 colour block.
struct DxtColorPalette {
    Rgba8 colors[4];
};

// Builds the four-entry palette from 5:6:5 endpoints c0/c1. When
// force_four_color is false and c0 > c1: colors[2] = (2a+b+1)/3 and
// colors[3] = (a+2b+1)/3 per channel. When c0 <= c1 without forcing:
// colors[2] = (a+b+1)/2 and colors[3] = transparent black. DXT3/DXT5 always
// force the four-colour palette (c0 <= c1 does not mean transparent).
DxtColorPalette jc_dxt_color_palette(std::uint16_t c0, std::uint16_t c1,
                                     bool force_four_color) noexcept;

// DXT3 explicit alpha: 4-bit nibble * 17 (the low nibble is masked).
std::uint8_t jc_dxt3_alpha_texel(std::uint8_t nibble) noexcept;

// One texel of the DXT5 8-entry alpha palette; selector is masked to 3 bits.
// a0 > a1 interpolates 6/7..1/7 with round-to-nearest (/7, +3 bias);
// a0 <= a1 interpolates 4/5..1/5 (/5, +2 bias) and selectors 6/7 become
// 0/255 in the short palette.
std::uint8_t jc_dxt5_alpha_texel(std::uint8_t a0, std::uint8_t a1, std::uint8_t selector) noexcept;

} // namespace just_godot
