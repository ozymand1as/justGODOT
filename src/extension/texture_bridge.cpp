#include "extension/texture_bridge.hpp"

#include "core/provenance.hpp"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstring>
#include <utility>

// ---------------------------------------------------------------------------
// Pure planning seam (no Godot types): see texture_bridge.hpp for the
// contract. The seam normalizes texture names, indexes asset keys, resolves
// the first non-empty slot (docs/decoding-reference.md section 4.3) and
// decodes through jc_decode_image; it creates no Godot resources.
// ---------------------------------------------------------------------------

namespace just_godot {

std::string jc_normalize_texture_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char character : name) {
        if (character == '\\') {
            out.push_back('/');
            continue;
        }
        if (character >= 'A' && character <= 'Z') {
            out.push_back(static_cast<char>(character + 32));
        } else {
            out.push_back(character);
        }
    }
    return out;
}

std::string_view jc_texture_basename(std::string_view name) noexcept {
    // Same rule as the shipped archive lookup (jc_lod_basename): the last '\'
    // or '/' separates; a bare name has no separator. The seam tests pin the
    // parity.
    const auto slash = name.find_last_of("\\/");
    return slash == std::string_view::npos ? name : name.substr(slash + 1);
}

JcTextureAssetIndex jc_build_texture_index(const std::vector<std::string> &asset_keys) {
    JcTextureAssetIndex index;
    index.entries.reserve(asset_keys.size());
    for (const std::string &key : asset_keys) {
        if (key.empty()) {
            continue; // empty keys never match a slot name
        }
        JcTextureIndexEntry entry;
        entry.key = key;
        entry.normalized_full = jc_normalize_texture_name(key);
        entry.normalized_base = std::string(jc_texture_basename(entry.normalized_full));
        index.entries.push_back(std::move(entry));
    }
    return index;
}

std::optional<std::string_view> jc_texture_index_lookup(const JcTextureAssetIndex &index,
                                                        std::string_view slot_name) {
    if (index.entries.empty() || slot_name.empty()) {
        return std::nullopt;
    }
    const std::string normalized_full = jc_normalize_texture_name(slot_name);
    const std::string normalized_base(jc_texture_basename(normalized_full));
    // Exact normalized full names win; a basename match is the fallback that
    // lets a bare slot name resolve a full build path (docs section 4.3).
    for (const JcTextureIndexEntry &entry : index.entries) {
        if (entry.normalized_full == normalized_full) {
            return std::string_view(entry.key);
        }
    }
    for (const JcTextureIndexEntry &entry : index.entries) {
        if (entry.normalized_base == normalized_base) {
            return std::string_view(entry.key);
        }
    }
    return std::nullopt;
}

const char *jc_texture_disposition_name(JcTextureDisposition disposition) noexcept {
    switch (disposition) {
    case JcTextureDisposition::Decoded:
        return "decoded";
    case JcTextureDisposition::Missing:
        return "missing";
    case JcTextureDisposition::DecodeFailed:
        return "decode_failed";
    case JcTextureDisposition::NoSlot:
        return "no_slot";
    }
    return "unknown"; // unreachable: the enum is exhaustive
}

JcMaterialTextureAssignment jc_plan_material_texture(const std::array<std::string, 4> &slots,
                                                     const JcTextureAssetIndex &index,
                                                     const JcTextureBytesLookup &bytes) {
    JcMaterialTextureAssignment assignment;

    // The FIRST non-empty slot is the diffuse authority (docs section 4.3);
    // later slots are never consumed without name/role evidence, so an
    // unresolvable first slot does not fall through to a later one.
    int slot_index = -1;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i].empty()) {
            slot_index = static_cast<int>(i);
            break;
        }
    }
    if (slot_index < 0) {
        assignment.disposition = JcTextureDisposition::NoSlot;
        assignment.reason = "material has no non-empty texture slot (docs 4.3)";
        return assignment;
    }
    assignment.slot_index = slot_index;
    assignment.slot_name = slots[static_cast<std::size_t>(slot_index)];

    const std::optional<std::string_view> matched =
        jc_texture_index_lookup(index, assignment.slot_name);
    if (!matched.has_value()) {
        assignment.disposition = JcTextureDisposition::Missing;
        assignment.reason =
            "texture slot '" + assignment.slot_name + "' not found in texture assets";
        return assignment;
    }
    assignment.matched_key = *matched;

    const std::optional<std::span<const std::uint8_t>> asset =
        bytes ? bytes(*matched) : std::nullopt;
    if (!asset.has_value()) {
        assignment.disposition = JcTextureDisposition::Missing;
        assignment.reason = "texture asset '" + assignment.matched_key + "' carries no bytes";
        return assignment;
    }

    // One decode path: jc_decode_image, never a re-decode. The decoder bounds
    // allocations (8192 px, 15 mips, 6 faces) before level bytes are read.
    auto decoded = jc_decode_image(*asset, assignment.matched_key);
    if (!decoded.has_value()) {
        assignment.disposition = JcTextureDisposition::DecodeFailed;
        assignment.reason = "texture asset '" + assignment.matched_key +
                            "' decode failed: " + decoded.error().reason;
        return assignment;
    }

    assignment.decoded = std::move(decoded.value());
    assignment.width = assignment.decoded->width;
    assignment.height = assignment.decoded->height;
    assignment.mip_count = assignment.decoded->mip_count;
    assignment.face_count = assignment.decoded->face_count;
    assignment.cube = assignment.decoded->cube;
    assignment.format_name = jc_texture_format_name(assignment.decoded->format);
    assignment.disposition = JcTextureDisposition::Decoded;
    assignment.reason.clear();
    return assignment;
}

std::vector<std::uint8_t> jc_missing_texture_rgba8() {
    // 8x8 top-down tightly packed RGBA8 checker, pixel parity with
    // godot/scripts/texture_material.gd missing_texture(): magenta when
    // (x / 4 + y / 4) is even, black otherwise (docs section 4.3).
    std::vector<std::uint8_t> rgba;
    constexpr std::uint32_t kSize = 8u;
    constexpr std::uint32_t kBlock = 4u;
    rgba.resize(static_cast<std::size_t>(kSize) * kSize * 4u);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const bool magenta = ((x / kBlock) + (y / kBlock)) % 2u == 0u;
            const std::size_t at = (static_cast<std::size_t>(y) * kSize + x) * 4u;
            rgba[at + 0] = magenta ? 255u : 0u;
            rgba[at + 1] = 0u;
            rgba[at + 2] = magenta ? 255u : 0u;
            rgba[at + 3] = 255u;
        }
    }
    return rgba;
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing texture bridge: wraps jc_decode_image into a Dictionary and
// builds the diagnostic missing-texture ImageTexture. MAIN THREAD ONLY for
// resource creation (plan sections 4.3/13.2).
// ---------------------------------------------------------------------------

namespace godot {

using just_godot::jc_decode_image;
using just_godot::jc_missing_texture_rgba8;
using just_godot::jc_provenance_name;
using just_godot::jc_texture_format_name;
// NOTE: just_godot::Texture is NOT imported here: godot::Texture (the engine
// base class) already occupies that name in this namespace. Decoder types are
// referenced with their just_godot:: qualification.

namespace {

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

std::string string_from_godot(const String &value) {
    // Keep the CharString buffer alive past the pointer: get_data() points
    // into the temporary returned by utf8() otherwise.
    const CharString utf8 = value.utf8();
    const char *data = utf8.get_data();
    return data != nullptr ? std::string(data) : std::string();
}

std::span<const std::uint8_t> span_from_packed(const PackedByteArray &bytes) {
    return bytes.size() > 0
               ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
               : std::span<const std::uint8_t>{};
}

PackedByteArray packed_from_rgba(const std::vector<std::uint8_t> &rgba) {
    PackedByteArray array;
    if (rgba.empty()) {
        return array;
    }
    array.resize(static_cast<int64_t>(rgba.size()));
    std::memcpy(array.ptrw(), rgba.data(), rgba.size());
    return array;
}

Dictionary make_error_dictionary(const just_godot::JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(just_godot::jc_error_code_name(error.code));
    error_info["source"] = String(error.source.c_str());
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = String(error.reason.c_str());
    error_info["formatted"] = String(error.format().c_str());
    return error_info;
}

} // namespace

void JCTextureBridge::_bind_methods() {
    ClassDB::bind_static_method("JCTextureBridge",
                                D_METHOD("decode_image_bytes", "bytes", "source_name"),
                                &JCTextureBridge::decode_image_bytes, DEFVAL("image"));
    ClassDB::bind_static_method("JCTextureBridge", D_METHOD("missing_texture_rgba8"),
                                &JCTextureBridge::missing_texture_rgba8);
    ClassDB::bind_static_method(
        "JCTextureBridge", D_METHOD("texture_from_rgba8_level", "level_bytes", "width", "height"),
        &JCTextureBridge::texture_from_rgba8_level);
    ClassDB::bind_static_method("JCTextureBridge", D_METHOD("make_missing_texture"),
                                &JCTextureBridge::make_missing_texture);
}

Dictionary JCTextureBridge::decode_image_bytes(const PackedByteArray &bytes, String source_name) {
    // Structured result; every failure path returns an empty levels array plus
    // a reason instead of crashing or printing.
    Dictionary result;
    result["levels"] = Array();
    result["width"] = static_cast<int64_t>(0);
    result["height"] = static_cast<int64_t>(0);
    result["mip_count"] = static_cast<int64_t>(0);
    result["face_count"] = static_cast<int64_t>(0);
    result["cube"] = false;
    result["format_name"] = String();
    result["disposition"] = String("error");
    result["provenance"] = String();
    result["error"] = Dictionary();

    const std::string source = string_from_godot(source_name);
    auto decoded = jc_decode_image(span_from_packed(bytes), source);
    if (!decoded.has_value()) {
        result["error"] = make_error_dictionary(decoded.error());
        return result;
    }

    const just_godot::Texture &texture = decoded.value();
    Array levels;
    for (const just_godot::TextureLevel &level : texture.levels) {
        levels.push_back(packed_from_rgba(level.rgba));
    }
    result["levels"] = levels;
    result["width"] = static_cast<int64_t>(texture.width);
    result["height"] = static_cast<int64_t>(texture.height);
    result["mip_count"] = static_cast<int64_t>(texture.mip_count);
    result["face_count"] = static_cast<int64_t>(texture.face_count);
    result["cube"] = texture.cube;
    result["format_name"] = string_from_view(jc_texture_format_name(texture.format));
    result["disposition"] = String("ok");
    result["provenance"] = string_from_view(jc_provenance_name(just_godot::JCProvenance::decoded));
    return result;
}

PackedByteArray JCTextureBridge::missing_texture_rgba8() {
    return packed_from_rgba(jc_missing_texture_rgba8());
}

Ref<ImageTexture> JCTextureBridge::texture_from_rgba8_level(const PackedByteArray &level_bytes,
                                                            int64_t width, int64_t height) {
    // One decoded level in, one ImageTexture out. Invalid input yields null
    // instead of crashing; the defensive dimension bound keeps the size
    // product far from int64 overflow before any allocation.
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535 ||
        level_bytes.size() != width * height * 4) {
        return Ref<ImageTexture>();
    }
    Ref<Image> image =
        Image::create_from_data(static_cast<int32_t>(width), static_cast<int32_t>(height), false,
                                Image::FORMAT_RGBA8, level_bytes);
    if (image.is_null()) {
        return Ref<ImageTexture>();
    }
    return ImageTexture::create_from_image(image);
}

Ref<ImageTexture> JCTextureBridge::make_missing_texture() {
    // The diagnostic 8x8 magenta checker (docs section 4.3); pixel parity with
    // godot/scripts/texture_material.gd missing_texture(). A `fallback`
    // marker, never original art; a fresh resource per call (no cached
    // global).
    Ref<ImageTexture> texture =
        texture_from_rgba8_level(packed_from_rgba(jc_missing_texture_rgba8()), 8, 8);
    if (texture.is_valid()) {
        texture->set_meta(StringName("provenance"),
                          string_from_view(jc_provenance_name(just_godot::JCProvenance::fallback)));
    }
    return texture;
}

} // namespace godot
