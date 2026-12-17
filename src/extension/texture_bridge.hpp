#pragma once

#include "assets/texture_decoder.hpp"

#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// C++ -> Godot texture bridge — M2 texture resolution.
//
// Connects the shipped-image decoder (jc_decode_image, jc_assets) to the
// material foundation: encoded image bytes (DDS/BMP/TGA) are decoded once into
// top-down tightly packed RGBA8 levels, and JCWorldAssembler assigns the first
// non-empty texture slot of every placed material to a decoded ImageTexture.
// Design: docs/implementation-plan.md sections 5.1/5.4 and
// docs/decoding-reference.md sections 4.1/4.3.
//
// Layering (plan section 5.1, same as the mesh/terrain bridges): the decoder
// stays pure and this file's Godot-facing half is the only place that creates
// Godot texture resources. The file has two halves:
//
// - A pure planning seam (namespace just_godot, no Godot types): texture-name
//   normalization, the deterministic asset index, the first-non-empty-slot
//   resolution of docs section 4.3, the per-material assignment decision
//   (decoded / missing / decode_failed / no_slot, with reasons) and the
//   diagnostic missing-texture bytes. It is unit-tested without a running
//   engine (tests/cpp/test_texture_bridge.cpp).
// - The Godot-facing JCTextureBridge class: decode_image_bytes wraps
//   jc_decode_image into a Dictionary for GDScript callers, and
//   make_missing_texture builds the diagnostic checker ImageTexture.
//
// Provenance (plan section 1.3): a Decoded assignment carries decoded texture
// data; the missing-texture checker is a `fallback` diagnostic marker and is
// never presented as original art. jc_decode_image is the only decode path —
// nothing in this file re-decodes or fabricates pixels.
// ---------------------------------------------------------------------------

namespace just_godot {

// Normalizes one texture name for matching: ASCII letters lowercased, every
// '\' replaced with '/' (docs/decoding-reference.md section 4.3: lookup is
// case-insensitive and '\' and '/' compare equal). Pure and deterministic;
// non-ASCII bytes pass through unchanged.
std::string jc_normalize_texture_name(std::string_view name);

// The basename of one texture name: the part after the last '\' or '/'. Pure;
// the rule matches the shipped archive lookup (jc_lod_basename), which the
// seam tests pin by parity.
std::string_view jc_texture_basename(std::string_view name) noexcept;

// One entry of the deterministic texture asset index, in asset-key insertion
// order. `normalized_full` is jc_normalize_texture_name of the full asset key;
// `normalized_base` is the basename of that normalized full name; `key` is the
// original asset key, reported verbatim.
struct JcTextureIndexEntry {
    std::string normalized_full;
    std::string normalized_base;
    std::string key;
};

// The normalized view of a texture asset dictionary: one entry per supplied
// asset key, in the caller's order. Empty keys are skipped. When two keys
// normalize identically, the FIRST one in insertion order wins every lookup
// (deterministic; duplicates are reported by the caller, never merged).
struct JcTextureAssetIndex {
    std::vector<JcTextureIndexEntry> entries;
};

// Builds the index. Pure: no I/O, no allocation beyond the entries themselves.
JcTextureAssetIndex jc_build_texture_index(const std::vector<std::string> &asset_keys);

// Resolves one material texture slot name against the index: the first entry
// whose normalized full name equals the normalized slot name wins; failing
// that, the first entry whose normalized basename equals the normalized slot
// basename wins (a bare basename matches a full build path and vice versa,
// docs section 4.3). Returns the ORIGINAL asset key (owned by the index, which
// must outlive the result), or nullopt when nothing matches. An empty slot
// name never matches.
std::optional<std::string_view> jc_texture_index_lookup(const JcTextureAssetIndex &index,
                                                        std::string_view slot_name);

// Per-material texture outcome. The provenance labels follow plan section 1.3:
// Decoded carries decoded texture data; Missing and DecodeFailed carry the
// diagnostic fallback marker; NoSlot assigns nothing.
enum class JcTextureDisposition : std::uint8_t {
    Decoded,      // The first non-empty slot resolved and jc_decode_image
                  // accepted the bytes: the albedo is decoded texture data.
    Missing,      // The first non-empty slot resolved to no asset, or the
                  // matched asset carried no bytes: the missing-texture
                  // diagnostic applies.
    DecodeFailed, // The asset was found but jc_decode_image rejected it: the
                  // missing-texture diagnostic applies and the decode error
                  // is reported verbatim in `reason`.
    NoSlot,       // The material carries no non-empty texture slot at all
                  // (docs section 4.3): no albedo is assigned and no fallback
                  // is invented — the material stays untextured.
};

// Returns the stable lowercase name of a disposition ("decoded", "missing",
// "decode_failed", "no_slot").
const char *jc_texture_disposition_name(JcTextureDisposition disposition) noexcept;

// One material's texture assignment (pure, deterministic).
struct JcMaterialTextureAssignment {
    int slot_index = -1;     // index of the first non-empty slot; -1 for NoSlot
    std::string slot_name;   // the slot name; empty for NoSlot
    std::string matched_key; // the asset key that matched; empty when unresolved
    JcTextureDisposition disposition = JcTextureDisposition::NoSlot;
    std::string reason; // empty only when Decoded; explains every other outcome
    // The decoded image (moved in when Decoded): levels[face * mip_count +
    // mip], top-down tightly packed RGBA8, cube faces +X,-X,+Y,-Y,+Z,-Z
    // (docs section 4.1). Absent for every other disposition.
    std::optional<Texture> decoded;
    // Decoded metadata; zero/empty when not Decoded.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mip_count = 0;
    std::uint32_t face_count = 0;
    bool cube = false;
    std::string format_name; // jc_texture_format_name of the decoded format
};

// Asset byte provider for the seam: the matched asset key in, the complete
// entry bytes out (nullopt when the key has no bytes). The returned span must
// outlive the call; the seam decodes it immediately.
using JcTextureBytesLookup =
    std::function<std::optional<std::span<const std::uint8_t>>(std::string_view)>;

// Plans one material's texture assignment. Pure: finds the FIRST non-empty
// slot (docs section 4.3 — later slots are the diffuse authority's backups and
// are never consumed without name/role evidence, so there is no fall-through
// past an unresolvable first slot), resolves the slot in the index, fetches
// the bytes through `bytes` and decodes them with jc_decode_image. Every
// outcome carries a reason except Decoded. Deterministic: the same slots,
// index and bytes always yield the same assignment. Caps and bounds come from
// the decoder (8192 px per side, 15 mips, 6 faces, docs section 4.1); the seam
// allocates only the levels the decoder already bounded.
JcMaterialTextureAssignment jc_plan_material_texture(const std::array<std::string, 4> &slots,
                                                     const JcTextureAssetIndex &index,
                                                     const JcTextureBytesLookup &bytes);

// The diagnostic missing-texture bytes (docs section 4.3): 8x8 top-down
// tightly packed RGBA8 magenta/black checker, pixel parity with
// godot/scripts/texture_material.gd missing_texture(): pixel (x, y) is magenta
// (255, 0, 255, 255) when (x / 4 + y / 4) is even, black (0, 0, 0, 255)
// otherwise. Pure and deterministic; exactly 256 bytes. Provenance: a
// `fallback` diagnostic marker, never original art.
std::vector<std::uint8_t> jc_missing_texture_rgba8();

} // namespace just_godot

namespace godot {

// Godot-facing texture bridge: decodes encoded image bytes (DDS/BMP/TGA) with
// jc_decode_image and builds the diagnostic missing-texture texture. Stateless;
// every method is static and returns structured results instead of crashing or
// printing.
//
// MAIN THREAD ONLY for make_missing_texture and texture_from_rgba8_level
// (they create Godot resources, plan sections 4.3/13.2); the other methods are
// pure data conversions but share the main-thread contract for consistency
// with the other bridges.
class JCTextureBridge : public RefCounted {
    GDCLASS(JCTextureBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Decodes one complete encoded image (DDS/BMP/TGA) through jc_decode_image
    // — the same decoder the asset tests and JCWorldAssembler use, so there is
    // exactly one decode path. bytes: the complete encoded entry; source_name:
    // the source label reported in errors (default "image").
    // Returns a Dictionary:
    //   "levels":       Array of PackedByteArray, order
    //                   levels[face * mip_count + mip], each top-down tightly
    //                   packed RGBA8 (docs section 4.1); cube faces use the
    //                   D3D/DDS order +X, -X, +Y, -Y, +Z, -Z;
    //   "width"/"height": the level-0 dimensions in pixels;
    //   "mip_count":    mips carried (clamped to the extent chain, docs 4.1);
    //   "face_count":   1, or 6 for a cube map;
    //   "cube":         true for a cube map;
    //   "format_name":  the stable uppercase format name ("DXT1", ...);
    //   "disposition":  "ok" or "error";
    //   "provenance":   "decoded" on success, else "";
    //   "error":        empty Dictionary on success, otherwise
    //                   {code, source, offset, reason, formatted}.
    // The call never crashes and never writes engine state beyond the result.
    static Dictionary decode_image_bytes(const PackedByteArray &bytes, String source_name);

    // The diagnostic missing-texture bytes (see jc_missing_texture_rgba8) as a
    // PackedByteArray: 256 bytes, the 8x8 magenta/black checker. Pure data.
    static PackedByteArray missing_texture_rgba8();

    // Builds one ImageTexture from one decoded level: level_bytes must be
    // top-down tightly packed RGBA8 (docs section 4.1) with exactly
    // width * height * 4 bytes. Returns null on invalid input (non-positive
    // dimensions, size mismatch, engine refusal) instead of crashing. No
    // mipmaps are generated: only the supplied level is uploaded, so a
    // decoder-built mip chain beyond level 0 stays deferred (documented
    // approximation, parity with godot/scripts/texture_material.gd).
    static Ref<ImageTexture> texture_from_rgba8_level(const PackedByteArray &level_bytes,
                                                      int64_t width, int64_t height);

    // Builds the diagnostic missing-texture ImageTexture: the 8x8 magenta
    // checker of docs/decoding-reference.md section 4.3, pixel parity with
    // godot/scripts/texture_material.gd missing_texture(). A fresh resource per
    // call (no cached global); provenance meta "fallback" — never original
    // art. Returns null only if the engine refuses the 8x8 image (defensive;
    // the bytes are always valid).
    static Ref<ImageTexture> make_missing_texture();
};

} // namespace godot
