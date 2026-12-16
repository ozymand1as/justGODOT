#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// SKL v1 skeleton reader — M5/PR4.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. The parser
// consumes one complete `.skl` record payload as a byte span and returns
// immutable typed data; the importer (a later layer) locates the record
// through jc_archive and builds the rig from it.
//
// Format evidence: docs/decoding-reference.md section 3.1 (shipped SKL v1).
// Repository layout: docs/implementation-plan.md section 3.2 (assets/),
// section 6.6 (animation), section 10 (byte tests plus the optional corpus),
// section 13 (contracts, one-term-per-thing, raw fields preserved) and
// milestone M5.
//
// Conventions:
// - SKL v1 is a little-endian record: 3-byte "SKL" magic, u32le version (1),
//   u32le bone_count, then one record per bone: u32le name_len, the name
//   bytes, and a fixed 140-byte payload. Every integer read goes through
//   explicit little-endian assembly; the host byte order is never assumed.
//   Big-endian duplicate records fail version validation (the swapped
//   version word reads back as 0x01000000).
// - Payload +60 holds the bind translation XYZ (f32le), +72 the parent index
//   (i32le, root = -1) and +76..139 the 16-float inverse-bind matrix. The
//   inverse-bind matrices are PRESERVED: the old native parser discarded
//   them and the plan (section 13.1) requires decoded data to be kept. The
//   row/column-major convention is not established by the docs, so the
//   floats keep their stored order for the later skinning step.
// - Parent indices must reference earlier bones (root = -1); a forward or
//   self reference, or any index below -1, is malformed. Several -1 bones
//   are structurally accepted (shipped rigs carry a single root at slot 0).
// - Skin remapping is by bone NAME, never slot position (docs 3.1); names
//   are exposed verbatim so a later step can remap, and parent links are
//   exposed so missing names can redistribute weight to the nearest shipped
//   ancestor there.
// - Caps bound every allocation before stream bytes are inspected (bone
//   count and name length are checked against the remaining bytes before
//   the bone vector is filled). The format has no recursion.
// - All decoded fields carry JCProvenance::decoded.
//
// Known shipped records: rico_pc.skl (pc.tab id 0x1a769b65, 22 bones) and
// KC_001.skl (id 0x35e3e18b, 33 bones).
// ---------------------------------------------------------------------------

// --- Record identity and caps (docs section 3.1) ----------------------------

inline constexpr std::uint32_t kSklVersion = 1;
inline constexpr std::size_t kSklHeaderBytes = 11;                        // magic + version + count
inline constexpr std::size_t kSklPayloadBytes = 140;                      // fixed per-bone payload
inline constexpr std::size_t kSklMinimumBoneBytes = 4 + kSklPayloadBytes; // name_len=0 floor
inline constexpr std::uint32_t kSklMaxBones = 512;
inline constexpr std::uint32_t kSklMaxNameLength = 256;

// Payload field offsets inside one bone payload (docs section 3.1).
inline constexpr std::size_t kSklBindTranslationOffset = 60; // f32le x, y, z
inline constexpr std::size_t kSklParentOffset = 72;          // i32le, root = -1
inline constexpr std::size_t kSklInverseBindOffset = 76;     // 16 f32le
inline constexpr std::size_t kSklInverseBindFloats = 16;

// Known shipped SKL records (docs section 3.1); the corpus check parses both.
inline constexpr std::uint32_t kSklKnownRicoRecordId = 0x1a769b65u;  // rico_pc.skl, 22 bones
inline constexpr std::uint32_t kSklKnownKc001RecordId = 0x35e3e18bu; // KC_001.skl, 33 bones

// --- One parsed bone (docs section 3.1) -------------------------------------

struct SkeletonBone {
    // Bone name as shipped, verbatim; skin remapping matches by this name.
    std::string name;
    // Parent bone index; -1 marks a root bone.
    std::int32_t parent = -1;
    // Bind translation in the bone's parent space (payload +60).
    std::array<float, 3> bind_translation{{0.0f, 0.0f, 0.0f}};
    // Inverse-bind matrix, 16 floats in stored order (payload +76..139).
    // The docs do not establish the row/column-major convention; the order
    // is preserved for the later skinning step and never guessed here.
    std::array<float, kSklInverseBindFloats> inverse_bind_matrix{};
};

// --- One parsed SKL v1 record ------------------------------------------------

struct Skeleton {
    std::vector<SkeletonBone> bones;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete SKL v1 record. Inputs: the record bytes and an optional
// `source` label for errors (defaults to "SKL"; callers pass the pc.tab
// record id or file name). Outputs: Skeleton with every bone's name, parent,
// bind translation and inverse-bind matrix preserved. Errors (malformed):
// bad magic, unsupported version (big-endian duplicates fail here), an
// implausible bone count or name length, truncated name/payload, a parent
// index that does not reference an earlier bone (root = -1), a non-finite
// bind translation or trailing bytes after the last bone. Provenance:
// decoded. Testable from byte vectors; no file I/O.
[[nodiscard]] JCResult<Skeleton> jc_parse_skeleton(std::span<const std::uint8_t> bytes,
                                                   std::string_view source = "SKL");

// Returns the first bone whose name matches, or nullptr when absent. Shipped
// rig names are unique (docs section 3.1); duplicates keep the first match.
// Inputs: a parsed skeleton and a name. No errors; pure lookup for the
// later by-name skin remap. Provenance: inherits the skeleton's.
const SkeletonBone *jc_skeleton_find_bone(const Skeleton &skeleton, std::string_view name) noexcept;

} // namespace just_godot
