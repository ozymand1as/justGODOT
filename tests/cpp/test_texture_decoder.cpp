#include "assets/texture_decoder.hpp"

#include "core/jc_error.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Rgba = std::array<std::uint8_t, 4>;

// --- little-endian byte writers (synthetic fixtures only) -------------------

void put_u8(std::vector<std::uint8_t> &out, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void put_u16(std::vector<std::uint8_t> &out, std::uint64_t value) {
    put_u8(out, value);
    put_u8(out, value >> 8);
}

void put_u32(std::vector<std::uint8_t> &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        put_u8(out, value >> shift);
}

void put_i32(std::vector<std::uint8_t> &out, std::int32_t value) {
    put_u32(out, static_cast<std::uint64_t>(static_cast<std::int64_t>(value)));
}

// --- DDS fixture builder -----------------------------------------------------

struct DdsPixel {
    std::uint32_t flags = 0;
    std::uint32_t fourcc = 0;
    std::uint32_t bits = 32;
    std::uint32_t rmask = 0;
    std::uint32_t gmask = 0;
    std::uint32_t bmask = 0;
    std::uint32_t amask = 0;
};

// Builds a complete DDS container: "DDS " + 124-byte DDS_HEADER + payload.
// mip_count == 0 leaves the DDSD_MIPMAPCOUNT flag clear.
std::vector<std::uint8_t> make_dds(std::uint32_t width, std::uint32_t height, const DdsPixel &pixel,
                                   const std::vector<std::uint8_t> &payload,
                                   std::uint32_t mip_count = 0, std::uint32_t caps2 = 0,
                                   std::uint32_t depth = 0) {
    std::vector<std::uint8_t> out;
    out.reserve(128 + payload.size());
    out.insert(out.end(), {'D', 'D', 'S', ' '});
    put_u32(out, 124); // +4 DDS_HEADER.dwSize
    std::uint32_t flags = 0x00000001u | 0x00000002u | 0x00000004u |
                          0x00001000u; // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    if (mip_count != 0)
        flags |= 0x00020000u; // MIPMAPCOUNT
    put_u32(out, flags);      // +8
    put_u32(out, height);     // +12
    put_u32(out, width);      // +16
    put_u32(out, 0);          // +20 dwPitchOrLinearSize (padding absent)
    put_u32(out, depth);      // +24
    put_u32(out, mip_count);  // +28
    for (int i = 0; i < 11; ++i)
        put_u32(out, 0);        // +32 reserved1[11]
    put_u32(out, 32);           // +76 DDS_PIXELFORMAT.dwSize
    put_u32(out, pixel.flags);  // +80
    put_u32(out, pixel.fourcc); // +84
    put_u32(out, pixel.bits);   // +88
    put_u32(out, pixel.rmask);  // +92
    put_u32(out, pixel.gmask);  // +96
    put_u32(out, pixel.bmask);  // +100
    put_u32(out, pixel.amask);  // +104
    put_u32(out, 0x00001000u);  // +108 dwCaps (DDSCAPS_TEXTURE)
    put_u32(out, caps2);        // +112
    put_u32(out, 0);            // +116 dwCaps3
    put_u32(out, 0);            // +120 dwCaps4
    put_u32(out, 0);            // +124 dwReserved2; payload starts at 128
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

DdsPixel dxt_pixel(std::uint32_t fourcc, std::uint32_t bits) {
    DdsPixel pixel;
    pixel.flags = 0x00000004u; // DDPCAPS_FOURCC
    pixel.fourcc = fourcc;
    pixel.bits = bits;
    return pixel;
}

std::uint32_t pack_indices(const std::uint8_t per_pixel[16]) {
    std::uint32_t indices = 0;
    for (int p = 0; p < 16; ++p)
        indices |= static_cast<std::uint32_t>(per_pixel[p] & 0x3u) << (p * 2);
    return indices;
}

std::vector<std::uint8_t> dxt1_block(std::uint32_t c0, std::uint32_t c1, std::uint32_t indices) {
    std::vector<std::uint8_t> block;
    put_u16(block, c0);
    put_u16(block, c1);
    put_u32(block, indices);
    return block;
}

std::vector<std::uint8_t> dxt3_block(std::uint32_t c0, std::uint32_t c1, std::uint32_t indices,
                                     const std::uint8_t alpha[8]) {
    // Standard BC2 layout: 8 bytes explicit alpha, then the DXT1 colour block.
    std::vector<std::uint8_t> block(alpha, alpha + 8);
    put_u16(block, c0);
    put_u16(block, c1);
    put_u32(block, indices);
    return block;
}

std::vector<std::uint8_t> dxt5_block(std::uint8_t a0, std::uint8_t a1,
                                     const std::uint8_t selectors[16], std::uint32_t c0,
                                     std::uint32_t c1, std::uint32_t indices) {
    std::vector<std::uint8_t> block;
    put_u8(block, a0);
    put_u8(block, a1);
    std::uint64_t bits = 0;
    for (int p = 0; p < 16; ++p)
        bits |= static_cast<std::uint64_t>(selectors[p] & 0x7u) << (p * 3);
    for (int i = 0; i < 6; ++i)
        put_u8(block, bits >> (i * 8));
    put_u16(block, c0);
    put_u16(block, c1);
    put_u32(block, indices);
    return block;
}

void append(std::vector<std::uint8_t> &out, const std::vector<std::uint8_t> &in) {
    out.insert(out.end(), in.begin(), in.end());
}

std::vector<std::uint8_t> bytes_prefix(const std::vector<std::uint8_t> &in, std::size_t count) {
    return std::vector<std::uint8_t>(in.begin(), in.begin() + count);
}

// --- BMP fixture builder -----------------------------------------------------

std::vector<std::uint8_t> make_bmp(std::int32_t width, std::int32_t height,
                                   const std::vector<std::uint8_t> &rows,
                                   std::uint32_t off_bits = 54, std::uint16_t planes = 1,
                                   std::uint16_t bits = 24, std::uint32_t compression = 0,
                                   std::uint32_t info_size = 40) {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'B', 'M'});
    put_u32(out, 14 + info_size + rows.size());
    put_u32(out, 0);
    put_u32(out, off_bits);
    put_u32(out, info_size);
    put_i32(out, width);
    put_i32(out, height);
    put_u16(out, planes);
    put_u16(out, bits);
    put_u32(out, compression);
    put_u32(out, 0); // image size
    put_u32(out, 0); // x ppm
    put_u32(out, 0); // y ppm
    put_u32(out, 0); // colors used
    put_u32(out, 0); // important colors
    append(out, rows);
    return out;
}

// --- TGA fixture builder -----------------------------------------------------

// TRUEVISION-XFILE trailer as the dispatcher recognizes it: the file must end
// with the signature plus a NUL. The 26-byte form prefixes two zero offsets.
std::vector<std::uint8_t> tga_footer(bool with_offsets) {
    std::vector<std::uint8_t> out;
    if (with_offsets) {
        put_u32(out, 0);
        put_u32(out, 0);
    }
    out.insert(out.end(), {'T', 'R', 'U', 'E', 'V', 'I', 'S', 'I', 'O', 'N', '-', 'X', 'F', 'I',
                           'L', 'E', '.'});
    put_u8(out, 0);
    return out;
}

std::vector<std::uint8_t> make_tga(std::uint32_t width, std::uint32_t height, std::uint8_t bits,
                                   std::uint8_t descriptor, const std::vector<std::uint8_t> &pixels,
                                   const std::vector<std::uint8_t> &id = {},
                                   const std::vector<std::uint8_t> *footer = nullptr,
                                   std::uint8_t image_type = 2, std::uint8_t colormap_type = 0) {
    std::vector<std::uint8_t> out;
    put_u8(out, id.size());
    put_u8(out, colormap_type);
    put_u8(out, image_type);
    put_u16(out, 0); // colour-map first entry
    put_u16(out, 0); // colour-map length
    put_u8(out, 0);  // colour-map entry size
    put_u16(out, 0); // x origin
    put_u16(out, 0); // y origin
    put_u16(out, width);
    put_u16(out, height);
    put_u8(out, bits);
    put_u8(out, descriptor);
    append(out, id);
    append(out, pixels);
    if (footer != nullptr)
        append(out, *footer);
    return out;
}

// Reads an Rgba8 value as a comparable byte array.
Rgba as_rgba(Rgba8 color) {
    return Rgba{color.r, color.g, color.b, color.a};
}

// Reads one RGBA texel out of a decoded level.
Rgba texel(const Texture &texture, std::uint32_t mip, std::uint32_t face, std::uint32_t x,
           std::uint32_t y) {
    const TextureLevel &level = texture.level(mip, face);
    const std::size_t at = (static_cast<std::size_t>(y) * level.width + x) * 4u;
    return Rgba{level.rgba[at], level.rgba[at + 1], level.rgba[at + 2], level.rgba[at + 3]};
}

} // namespace

TEST_CASE("channel expansion pins exact bytes", "[texture]") {
    // 5:6:5 (docs section 4.1): R=(v<<3)|(v>>2), G=(v<<2)|(v>>4),
    // B=(v<<3)|(v>>2).
    REQUIRE(as_rgba(jc_expand_565(0xffff)) == Rgba{255, 255, 255, 255});
    REQUIRE(as_rgba(jc_expand_565(0x0000)) == Rgba{0, 0, 0, 255});
    // r5=16, g6=32, b5=8 -> 132, 130, 66.
    REQUIRE(as_rgba(jc_expand_565(0x8408)) == Rgba{132, 130, 66, 255});

    // 1:5:5:5: every channel is 5 bits, so (v<<3)|(v>>2).
    // r5=31, g5=15, b5=7 -> (31<<10)|(15<<5)|7 = 0x7de7 -> 255, 123, 57.
    REQUIRE(as_rgba(jc_expand_1555(0x7de7, true)) == Rgba{255, 123, 57, 0});
    REQUIRE(as_rgba(jc_expand_1555(0xfde7, true)) == Rgba{255, 123, 57, 255});
    REQUIRE(as_rgba(jc_expand_1555(0x7de7, false)) == Rgba{255, 123, 57, 255});

    // 4:4:4:4: alpha is the top nibble; every nibble scales by 17.
    REQUIRE(as_rgba(jc_expand_4444(0x1234)) == Rgba{34, 51, 68, 17});
    REQUIRE(as_rgba(jc_expand_4444(0xffff)) == Rgba{255, 255, 255, 255});
}

TEST_CASE("DXT colour palette pins both colour-pair cases", "[texture]") {
    // c0 > c1: four colours with (2a+b+1)/3 and (a+2b+1)/3 interpolants.
    // red = 0xF800, blue = 0x001F.
    DxtColorPalette four = jc_dxt_color_palette(0xf800, 0x001f, false);
    REQUIRE(as_rgba(four.colors[0]) == Rgba{255, 0, 0, 255});
    REQUIRE(as_rgba(four.colors[1]) == Rgba{0, 0, 255, 255});
    REQUIRE(as_rgba(four.colors[2]) == Rgba{170, 0, 85, 255});
    REQUIRE(as_rgba(four.colors[3]) == Rgba{85, 0, 170, 255});

    // c0 <= c1: three colours with (a+b+1)/2 and selector 3 transparent.
    DxtColorPalette three = jc_dxt_color_palette(0x001f, 0xf800, false);
    REQUIRE(as_rgba(three.colors[0]) == Rgba{0, 0, 255, 255});
    REQUIRE(as_rgba(three.colors[1]) == Rgba{255, 0, 0, 255});
    REQUIRE(as_rgba(three.colors[2]) == Rgba{128, 0, 128, 255});
    REQUIRE(as_rgba(three.colors[3]) == Rgba{0, 0, 0, 0});

    // DXT3/DXT5 force the four-colour palette even when c0 <= c1.
    DxtColorPalette forced = jc_dxt_color_palette(0x001f, 0xf800, true);
    REQUIRE(as_rgba(forced.colors[2]) == Rgba{85, 0, 170, 255});
    REQUIRE(as_rgba(forced.colors[3]) == Rgba{170, 0, 85, 255});
}

TEST_CASE("DXT3 alpha is the nibble times 17", "[texture]") {
    REQUIRE(jc_dxt3_alpha_texel(0) == 0);
    REQUIRE(jc_dxt3_alpha_texel(1) == 17);
    REQUIRE(jc_dxt3_alpha_texel(5) == 85);
    REQUIRE(jc_dxt3_alpha_texel(15) == 255);
    REQUIRE(jc_dxt3_alpha_texel(0x1f) == 255); // Only the nibble counts.
}

TEST_CASE("DXT5 alpha palette pins both branches", "[texture]") {
    // a0 > a1: 6/7..1/7 interpolants, /7 with +3 bias.
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 0) == 200);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 1) == 50);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 2) == 179);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 3) == 157);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 4) == 136);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 5) == 114);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 6) == 93);
    REQUIRE(jc_dxt5_alpha_texel(200, 50, 7) == 71);

    // a0 <= a1: short palette, 4/5..1/5 with +2 bias; 6/7 are 0/255.
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 0) == 50);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 1) == 200);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 2) == 80);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 3) == 110);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 4) == 140);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 5) == 170);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 6) == 0);
    REQUIRE(jc_dxt5_alpha_texel(50, 200, 7) == 255);
}

TEST_CASE("DDS DXT1 decodes palette and selector order end to end", "[texture]") {
    // 4x4, one block; selector of pixel p is p & 3, so row 0 walks the whole
    // palette and row-major order is pinned.
    std::uint8_t selectors[16];
    for (int p = 0; p < 16; ++p)
        selectors[p] = static_cast<std::uint8_t>(p & 3);
    auto block = dxt1_block(0xf800, 0x001f, pack_indices(selectors));
    auto dds = make_dds(4, 4, dxt_pixel(0x31545844u, 4), block);

    auto result = jc_decode_dds(dds, "unit.dds");
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.format == TextureFormat::Dxt1);
    REQUIRE(texture.mip_count == 1);
    REQUIRE(texture.face_count == 1);
    REQUIRE_FALSE(texture.cube);
    REQUIRE(texture.level().width == 4);
    REQUIRE(texture.level().height == 4);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{255, 0, 0, 255});
    REQUIRE(texel(texture, 0, 0, 1, 0) == Rgba{0, 0, 255, 255});
    REQUIRE(texel(texture, 0, 0, 2, 0) == Rgba{170, 0, 85, 255});
    REQUIRE(texel(texture, 0, 0, 3, 0) == Rgba{85, 0, 170, 255});
    REQUIRE(texel(texture, 0, 0, 0, 3) == Rgba{255, 0, 0, 255});
}

TEST_CASE("DDS DXT1 c0<=c1 yields transparent black selector 3", "[texture]") {
    std::uint8_t selectors[16];
    for (int p = 0; p < 16; ++p)
        selectors[p] = 3;
    selectors[5] = 2; // One texel exercises the midpoint instead.
    auto block = dxt1_block(0x001f, 0xf800, pack_indices(selectors));
    auto dds = make_dds(4, 4, dxt_pixel(0x31545844u, 4), block);

    auto result = jc_decode_dds(dds);
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{0, 0, 0, 0});
    REQUIRE(texel(texture, 0, 0, 3, 3) == Rgba{0, 0, 0, 0});
    REQUIRE(texel(texture, 0, 0, 1, 1) == Rgba{128, 0, 128, 255});
}

TEST_CASE("DDS DXT3 decodes explicit alpha and forced palette", "[texture]") {
    // c0 <= c1 (blue <= red) but DXT3 keeps the four-colour palette, so
    // selector 2/3 are interpolants, never transparent black. Alpha bytes:
    // the even pixel of each byte is its low nibble, the odd its high.
    std::uint8_t selectors[16];
    for (int p = 0; p < 16; ++p)
        selectors[p] = static_cast<std::uint8_t>(p & 3);
    const std::uint8_t alpha[8] = {0x10, 0x53, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00};
    auto block = dxt3_block(0x001f, 0xf800, pack_indices(selectors), alpha);
    auto dds = make_dds(4, 4, dxt_pixel(0x33545844u, 8), block);

    auto result = jc_decode_dds(dds);
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.format == TextureFormat::Dxt3);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{0, 0, 255, 0});
    REQUIRE(texel(texture, 0, 0, 1, 0) == Rgba{255, 0, 0, 17});
    REQUIRE(texel(texture, 0, 0, 2, 0) == Rgba{85, 0, 170, 51});
    REQUIRE(texel(texture, 0, 0, 3, 0) == Rgba{170, 0, 85, 85});
    REQUIRE(texel(texture, 0, 0, 0, 1) == Rgba{0, 0, 255, 0});
    REQUIRE(texel(texture, 0, 0, 1, 1) == Rgba{255, 0, 0, 255});
}

TEST_CASE("DDS DXT5 decodes alpha palette and colour indices", "[texture]") {
    // a0 > a1 branch: pixel p uses alpha selector p & 7 and colour selector
    // p & 3, covering every palette entry in two rows.
    std::uint8_t alpha_selectors[16];
    std::uint8_t color_selectors[16];
    for (int p = 0; p < 16; ++p) {
        alpha_selectors[p] = static_cast<std::uint8_t>(p & 7);
        color_selectors[p] = static_cast<std::uint8_t>(p & 3);
    }
    auto block =
        dxt5_block(200, 50, alpha_selectors, 0xf800, 0x001f, pack_indices(color_selectors));
    auto dds = make_dds(4, 4, dxt_pixel(0x35545844u, 8), block);

    auto result = jc_decode_dds(dds);
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.format == TextureFormat::Dxt5);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{255, 0, 0, 200});
    REQUIRE(texel(texture, 0, 0, 1, 0) == Rgba{0, 0, 255, 50});
    REQUIRE(texel(texture, 0, 0, 2, 0) == Rgba{170, 0, 85, 179});
    REQUIRE(texel(texture, 0, 0, 3, 0) == Rgba{85, 0, 170, 157});
    REQUIRE(texel(texture, 0, 0, 0, 1) == Rgba{255, 0, 0, 136});
    REQUIRE(texel(texture, 0, 0, 1, 1) == Rgba{0, 0, 255, 114});
    REQUIRE(texel(texture, 0, 0, 2, 1) == Rgba{170, 0, 85, 93});
    REQUIRE(texel(texture, 0, 0, 3, 1) == Rgba{85, 0, 170, 71});

    // a0 <= a1 branch: selectors 6/7 become 0/255 in the short palette.
    std::uint8_t short_selectors[16] = {};
    short_selectors[6] = 6;
    short_selectors[7] = 7;
    short_selectors[2] = 2;
    auto short_block =
        dxt5_block(50, 200, short_selectors, 0xf800, 0x001f, pack_indices(color_selectors));
    auto short_dds = make_dds(4, 4, dxt_pixel(0x35545844u, 8), short_block);
    auto short_result = jc_decode_dds(short_dds);
    REQUIRE(short_result);
    const Texture &short_texture = short_result.value();
    REQUIRE(texel(short_texture, 0, 0, 2, 0) == Rgba{170, 0, 85, 80});
    REQUIRE(texel(short_texture, 0, 0, 2, 1) == Rgba{170, 0, 85, 0});
    REQUIRE(texel(short_texture, 0, 0, 3, 1) == Rgba{85, 0, 170, 255});
}

TEST_CASE("DDS mip chain sizes levels and clamps the count", "[texture]") {
    // 8x4 with four mips: 8x4, 4x2, 2x1, 1x1. Sub-4x4 levels keep one block
    // and only write in-bounds texels.
    std::uint8_t zero_selectors[16] = {};
    std::uint8_t wrap_selectors[16];
    for (int p = 0; p < 16; ++p)
        wrap_selectors[p] = static_cast<std::uint8_t>(p & 3);
    std::uint8_t pair_selectors[16] = {};
    pair_selectors[0] = 0;
    pair_selectors[1] = 1;

    std::vector<std::uint8_t> payload;
    append(payload, dxt1_block(0xf800, 0x001f, pack_indices(wrap_selectors)));
    append(payload, dxt1_block(0x07e0, 0x07e0, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0x001f, 0x001f, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0xf800, 0x07e0, pack_indices(pair_selectors)));
    append(payload, dxt1_block(0xffff, 0xffff, pack_indices(zero_selectors)));
    auto dds = make_dds(8, 4, dxt_pixel(0x31545844u, 4), payload, 4);

    auto result = jc_decode_dds(dds, "mips.dds");
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.mip_count == 4);
    REQUIRE(texture.levels.size() == 4);
    REQUIRE(texture.level(0).width == 8);
    REQUIRE(texture.level(0).height == 4);
    REQUIRE(texture.level(1).width == 4);
    REQUIRE(texture.level(1).height == 2);
    REQUIRE(texture.level(2).width == 2);
    REQUIRE(texture.level(2).height == 1);
    REQUIRE(texture.level(3).width == 1);
    REQUIRE(texture.level(3).height == 1);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{255, 0, 0, 255});
    REQUIRE(texel(texture, 0, 0, 2, 0) == Rgba{170, 0, 85, 255});
    REQUIRE(texel(texture, 0, 0, 4, 0) == Rgba{0, 255, 0, 255});
    REQUIRE(texel(texture, 0, 0, 7, 3) == Rgba{0, 255, 0, 255});
    for (std::uint32_t x = 0; x < 4; ++x)
        REQUIRE(texel(texture, 1, 0, x, 1) == Rgba{0, 0, 255, 255});
    REQUIRE(texel(texture, 2, 0, 0, 0) == Rgba{255, 0, 0, 255});
    REQUIRE(texel(texture, 2, 0, 1, 0) == Rgba{0, 255, 0, 255});
    REQUIRE(texel(texture, 3, 0, 0, 0) == Rgba{255, 255, 255, 255});
    REQUIRE(texture.decoded_bytes() == 8 * 4 * 4u + 4 * 2 * 4u + 2 * 4u + 4u);

    // A header asking for 99 mips clamps to the extent chain (4 levels).
    auto clamped = make_dds(8, 4, dxt_pixel(0x31545844u, 4), payload, 99);
    auto clamped_result = jc_decode_dds(clamped);
    REQUIRE(clamped_result);
    REQUIRE(clamped_result.value().mip_count == 4);

    // Without DDSD_MIPMAPCOUNT the texture has a single level.
    auto single = make_dds(8, 4, dxt_pixel(0x31545844u, 4), bytes_prefix(payload, 16));
    auto single_result = jc_decode_dds(single);
    REQUIRE(single_result);
    REQUIRE(single_result.value().mip_count == 1);
    REQUIRE(single_result.value().levels.size() == 1);
}

TEST_CASE("DDS short final mip is zero-filled", "[texture]") {
    std::uint8_t zero_selectors[16] = {};
    std::vector<std::uint8_t> payload;
    append(payload, dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0x001f, 0x001f, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0x07e0, 0x07e0, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0xffff, 0xffff, pack_indices(zero_selectors)));
    REQUIRE(payload.size() == 32);

    // 8x2 with three mips needs 16+8+8 = 32 bytes for levels 0..1 plus the
    // final 1x1 level; ship only 28 bytes so the final level is short.
    auto dds = make_dds(8, 2, dxt_pixel(0x31545844u, 4), bytes_prefix(payload, 28), 3);
    auto result = jc_decode_dds(dds);
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.mip_count == 3);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{255, 0, 0, 255});
    REQUIRE(texel(texture, 1, 0, 0, 0) == Rgba{0, 255, 0, 255});
    // The final 2x1 level has 4 of 8 bytes: the block is missing and stays
    // zero-filled instead of failing.
    REQUIRE(texture.level(2).width == 2);
    REQUIRE(texture.level(2).height == 1);
    REQUIRE(texel(texture, 2, 0, 0, 0) == Rgba{0, 0, 0, 0});

    // Zero bytes for the final level are still an error. Offsets are
    // absolute span positions: the final level starts at 128 + 16 + 8.
    auto empty = make_dds(8, 2, dxt_pixel(0x31545844u, 4), bytes_prefix(payload, 24), 3);
    auto empty_result = jc_decode_dds(empty, "short.dds");
    REQUIRE_FALSE(empty_result);
    REQUIRE(empty_result.error().code == JCErrorCode::malformed);
    REQUIRE(empty_result.error().offset == 152);
    REQUIRE(empty_result.error().reason.find("truncated final mip") != std::string::npos);
}

TEST_CASE("DDS truncation before the final level is an error", "[texture]") {
    std::uint8_t zero_selectors[16] = {};
    std::vector<std::uint8_t> payload;
    for (int i = 0; i < 4; ++i)
        append(payload, dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors)));

    // 8x4 with four mips: cut 4 bytes short of the third level. Offsets are
    // absolute span positions: the third level starts at 128 + 16 + 8.
    auto dds = make_dds(8, 4, dxt_pixel(0x31545844u, 4), bytes_prefix(payload, 28), 4);
    auto result = jc_decode_dds(dds, "trunc.dds");
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().source == "trunc.dds");
    REQUIRE(result.error().offset == 152);
    REQUIRE(result.error().reason.find("truncated mip level") != std::string::npos);
}

TEST_CASE("DDS cube decodes six faces in +X,-X,+Y,-Y,+Z,-Z order", "[texture]") {
    // Face f is a solid 4x4 block whose endpoints expand to a distinct
    // colour; c0 == c1 keeps every selector on colour 0.
    const std::uint32_t face_colors[6] = {
        0xf800u, // +X red
        0x07e0u, // -X green
        0x001fu, // +Y blue
        0xffffu, // -Y white
        0x0000u, // +Z black
        0xf81fu, // -Z magenta
    };
    std::uint8_t zero_selectors[16] = {};
    std::vector<std::uint8_t> payload;
    for (std::uint32_t face = 0; face < 6; ++face)
        append(payload,
               dxt1_block(face_colors[face], face_colors[face], pack_indices(zero_selectors)));
    auto dds = make_dds(4, 4, dxt_pixel(0x31545844u, 4), payload, 0, 0x200u);

    auto result = jc_decode_dds(dds, "cube.dds");
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.cube);
    REQUIRE(texture.face_count == 6);
    REQUIRE(texture.levels.size() == 6);
    const Rgba expected[6] = {
        Rgba{255, 0, 0, 255},     Rgba{0, 255, 0, 255}, Rgba{0, 0, 255, 255},
        Rgba{255, 255, 255, 255}, Rgba{0, 0, 0, 255},   Rgba{255, 0, 255, 255},
    };
    for (std::uint32_t face = 0; face < 6; ++face) {
        REQUIRE(texel(texture, 0, face, 0, 0) == expected[face]);
        REQUIRE(texel(texture, 0, face, 3, 3) == expected[face]);
    }

    // With two mips the index is face * mip_count + mip.
    std::vector<std::uint8_t> mip_payload;
    for (std::uint32_t face = 0; face < 6; ++face) {
        append(mip_payload,
               dxt1_block(face_colors[face], face_colors[face], pack_indices(zero_selectors)));
        append(mip_payload,
               dxt1_block(face_colors[face], face_colors[face], pack_indices(zero_selectors)));
    }
    auto mip_dds = make_dds(4, 4, dxt_pixel(0x31545844u, 4), mip_payload, 2, 0x200u);
    auto mip_result = jc_decode_dds(mip_dds);
    REQUIRE(mip_result);
    const Texture &mip_texture = mip_result.value();
    REQUIRE(mip_texture.mip_count == 2);
    REQUIRE(mip_texture.levels.size() == 12);
    REQUIRE(mip_texture.level(0, 0).width == 4);
    REQUIRE(mip_texture.level(1, 0).width == 2);
    REQUIRE(mip_texture.level(1, 0).height == 2);
    REQUIRE(texel(mip_texture, 0, 0, 0, 0) == expected[0]);
    REQUIRE(texel(mip_texture, 1, 0, 1, 1) == expected[0]);
    REQUIRE(texel(mip_texture, 0, 1, 0, 0) == expected[1]);
    REQUIRE(texel(mip_texture, 1, 1, 0, 0) == expected[1]);

    // Cube faces must be square.
    auto bad = make_dds(4, 2, dxt_pixel(0x31545844u, 4), payload, 0, 0x200u);
    auto bad_result = jc_decode_dds(bad);
    REQUIRE_FALSE(bad_result);
    REQUIRE(bad_result.error().code == JCErrorCode::malformed);
    REQUIRE(bad_result.error().reason.find("square") != std::string::npos);
}

TEST_CASE("DDS rejects volume textures", "[texture]") {
    std::uint8_t zero_selectors[16] = {};
    auto block = dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors));
    auto volume = make_dds(4, 4, dxt_pixel(0x31545844u, 4), block, 0, 0x200000u);
    auto volume_result = jc_decode_dds(volume, "vol.dds");
    REQUIRE_FALSE(volume_result);
    REQUIRE(volume_result.error().code == JCErrorCode::unsupported);
    REQUIRE(volume_result.error().reason.find("volume") != std::string::npos);

    // depth > 1 is a volume even without the caps2 bit.
    auto deep = make_dds(4, 4, dxt_pixel(0x31545844u, 4), block, 0, 0, 4);
    auto deep_result = jc_decode_dds(deep);
    REQUIRE_FALSE(deep_result);
    REQUIRE(deep_result.error().code == JCErrorCode::unsupported);
}

TEST_CASE("DDS rejects DXT2, DXT4, DX10 and unknown FourCCs", "[texture]") {
    std::uint8_t zero_selectors[16] = {};
    auto block = dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors));

    auto dxt2 = make_dds(4, 4, dxt_pixel(0x32545844u, 8), block);
    auto dxt2_result = jc_decode_dds(dxt2);
    REQUIRE_FALSE(dxt2_result);
    REQUIRE(dxt2_result.error().code == JCErrorCode::unsupported);
    REQUIRE(dxt2_result.error().reason.find("DXT2") != std::string::npos);

    auto dxt4 = make_dds(4, 4, dxt_pixel(0x34545844u, 8), block);
    auto dxt4_result = jc_decode_dds(dxt4);
    REQUIRE_FALSE(dxt4_result);
    REQUIRE(dxt4_result.error().code == JCErrorCode::unsupported);
    REQUIRE(dxt4_result.error().reason.find("DXT4") != std::string::npos);

    auto dx10 = make_dds(4, 4, dxt_pixel(0x30315844u, 32), block);
    auto dx10_result = jc_decode_dds(dx10);
    REQUIRE_FALSE(dx10_result);
    REQUIRE(dx10_result.error().code == JCErrorCode::unsupported);
    REQUIRE(dx10_result.error().reason.find("DX10") != std::string::npos);

    // 'XYZW' little-endian is 0x575a5958.
    auto unknown = make_dds(4, 4, dxt_pixel(0x575a5958u, 32), block);
    auto unknown_result = jc_decode_dds(unknown);
    REQUIRE_FALSE(unknown_result);
    REQUIRE(unknown_result.error().code == JCErrorCode::unsupported);
    REQUIRE(unknown_result.error().reason.find("0x575a5958") != std::string::npos);
}

TEST_CASE("DDS FourCC overrides stray bit counts and masks", "[texture]") {
    // Eight shipped files are DXT5/DXT3 with non-zero bit-count or mask
    // fields; the FourCC must still win (docs section 4.1).
    std::uint8_t alpha_selectors[16] = {};
    std::uint8_t color_selectors[16];
    for (int p = 0; p < 16; ++p)
        color_selectors[p] = static_cast<std::uint8_t>(p & 3);
    auto block = dxt5_block(255, 0, alpha_selectors, 0xf800, 0x001f, pack_indices(color_selectors));

    DdsPixel stray;
    stray.flags = 0x00000004u | 0x00000040u | 0x00000001u; // FOURCC|RGB|ALPHAPIXELS
    stray.fourcc = 0x35545844u;                            // "DXT5"
    stray.bits = 512;
    stray.rmask = 0x00ff0000u;
    stray.gmask = 0x0000ff00u;
    stray.bmask = 0x000000ffu;
    stray.amask = 0xff000000u;
    auto dds = make_dds(4, 4, stray, block);
    auto result = jc_decode_dds(dds, "stray.dds");
    REQUIRE(result);
    REQUIRE(result.value().format == TextureFormat::Dxt5);
    REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{255, 0, 0, 255});
    REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{0, 0, 255, 255});
    REQUIRE(texel(result.value(), 0, 0, 2, 0) == Rgba{170, 0, 85, 255});

    // The same override for a stray DXT3 with bit count 256.
    const std::uint8_t alpha[8] = {0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    std::uint8_t zero_selectors[16] = {};
    auto dxt3 = dxt3_block(0x001f, 0xf800, pack_indices(zero_selectors), alpha);
    DdsPixel stray3;
    stray3.flags = 0x00000004u;
    stray3.fourcc = 0x33545844u; // "DXT3"
    stray3.bits = 256;
    auto dxt3_dds = make_dds(4, 4, stray3, dxt3);
    auto dxt3_result = jc_decode_dds(dxt3_dds);
    REQUIRE(dxt3_result);
    REQUIRE(dxt3_result.value().format == TextureFormat::Dxt3);
    REQUIRE(texel(dxt3_result.value(), 0, 0, 0, 0) == Rgba{0, 0, 255, 255});
}

TEST_CASE("DDS uncompressed formats pin exact RGBA bytes", "[texture]") {
    // A8R8G8B8: stored B,G,R,A must come out R,G,B,A (no BGRA leakage).
    {
        DdsPixel pixel;
        pixel.flags = 0x00000040u | 0x00000001u; // RGB|ALPHAPIXELS
        pixel.bits = 32;
        pixel.rmask = 0x00ff0000u;
        pixel.gmask = 0x0000ff00u;
        pixel.bmask = 0x000000ffu;
        pixel.amask = 0xff000000u;
        const std::uint8_t payload[8] = {0x11, 0x22, 0x33, 0x44, 0xaa, 0xbb, 0xcc, 0xdd};
        auto dds = make_dds(2, 1, pixel, std::vector<std::uint8_t>(payload, payload + 8));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::A8R8G8B8);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 0x44});
        REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{0xcc, 0xbb, 0xaa, 0xdd});
    }

    // X8R8G8B8: the fourth byte is ignored, alpha is 255.
    {
        DdsPixel pixel;
        pixel.flags = 0x00000040u; // RGB
        pixel.bits = 32;
        pixel.rmask = 0x00ff0000u;
        pixel.gmask = 0x0000ff00u;
        pixel.bmask = 0x000000ffu;
        const std::uint8_t payload[4] = {0x11, 0x22, 0x33, 0x99};
        auto dds = make_dds(1, 1, pixel, std::vector<std::uint8_t>(payload, payload + 4));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::X8R8G8B8);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 255});
    }

    // BGR24.
    {
        DdsPixel pixel;
        pixel.flags = 0x00000040u;
        pixel.bits = 24;
        pixel.rmask = 0x00ff0000u;
        pixel.gmask = 0x0000ff00u;
        pixel.bmask = 0x000000ffu;
        const std::uint8_t payload[6] = {0x11, 0x22, 0x33, 0xaa, 0xbb, 0xcc};
        auto dds = make_dds(2, 1, pixel, std::vector<std::uint8_t>(payload, payload + 6));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::Bgr24);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 255});
        REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{0xcc, 0xbb, 0xaa, 255});
    }

    // R5G6B5, A1R5G5B5, X1R5G5B5 and A4R4G4B4 share one row each.
    {
        DdsPixel r5g6b5;
        r5g6b5.flags = 0x00000040u;
        r5g6b5.bits = 16;
        r5g6b5.rmask = 0xf800u;
        r5g6b5.gmask = 0x07e0u;
        r5g6b5.bmask = 0x001fu;
        const std::uint8_t payload[4] = {0x00, 0xf8, 0xe0, 0x07};
        auto dds = make_dds(2, 1, r5g6b5, std::vector<std::uint8_t>(payload, payload + 4));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::R5G6B5);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{255, 0, 0, 255});
        REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{0, 255, 0, 255});
    }
    {
        DdsPixel a1r5g5b5;
        a1r5g5b5.flags = 0x00000040u | 0x00000001u;
        a1r5g5b5.bits = 16;
        a1r5g5b5.rmask = 0x7c00u;
        a1r5g5b5.gmask = 0x03e0u;
        a1r5g5b5.bmask = 0x001fu;
        a1r5g5b5.amask = 0x8000u;
        const std::uint8_t payload[4] = {0xff, 0xff, 0xff, 0x7f};
        auto dds = make_dds(2, 1, a1r5g5b5, std::vector<std::uint8_t>(payload, payload + 4));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::A1R5G5B5);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{255, 255, 255, 255});
        REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{255, 255, 255, 0});
    }
    {
        DdsPixel x1r5g5b5;
        x1r5g5b5.flags = 0x00000040u;
        x1r5g5b5.bits = 16;
        x1r5g5b5.rmask = 0x7c00u;
        x1r5g5b5.gmask = 0x03e0u;
        x1r5g5b5.bmask = 0x001fu;
        const std::uint8_t payload[2] = {0xff, 0x7f};
        auto dds = make_dds(1, 1, x1r5g5b5, std::vector<std::uint8_t>(payload, payload + 2));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::X1R5G5B5);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{255, 255, 255, 255});
    }
    {
        DdsPixel a4r4g4b4;
        a4r4g4b4.flags = 0x00000040u | 0x00000001u;
        a4r4g4b4.bits = 16;
        a4r4g4b4.rmask = 0x0f00u;
        a4r4g4b4.gmask = 0x00f0u;
        a4r4g4b4.bmask = 0x000fu;
        a4r4g4b4.amask = 0xf000u;
        const std::uint8_t payload[2] = {0x34, 0x12};
        auto dds = make_dds(1, 1, a4r4g4b4, std::vector<std::uint8_t>(payload, payload + 2));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::A4R4G4B4);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{34, 51, 68, 17});
    }

    // L8 and A8L8.
    {
        DdsPixel l8;
        l8.flags = 0x00020000u; // LUMINANCE
        l8.bits = 8;
        l8.rmask = 0x000000ffu;
        const std::uint8_t payload[2] = {0x80, 0x40};
        auto dds = make_dds(2, 1, l8, std::vector<std::uint8_t>(payload, payload + 2));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::L8);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{128, 128, 128, 255});
        REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{64, 64, 64, 255});
    }
    {
        DdsPixel a8l8;
        a8l8.flags = 0x00020000u;
        a8l8.bits = 16;
        a8l8.rmask = 0x000000ffu;
        a8l8.amask = 0x0000ff00u;
        const std::uint8_t payload[4] = {0x80, 0x40, 0x20, 0x10};
        auto dds = make_dds(2, 1, a8l8, std::vector<std::uint8_t>(payload, payload + 4));
        auto result = jc_decode_dds(dds);
        REQUIRE(result);
        REQUIRE(result.value().format == TextureFormat::A8L8);
        REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{128, 128, 128, 64});
        REQUIRE(texel(result.value(), 0, 0, 1, 0) == Rgba{32, 32, 32, 16});
    }
}

TEST_CASE("DDS palette8 maps indices through the BGRA palette", "[texture]") {
    DdsPixel pixel;
    pixel.flags = 0x00000020u; // PALETTEINDEXED8
    pixel.bits = 8;

    // D3DX legacy palette: 256 entries of B, G, R, A bytes.
    std::vector<std::uint8_t> palette;
    Rgba expected[2];
    for (std::uint32_t i = 0; i < 256; ++i) {
        const std::uint8_t b = static_cast<std::uint8_t>(7u * i);
        const std::uint8_t g = static_cast<std::uint8_t>(13u * i + 5u);
        const std::uint8_t r = static_cast<std::uint8_t>(29u * i + 9u);
        put_u8(palette, b);
        put_u8(palette, g);
        put_u8(palette, r);
        put_u8(palette, 255);
        if (i == 3 || i == 255)
            expected[i == 3 ? 0 : 1] = Rgba{r, g, b, 255};
    }
    const std::uint8_t indices[2] = {0x03, 0xff};
    append(palette, std::vector<std::uint8_t>(indices, indices + 2));

    auto dds = make_dds(2, 1, pixel, palette);
    auto result = jc_decode_dds(dds);
    REQUIRE(result);
    REQUIRE(result.value().format == TextureFormat::Palette8);
    REQUIRE(texel(result.value(), 0, 0, 0, 0) == expected[0]);
    REQUIRE(texel(result.value(), 0, 0, 1, 0) == expected[1]);

    // A truncated palette is an error at the palette offset.
    auto short_dds = make_dds(2, 1, pixel, bytes_prefix(palette, 512));
    auto short_result = jc_decode_dds(short_dds);
    REQUIRE_FALSE(short_result);
    REQUIRE(short_result.error().code == JCErrorCode::malformed);
    REQUIRE(short_result.error().offset == 128);
    REQUIRE(short_result.error().reason.find("palette") != std::string::npos);
}

TEST_CASE("DDS header errors carry source, offset and reason", "[texture]") {
    // Default source label.
    auto junk = std::vector<std::uint8_t>(128, 0x42);
    auto junk_result = jc_decode_dds(junk);
    REQUIRE_FALSE(junk_result);
    REQUIRE(junk_result.error().source == "dds");
    REQUIRE(junk_result.error().code == JCErrorCode::malformed);
    REQUIRE(junk_result.error().offset == 0);
    REQUIRE(junk_result.error().format() == "dds@0x0: DDS: bad magic (malformed)");

    // Explicit source label and a named format string.
    auto named = jc_decode_dds(junk, "textures/unit.dds");
    REQUIRE_FALSE(named);
    REQUIRE(named.error().source == "textures/unit.dds");
    REQUIRE(named.error().format() == "textures/unit.dds@0x0: DDS: bad magic (malformed)");

    // Short payload.
    auto tiny = std::vector<std::uint8_t>(100, 0);
    auto tiny_result = jc_decode_dds(tiny);
    REQUIRE_FALSE(tiny_result);
    REQUIRE(tiny_result.error().offset == 0);
    REQUIRE(tiny_result.error().reason.find("128-byte header") != std::string::npos);

    // Zero width.
    std::uint8_t zero_selectors[16] = {};
    auto block = dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors));
    auto zero = make_dds(0, 4, dxt_pixel(0x31545844u, 4), block);
    auto zero_result = jc_decode_dds(zero);
    REQUIRE_FALSE(zero_result);
    REQUIRE(zero_result.error().reason.find("zero width or height") != std::string::npos);

    // Oversized dimensions are rejected before any allocation.
    auto huge = make_dds(9000, 4, dxt_pixel(0x31545844u, 4), block);
    auto huge_result = jc_decode_dds(huge);
    REQUIRE_FALSE(huge_result);
    REQUIRE(huge_result.error().reason.find("8192") != std::string::npos);

    // Bad DDS_HEADER.dwSize at +4.
    auto bad_size = make_dds(4, 4, dxt_pixel(0x31545844u, 4), block);
    bad_size[4] = 123;
    bad_size[5] = 0;
    bad_size[6] = 0;
    bad_size[7] = 0;
    auto bad_size_result = jc_decode_dds(bad_size);
    REQUIRE_FALSE(bad_size_result);
    REQUIRE(bad_size_result.error().offset == 4);
    REQUIRE(bad_size_result.error().reason.find("dwSize") != std::string::npos);
}

TEST_CASE("BMP bottom-up rows flip and padding is skipped", "[texture]") {
    // 3x2, 24-bit: rows pad 9 bytes to 12. Stored bottom-up, so the first
    // stored row is the image bottom. Padding bytes would misalign the output
    // if the decoder trusted dwPitchOrLinearSize-style padding.
    const std::uint8_t p0[3] = {0x11, 0x22, 0x33}; // B,G,R -> 33,22,11
    const std::uint8_t p1[3] = {0x44, 0x55, 0x66};
    const std::uint8_t p2[3] = {0x77, 0x88, 0x99};
    const std::uint8_t p3[3] = {0xaa, 0xbb, 0xcc};
    const std::uint8_t p4[3] = {0xde, 0xef, 0x01};
    const std::uint8_t p5[3] = {0x12, 0x34, 0x56};
    const std::uint8_t pad[3] = {0xff, 0xff, 0xff};

    std::vector<std::uint8_t> rows;
    append(rows, std::vector<std::uint8_t>(p3, p3 + 3));
    append(rows, std::vector<std::uint8_t>(p4, p4 + 3));
    append(rows, std::vector<std::uint8_t>(p5, p5 + 3));
    append(rows, std::vector<std::uint8_t>(pad, pad + 3));
    append(rows, std::vector<std::uint8_t>(p0, p0 + 3));
    append(rows, std::vector<std::uint8_t>(p1, p1 + 3));
    append(rows, std::vector<std::uint8_t>(p2, p2 + 3));
    append(rows, std::vector<std::uint8_t>(pad, pad + 3));
    auto dds = make_bmp(3, 2, rows);

    auto result = jc_decode_bmp(dds, "unit.bmp");
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.format == TextureFormat::Bgr24);
    REQUIRE(texture.mip_count == 1);
    REQUIRE(texture.face_count == 1);
    REQUIRE(texture.source_bottom_up);
    REQUIRE(texture.levels.size() == 1);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 255});
    REQUIRE(texel(texture, 0, 0, 1, 0) == Rgba{0x66, 0x55, 0x44, 255});
    REQUIRE(texel(texture, 0, 0, 2, 0) == Rgba{0x99, 0x88, 0x77, 255});
    REQUIRE(texel(texture, 0, 0, 0, 1) == Rgba{0xcc, 0xbb, 0xaa, 255});
    REQUIRE(texel(texture, 0, 0, 1, 1) == Rgba{0x01, 0xef, 0xde, 255});
    REQUIRE(texel(texture, 0, 0, 2, 1) == Rgba{0x56, 0x34, 0x12, 255});
}

TEST_CASE("BMP negative height is top-down", "[texture]") {
    const std::uint8_t top[3] = {0x11, 0x22, 0x33};
    const std::uint8_t bottom[3] = {0x44, 0x55, 0x66};
    const std::uint8_t pad[1] = {0xff}; // 1 px row pads 3 bytes to 4.
    std::vector<std::uint8_t> rows;
    append(rows, std::vector<std::uint8_t>(top, top + 3));
    append(rows, std::vector<std::uint8_t>(pad, pad + 1));
    append(rows, std::vector<std::uint8_t>(bottom, bottom + 3));
    append(rows, std::vector<std::uint8_t>(pad, pad + 1));
    auto dds = make_bmp(1, -2, rows);

    auto result = jc_decode_bmp(dds);
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE_FALSE(texture.source_bottom_up);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 255});
    REQUIRE(texel(texture, 0, 0, 0, 1) == Rgba{0x66, 0x55, 0x44, 255});
}

TEST_CASE("BMP rejections are structured", "[texture]") {
    const std::uint8_t pixel[3] = {0x11, 0x22, 0x33};
    std::vector<std::uint8_t> rows(pixel, pixel + 3);

    auto bad_magic = make_bmp(1, 1, rows);
    bad_magic[0] = 'X';
    auto bad_magic_result = jc_decode_bmp(bad_magic);
    REQUIRE_FALSE(bad_magic_result);
    REQUIRE(bad_magic_result.error().code == JCErrorCode::malformed);
    REQUIRE(bad_magic_result.error().reason.find("bad magic") != std::string::npos);

    auto eight_bit = make_bmp(1, 1, rows, 54, 1, 8);
    auto eight_result = jc_decode_bmp(eight_bit);
    REQUIRE_FALSE(eight_result);
    REQUIRE(eight_result.error().code == JCErrorCode::unsupported);

    auto rle = make_bmp(1, 1, rows, 54, 1, 24, 1);
    auto rle_result = jc_decode_bmp(rle);
    REQUIRE_FALSE(rle_result);
    REQUIRE(rle_result.error().code == JCErrorCode::unsupported);

    auto planes = make_bmp(1, 1, rows, 54, 2);
    auto planes_result = jc_decode_bmp(planes);
    REQUIRE_FALSE(planes_result);
    REQUIRE(planes_result.error().code == JCErrorCode::unsupported);

    // Pixel data overlapping the headers.
    auto overlap = make_bmp(1, 1, rows, 40);
    auto overlap_result = jc_decode_bmp(overlap);
    REQUIRE_FALSE(overlap_result);
    REQUIRE(overlap_result.error().code == JCErrorCode::malformed);

    // Truncated pixel array.
    auto truncated = make_bmp(2, 1, rows);
    auto truncated_result = jc_decode_bmp(truncated);
    REQUIRE_FALSE(truncated_result);
    REQUIRE(truncated_result.error().code == JCErrorCode::malformed);
    REQUIRE(truncated_result.error().reason.find("truncated") != std::string::npos);
}

TEST_CASE("TGA type-2 24-bit decodes bottom-up with footer", "[texture]") {
    // 2x2 stored bottom-up: the first stored row is the image bottom.
    const std::uint8_t bottom_row[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    const std::uint8_t top_row[6] = {0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc};
    std::vector<std::uint8_t> pixels;
    append(pixels, std::vector<std::uint8_t>(bottom_row, bottom_row + 6));
    append(pixels, std::vector<std::uint8_t>(top_row, top_row + 6));
    const auto footer = tga_footer(false);
    auto tga = make_tga(2, 2, 24, 0x00, pixels, {}, &footer);

    auto result = jc_decode_tga(tga, "unit.tga");
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.format == TextureFormat::Bgr24);
    REQUIRE(texture.mip_count == 1);
    REQUIRE(texture.face_count == 1);
    REQUIRE(texture.source_bottom_up);
    REQUIRE(texel(texture, 0, 0, 0, 0) == Rgba{0x99, 0x88, 0x77, 255});
    REQUIRE(texel(texture, 0, 0, 1, 0) == Rgba{0xcc, 0xbb, 0xaa, 255});
    REQUIRE(texel(texture, 0, 0, 0, 1) == Rgba{0x33, 0x22, 0x11, 255});
    REQUIRE(texel(texture, 0, 0, 1, 1) == Rgba{0x66, 0x55, 0x44, 255});
}

TEST_CASE("TGA 32-bit alpha follows the descriptor bit count", "[texture]") {
    const std::uint8_t pixels[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    std::vector<std::uint8_t> data(pixels, pixels + 8);

    // Alpha-bit count 8: the stored fourth byte is alpha.
    auto with_alpha = make_tga(2, 1, 32, 0x08, data);
    auto alpha_result = jc_decode_tga(with_alpha);
    REQUIRE(alpha_result);
    REQUIRE(alpha_result.value().format == TextureFormat::Bgra32);
    REQUIRE(texel(alpha_result.value(), 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 0x44});
    REQUIRE(texel(alpha_result.value(), 0, 0, 1, 0) == Rgba{0x77, 0x66, 0x55, 0x88});

    // Alpha-bit count 0: A = 255 even for 32 bpp.
    auto no_alpha = make_tga(2, 1, 32, 0x00, data);
    auto no_alpha_result = jc_decode_tga(no_alpha);
    REQUIRE(no_alpha_result);
    REQUIRE(texel(no_alpha_result.value(), 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 255});
}

TEST_CASE("TGA descriptor 0x20 selects top-down and id offsets pixels", "[texture]") {
    const std::uint8_t row0[3] = {0x01, 0x02, 0x03};
    const std::uint8_t row1[3] = {0x04, 0x05, 0x06};
    std::vector<std::uint8_t> pixels;
    append(pixels, std::vector<std::uint8_t>(row0, row0 + 3));
    append(pixels, std::vector<std::uint8_t>(row1, row1 + 3));
    auto top_down = make_tga(1, 2, 24, 0x20, pixels);
    auto result = jc_decode_tga(top_down);
    REQUIRE(result);
    REQUIRE_FALSE(result.value().source_bottom_up);
    REQUIRE(texel(result.value(), 0, 0, 0, 0) == Rgba{0x03, 0x02, 0x01, 255});
    REQUIRE(texel(result.value(), 0, 0, 0, 1) == Rgba{0x06, 0x05, 0x04, 255});

    // An id string shifts the pixel array by its length.
    const std::uint8_t one_pixel[3] = {0x11, 0x22, 0x33};
    const std::uint8_t id[3] = {0xaa, 0xbb, 0xcc};
    auto with_id = make_tga(1, 1, 24, 0x00, std::vector<std::uint8_t>(one_pixel, one_pixel + 3),
                            std::vector<std::uint8_t>(id, id + 3));
    auto id_result = jc_decode_tga(with_id);
    REQUIRE(id_result);
    REQUIRE(texel(id_result.value(), 0, 0, 0, 0) == Rgba{0x33, 0x22, 0x11, 255});
}

TEST_CASE("TGA rejections are structured", "[texture]") {
    const std::uint8_t pixel[3] = {0x11, 0x22, 0x33};
    std::vector<std::uint8_t> pixels(pixel, pixel + 3);
    const auto footer = tga_footer(true); // 26-byte form with zero offsets.

    auto rle = make_tga(1, 1, 24, 0x00, pixels, {}, &footer, 10);
    auto rle_result = jc_decode_tga(rle);
    REQUIRE_FALSE(rle_result);
    REQUIRE(rle_result.error().code == JCErrorCode::unsupported);
    REQUIRE(rle_result.error().reason.find("true-colour") != std::string::npos);

    auto mapped = make_tga(1, 1, 24, 0x00, pixels, {}, &footer, 2, 1);
    auto mapped_result = jc_decode_tga(mapped);
    REQUIRE_FALSE(mapped_result);
    REQUIRE(mapped_result.error().code == JCErrorCode::unsupported);
    REQUIRE(mapped_result.error().reason.find("colour-mapped") != std::string::npos);

    auto sixteen = make_tga(1, 1, 16, 0x00, pixels, {}, &footer);
    auto sixteen_result = jc_decode_tga(sixteen);
    REQUIRE_FALSE(sixteen_result);
    REQUIRE(sixteen_result.error().code == JCErrorCode::unsupported);

    // 27 trailing bytes exceed the footer allowance.
    std::vector<std::uint8_t> trailing(27, 0xff);
    auto fat = make_tga(1, 1, 24, 0x00, pixels, {}, &trailing);
    auto fat_result = jc_decode_tga(fat);
    REQUIRE_FALSE(fat_result);
    REQUIRE(fat_result.error().code == JCErrorCode::malformed);
    REQUIRE(fat_result.error().reason.find("trailing") != std::string::npos);

    // Truncated pixel array.
    auto truncated = make_tga(2, 1, 24, 0x00, pixels);
    auto truncated_result = jc_decode_tga(truncated);
    REQUIRE_FALSE(truncated_result);
    REQUIRE(truncated_result.error().code == JCErrorCode::malformed);

    // Short header.
    auto tiny = std::vector<std::uint8_t>(17, 0);
    auto tiny_result = jc_decode_tga(tiny);
    REQUIRE_FALSE(tiny_result);
    REQUIRE(tiny_result.error().offset == 0);
}

TEST_CASE("decode_image dispatches by magic and footer", "[texture]") {
    std::uint8_t zero_selectors[16] = {};
    auto block = dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors));
    auto dds = make_dds(4, 4, dxt_pixel(0x31545844u, 4), block);
    auto dds_result = jc_decode_image(dds, "dispatch.dds");
    REQUIRE(dds_result);
    REQUIRE(dds_result.value().format == TextureFormat::Dxt1);

    const std::uint8_t bmp_row[4] = {0x11, 0x22, 0x33, 0xff}; // 3 bytes + pad
    auto bmp = make_bmp(1, 1, std::vector<std::uint8_t>(bmp_row, bmp_row + 4));
    auto bmp_result = jc_decode_image(bmp);
    REQUIRE(bmp_result);
    REQUIRE(bmp_result.value().format == TextureFormat::Bgr24);

    const auto footer = tga_footer(false);
    auto tga =
        make_tga(1, 1, 24, 0x00, std::vector<std::uint8_t>(bmp_row, bmp_row + 3), {}, &footer);
    auto tga_result = jc_decode_image(tga);
    REQUIRE(tga_result);
    REQUIRE(tga_result.value().format == TextureFormat::Bgr24);

    auto junk = std::vector<std::uint8_t>(64, 0x01);
    auto junk_result = jc_decode_image(junk);
    REQUIRE_FALSE(junk_result);
    REQUIRE(junk_result.error().code == JCErrorCode::unsupported);
    REQUIRE(junk_result.error().reason.find("unrecognised") != std::string::npos);
}

TEST_CASE("texture metadata and level accessor pin the value shape", "[texture]") {
    std::uint8_t zero_selectors[16] = {};
    std::vector<std::uint8_t> payload;
    // mip0 (8x4) needs two blocks, mip1 (4x2) one more.
    append(payload, dxt1_block(0xf800, 0x001f, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0x001f, 0x001f, pack_indices(zero_selectors)));
    append(payload, dxt1_block(0x001f, 0x001f, pack_indices(zero_selectors)));
    auto dds = make_dds(8, 4, dxt_pixel(0x31545844u, 4), payload, 2);
    auto result = jc_decode_dds(dds);
    REQUIRE(result);
    const Texture &texture = result.value();
    REQUIRE(texture.width == 8);
    REQUIRE(texture.height == 4);
    REQUIRE(texture.mip_count == 2);
    REQUIRE(texture.face_count == 1);
    REQUIRE_FALSE(texture.cube);
    REQUIRE_FALSE(texture.source_bottom_up);
    REQUIRE(std::string_view(jc_texture_format_name(texture.format)) == "DXT1");
    REQUIRE(std::string_view(jc_texture_format_name(TextureFormat::Unknown)) == "unknown");
    REQUIRE(texture.decoded_bytes() == 8 * 4 * 4u + 4 * 2 * 4u);
    REQUIRE(&texture.level(0, 0) == &texture.levels[0]);
    REQUIRE(&texture.level(1, 0) == &texture.levels[1]);
    REQUIRE(texture.level().width == 8);
    REQUIRE(texture.level(1).width == 4);
}
