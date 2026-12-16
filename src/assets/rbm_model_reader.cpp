#include "assets/rbm_model_reader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

namespace just_godot {
namespace {

// ---------------------------------------------------------------------------
// Format constants. Layout evidence: docs/decoding-reference.md sections
// 2.1 (header, material block, caps implied by the shipped census) and 2.2
// (skin stream). Caps bound allocations before stream bytes are inspected.
// ---------------------------------------------------------------------------

constexpr std::uint32_t kFormatVersion = 5;
constexpr std::uint32_t kSentinel = 0x89abcdefu;
constexpr float kBoundsEpsilon = 0.01f; // docs section 2.1: within 0.01
constexpr std::size_t kHeaderSize = 0x31;
constexpr std::size_t kMagicSize = 5;
constexpr std::uint32_t kMaxMaterialCount = 128;
constexpr std::uint32_t kMaxVertexCount = 1000000;
constexpr std::uint32_t kMaxIndexCount = 3000000;
constexpr std::uint32_t kMaxStringLength = 1024;
constexpr std::uint32_t kMaxBoneIndex = 4096;
constexpr std::size_t kSkinRecordBytes = 8;   // weight[4] + palette_index[4]
constexpr std::size_t kSkinPaletteWords = 21; // 3 header + 18 palette/filler words
constexpr std::size_t kSkinPaletteBytes = kSkinPaletteWords * 4;
constexpr std::size_t kMaxTrailingBytes = 3; // shipped entries pad with NULs

// Little-endian scalar reads; the host byte order is never assumed.
std::uint16_t le16(const std::uint8_t *p) noexcept {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t le32(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

float f32_from_bits(std::uint32_t bits) noexcept {
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

JCError make_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source.assign(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

std::string ascii_lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char character : text) {
        if (character >= 'A' && character <= 'Z')
            out.push_back(static_cast<char>(character - 'A' + 'a'));
        else
            out.push_back(character);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Colour and normal decode rules (docs/decoding-reference.md section 2.1).
// D3DCOLOR memory order is B,G,R,A.
// ---------------------------------------------------------------------------

// Encoded vector: (2R/255-1, 2G/255-1, 2B/255-1).
std::array<float, 3> decode_encoded_normal(std::uint8_t b, std::uint8_t g,
                                           std::uint8_t r) noexcept {
    return {2.0f * r / 255.0f - 1.0f, 2.0f * g / 255.0f - 1.0f, 2.0f * b / 255.0f - 1.0f};
}

// Raw vertex colour: (R,G,B)/255, no 2c-1 step.
std::array<float, 3> decode_raw_color(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    return {r / 255.0f, g / 255.0f, b / 255.0f};
}

// Legacy packed normal: signed i8 / 127.
std::array<float, 3> decode_legacy_normal(std::int8_t x, std::int8_t y, std::int8_t z) noexcept {
    return {static_cast<float>(x) / 127.0f, static_cast<float>(y) / 127.0f,
            static_cast<float>(z) / 127.0f};
}

// ---------------------------------------------------------------------------
// Bounded little-endian reader over one entry span. Every read is
// bounds-checked; the first failure is sticky and available via failure().
// ---------------------------------------------------------------------------

class RbmReader {
public:
    RbmReader(std::span<const std::uint8_t> bytes, std::string_view source) noexcept
        : bytes_(bytes), source_(source) {}

    JCOffset offset() const noexcept { return static_cast<JCOffset>(position_); }
    std::size_t remaining() const noexcept { return bytes_.size() - position_; }
    std::size_t size() const noexcept { return bytes_.size(); }

    bool has(JCOffset at, std::size_t count) const noexcept {
        return at <= bytes_.size() && bytes_.size() - at >= count;
    }

    bool failed() const noexcept { return failed_; }
    const JCError &failure() const noexcept { return error_; }

    bool read_u8(std::uint8_t &out, std::string_view what) {
        if (failed_)
            return false;
        if (remaining() < 1)
            return fail(JCErrorCode::malformed, offset(),
                        std::string("RBMDL: truncated while reading ") + std::string(what));
        out = bytes_[position_++];
        return true;
    }

    bool read_u16(std::uint16_t &out, std::string_view what) {
        if (failed_)
            return false;
        if (remaining() < 2)
            return fail(JCErrorCode::malformed, offset(),
                        std::string("RBMDL: truncated while reading ") + std::string(what));
        out = le16(bytes_.data() + position_);
        position_ += 2;
        return true;
    }

    bool read_u32(std::uint32_t &out, std::string_view what) {
        if (failed_)
            return false;
        if (remaining() < 4)
            return fail(JCErrorCode::malformed, offset(),
                        std::string("RBMDL: truncated while reading ") + std::string(what));
        out = le32(bytes_.data() + position_);
        position_ += 4;
        return true;
    }

    bool read_f32(float &out, std::string_view what) {
        std::uint32_t bits = 0;
        if (!read_u32(bits, what))
            return false;
        out = f32_from_bits(bits);
        return true;
    }

    bool read_bytes(std::span<std::uint8_t> out, std::string_view what) {
        if (failed_)
            return false;
        if (remaining() < out.size())
            return fail(JCErrorCode::malformed, offset(),
                        std::string("RBMDL: truncated while reading ") + std::string(what));
        for (std::size_t i = 0; i < out.size(); ++i)
            out[i] = bytes_[position_ + i];
        position_ += out.size();
        return true;
    }

    // Reads "<u32 length><bytes>": length is capped before the payload is
    // touched, empty strings are rejected unless allow_empty, and every byte
    // must be printable ASCII (0x20..0x7e), like the shipped decoder.
    bool read_string(std::string &out, std::uint32_t max_length, bool allow_empty,
                     std::string_view what) {
        std::uint32_t length = 0;
        if (!read_u32(length, what))
            return false;
        if (length > max_length)
            return fail(JCErrorCode::malformed, offset() - 4,
                        "RBMDL: implausible " + std::string(what) + " length " +
                            std::to_string(length));
        if (!allow_empty && length == 0)
            return fail(JCErrorCode::malformed, offset(), "RBMDL: empty " + std::string(what));
        if (length > remaining())
            return fail(JCErrorCode::malformed, offset(),
                        std::string("RBMDL: truncated while reading ") + std::string(what));
        out.assign(reinterpret_cast<const char *>(bytes_.data() + position_), length);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const std::uint8_t c = static_cast<std::uint8_t>(out[i]);
            if (c < 0x20 || c > 0x7e)
                return fail(JCErrorCode::malformed, offset() + static_cast<JCOffset>(i),
                            "RBMDL: non-printable " + std::string(what));
        }
        position_ += length;
        return true;
    }

    // Checked random-access peeks; the position never moves.
    bool peek_u8(JCOffset at, std::uint8_t &out) const {
        if (!has(at, 1))
            return false;
        out = bytes_[static_cast<std::size_t>(at)];
        return true;
    }

    bool peek_i8(JCOffset at, std::int8_t &out) const {
        std::uint8_t raw = 0;
        if (!peek_u8(at, raw))
            return false;
        out = static_cast<std::int8_t>(raw);
        return true;
    }

    bool peek_u16(JCOffset at, std::uint16_t &out) const {
        if (!has(at, 2))
            return false;
        out = le16(bytes_.data() + static_cast<std::size_t>(at));
        return true;
    }

    bool peek_u32(JCOffset at, std::uint32_t &out) const {
        if (!has(at, 4))
            return false;
        out = le32(bytes_.data() + static_cast<std::size_t>(at));
        return true;
    }

    bool peek_f32(JCOffset at, float &out) const {
        std::uint32_t bits = 0;
        if (!peek_u32(at, bits))
            return false;
        out = f32_from_bits(bits);
        return true;
    }

    bool seek(JCOffset at, std::string_view what) {
        if (failed_)
            return false;
        if (at > bytes_.size())
            return fail(JCErrorCode::malformed, at,
                        std::string("RBMDL: offset past the entry while ") + std::string(what));
        position_ = static_cast<std::size_t>(at);
        return true;
    }

    // Records the first failure. Const because structural probes hold the
    // reader by const reference; the error state is mutable.
    bool fail(JCErrorCode code, JCOffset at, std::string reason) const {
        if (!failed_) {
            failed_ = true;
            error_ = make_error(code, source_, at, std::move(reason));
        }
        return false;
    }

private:
    std::span<const std::uint8_t> bytes_;
    std::string_view source_;
    std::size_t position_ = 0;
    mutable bool failed_ = false;
    mutable JCError error_;
};

// ---------------------------------------------------------------------------
// Material family matching (docs/decoding-reference.md section 2.1 table).
// Exact-name branches are case-sensitive and win; other-cased names keep the
// legacy decoding. "*Skinned*" is a case-insensitive substring check and is
// gated by RbmParseOptions::allow_skinned_bind_pose.
// ---------------------------------------------------------------------------

struct FamilyMatch {
    RbmMaterialFamily family = RbmMaterialFamily::Unknown;
    std::uint32_t tail_bytes = 4; // material-specific tail words before the index count
    bool skinned_gated = false;   // skinned name seen while the opt-in flag is off
};

FamilyMatch match_family(std::string_view name, const RbmParseOptions &options) {
    const std::string key = ascii_lower(name);
    if (key.find("skinned") != std::string::npos) {
        if (!options.allow_skinned_bind_pose)
            return {RbmMaterialFamily::Skinned, 0, true};
        return {RbmMaterialFamily::Skinned, 0, false};
    }
    // Exact-name branches first: their other-cased keys map to legacy layouts.
    if (name == "DiffuseVertexColors" || name == "WaterSurface")
        return {RbmMaterialFamily::Soa16VertexColors, 4, false};
    if (name == "DiffuseVertexColorsBump" || name == "FacadeVertexColorsBump")
        return {RbmMaterialFamily::BumpBasis36, 4, false};
    if (name == "VegetationDetailVertexColors")
        return {RbmMaterialFamily::VegetationDetail44, 4, false};
    if (name == "FacadeBump" || name == "DiffuseBump" || name == "VegetationBump")
        return {RbmMaterialFamily::BumpBasis32, 4, false};
    if (name == "VegetationTex1")
        return {RbmMaterialFamily::VegetationTex1Float32, 4, false};
    // Other-cased legacy branches.
    if (key == "diffusevertexcolors" || key == "watersurface")
        return {RbmMaterialFamily::Soa16Legacy, 4, false};
    if (key == "carpaint" || key == "chrome" || key == "decalalpha" || key == "decaloverlay" ||
        key == "road" || key == "decalfaction" || key == "factiondecal")
        return {RbmMaterialFamily::Soa12, 4, false};
    if (key == "decalposter")
        return {RbmMaterialFamily::GenericInterleaved24, 0, false};
    if (key == "emissivealpha" || key == "additivealpha" || key == "movie")
        return {RbmMaterialFamily::EmissiveAlpha20, 4, false};
    if (key == "halo")
        return {RbmMaterialFamily::Halo20, 4, false};
    if (key == "diffusevertexcolorsbump" || key == "facadevertexcolorsbump")
        return {RbmMaterialFamily::LegacyBump36, 4, false};
    if (key == "vegetationfoliagebillboard")
        return {RbmMaterialFamily::VegetationFoliageBillboard40, 4, false};
    if (key == "vegetationdetailvertexcolors")
        return {RbmMaterialFamily::VegetationDetail44Legacy, 4, false};
    if (key == "facadevertexcolors")
        return {RbmMaterialFamily::FacadeVertexColors28, 4, false};
    if (key == "diffusebump" || key == "facadebump")
        return {RbmMaterialFamily::LegacyBump32, 4, false};
    if (key == "vegetationtex1" || key == "vegetationtex1a" || key == "vegetationbump")
        return {RbmMaterialFamily::VegetationTex1Legacy, 4, false};
    if (key == "diffuse" || key == "window" || key == "specular" || key == "facade" ||
        key == "diffusealpha")
        return {RbmMaterialFamily::GenericInterleaved24, 4, false};
    return {RbmMaterialFamily::Unknown, 4, false};
}

struct FamilySpec {
    bool soa = false;
    bool skinned = false;
    std::uint32_t record_stride = 0;    // interleaved record / SoA position stride
    std::uint32_t attribute_stride = 0; // preferred SoA attribute record size
};

FamilySpec family_spec(RbmMaterialFamily family) noexcept {
    switch (family) {
    case RbmMaterialFamily::GenericInterleaved24:
        return {false, false, 24, 0};
    case RbmMaterialFamily::Soa12:
        return {true, false, 12, 12};
    case RbmMaterialFamily::Soa16VertexColors:
        return {true, false, 12, 16};
    case RbmMaterialFamily::Soa16Legacy:
        return {true, false, 12, 16};
    case RbmMaterialFamily::BumpBasis32:
        return {false, false, 32, 0};
    case RbmMaterialFamily::BumpBasis36:
        return {false, false, 36, 0};
    case RbmMaterialFamily::FacadeVertexColors28:
        return {false, false, 28, 0};
    case RbmMaterialFamily::VegetationTex1Float32:
        return {false, false, 32, 0};
    case RbmMaterialFamily::VegetationTex1Legacy:
        return {false, false, 32, 0};
    case RbmMaterialFamily::VegetationDetail44:
        return {false, false, 44, 0};
    case RbmMaterialFamily::VegetationDetail44Legacy:
        return {false, false, 44, 0};
    case RbmMaterialFamily::VegetationFoliageBillboard40:
        return {false, false, 40, 0};
    case RbmMaterialFamily::EmissiveAlpha20:
        return {false, false, 20, 0};
    case RbmMaterialFamily::Halo20:
        return {false, false, 20, 0};
    case RbmMaterialFamily::LegacyBump32:
        return {false, false, 32, 0};
    case RbmMaterialFamily::LegacyBump36:
        return {false, false, 36, 0};
    case RbmMaterialFamily::Skinned:
        return {true, true, 12, 0};
    case RbmMaterialFamily::Unknown:
        break;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Structural stream detection: index blocks, material boundaries and the
// skinned attribute probe (docs/decoding-reference.md section 2.1: "count
// words, valid indices, the sentinel and next-material boundaries").
// ---------------------------------------------------------------------------

struct IndexBlock {
    std::uint32_t count = 0;
    JCOffset count_offset = 0;
    JCOffset sentinel_offset = 0;
};

// Validates a candidate index block at `at`: a nonzero count that is a
// multiple of 3 and within the cap, in-range u16 indices, and the
// 0x89abcdef sentinel directly after the index array.
bool try_index_block(const RbmReader &reader, JCOffset at, std::uint32_t vertex_count,
                     IndexBlock &out) {
    if (!reader.has(at, 4))
        return false;
    std::uint32_t index_count = 0;
    if (!reader.peek_u32(at, index_count))
        return false;
    if (index_count == 0 || index_count % 3 != 0 || index_count > kMaxIndexCount)
        return false;
    const JCOffset sentinel_offset = at + 4 + static_cast<JCOffset>(index_count) * 2;
    std::uint32_t sentinel = 0;
    if (!reader.peek_u32(sentinel_offset, sentinel) || sentinel != kSentinel)
        return false;
    for (std::uint32_t i = 0; i < index_count; ++i) {
        std::uint16_t index = 0;
        if (!reader.peek_u16(at + 4 + static_cast<JCOffset>(i) * 2, index) || index >= vertex_count)
            return false;
    }
    out = IndexBlock{index_count, at, sentinel_offset};
    return true;
}

// True when `at` begins a plausible RBMDL material: a bounded printable name
// length plus name. Used to reject accidental index blocks inside the opaque
// bone stream of a skinned material.
bool plausible_material_start(const RbmReader &reader, JCOffset at) {
    if (!reader.has(at, 4))
        return false;
    std::uint32_t length = 0;
    if (!reader.peek_u32(at, length) || length == 0 || length > kMaxStringLength)
        return false;
    if (!reader.has(at + 4, length))
        return false;
    for (std::uint32_t i = 0; i < length; ++i) {
        std::uint8_t c = 0;
        if (!reader.peek_u8(at + 4 + static_cast<JCOffset>(i), c) || c < 0x20 || c > 0x7e)
            return false;
    }
    return true;
}

struct SkinnedAttributes {
    std::uint32_t record_bytes = 0;
    std::uint32_t uv_offset = 0;
    JCOffset end_offset = 0;
};

// Finds the per-vertex attribute record of a skinned material. Records are a
// packed normal word followed by one or two UV pairs; 28-byte records also
// carry tangent+bitangent between the normal and the diffuse UV. The bone
// stream starts with a second copy of the vertex count, which is the anchor
// that makes the record size unambiguous (docs/decoding-reference.md 2.2).
bool probe_skinned_attributes(const RbmReader &reader, JCOffset start, std::uint32_t vertex_count,
                              SkinnedAttributes &out) {
    static constexpr std::uint32_t kCandidates[] = {12, 16, 20, 28, 32, 36};
    for (const std::uint32_t candidate : kCandidates) {
        const JCOffset end = start + static_cast<JCOffset>(candidate) * vertex_count;
        if (!reader.has(end, 4))
            continue;
        std::uint32_t anchor = 0;
        if (!reader.peek_u32(end, anchor) || anchor != vertex_count)
            continue;
        // Skinned attributes below 20 B use UV@4; 20 B and larger use UV@12.
        const std::uint32_t uv_offset = candidate >= 20 ? 12u : 4u;
        std::uint32_t plausible = 0;
        bool finite = true;
        for (std::uint32_t i = 0; i < vertex_count && finite; ++i) {
            const JCOffset base = start + static_cast<JCOffset>(i) * candidate;
            std::uint8_t pad = 0;
            if (!reader.peek_u8(base + 3, pad) || (pad != 0 && pad != 128 && pad != 255)) {
                finite = false;
                break;
            }
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(base + uv_offset, u) ||
                !reader.peek_f32(base + uv_offset + 4, v)) {
                finite = false;
                break;
            }
            if (!std::isfinite(u) || !std::isfinite(v) || std::abs(u) > 64.0f ||
                std::abs(v) > 64.0f) {
                finite = false;
                break;
            }
            if (u >= -4.0f && u <= 5.0f && v >= -4.0f && v <= 5.0f)
                ++plausible;
        }
        if (!finite || plausible * 2 < vertex_count)
            continue;
        out = SkinnedAttributes{candidate, uv_offset, end};
        return true;
    }
    return false;
}

// Skips the opaque bone index/weight/palette stream and finds the real index
// block. The candidate must be followed by the sentinel and either the entry
// end (last material) or a printable next-material name.
bool scan_skinned_index_block(const RbmReader &reader, JCOffset start, std::uint32_t vertex_count,
                              IndexBlock &out) {
    const JCOffset limit =
        std::min<JCOffset>(static_cast<JCOffset>(reader.size()),
                           start + static_cast<JCOffset>(vertex_count) * 32 + 65536);
    for (JCOffset offset = start; offset + 8 <= limit; offset += 4) {
        std::uint32_t count = 0;
        if (!reader.peek_u32(offset, count))
            continue;
        if (count == 0 || count % 3 != 0 || count > kMaxIndexCount || count > vertex_count * 12u)
            continue;
        if (!try_index_block(reader, offset, vertex_count, out))
            continue;
        const JCOffset after = out.sentinel_offset + 4;
        if (after > reader.size())
            continue;
        if (reader.size() - after <= 3 || plausible_material_start(reader, after))
            return true;
    }
    return false;
}

// Decodes the skin stream of a skinned material (docs/decoding-reference.md
// section 2.2): a repeated vertex count, N x {weight[4], palette_index[4]},
// then a 21-word palette block (word0 = 1, word1 = vertex_count, word2 = 0,
// words 3..20 = up to 18 global bone indices then 0xffffffff filler).
// Weighted palette indices resolve to global skeleton indices; zero-weight
// slots are ignored; weights are normalised because shipped sums are 252..255.
bool decode_skin_stream(const RbmReader &reader, JCOffset start, JCOffset end,
                        std::uint32_t vertex_count, RbmMaterial &out) {
    if (!reader.has(start, 4))
        return reader.fail(JCErrorCode::malformed, start,
                           "RBMDL: skinned bone stream is truncated");
    std::uint32_t anchor = 0;
    if (!reader.peek_u32(start, anchor))
        return false;
    if (anchor != vertex_count)
        return reader.fail(JCErrorCode::malformed, start,
                           "RBMDL: skinned bone stream count does not match vertices");
    const JCOffset records = start + 4;
    const JCOffset palette_offset =
        records + static_cast<JCOffset>(vertex_count) * kSkinRecordBytes;
    if (palette_offset + kSkinPaletteBytes != end)
        return reader.fail(JCErrorCode::malformed, palette_offset,
                           "RBMDL: skinned bone stream has an unexpected palette size");
    std::uint32_t word = 0;
    if (!reader.peek_u32(palette_offset, word) || word != 1)
        return reader.fail(JCErrorCode::malformed, palette_offset,
                           "RBMDL: unsupported skinned palette flags");
    if (!reader.peek_u32(palette_offset + 4, word) || word != vertex_count)
        return reader.fail(JCErrorCode::malformed, palette_offset + 4,
                           "RBMDL: skinned palette count does not match vertices");
    if (!reader.peek_u32(palette_offset + 8, word) || word != 0)
        return reader.fail(JCErrorCode::malformed, palette_offset + 8,
                           "RBMDL: unsupported skinned palette header");

    // The block is always 21 words (3 header + 18 palette/filler words); a
    // reader finds the first 0xffffffff and requires the rest to be filler.
    // The newest code allows 18 real palette entries (older "17" comments are
    // stale).
    std::vector<std::int32_t> palette;
    bool terminated = false;
    for (std::uint32_t entry = 0; entry < kSkinPaletteWords - 3; ++entry) {
        std::uint32_t value = 0;
        if (!reader.peek_u32(palette_offset + 12 + entry * 4, value))
            return false;
        if (!terminated) {
            if (value == 0xffffffffu) {
                terminated = true;
                continue;
            }
            if (value >= kMaxBoneIndex)
                return reader.fail(JCErrorCode::malformed, palette_offset + 12 + entry * 4,
                                   "RBMDL: implausible global bone index " + std::to_string(value));
            palette.push_back(static_cast<std::int32_t>(value));
        } else if (value != 0xffffffffu) {
            return reader.fail(JCErrorCode::malformed, palette_offset + 12 + entry * 4,
                               "RBMDL: non-0xffffffff filler in the skinned palette");
        }
    }
    if (palette.empty())
        return reader.fail(JCErrorCode::malformed, palette_offset + 12,
                           "RBMDL: empty skinned palette");

    out.skin.resize(vertex_count);
    out.skin_palette = std::move(palette);
    for (std::uint32_t i = 0; i < vertex_count; ++i) {
        const JCOffset base = records + static_cast<JCOffset>(i) * kSkinRecordBytes;
        RbmSkinInfluence influence;
        for (std::size_t slot = 0; slot < 4; ++slot) {
            std::uint8_t weight = 0;
            std::uint8_t palette_index = 0;
            if (!reader.peek_u8(base + slot, weight))
                return false;
            if (!reader.peek_u8(base + 4 + slot, palette_index))
                return false;
            influence.weight[slot] = weight;
            influence.palette_index[slot] = palette_index;
            if (weight == 0) {
                influence.bone[slot] = 0;
                influence.normalized_weight[slot] = 0.0f;
                continue;
            }
            if (palette_index >= out.skin_palette.size())
                return reader.fail(JCErrorCode::malformed, base + 4 + slot,
                                   "RBMDL: skinned bone index " + std::to_string(palette_index) +
                                       " outside the " + std::to_string(out.skin_palette.size()) +
                                       "-entry palette");
            influence.bone[slot] = static_cast<std::uint32_t>(out.skin_palette[palette_index]);
        }
        const std::uint32_t total = influence.total_weight();
        if (total == 0)
            return reader.fail(JCErrorCode::malformed, base,
                               "RBMDL: skinned vertex has zero total bone weight");
        for (std::size_t slot = 0; slot < 4; ++slot)
            influence.normalized_weight[slot] =
                static_cast<float>(influence.weight[slot]) / static_cast<float>(total);
        out.skin[i] = influence;
    }
    return true;
}

// ---------------------------------------------------------------------------
// One material block: strings, descriptor, structural stream detection,
// positions with bounds validation, per-family attribute decode, tail,
// indices and source ranges.
// ---------------------------------------------------------------------------

bool parse_material(RbmReader &reader, const RbmHeader &header, const RbmParseOptions &options,
                    RbmMaterial &out) {
    const JCOffset block_begin = reader.offset();
    out.source.block.begin = block_begin;

    if (!reader.read_string(out.name, kMaxStringLength, false, "material name"))
        return false;
    out.source.name = RbmRange{block_begin + 4, reader.offset()};
    for (std::size_t slot = 0; slot < out.textures.size(); ++slot) {
        const JCOffset texture_begin = reader.offset();
        if (!reader.read_string(out.textures[slot], kMaxStringLength, true, "texture name"))
            return false;
        out.source.textures[slot] = RbmRange{texture_begin, reader.offset()};
    }

    // Constants and opacity are preserved as stored (the shipped invariant is
    // twelve 1.0 then four 0.0, opacity 1.0); only opacity is range-checked.
    const JCOffset constants_begin = reader.offset();
    for (float &constant : out.constants) {
        if (!reader.read_f32(constant, "material constants"))
            return false;
    }
    out.source.constants = RbmRange{constants_begin, reader.offset()};
    const JCOffset opacity_begin = reader.offset();
    if (!reader.read_f32(out.opacity, "opacity"))
        return false;
    out.source.opacity = RbmRange{opacity_begin, reader.offset()};
    if (!std::isfinite(out.opacity))
        return reader.fail(JCErrorCode::malformed, opacity_begin, "RBMDL: non-finite opacity");

    const JCOffset primitive_begin = reader.offset();
    if (!reader.read_u32(out.primitive, "primitive"))
        return false;
    if (out.primitive != 3)
        return reader.fail(JCErrorCode::unsupported, primitive_begin,
                           "RBMDL: unsupported primitive " + std::to_string(out.primitive));

    const JCOffset vertex_count_begin = reader.offset();
    if (!reader.read_u32(out.vertex_count, "vertex count"))
        return false;
    if (out.vertex_count == 0 || out.vertex_count > kMaxVertexCount)
        return reader.fail(JCErrorCode::malformed, vertex_count_begin,
                           "RBMDL: implausible vertex count " + std::to_string(out.vertex_count));

    const FamilyMatch match = match_family(out.name, options);
    if (match.skinned_gated)
        return reader.fail(JCErrorCode::unsupported, block_begin,
                           "RBMDL: skinned material '" + out.name +
                               "' requires allow_skinned_bind_pose");
    if (match.family == RbmMaterialFamily::Unknown)
        return reader.fail(JCErrorCode::unsupported, block_begin,
                           "RBMDL: unsupported material layout '" + out.name + "'");
    const FamilySpec spec = family_spec(match.family);
    out.layout.family = match.family;
    out.layout.record_stride = spec.record_stride;
    out.layout.tail_bytes = match.tail_bytes;
    out.layout.skinned = spec.skinned;

    const std::uint32_t vertex_count = out.vertex_count;
    const JCOffset vertex_start = reader.offset();
    const JCOffset vertex_bytes = static_cast<JCOffset>(vertex_count) * spec.record_stride;

    IndexBlock block;
    JCOffset attribute_start = 0;
    std::uint32_t attribute_stride = 0;
    std::uint32_t skinned_uv_offset = 0;
    JCOffset skin_stream_begin = 0;
    JCOffset skin_stream_end = 0;

    if (!spec.soa) {
        // Interleaved: vertex records, then the tail, then the index block.
        if (!reader.has(vertex_start, vertex_bytes))
            return reader.fail(JCErrorCode::malformed, vertex_start,
                               "RBMDL: interleaved vertex records run past the entry");
        const JCOffset index_count_offset = vertex_start + vertex_bytes + match.tail_bytes;
        if (!try_index_block(reader, index_count_offset, vertex_count, block))
            return reader.fail(JCErrorCode::malformed, index_count_offset,
                               "RBMDL: no valid index block after the interleaved vertex records");
    } else if (!spec.skinned) {
        // SoA: positions[3N], a repeated count word, then 12/16-byte
        // attribute records. The record size is resolved structurally: both
        // candidates are tried and exactly one must make the index block
        // validate (the same material name can ship with and without the
        // colour stream).
        if (!reader.has(vertex_start, vertex_bytes + 4))
            return reader.fail(JCErrorCode::malformed, vertex_start,
                               "RBMDL: SoA position stream runs past the entry");
        std::uint32_t repeated_count = 0;
        if (!reader.peek_u32(vertex_start + vertex_bytes, repeated_count))
            return false;
        if (repeated_count != vertex_count)
            return reader.fail(JCErrorCode::malformed, vertex_start + vertex_bytes,
                               "RBMDL: SoA count word " + std::to_string(repeated_count) +
                                   " does not match vertex count " + std::to_string(vertex_count));
        attribute_start = vertex_start + vertex_bytes + 4;
        out.source.count_word = RbmRange{vertex_start + vertex_bytes, attribute_start};

        const std::array<std::uint32_t, 2> candidates = {
            spec.attribute_stride,
            spec.attribute_stride == 16 ? 12u : 16u,
        };
        std::uint32_t candidate_count = 0;
        for (const std::uint32_t candidate : candidates) {
            const JCOffset total =
                static_cast<JCOffset>(vertex_count) * candidate + match.tail_bytes;
            if (!reader.has(attribute_start, total))
                continue;
            const JCOffset candidate_offset = attribute_start + total;
            IndexBlock candidate_block;
            if (!try_index_block(reader, candidate_offset, vertex_count, candidate_block))
                continue;
            ++candidate_count;
            if (candidate_count == 1) {
                attribute_stride = candidate;
                block = candidate_block;
            }
        }
        if (candidate_count == 0)
            return reader.fail(JCErrorCode::malformed, attribute_start,
                               "RBMDL: no valid SoA index block for a 12/16-byte attribute record");
        if (candidate_count > 1)
            return reader.fail(
                JCErrorCode::malformed, attribute_start,
                "RBMDL: ambiguous SoA attribute record (both 12 and 16 bytes validate)");
    } else {
        // Skinned bind pose (opt-in): SoA positions, count word, probed
        // attribute records, then the opaque bone stream before the indices.
        if (!reader.has(vertex_start, vertex_bytes + 4))
            return reader.fail(JCErrorCode::malformed, vertex_start,
                               "RBMDL: skinned position stream runs past the entry");
        std::uint32_t repeated_count = 0;
        if (!reader.peek_u32(vertex_start + vertex_bytes, repeated_count))
            return false;
        if (repeated_count != vertex_count)
            return reader.fail(JCErrorCode::malformed, vertex_start + vertex_bytes,
                               "RBMDL: skinned count word " + std::to_string(repeated_count) +
                                   " does not match vertex count " + std::to_string(vertex_count));
        attribute_start = vertex_start + vertex_bytes + 4;
        out.source.count_word = RbmRange{vertex_start + vertex_bytes, attribute_start};
        SkinnedAttributes skinned_attributes;
        if (!probe_skinned_attributes(reader, attribute_start, vertex_count, skinned_attributes))
            return reader.fail(JCErrorCode::malformed, attribute_start,
                               "RBMDL: no supported skinned bind-pose attribute record");
        attribute_stride = skinned_attributes.record_bytes;
        skinned_uv_offset = skinned_attributes.uv_offset;
        if (!scan_skinned_index_block(reader, skinned_attributes.end_offset, vertex_count, block))
            return reader.fail(JCErrorCode::malformed, skinned_attributes.end_offset,
                               "RBMDL: no valid index block after the skinned records");
        skin_stream_begin = skinned_attributes.end_offset;
        skin_stream_end = block.count_offset;
        if (!decode_skin_stream(reader, skin_stream_begin, skin_stream_end, vertex_count, out))
            return false;
    }

    out.layout.attribute_stride = attribute_stride;
    out.source.vertex_stream = RbmRange{vertex_start, vertex_start + vertex_bytes};
    if (spec.soa)
        out.source.attribute_stream =
            RbmRange{attribute_start,
                     attribute_start + static_cast<JCOffset>(vertex_count) * attribute_stride};

    // Positions: finite and inside the declared bounds within 0.01 (the
    // check that catches a wrong layout). No axis conversion, no rescale.
    out.positions.resize(static_cast<std::size_t>(vertex_count) * 3);
    for (std::uint32_t i = 0; i < vertex_count; ++i) {
        const JCOffset offset = vertex_start + static_cast<JCOffset>(i) * spec.record_stride;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        if (!reader.peek_f32(offset, x) || !reader.peek_f32(offset + 4, y) ||
            !reader.peek_f32(offset + 8, z))
            return false;
        for (const float value : {x, y, z}) {
            if (!std::isfinite(value))
                return reader.fail(JCErrorCode::malformed, offset,
                                   "RBMDL: non-finite vertex position");
        }
        const bool inside = x >= header.bounds.min[0] - kBoundsEpsilon &&
                            x <= header.bounds.max[0] + kBoundsEpsilon &&
                            y >= header.bounds.min[1] - kBoundsEpsilon &&
                            y <= header.bounds.max[1] + kBoundsEpsilon &&
                            z >= header.bounds.min[2] - kBoundsEpsilon &&
                            z <= header.bounds.max[2] + kBoundsEpsilon;
        if (!inside)
            return reader.fail(JCErrorCode::malformed, offset,
                               "RBMDL: vertex outside declared bounds at (" + std::to_string(x) +
                                   ", " + std::to_string(y) + ", " + std::to_string(z) + ")");
        out.positions[i * 3 + 0] = x;
        out.positions[i * 3 + 1] = y;
        out.positions[i * 3 + 2] = z;
    }

    // Per-family attribute decode. Offsets follow the docs/decoding-
    // reference.md section 2.1 table; raw words are preserved, never coerced.
    const JCOffset attr_begin = attribute_start;
    switch (match.family) {
    case RbmMaterialFamily::GenericInterleaved24: {
        // 24 B: position@0, encoded normal@12, UV@16.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 24;
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (!reader.peek_u8(row + 12, b) || !reader.peek_u8(row + 13, g) ||
                !reader.peek_u8(row + 14, r))
                return false;
            const std::array<float, 3> normal = decode_encoded_normal(b, g, r);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 16, u) || !reader.peek_f32(row + 20, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::Soa12: {
        // SoA12: UV@0, encoded normal@8; a structurally resolved 16-byte
        // record preserves its extra word at +12 raw.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        if (attribute_stride == 16)
            out.color_words.resize(vertex_count);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset offset = attr_begin + static_cast<JCOffset>(i) * attribute_stride;
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(offset, u) || !reader.peek_f32(offset + 4, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (!reader.peek_u8(offset + 8, b) || !reader.peek_u8(offset + 9, g) ||
                !reader.peek_u8(offset + 10, r))
                return false;
            const std::array<float, 3> normal = decode_encoded_normal(b, g, r);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            if (attribute_stride == 16) {
                std::array<std::uint8_t, 4> &word = out.color_words[i];
                for (std::size_t c = 0; c < 4; ++c) {
                    if (!reader.peek_u8(offset + 12 + c, word[c]))
                        return false;
                }
            }
        }
        break;
    }
    case RbmMaterialFamily::Soa16VertexColors: {
        // SoA16: UV@0, raw colour@8, encoded normal@12 (exact
        // DiffuseVertexColors/WaterSurface; guest VS31/VS63). A structurally
        // accepted 12-byte record (none in the shipped census) has no second
        // word and keeps the legacy i8 decode below.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        const bool sixteen = attribute_stride >= 16;
        if (sixteen) {
            out.layout.has_vertex_colors = true;
            out.vertex_colors.resize(static_cast<std::size_t>(vertex_count) * 3);
            out.color_words.resize(vertex_count);
        }
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset offset = attr_begin + static_cast<JCOffset>(i) * attribute_stride;
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(offset, u) || !reader.peek_f32(offset + 4, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
            if (sixteen) {
                std::array<std::uint8_t, 4> &word = out.color_words[i];
                for (std::size_t c = 0; c < 4; ++c) {
                    if (!reader.peek_u8(offset + 8 + c, word[c]))
                        return false;
                }
                const std::array<float, 3> color = decode_raw_color(word[0], word[1], word[2]);
                out.vertex_colors[i * 3 + 0] = color[0];
                out.vertex_colors[i * 3 + 1] = color[1];
                out.vertex_colors[i * 3 + 2] = color[2];
                std::uint8_t b = 0;
                std::uint8_t g = 0;
                std::uint8_t r = 0;
                if (!reader.peek_u8(offset + 12, b) || !reader.peek_u8(offset + 13, g) ||
                    !reader.peek_u8(offset + 14, r))
                    return false;
                const std::array<float, 3> normal = decode_encoded_normal(b, g, r);
                out.normals[i * 3 + 0] = normal[0];
                out.normals[i * 3 + 1] = normal[1];
                out.normals[i * 3 + 2] = normal[2];
            } else {
                std::int8_t nx = 0;
                std::int8_t ny = 0;
                std::int8_t nz = 0;
                if (!reader.peek_i8(offset + 8, nx) || !reader.peek_i8(offset + 9, ny) ||
                    !reader.peek_i8(offset + 10, nz))
                    return false;
                const std::array<float, 3> normal = decode_legacy_normal(nx, ny, nz);
                out.normals[i * 3 + 0] = normal[0];
                out.normals[i * 3 + 1] = normal[1];
                out.normals[i * 3 + 2] = normal[2];
            }
        }
        break;
    }
    case RbmMaterialFamily::Soa16Legacy: {
        // Legacy SoA16 (other-cased names): UV@0, i8 normal@8, raw
        // colour@12. The colour word is preserved raw and decoded (R,G,B)/255;
        // a structurally resolved 12-byte record carries no colour word.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        const bool sixteen = attribute_stride >= 16;
        if (sixteen) {
            out.layout.has_vertex_colors = true;
            out.vertex_colors.resize(static_cast<std::size_t>(vertex_count) * 3);
            out.color_words.resize(vertex_count);
        }
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset offset = attr_begin + static_cast<JCOffset>(i) * attribute_stride;
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(offset, u) || !reader.peek_f32(offset + 4, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
            std::int8_t nx = 0;
            std::int8_t ny = 0;
            std::int8_t nz = 0;
            if (!reader.peek_i8(offset + 8, nx) || !reader.peek_i8(offset + 9, ny) ||
                !reader.peek_i8(offset + 10, nz))
                return false;
            const std::array<float, 3> normal = decode_legacy_normal(nx, ny, nz);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            if (sixteen) {
                std::array<std::uint8_t, 4> &word = out.color_words[i];
                for (std::size_t c = 0; c < 4; ++c) {
                    if (!reader.peek_u8(offset + 12 + c, word[c]))
                        return false;
                }
                const std::array<float, 3> color = decode_raw_color(word[0], word[1], word[2]);
                out.vertex_colors[i * 3 + 0] = color[0];
                out.vertex_colors[i * 3 + 1] = color[1];
                out.vertex_colors[i * 3 + 2] = color[2];
            }
        }
        break;
    }
    case RbmMaterialFamily::BumpBasis32:
    case RbmMaterialFamily::BumpBasis36: {
        // 32/36 B: position@0, basis COLOR0/1/2@12/16/20 (COLOR0 = world
        // normal/Z, COLOR1 = X, COLOR2 = Y), UV@24/28; 36 B adds a raw
        // COLOR3 vertex colour at +24. No i8 normal stream is invented.
        const bool is_36 = match.family == RbmMaterialFamily::BumpBasis36;
        out.layout.has_uvs = true;
        out.layout.has_basis = true;
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        out.basis0.resize(vertex_count);
        out.basis1.resize(vertex_count);
        out.basis2.resize(vertex_count);
        if (is_36)
            out.layout.has_vertex_colors = true;
        if (is_36)
            out.vertex_colors.resize(static_cast<std::size_t>(vertex_count) * 3);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * spec.record_stride;
            for (int basis = 0; basis < 3; ++basis) {
                std::uint8_t b = 0;
                std::uint8_t g = 0;
                std::uint8_t r = 0;
                if (!reader.peek_u8(row + 12 + basis * 4, b) ||
                    !reader.peek_u8(row + 13 + basis * 4, g) ||
                    !reader.peek_u8(row + 14 + basis * 4, r))
                    return false;
                const std::array<float, 3> decoded = decode_encoded_normal(b, g, r);
                (basis == 0 ? out.basis0 : basis == 1 ? out.basis1 : out.basis2)[i] = decoded;
            }
            if (is_36) {
                std::uint8_t b = 0;
                std::uint8_t g = 0;
                std::uint8_t r = 0;
                if (!reader.peek_u8(row + 24, b) || !reader.peek_u8(row + 25, g) ||
                    !reader.peek_u8(row + 26, r))
                    return false;
                const std::array<float, 3> color = decode_raw_color(b, g, r);
                out.vertex_colors[i * 3 + 0] = color[0];
                out.vertex_colors[i * 3 + 1] = color[1];
                out.vertex_colors[i * 3 + 2] = color[2];
            }
            float u = 0.0f;
            float v = 0.0f;
            const JCOffset uv_offset = is_36 ? 28 : 24;
            if (!reader.peek_f32(row + uv_offset, u) || !reader.peek_f32(row + uv_offset + 4, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::FacadeVertexColors28: {
        // 28 B: position@0, raw COLOR0@12, encoded COLOR1 normal@16, UV@20
        // (guest VS6 register order).
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.layout.has_vertex_colors = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        out.vertex_colors.resize(static_cast<std::size_t>(vertex_count) * 3);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 28;
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (!reader.peek_u8(row + 12, b) || !reader.peek_u8(row + 13, g) ||
                !reader.peek_u8(row + 14, r))
                return false;
            const std::array<float, 3> color = decode_raw_color(b, g, r);
            out.vertex_colors[i * 3 + 0] = color[0];
            out.vertex_colors[i * 3 + 1] = color[1];
            out.vertex_colors[i * 3 + 2] = color[2];
            if (!reader.peek_u8(row + 16, b) || !reader.peek_u8(row + 17, g) ||
                !reader.peek_u8(row + 18, r))
                return false;
            const std::array<float, 3> normal = decode_encoded_normal(b, g, r);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 20, u) || !reader.peek_f32(row + 24, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::VegetationTex1Float32: {
        // 32 B: position@0, FLOAT3 normal@12 stored verbatim, UV@24.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 32;
            float nx = 0.0f;
            float ny = 0.0f;
            float nz = 0.0f;
            if (!reader.peek_f32(row + 12, nx) || !reader.peek_f32(row + 16, ny) ||
                !reader.peek_f32(row + 20, nz))
                return false;
            if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz))
                return reader.fail(JCErrorCode::malformed, row + 12,
                                   "RBMDL: non-finite FLOAT3 normal");
            out.normals[i * 3 + 0] = nx;
            out.normals[i * 3 + 1] = ny;
            out.normals[i * 3 + 2] = nz;
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 24, u) || !reader.peek_f32(row + 28, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::VegetationTex1Legacy: {
        // 32 B: position@0, legacy packed i8 normal@12, UV@24 (Tex1A and
        // other-cased legacy names).
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 32;
            std::int8_t nx = 0;
            std::int8_t ny = 0;
            std::int8_t nz = 0;
            if (!reader.peek_i8(row + 12, nx) || !reader.peek_i8(row + 13, ny) ||
                !reader.peek_i8(row + 14, nz))
                return false;
            const std::array<float, 3> normal = decode_legacy_normal(nx, ny, nz);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 24, u) || !reader.peek_f32(row + 28, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::VegetationDetail44: {
        // 44 B: position@0, FLOAT3 normal@12, raw colour@24, UV@28; the
        // second UV at +36 is deferred and preserved raw.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.layout.has_vertex_colors = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        out.vertex_colors.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.second_uv_words.resize(vertex_count);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 44;
            float nx = 0.0f;
            float ny = 0.0f;
            float nz = 0.0f;
            if (!reader.peek_f32(row + 12, nx) || !reader.peek_f32(row + 16, ny) ||
                !reader.peek_f32(row + 20, nz))
                return false;
            if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz))
                return reader.fail(JCErrorCode::malformed, row + 12,
                                   "RBMDL: non-finite FLOAT3 normal");
            out.normals[i * 3 + 0] = nx;
            out.normals[i * 3 + 1] = ny;
            out.normals[i * 3 + 2] = nz;
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (!reader.peek_u8(row + 24, b) || !reader.peek_u8(row + 25, g) ||
                !reader.peek_u8(row + 26, r))
                return false;
            const std::array<float, 3> color = decode_raw_color(b, g, r);
            out.vertex_colors[i * 3 + 0] = color[0];
            out.vertex_colors[i * 3 + 1] = color[1];
            out.vertex_colors[i * 3 + 2] = color[2];
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 28, u) || !reader.peek_f32(row + 32, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
            std::array<std::uint8_t, 8> &second = out.second_uv_words[i];
            for (std::size_t c = 0; c < 8; ++c) {
                if (!reader.peek_u8(row + 36 + c, second[c]))
                    return false;
            }
        }
        break;
    }
    case RbmMaterialFamily::VegetationDetail44Legacy:
    case RbmMaterialFamily::LegacyBump32:
    case RbmMaterialFamily::LegacyBump36: {
        // Other-cased legacy records: i8 normal@12, UV@16.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * spec.record_stride;
            std::int8_t nx = 0;
            std::int8_t ny = 0;
            std::int8_t nz = 0;
            if (!reader.peek_i8(row + 12, nx) || !reader.peek_i8(row + 13, ny) ||
                !reader.peek_i8(row + 14, nz))
                return false;
            const std::array<float, 3> normal = decode_legacy_normal(nx, ny, nz);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 16, u) || !reader.peek_f32(row + 20, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::VegetationFoliageBillboard40: {
        // 40 B: position@0, UV@24; the packed words at +12..+24 and the card
        // data at +32..+40 are preserved raw. CPU card expansion is a native
        // reconstruction and belongs to the loader, not the reader.
        out.layout.has_uvs = true;
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        out.packed_words.resize(vertex_count);
        out.card_data_words.resize(vertex_count);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 40;
            std::array<std::uint8_t, 12> &packed = out.packed_words[i];
            for (std::size_t c = 0; c < 12; ++c) {
                if (!reader.peek_u8(row + 12 + c, packed[c]))
                    return false;
            }
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 24, u) || !reader.peek_f32(row + 28, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
            std::array<std::uint8_t, 8> &card = out.card_data_words[i];
            for (std::size_t c = 0; c < 8; ++c) {
                if (!reader.peek_u8(row + 32 + c, card[c]))
                    return false;
            }
        }
        break;
    }
    case RbmMaterialFamily::EmissiveAlpha20: {
        // 20 B: position@0, float UV@12; no normal (VS56).
        out.layout.has_uvs = true;
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 20;
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(row + 12, u) || !reader.peek_f32(row + 16, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
        }
        break;
    }
    case RbmMaterialFamily::Halo20: {
        // 20 B: position@0, COLOR0 corner@12 (UV = {byte14, byte13}/255),
        // COLOR1 tint@16; no normal (VS61).
        out.layout.has_uvs = true;
        out.layout.has_vertex_colors = true;
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        out.vertex_colors.resize(static_cast<std::size_t>(vertex_count) * 3);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset row = vertex_start + static_cast<JCOffset>(i) * 20;
            std::uint8_t corner_r = 0;
            std::uint8_t corner_g = 0;
            if (!reader.peek_u8(row + 14, corner_r) || !reader.peek_u8(row + 13, corner_g))
                return false;
            out.uvs[i * 2 + 0] = static_cast<float>(corner_r) / 255.0f;
            out.uvs[i * 2 + 1] = static_cast<float>(corner_g) / 255.0f;
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (!reader.peek_u8(row + 16, b) || !reader.peek_u8(row + 17, g) ||
                !reader.peek_u8(row + 18, r))
                return false;
            const std::array<float, 3> color = decode_raw_color(b, g, r);
            out.vertex_colors[i * 3 + 0] = color[0];
            out.vertex_colors[i * 3 + 1] = color[1];
            out.vertex_colors[i * 3 + 2] = color[2];
        }
        break;
    }
    case RbmMaterialFamily::Skinned: {
        // Skinned bind pose: attribute word0 is the D3DCOLOR encoded normal
        // (memory B,G,R,A, alpha usually 128); UV@4 below 20 B records and
        // UV@12 at 20 B and larger. The full record is preserved raw.
        out.layout.has_normals = true;
        out.layout.has_uvs = true;
        out.normals.resize(static_cast<std::size_t>(vertex_count) * 3);
        out.uvs.resize(static_cast<std::size_t>(vertex_count) * 2);
        out.raw_attribute_records.resize(static_cast<std::size_t>(attribute_stride) * vertex_count);
        for (std::uint32_t i = 0; i < vertex_count; ++i) {
            const JCOffset offset = attr_begin + static_cast<JCOffset>(i) * attribute_stride;
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (!reader.peek_u8(offset, b) || !reader.peek_u8(offset + 1, g) ||
                !reader.peek_u8(offset + 2, r))
                return false;
            const std::array<float, 3> normal = decode_encoded_normal(b, g, r);
            out.normals[i * 3 + 0] = normal[0];
            out.normals[i * 3 + 1] = normal[1];
            out.normals[i * 3 + 2] = normal[2];
            float u = 0.0f;
            float v = 0.0f;
            if (!reader.peek_f32(offset + skinned_uv_offset, u) ||
                !reader.peek_f32(offset + skinned_uv_offset + 4, v))
                return false;
            out.uvs[i * 2 + 0] = u;
            out.uvs[i * 2 + 1] = v;
            std::span<std::uint8_t> record(out.raw_attribute_records.data() +
                                               static_cast<std::size_t>(i) * attribute_stride,
                                           attribute_stride);
            for (std::size_t c = 0; c < record.size(); ++c) {
                if (!reader.peek_u8(offset + c, record[c]))
                    return false;
            }
        }
        break;
    }
    case RbmMaterialFamily::Unknown:
        break;
    }

    // Material-specific tail: preserved as stored (0 or 4 bytes shipped).
    if (!spec.skinned && match.tail_bytes > 0) {
        const JCOffset tail_begin = block.count_offset - match.tail_bytes;
        out.source.tail = RbmRange{tail_begin, block.count_offset};
        out.tail.resize(match.tail_bytes);
        std::span<std::uint8_t> tail(out.tail);
        if (!reader.has(tail_begin, match.tail_bytes))
            return false;
        for (std::size_t c = 0; c < tail.size(); ++c) {
            if (!reader.peek_u8(tail_begin + c, tail[c]))
                return false;
        }
    }

    // Indices: preserved verbatim; every index must be in range.
    if (!reader.has(block.count_offset, 4))
        return false;
    out.source.index_count = RbmRange{block.count_offset, block.count_offset + 4};
    out.index_count = block.count;
    out.source.indices = RbmRange{block.count_offset + 4,
                                  block.count_offset + 4 + static_cast<JCOffset>(block.count) * 2};
    out.source.sentinel = RbmRange{block.sentinel_offset, block.sentinel_offset + 4};
    out.source.block.end = block.sentinel_offset + 4;
    if (spec.skinned)
        out.source.skin_stream = RbmRange{skin_stream_begin, skin_stream_end};
    out.indices.resize(block.count);
    for (std::uint32_t i = 0; i < block.count; ++i) {
        std::uint16_t index = 0;
        if (!reader.peek_u16(block.count_offset + 4 + static_cast<JCOffset>(i) * 2, index))
            return false;
        if (index >= vertex_count)
            return reader.fail(JCErrorCode::malformed,
                               block.count_offset + 4 + static_cast<JCOffset>(i) * 2,
                               "RBMDL: index " + std::to_string(index) + " >= vertex count " +
                                   std::to_string(vertex_count));
        out.indices[i] = index;
    }

    return reader.seek(block.sentinel_offset + 4, "advancing to the next material");
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

const char *jc_rbm_material_family_name(RbmMaterialFamily family) noexcept {
    switch (family) {
    case RbmMaterialFamily::Unknown:
        return "unknown";
    case RbmMaterialFamily::GenericInterleaved24:
        return "generic-interleaved-24";
    case RbmMaterialFamily::Soa12:
        return "soa12";
    case RbmMaterialFamily::Soa16VertexColors:
        return "soa16-vertex-colors";
    case RbmMaterialFamily::Soa16Legacy:
        return "soa16-legacy";
    case RbmMaterialFamily::BumpBasis32:
        return "bump-basis-32";
    case RbmMaterialFamily::BumpBasis36:
        return "bump-basis-36";
    case RbmMaterialFamily::FacadeVertexColors28:
        return "facade-vertex-colors-28";
    case RbmMaterialFamily::VegetationTex1Float32:
        return "vegetation-tex1-float32";
    case RbmMaterialFamily::VegetationTex1Legacy:
        return "vegetation-tex1-legacy";
    case RbmMaterialFamily::VegetationDetail44:
        return "vegetation-detail-44";
    case RbmMaterialFamily::VegetationDetail44Legacy:
        return "vegetation-detail-44-legacy";
    case RbmMaterialFamily::VegetationFoliageBillboard40:
        return "vegetation-foliage-billboard-40";
    case RbmMaterialFamily::EmissiveAlpha20:
        return "emissive-alpha-20";
    case RbmMaterialFamily::Halo20:
        return "halo-20";
    case RbmMaterialFamily::LegacyBump32:
        return "legacy-bump-32";
    case RbmMaterialFamily::LegacyBump36:
        return "legacy-bump-36";
    case RbmMaterialFamily::Skinned:
        return "skinned";
    }
    return "unknown";
}

const char *jc_rbm_family_disposition_name(RbmFamilyDisposition disposition) noexcept {
    switch (disposition) {
    case RbmFamilyDisposition::Implemented:
        return "implemented";
    case RbmFamilyDisposition::Deferred:
        return "deferred";
    case RbmFamilyDisposition::Unknown:
        return "unknown";
    }
    return "unknown";
}

std::span<const RbmFamilyInfo> jc_rbm_family_dispositions() noexcept {
    // One row per RbmMaterialFamily value, in enum order (M3 acceptance:
    // every material family has a disposition). Deferred subfields are named
    // in the note; the families themselves decode.
    static constexpr std::array<RbmFamilyInfo, 18> kTable = {{
        {RbmMaterialFamily::Unknown, "unknown", RbmFamilyDisposition::Unknown,
         "unrecognised material name: the parse fails with unsupported"},
        {RbmMaterialFamily::GenericInterleaved24, "generic-interleaved-24",
         RbmFamilyDisposition::Implemented,
         "Diffuse/Window/Specular/Facade/DiffuseAlpha/DecalPoster: pos@0, encoded normal@12, "
         "uv@16"},
        {RbmMaterialFamily::Soa12, "soa12", RbmFamilyDisposition::Implemented,
         "CarPaint/Chrome/Road/DecalAlpha/DecalOverlay/DecalFaction/FactionDecal: uv@0, encoded "
         "normal@8"},
        {RbmMaterialFamily::Soa16VertexColors, "soa16-vertex-colors",
         RbmFamilyDisposition::Implemented,
         "exact DiffuseVertexColors/WaterSurface: uv@0, raw colour@8, encoded normal@12"},
        {RbmMaterialFamily::Soa16Legacy, "soa16-legacy", RbmFamilyDisposition::Implemented,
         "other-cased DiffuseVertexColors/WaterSurface: uv@0, i8 normal@8, raw colour@12"},
        {RbmMaterialFamily::BumpBasis32, "bump-basis-32", RbmFamilyDisposition::Implemented,
         "exact FacadeBump/DiffuseBump/VegetationBump: basis COLOR0/1/2@12/16/20, uv@24"},
        {RbmMaterialFamily::BumpBasis36, "bump-basis-36", RbmFamilyDisposition::Implemented,
         "exact FacadeVertexColorsBump/DiffuseVertexColorsBump: basis@12/16/20, raw COLOR3@24, "
         "uv@28"},
        {RbmMaterialFamily::FacadeVertexColors28, "facade-vertex-colors-28",
         RbmFamilyDisposition::Implemented,
         "FacadeVertexColors: raw COLOR0@12, encoded COLOR1 normal@16, uv@20"},
        {RbmMaterialFamily::VegetationTex1Float32, "vegetation-tex1-float32",
         RbmFamilyDisposition::Implemented,
         "exact VegetationTex1: FLOAT3 normal@12 verbatim, uv@24"},
        {RbmMaterialFamily::VegetationTex1Legacy, "vegetation-tex1-legacy",
         RbmFamilyDisposition::Implemented,
         "VegetationTex1A and other-cased legacy names: packed i8 normal@12, uv@24"},
        {RbmMaterialFamily::VegetationDetail44, "vegetation-detail-44",
         RbmFamilyDisposition::Implemented,
         "exact VegetationDetailVertexColors: FLOAT3 normal@12, raw colour@24, uv@28; second UV@36 "
         "deferred "
         "(preserved raw)"},
        {RbmMaterialFamily::VegetationDetail44Legacy, "vegetation-detail-44-legacy",
         RbmFamilyDisposition::Implemented,
         "other-cased VegetationDetailVertexColors: i8 normal@12, uv@16"},
        {RbmMaterialFamily::VegetationFoliageBillboard40, "vegetation-foliage-billboard-40",
         RbmFamilyDisposition::Implemented,
         "pos@0, uv@24; packed words@12..24 and card data@32..40 preserved raw; CPU card expansion "
         "deferred "
         "to the loader (native reconstruction)"},
        {RbmMaterialFamily::EmissiveAlpha20, "emissive-alpha-20", RbmFamilyDisposition::Implemented,
         "EmissiveAlpha/AdditiveAlpha/Movie: pos@0, float uv@12, no normal"},
        {RbmMaterialFamily::Halo20, "halo-20", RbmFamilyDisposition::Implemented,
         "pos@0, COLOR0 corner uv@12 ({byte14,byte13}/255), COLOR1 tint@16, no normal"},
        {RbmMaterialFamily::LegacyBump32, "legacy-bump-32", RbmFamilyDisposition::Implemented,
         "other-cased FacadeBump/DiffuseBump/VegetationBump: i8 normal@12, uv@16"},
        {RbmMaterialFamily::LegacyBump36, "legacy-bump-36", RbmFamilyDisposition::Implemented,
         "other-cased FacadeVertexColorsBump/DiffuseVertexColorsBump: i8 normal@12, uv@16"},
        {RbmMaterialFamily::Skinned, "skinned", RbmFamilyDisposition::Implemented,
         "*Skinned* bind pose, opt-in via allow_skinned_bind_pose; bone stream decoded with "
         "normalised "
         "weights; animation deferred to M5"},
    }};
    static_assert(kTable.size() == 18, "disposition table must cover every family");
    return kTable;
}

JCResult<RbmModel> jc_parse_rbm(std::span<const std::uint8_t> bytes, std::string_view source,
                                const RbmParseOptions &options) {
    RbmReader reader(bytes, source);
    RbmModel model;

    if (bytes.size() < kHeaderSize)
        return JCResult<RbmModel>::err(make_error(
            JCErrorCode::malformed, source, 0, "RBMDL: entry is shorter than the 49-byte header"));

    std::uint32_t version = 0;
    if (!reader.read_u32(version, "format version"))
        return JCResult<RbmModel>::err(reader.failure());
    if (version != kFormatVersion)
        return JCResult<RbmModel>::err(
            make_error(JCErrorCode::malformed, source, 0,
                       "RBMDL: unexpected format version " + std::to_string(version)));
    model.header.format_version = version;

    std::uint8_t magic[kMagicSize] = {};
    if (!reader.read_bytes(magic, "magic"))
        return JCResult<RbmModel>::err(reader.failure());
    if (std::memcmp(magic, "RBMDL", kMagicSize) != 0)
        return JCResult<RbmModel>::err(
            make_error(JCErrorCode::malformed, source, 4, "RBMDL: bad magic"));

    if (!reader.read_u32(model.header.lod, "lod"))
        return JCResult<RbmModel>::err(reader.failure());
    if (!reader.read_u32(model.header.flags, "flags"))
        return JCResult<RbmModel>::err(reader.failure());
    if (!reader.read_u32(model.header.unknown_11, "unknown_11"))
        return JCResult<RbmModel>::err(reader.failure());

    for (float &value : model.header.bounds.min) {
        if (!reader.read_f32(value, "bounds"))
            return JCResult<RbmModel>::err(reader.failure());
    }
    for (float &value : model.header.bounds.max) {
        if (!reader.read_f32(value, "bounds"))
            return JCResult<RbmModel>::err(reader.failure());
    }
    for (int axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(model.header.bounds.min[axis]) ||
            !std::isfinite(model.header.bounds.max[axis]))
            return JCResult<RbmModel>::err(
                make_error(JCErrorCode::malformed, source, 0x15, "RBMDL: non-finite bounds"));
        if (model.header.bounds.min[axis] > model.header.bounds.max[axis])
            return JCResult<RbmModel>::err(
                make_error(JCErrorCode::malformed, source, 0x15, "RBMDL: inverted bounds"));
    }

    if (!reader.read_u32(model.header.material_count, "material count"))
        return JCResult<RbmModel>::err(reader.failure());
    if (model.header.material_count == 0 || model.header.material_count > kMaxMaterialCount)
        return JCResult<RbmModel>::err(make_error(JCErrorCode::malformed, source, 0x2d,
                                                  "RBMDL: implausible material count " +
                                                      std::to_string(model.header.material_count)));

    model.materials.reserve(model.header.material_count);
    for (std::uint32_t i = 0; i < model.header.material_count; ++i) {
        RbmMaterial material;
        if (!parse_material(reader, model.header, options, material))
            return JCResult<RbmModel>::err(reader.failure());
        if (material.layout.skinned)
            model.skinned = true;
        model.materials.push_back(std::move(material));
    }

    // Shipped entries may pad the end with up to 3 NUL bytes; anything else
    // is trailing garbage.
    if (reader.remaining() > kMaxTrailingBytes)
        return JCResult<RbmModel>::err(make_error(JCErrorCode::malformed, source, reader.offset(),
                                                  "RBMDL: trailing bytes after the last material"));
    while (reader.remaining() > 0) {
        std::uint8_t pad = 0;
        if (!reader.read_u8(pad, "trailing padding"))
            return JCResult<RbmModel>::err(reader.failure());
        if (pad != 0)
            return JCResult<RbmModel>::err(make_error(JCErrorCode::malformed, source,
                                                      reader.offset() - 1,
                                                      "RBMDL: non-zero trailing padding"));
    }

    return JCResult<RbmModel>::ok(std::move(model));
}

double jc_rbm_signed_volume(const RbmMaterial &material) noexcept {
    const std::size_t index_count = material.indices.size();
    if (index_count < 3 || index_count % 3 != 0)
        return 0.0;
    const std::size_t vertex_count = material.positions.size() / 3;
    double volume = 0.0;
    for (std::size_t tri = 0; tri < index_count; tri += 3) {
        const std::uint32_t ia = material.indices[tri];
        const std::uint32_t ib = material.indices[tri + 1];
        const std::uint32_t ic = material.indices[tri + 2];
        if (ia >= vertex_count || ib >= vertex_count || ic >= vertex_count)
            return 0.0;
        const double ax = material.positions[static_cast<std::size_t>(ia) * 3];
        const double ay = material.positions[static_cast<std::size_t>(ia) * 3 + 1];
        const double az = material.positions[static_cast<std::size_t>(ia) * 3 + 2];
        const double bx = material.positions[static_cast<std::size_t>(ib) * 3];
        const double by = material.positions[static_cast<std::size_t>(ib) * 3 + 1];
        const double bz = material.positions[static_cast<std::size_t>(ib) * 3 + 2];
        const double cx = material.positions[static_cast<std::size_t>(ic) * 3];
        const double cy = material.positions[static_cast<std::size_t>(ic) * 3 + 1];
        const double cz = material.positions[static_cast<std::size_t>(ic) * 3 + 2];
        // dot(a, cross(b, c)); the closed-surface sum over 6 gives the volume.
        volume += ax * (by * cz - bz * cy) + ay * (bz * cx - bx * cz) + az * (bx * cy - by * cx);
    }
    return volume / 6.0;
}

} // namespace just_godot