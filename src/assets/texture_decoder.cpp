#include "assets/texture_decoder.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string>

namespace just_godot {
namespace {

// ---------------------------------------------------------------------------
// Container constants. Layout evidence: docs/decoding-reference.md section
// 4.1 (DDS header fields, caps and pixel-format flags) and the shipped-corpus
// census in section 4.2.
// ---------------------------------------------------------------------------

constexpr std::uint32_t kDdsMagic = 0x20534444u; // "DDS "
constexpr std::uint32_t kDdsHeaderSize = 124u;   // DDS_HEADER.dwSize
constexpr std::uint32_t kDdsPixelFormatSize = 32u;
constexpr std::uint32_t kDdsHeaderSpan = 128u; // magic + DDS_HEADER
constexpr std::uint32_t kDdpfAlphapixels = 0x00000001u;
constexpr std::uint32_t kDdpfFourcc = 0x00000004u;
constexpr std::uint32_t kDdpfPaletteIndexed8 = 0x00000020u;
constexpr std::uint32_t kDdpfRgb = 0x00000040u;
constexpr std::uint32_t kDdpfLuminance = 0x00020000u;
constexpr std::uint32_t kDdsdMipmapCount = 0x00020000u;
constexpr std::uint32_t kDdsCaps2Cubemap = 0x00000200u;
constexpr std::uint32_t kDdsCaps2Volume = 0x00200000u;
constexpr std::uint32_t kFourccDxt1 = 0x31545844u; // "DXT1"
constexpr std::uint32_t kFourccDxt2 = 0x32545844u; // "DXT2"
constexpr std::uint32_t kFourccDxt3 = 0x33545844u; // "DXT3"
constexpr std::uint32_t kFourccDxt4 = 0x34545844u; // "DXT4"
constexpr std::uint32_t kFourccDxt5 = 0x35545844u; // "DXT5"
constexpr std::uint32_t kFourccDx10 = 0x30315844u; // "DX10"

// The shipped assets are at most 512 px. The cap is the D3D9 target-class
// limit, not a claim about the originals; it also bounds a malformed header's
// allocation before any level bytes are checked.
constexpr std::uint32_t kMaxDimension = 8192u;
constexpr std::uint32_t kMaxMipLevels = 15u;
constexpr std::uint32_t kCubeFaceCount = 6u;
constexpr std::size_t kPaletteEntryCount = 256u;
constexpr std::size_t kPaletteByteSize = kPaletteEntryCount * 4u;

constexpr std::size_t kBmpFileHeaderSize = 14u;
constexpr std::size_t kBmpInfoHeaderSize = 40u;
constexpr std::size_t kBmpMinHeaderSpan = kBmpFileHeaderSize + kBmpInfoHeaderSize;
constexpr std::uint32_t kBmpBitCount = 24u;
constexpr std::uint32_t kBmpCompressionRgb = 0u; // BI_RGB

constexpr std::size_t kTgaHeaderSize = 18u;
constexpr std::size_t kTgaMaxTrailing = 26u; // TRUEVISION-XFILE footer

// Little-endian scalar reads; the host byte order is never assumed.
std::uint16_t le16(const std::uint8_t *p) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t le32(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source.assign(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// Formats a FourCC as 0x followed by eight lowercase hex digits.
std::string format_fourcc(std::uint32_t fourcc) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out = "0x";
    for (int shift = 28; shift >= 0; shift -= 4)
        out.push_back(kHex[(fourcc >> shift) & 0x0fu]);
    return out;
}

// Bit replication for the DXT/D3D colour expansions: a `bits`-wide channel
// fills 8 bits by repeating its top bits, e.g. 5 -> (v<<3)|(v>>2),
// 6 -> (v<<2)|(v>>4), 4 -> v*17 (docs/decoding-reference.md section 4.1).
std::uint8_t expand5(std::uint32_t value) noexcept {
    return static_cast<std::uint8_t>((value << 3) | (value >> 2));
}

std::uint8_t expand6(std::uint32_t value) noexcept {
    return static_cast<std::uint8_t>((value << 2) | (value >> 4));
}

std::uint8_t expand4(std::uint32_t value) noexcept {
    return static_cast<std::uint8_t>(value * 17u);
}

// Round-to-nearest integer forms of the D3D9 software decoder's interpolants:
// for x = 2a + b, floor((x + 1) / 3) is nearest; likewise /7 (+3) and /5 (+2).
std::uint32_t interpolate_third(std::uint32_t a, std::uint32_t b) noexcept {
    return (2u * a + b + 1u) / 3u;
}

std::uint32_t interpolate_half(std::uint32_t a, std::uint32_t b) noexcept {
    return (a + b + 1u) / 2u;
}

void write_texel(TextureLevel &level, std::uint32_t x, std::uint32_t y, Rgba8 color) noexcept {
    const std::size_t at = (static_cast<std::size_t>(y) * level.width + x) * 4u;
    level.rgba[at + 0] = color.r;
    level.rgba[at + 1] = color.g;
    level.rgba[at + 2] = color.b;
    level.rgba[at + 3] = color.a;
}

// Uncompressed DDS/BMP/TGA texels. Stored BGRA/BGR/BGR24 memory is swizzled
// to the RGBA output order here, so no level ever leaks BGRA. Palette8 and
// the compressed formats are handled by their callers.
Rgba8 decode_uncompressed_texel(TextureFormat format, const std::uint8_t *p) noexcept {
    switch (format) {
    case TextureFormat::A8R8G8B8:
    case TextureFormat::Bgra32:
        return Rgba8{p[2], p[1], p[0], p[3]};
    case TextureFormat::X8R8G8B8:
        return Rgba8{p[2], p[1], p[0], 255};
    case TextureFormat::Bgr24:
        return Rgba8{p[2], p[1], p[0], 255};
    case TextureFormat::L8:
        return Rgba8{p[0], p[0], p[0], 255};
    case TextureFormat::A8L8:
        return Rgba8{p[0], p[0], p[0], p[1]};
    case TextureFormat::R5G6B5:
        return jc_expand_565(le16(p));
    case TextureFormat::A1R5G5B5:
        return jc_expand_1555(le16(p), true);
    case TextureFormat::X1R5G5B5:
        return jc_expand_1555(le16(p), false);
    case TextureFormat::A4R4G4B4:
        return jc_expand_4444(le16(p));
    default:
        return Rgba8{};
    }
}

std::uint32_t format_pixel_bytes(TextureFormat format) noexcept {
    switch (format) {
    case TextureFormat::L8:
    case TextureFormat::Palette8:
        return 1;
    case TextureFormat::A8L8:
    case TextureFormat::R5G6B5:
    case TextureFormat::A1R5G5B5:
    case TextureFormat::X1R5G5B5:
    case TextureFormat::A4R4G4B4:
        return 2;
    case TextureFormat::Bgr24:
        return 3;
    default:
        return 4;
    }
}

// ---------------------------------------------------------------------------
// DXT block decode. Block layouts (docs/decoding-reference.md section 4.1):
// DXT1  8 bytes: c0, c1, 32-bit colour indices.
// DXT3 16 bytes: 8 bytes explicit alpha, then c0, c1, 32-bit colour indices.
// DXT5 16 bytes: alpha0, alpha1, 6 bytes 3-bit selectors, c0, c1, indices.
// Texels outside a level smaller than 4x4 are padding and are not written.
// ---------------------------------------------------------------------------

void decode_dxt1_block(TextureLevel &level, std::uint32_t block_x, std::uint32_t block_y,
                       const std::uint8_t *block) noexcept {
    const DxtColorPalette palette = jc_dxt_color_palette(le16(block), le16(block + 2), false);
    const std::uint32_t indices = le32(block + 4);
    for (std::uint32_t py = 0; py < 4; ++py) {
        for (std::uint32_t px = 0; px < 4; ++px) {
            const std::uint32_t x = block_x * 4u + px;
            const std::uint32_t y = block_y * 4u + py;
            if (x >= level.width || y >= level.height)
                continue;
            const std::uint32_t pixel = py * 4u + px;
            write_texel(level, x, y, palette.colors[(indices >> (pixel * 2u)) & 0x3u]);
        }
    }
}

void decode_dxt3_block(TextureLevel &level, std::uint32_t block_x, std::uint32_t block_y,
                       const std::uint8_t *block) noexcept {
    // DXT3 is 8 bytes of explicit 4-bit alpha followed by a DXT1 colour block.
    // The colour is always the four-colour palette (c0 <= c1 does not mean
    // transparent); alpha is the explicit nibble * 17. The even pixel of each
    // alpha byte is its low nibble, the odd pixel its high nibble.
    const DxtColorPalette palette = jc_dxt_color_palette(le16(block + 8), le16(block + 10), true);
    const std::uint32_t indices = le32(block + 12);
    for (std::uint32_t py = 0; py < 4; ++py) {
        for (std::uint32_t px = 0; px < 4; ++px) {
            const std::uint32_t x = block_x * 4u + px;
            const std::uint32_t y = block_y * 4u + py;
            if (x >= level.width || y >= level.height)
                continue;
            const std::uint32_t pixel = py * 4u + px;
            const std::uint8_t alpha_byte = block[pixel / 2u];
            const std::uint32_t nibble = (alpha_byte >> ((pixel & 1u) * 4u)) & 0x0fu;
            Rgba8 color = palette.colors[(indices >> (pixel * 2u)) & 0x3u];
            color.a = jc_dxt3_alpha_texel(static_cast<std::uint8_t>(nibble));
            write_texel(level, x, y, color);
        }
    }
}

void decode_dxt5_block(TextureLevel &level, std::uint32_t block_x, std::uint32_t block_y,
                       const std::uint8_t *block) noexcept {
    const std::uint32_t a0 = block[0];
    const std::uint32_t a1 = block[1];
    std::uint64_t alpha_bits = 0;
    for (std::uint32_t byte = 0; byte < 6; ++byte)
        alpha_bits |= static_cast<std::uint64_t>(block[2u + byte]) << (byte * 8u);
    const DxtColorPalette palette = jc_dxt_color_palette(le16(block + 8), le16(block + 10), true);
    const std::uint32_t indices = le32(block + 12);
    for (std::uint32_t py = 0; py < 4; ++py) {
        for (std::uint32_t px = 0; px < 4; ++px) {
            const std::uint32_t x = block_x * 4u + px;
            const std::uint32_t y = block_y * 4u + py;
            if (x >= level.width || y >= level.height)
                continue;
            const std::uint32_t pixel = py * 4u + px;
            const std::uint32_t alpha_selector =
                static_cast<std::uint32_t>((alpha_bits >> (pixel * 3u)) & 0x7u);
            Rgba8 color = palette.colors[(indices >> (pixel * 2u)) & 0x3u];
            color.a =
                jc_dxt5_alpha_texel(static_cast<std::uint8_t>(a0), static_cast<std::uint8_t>(a1),
                                    static_cast<std::uint8_t>(alpha_selector));
            write_texel(level, x, y, color);
        }
    }
}

// Decodes one whole block-formatted level. `available` is the number of level
// bytes actually present; blocks past it stay zero-filled (short final mip).
void decode_block_level(TextureLevel &level, TextureFormat format, const std::uint8_t *data,
                        std::size_t available, std::uint64_t row_pitch) noexcept {
    const std::uint32_t block_bytes = format == TextureFormat::Dxt1 ? 8u : 16u;
    const std::uint32_t blocks_x = (level.width + 3u) / 4u;
    const std::uint32_t blocks_y = (level.height + 3u) / 4u;
    for (std::uint32_t by = 0; by < blocks_y; ++by) {
        for (std::uint32_t bx = 0; bx < blocks_x; ++bx) {
            const std::size_t at =
                static_cast<std::size_t>(by) * static_cast<std::size_t>(row_pitch) +
                static_cast<std::size_t>(bx) * block_bytes;
            if (at > available || available - at < block_bytes)
                continue; // Zero padding of a short final mip.
            const std::uint8_t *block = data + at;
            if (format == TextureFormat::Dxt1)
                decode_dxt1_block(level, bx, by, block);
            else if (format == TextureFormat::Dxt3)
                decode_dxt3_block(level, bx, by, block);
            else
                decode_dxt5_block(level, bx, by, block);
        }
    }
}

} // namespace

const char *jc_texture_format_name(TextureFormat format) noexcept {
    switch (format) {
    case TextureFormat::Dxt1:
        return "DXT1";
    case TextureFormat::Dxt3:
        return "DXT3";
    case TextureFormat::Dxt5:
        return "DXT5";
    case TextureFormat::A8R8G8B8:
        return "A8R8G8B8";
    case TextureFormat::X8R8G8B8:
        return "X8R8G8B8";
    case TextureFormat::L8:
        return "L8";
    case TextureFormat::A8L8:
        return "A8L8";
    case TextureFormat::R5G6B5:
        return "R5G6B5";
    case TextureFormat::A1R5G5B5:
        return "A1R5G5B5";
    case TextureFormat::X1R5G5B5:
        return "X1R5G5B5";
    case TextureFormat::A4R4G4B4:
        return "A4R4G4B4";
    case TextureFormat::Bgr24:
        return "BGR24";
    case TextureFormat::Bgra32:
        return "BGRA32";
    case TextureFormat::Palette8:
        return "PALETTE8";
    case TextureFormat::Unknown:
        break;
    }
    return "unknown";
}

const TextureLevel &Texture::level(std::uint32_t mip, std::uint32_t face) const {
    return levels[static_cast<std::size_t>(face) * mip_count + mip];
}

std::uint64_t Texture::decoded_bytes() const noexcept {
    std::uint64_t total = 0;
    for (const TextureLevel &level : levels)
        total += level.rgba.size();
    return total;
}

Rgba8 jc_expand_565(std::uint16_t value) noexcept {
    return Rgba8{expand5((value >> 11) & 0x1fu), expand6((value >> 5) & 0x3fu),
                 expand5(value & 0x1fu), 255};
}

Rgba8 jc_expand_1555(std::uint16_t value, bool use_alpha_bit) noexcept {
    const std::uint8_t alpha = use_alpha_bit ? ((value & 0x8000u) != 0 ? 255 : 0) : 255;
    return Rgba8{expand5((value >> 10) & 0x1fu), expand5((value >> 5) & 0x1fu),
                 expand5(value & 0x1fu), alpha};
}

Rgba8 jc_expand_4444(std::uint16_t value) noexcept {
    return Rgba8{expand4((value >> 8) & 0x0fu), expand4((value >> 4) & 0x0fu),
                 expand4(value & 0x0fu), expand4(value >> 12)};
}

DxtColorPalette jc_dxt_color_palette(std::uint16_t c0, std::uint16_t c1,
                                     bool force_four_color) noexcept {
    DxtColorPalette palette{};
    const Rgba8 a = jc_expand_565(c0);
    const Rgba8 b = jc_expand_565(c1);
    palette.colors[0] = a;
    palette.colors[1] = b;
    if (force_four_color || c0 > c1) {
        palette.colors[2] = Rgba8{static_cast<std::uint8_t>(interpolate_third(a.r, b.r)),
                                  static_cast<std::uint8_t>(interpolate_third(a.g, b.g)),
                                  static_cast<std::uint8_t>(interpolate_third(a.b, b.b)), 255};
        palette.colors[3] = Rgba8{static_cast<std::uint8_t>(interpolate_third(b.r, a.r)),
                                  static_cast<std::uint8_t>(interpolate_third(b.g, a.g)),
                                  static_cast<std::uint8_t>(interpolate_third(b.b, a.b)), 255};
    } else {
        palette.colors[2] = Rgba8{static_cast<std::uint8_t>(interpolate_half(a.r, b.r)),
                                  static_cast<std::uint8_t>(interpolate_half(a.g, b.g)),
                                  static_cast<std::uint8_t>(interpolate_half(a.b, b.b)), 255};
        palette.colors[3] = Rgba8{}; // Transparent black.
    }
    return palette;
}

std::uint8_t jc_dxt3_alpha_texel(std::uint8_t nibble) noexcept {
    return static_cast<std::uint8_t>((nibble & 0x0fu) * 17u);
}

std::uint8_t jc_dxt5_alpha_texel(std::uint8_t a0, std::uint8_t a1, std::uint8_t selector) noexcept {
    const std::uint32_t sel = selector & 0x7u;
    if (sel == 0)
        return a0;
    if (sel == 1)
        return a1;
    if (a0 > a1) {
        // 6/7..1/7 interpolants, round-to-nearest (/7 with +3 bias).
        const std::uint32_t i = sel - 1u; // 1..6
        return static_cast<std::uint8_t>(((7u - i) * a0 + i * a1 + 3u) / 7u);
    }
    if (sel <= 5) {
        // 4/5..1/5 interpolants (/5 with +2 bias); selectors 6/7 are the
        // explicit 0/255 of the short palette.
        const std::uint32_t i = sel - 1u; // 1..4
        return static_cast<std::uint8_t>(((5u - i) * a0 + i * a1 + 2u) / 5u);
    }
    return sel == 6 ? 0 : 255;
}

JCResult<Texture> jc_decode_dds(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kDdsHeaderSpan)
        return JCResult<Texture>::err(make_error(
            JCErrorCode::malformed, source, 0, "DDS: payload is shorter than the 128-byte header"));
    if (le32(bytes.data()) != kDdsMagic)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 0, "DDS: bad magic"));
    if (le32(bytes.data() + 4) != kDdsHeaderSize)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 4, "DDS: DDS_HEADER dwSize is not 124"));
    if (le32(bytes.data() + 76) != kDdsPixelFormatSize)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 76,
                                                 "DDS: DDS_PIXELFORMAT dwSize is not 32"));

    const std::uint32_t flags = le32(bytes.data() + 8);
    const std::uint32_t height = le32(bytes.data() + 12);
    const std::uint32_t width = le32(bytes.data() + 16);
    const std::uint32_t depth = le32(bytes.data() + 24);
    const std::uint32_t caps2 = le32(bytes.data() + 112);
    if (width == 0 || height == 0)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 12, "DDS: zero width or height"));
    if (width > kMaxDimension || height > kMaxDimension)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 16,
                                                 "DDS: dimensions exceed the 8192 decode cap"));
    if ((caps2 & kDdsCaps2Volume) != 0 || depth > 1)
        return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 112,
                                                 "DDS: volume textures are not decoded"));
    const bool cube = (caps2 & kDdsCaps2Cubemap) != 0;
    if (cube && width != height)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 112, "DDS: cube map face is not square"));

    // Format selection follows the container, not the bit count alone:
    // FourCC wins over a stray bit count/mask (eight shipped files are DXT5/
    // DXT3 with non-zero bit-count or RGB-mask fields and are ordinary
    // blocks). docs/decoding-reference.md section 4.1.
    const std::uint32_t pf_flags = le32(bytes.data() + 80);
    const std::uint32_t fourcc = le32(bytes.data() + 84);
    const std::uint32_t bits = le32(bytes.data() + 88);
    const std::uint32_t rmask = le32(bytes.data() + 92);
    const std::uint32_t gmask = le32(bytes.data() + 96);
    const std::uint32_t bmask = le32(bytes.data() + 100);
    const std::uint32_t amask = le32(bytes.data() + 104);

    TextureFormat format = TextureFormat::Unknown;
    std::uint32_t source_bits = 0;
    std::uint64_t data_offset = kDdsHeaderSpan;
    std::array<Rgba8, 256> palette{};

    if ((pf_flags & kDdpfFourcc) != 0) {
        if (fourcc == kFourccDxt1) {
            format = TextureFormat::Dxt1;
            source_bits = 4;
        } else if (fourcc == kFourccDxt3) {
            format = TextureFormat::Dxt3;
            source_bits = 8;
        } else if (fourcc == kFourccDxt5) {
            format = TextureFormat::Dxt5;
            source_bits = 8;
        } else if (fourcc == kFourccDxt2 || fourcc == kFourccDxt4) {
            return JCResult<Texture>::err(
                make_error(JCErrorCode::unsupported, source, 84,
                           "DDS: DXT2/DXT4 premultiply variants are not decoded"));
        } else if (fourcc == kFourccDx10) {
            return JCResult<Texture>::err(
                make_error(JCErrorCode::unsupported, source, 84,
                           "DDS: DX10 header extension is not supported"));
        } else {
            return JCResult<Texture>::err(
                make_error(JCErrorCode::unsupported, source, 84,
                           "DDS: unsupported FourCC " + format_fourcc(fourcc)));
        }
    } else if ((pf_flags & kDdpfPaletteIndexed8) != 0) {
        if (cube)
            return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 80,
                                                     "DDS: paletted cube maps are not decoded"));
        if (bits != 8)
            return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 88,
                                                     "DDS: paletted texture is not 8-bit"));
        if (bytes.size() < data_offset + kPaletteByteSize)
            return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, data_offset,
                                                     "DDS: palette is truncated"));
        // D3DX legacy palette: 256 entries of B, G, R, A bytes.
        for (std::size_t i = 0; i < kPaletteEntryCount; ++i) {
            const std::uint8_t *entry =
                bytes.data() + static_cast<std::size_t>(data_offset) + i * 4u;
            palette[i] = Rgba8{entry[2], entry[1], entry[0], entry[3]};
        }
        data_offset += kPaletteByteSize;
        format = TextureFormat::Palette8;
        source_bits = 8;
    } else if ((pf_flags & kDdpfLuminance) != 0) {
        if (bits == 8 && (rmask & 0xffu) != 0) {
            format = TextureFormat::L8;
            source_bits = 8;
        } else if (bits == 16 && (rmask & 0xffu) != 0 && (amask & 0xff00u) != 0) {
            format = TextureFormat::A8L8;
            source_bits = 16;
        } else {
            return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 88,
                                                     "DDS: unsupported luminance format"));
        }
    } else if ((pf_flags & kDdpfRgb) != 0) {
        if (bits == 32 && rmask == 0x00ff0000u && gmask == 0x0000ff00u && bmask == 0x000000ffu) {
            const bool alpha = (pf_flags & kDdpfAlphapixels) != 0 && amask == 0xff000000u;
            format = alpha ? TextureFormat::A8R8G8B8 : TextureFormat::X8R8G8B8;
            source_bits = 32;
        } else if (bits == 16 && rmask == 0xf800u && gmask == 0x07e0u && bmask == 0x001fu) {
            format = TextureFormat::R5G6B5;
            source_bits = 16;
        } else if (bits == 16 && rmask == 0x7c00u && gmask == 0x03e0u && bmask == 0x001fu) {
            const bool alpha = (pf_flags & kDdpfAlphapixels) != 0 && amask == 0x8000u;
            format = alpha ? TextureFormat::A1R5G5B5 : TextureFormat::X1R5G5B5;
            source_bits = 16;
        } else if (bits == 16 && rmask == 0x0f00u && gmask == 0x00f0u && bmask == 0x000fu) {
            format = TextureFormat::A4R4G4B4;
            source_bits = 16;
        } else if (bits == 24 && rmask == 0x00ff0000u && gmask == 0x0000ff00u &&
                   bmask == 0x000000ffu) {
            format = TextureFormat::Bgr24;
            source_bits = 24;
        } else {
            return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 88,
                                                     "DDS: unsupported uncompressed RGB masks"));
        }
    } else {
        return JCResult<Texture>::err(
            make_error(JCErrorCode::unsupported, source, 80,
                       "DDS: pixel format is neither FourCC, palette, luminance nor RGB"));
    }

    // Mips clamp to the extent chain and the 15-level D3D9 cap.
    std::uint32_t full_levels = 1;
    for (std::uint32_t extent = std::max(width, height); extent > 1; extent >>= 1)
        ++full_levels;
    std::uint32_t mip_count = 1;
    if ((flags & kDdsdMipmapCount) != 0)
        mip_count = le32(bytes.data() + 28);
    if (mip_count == 0)
        mip_count = 1;
    mip_count = std::min({mip_count, full_levels, kMaxMipLevels});

    const std::uint32_t faces = cube ? kCubeFaceCount : 1u;
    const std::uint32_t block_bytes =
        format == TextureFormat::Dxt1                                      ? 8u
        : (format == TextureFormat::Dxt3 || format == TextureFormat::Dxt5) ? 16u
                                                                           : 0u;

    Texture texture;
    texture.width = width;
    texture.height = height;
    texture.format = format;
    texture.mip_count = mip_count;
    texture.face_count = faces;
    texture.cube = cube;
    texture.levels.resize(static_cast<std::size_t>(faces) * mip_count);

    // Levels are stored face-major, then mip, tightly packed: legacy
    // dwPitchOrLinearSize padding is absent from the shipped data.
    std::uint64_t offset = data_offset;
    for (std::uint32_t face = 0; face < faces; ++face) {
        for (std::uint32_t mip = 0; mip < mip_count; ++mip) {
            TextureLevel &level = texture.levels[static_cast<std::size_t>(face) * mip_count + mip];
            level.width = std::max(1u, width >> mip);
            level.height = std::max(1u, height >> mip);
            std::uint64_t row_pitch = 0;
            std::uint64_t level_size = 0;
            if (block_bytes != 0) {
                const std::uint64_t blocks_x = (level.width + 3u) / 4u;
                const std::uint64_t blocks_y = (level.height + 3u) / 4u;
                row_pitch = blocks_x * block_bytes;
                level_size = row_pitch * blocks_y;
            } else {
                row_pitch = (static_cast<std::uint64_t>(level.width) * source_bits + 7u) / 8u;
                level_size = row_pitch * level.height;
            }
            if (level_size == 0)
                return JCResult<Texture>::err(
                    make_error(JCErrorCode::malformed, source, offset, "DDS: empty mip level"));
            if (offset > bytes.size())
                return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, offset,
                                                         "DDS: mip chain runs past the payload"));
            const std::uint64_t available = bytes.size() - offset;
            const bool last_level = face + 1u == faces && mip + 1u == mip_count;
            if (available < level_size && !last_level)
                return JCResult<Texture>::err(
                    make_error(JCErrorCode::malformed, source, offset,
                               "DDS: truncated mip level before the final level"));
            if (available == 0)
                return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, offset,
                                                         "DDS: truncated final mip level"));
            const std::uint64_t take = std::min(available, level_size);
            const std::uint64_t pixels = static_cast<std::uint64_t>(level.width) * level.height;
            if (pixels > std::numeric_limits<std::size_t>::max() / 4u)
                return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, offset,
                                                         "DDS: decoded level is too large"));
            level.rgba.assign(static_cast<std::size_t>(pixels) * 4u, 0);
            const std::uint8_t *data = bytes.data() + static_cast<std::size_t>(offset);
            if (block_bytes != 0) {
                decode_block_level(level, format, data, static_cast<std::size_t>(take), row_pitch);
            } else {
                const std::uint32_t pixel_bytes = format_pixel_bytes(format);
                const std::size_t available_here = static_cast<std::size_t>(take);
                for (std::uint32_t y = 0; y < level.height; ++y) {
                    const std::size_t row_at =
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(row_pitch);
                    if (row_at >= available_here)
                        break; // Short final mip: missing rows stay zero.
                    const std::size_t row_bytes = std::min<std::size_t>(
                        static_cast<std::size_t>(row_pitch), available_here - row_at);
                    const std::uint8_t *row = data + row_at;
                    for (std::uint32_t x = 0;
                         x < level.width &&
                         static_cast<std::size_t>(x + 1u) * pixel_bytes <= row_bytes;
                         ++x) {
                        const std::uint8_t *texel = row + static_cast<std::size_t>(x) * pixel_bytes;
                        Rgba8 color{};
                        if (format == TextureFormat::Palette8)
                            color = palette[texel[0]];
                        else
                            color = decode_uncompressed_texel(format, texel);
                        write_texel(level, x, y, color);
                    }
                }
            }
            offset += take;
        }
    }
    return JCResult<Texture>::ok(std::move(texture));
}

JCResult<Texture> jc_decode_bmp(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kBmpMinHeaderSpan)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 0,
                                                 "BMP: payload is shorter than the file headers"));
    if (bytes[0] != 'B' || bytes[1] != 'M')
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 0, "BMP: bad magic"));
    const std::uint32_t pixel_offset = le32(bytes.data() + 10);
    const std::uint32_t info_size = le32(bytes.data() + 14);
    if (info_size < kBmpInfoHeaderSize)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 14,
                                                 "BMP: BITMAPINFOHEADER is shorter than 40 bytes"));
    if (static_cast<std::uint64_t>(pixel_offset) < kBmpFileHeaderSize + info_size)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 10,
                                                 "BMP: pixel data overlaps the file headers"));
    const std::int32_t signed_width = static_cast<std::int32_t>(le32(bytes.data() + 18));
    const std::int32_t signed_height = static_cast<std::int32_t>(le32(bytes.data() + 22));
    const std::uint32_t planes = le16(bytes.data() + 26);
    const std::uint32_t bits = le16(bytes.data() + 28);
    const std::uint32_t compression = le32(bytes.data() + 30);
    if (signed_width <= 0 || signed_height == 0)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 18,
                                                 "BMP: zero or negative width, or zero height"));
    if (signed_height == std::numeric_limits<std::int32_t>::min())
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 22, "BMP: height overflows"));
    if (planes != 1)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::unsupported, source, 26, "BMP: plane count is not 1"));
    if (bits != kBmpBitCount)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::unsupported, source, 28, "BMP: only 24-bit BI_RGB is decoded"));
    if (compression != kBmpCompressionRgb)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::unsupported, source, 30, "BMP: only BI_RGB is decoded"));

    const std::uint32_t width = static_cast<std::uint32_t>(signed_width);
    const std::uint32_t height =
        signed_height < 0 ? static_cast<std::uint32_t>(-static_cast<std::int64_t>(signed_height))
                          : static_cast<std::uint32_t>(signed_height);
    if (width > kMaxDimension || height > kMaxDimension)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 18,
                                                 "BMP: dimensions exceed the 8192 decode cap"));

    // Rows are padded to a 4-byte boundary.
    const std::uint64_t row_pitch =
        (static_cast<std::uint64_t>(width) * 3u + 3u) & ~static_cast<std::uint64_t>(3u);
    if (pixel_offset > bytes.size() || row_pitch > (bytes.size() - pixel_offset) / height)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, pixel_offset,
                                                 "BMP: pixel array is truncated"));

    Texture texture;
    texture.width = width;
    texture.height = height;
    texture.format = TextureFormat::Bgr24;
    texture.mip_count = 1;
    texture.face_count = 1;
    texture.source_bottom_up = signed_height > 0;
    texture.levels.resize(1);
    TextureLevel &level = texture.levels.front();
    level.width = width;
    level.height = height;
    level.rgba.assign(static_cast<std::size_t>(width) * height * 4u, 0);
    const std::uint8_t *data = bytes.data() + pixel_offset;
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint32_t source_row = texture.source_bottom_up ? height - 1u - y : y;
        const std::uint8_t *row = data + static_cast<std::size_t>(source_row) * row_pitch;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint8_t *texel = row + static_cast<std::size_t>(x) * 3u;
            write_texel(level, x, y, decode_uncompressed_texel(TextureFormat::Bgr24, texel));
        }
    }
    return JCResult<Texture>::ok(std::move(texture));
}

JCResult<Texture> jc_decode_tga(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kTgaHeaderSize)
        return JCResult<Texture>::err(make_error(
            JCErrorCode::malformed, source, 0, "TGA: payload is shorter than the 18-byte header"));
    if (bytes[1] != 0)
        return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 1,
                                                 "TGA: colour-mapped files are not decoded"));
    if (bytes[2] != 2)
        return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 2,
                                                 "TGA: only uncompressed true-colour is decoded"));
    const std::uint32_t id_length = bytes[0];
    const std::uint32_t width = le16(bytes.data() + 12);
    const std::uint32_t height = le16(bytes.data() + 14);
    const std::uint32_t bits = bytes[16];
    const std::uint32_t descriptor = bytes[17];
    if (width == 0 || height == 0)
        return JCResult<Texture>::err(
            make_error(JCErrorCode::malformed, source, 12, "TGA: zero width or height"));
    if (width > kMaxDimension || height > kMaxDimension)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, 12,
                                                 "TGA: dimensions exceed the 8192 decode cap"));
    if (bits != 24 && bits != 32)
        return JCResult<Texture>::err(make_error(JCErrorCode::unsupported, source, 16,
                                                 "TGA: only 24/32-bit true-colour is decoded"));

    const std::uint32_t bytes_per_pixel = bits / 8u;
    const std::uint64_t row_pitch = static_cast<std::uint64_t>(width) * bytes_per_pixel;
    const std::uint64_t pixel_offset = kTgaHeaderSize + id_length;
    if (pixel_offset > bytes.size() || row_pitch > (bytes.size() - pixel_offset) / height)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source, pixel_offset,
                                                 "TGA: pixel array is truncated"));
    const std::uint64_t payload = row_pitch * height;
    const std::uint64_t trailing = bytes.size() - pixel_offset - payload;
    if (trailing > kTgaMaxTrailing)
        return JCResult<Texture>::err(make_error(JCErrorCode::malformed, source,
                                                 pixel_offset + payload,
                                                 "TGA: trailing data after the pixels"));

    Texture texture;
    texture.width = width;
    texture.height = height;
    texture.format = bits == 24 ? TextureFormat::Bgr24 : TextureFormat::Bgra32;
    texture.mip_count = 1;
    texture.face_count = 1;
    texture.source_bottom_up = (descriptor & 0x20u) == 0;
    texture.levels.resize(1);
    TextureLevel &level = texture.levels.front();
    level.width = width;
    level.height = height;
    level.rgba.assign(static_cast<std::size_t>(width) * height * 4u, 0);
    // A 32-bit image uses the stored fourth byte as alpha only when the
    // descriptor's alpha-bit count is nonzero.
    const bool has_alpha = bits == 32 && (descriptor & 0x0fu) != 0;
    const std::uint8_t *data = bytes.data() + static_cast<std::size_t>(pixel_offset);
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint32_t source_row = texture.source_bottom_up ? height - 1u - y : y;
        const std::uint8_t *row = data + static_cast<std::size_t>(source_row) * row_pitch;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint8_t *texel = row + static_cast<std::size_t>(x) * bytes_per_pixel;
            Rgba8 color{};
            color.r = texel[2];
            color.g = texel[1];
            color.b = texel[0];
            color.a = has_alpha ? texel[3] : 255;
            write_texel(level, x, y, color);
        }
    }
    return JCResult<Texture>::ok(std::move(texture));
}

JCResult<Texture> jc_decode_image(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "DDS ", 4) == 0)
        return jc_decode_dds(bytes, source);
    if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M')
        return jc_decode_bmp(bytes, source);
    if (bytes.size() >= 26) {
        // TRUEVISION-XFILE footer: 16-byte signature plus the zero extension
        // area offset; the dispatch sees signature + NUL in the last 17 bytes.
        static constexpr char kFooter[] = "TRUEVISION-XFILE.";
        constexpr std::size_t kFooterLength = sizeof(kFooter) - 1;
        const auto signature = bytes.subspan(bytes.size() - (kFooterLength + 1u));
        if (std::memcmp(signature.data(), kFooter, kFooterLength) == 0 &&
            signature[kFooterLength] == 0)
            return jc_decode_tga(bytes, source);
    }
    return JCResult<Texture>::err(
        make_error(JCErrorCode::unsupported, source, 0, "unrecognised image container"));
}

} // namespace just_godot
