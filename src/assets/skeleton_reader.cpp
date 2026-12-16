#include "assets/skeleton_reader.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace just_godot {

namespace {

// Explicit little-endian assembly: the host byte order is never assumed
// (docs section 3.1: SKL v1 is a little-endian record).
std::uint32_t read_u32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

float read_f32_le(const std::uint8_t *p) noexcept {
    const std::uint32_t bits = read_u32_le(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

JCError skeleton_error(JCErrorCode code, std::string_view source, JCOffset offset,
                       std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string("SKL") : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

} // namespace

JCResult<Skeleton> jc_parse_skeleton(std::span<const std::uint8_t> bytes, std::string_view source) {
    if (bytes.size() < kSklHeaderBytes) {
        return JCResult<Skeleton>::err(
            skeleton_error(JCErrorCode::malformed, source, bytes.size(),
                           "record is shorter than the 11-byte SKL header"));
    }
    if (bytes[0] != 'S' || bytes[1] != 'K' || bytes[2] != 'L') {
        return JCResult<Skeleton>::err(
            skeleton_error(JCErrorCode::malformed, source, 0, "bad magic (expected \"SKL\")"));
    }
    const std::uint32_t version = read_u32_le(bytes.data() + 3);
    if (version != kSklVersion) {
        return JCResult<Skeleton>::err(
            skeleton_error(JCErrorCode::malformed, source, 3,
                           "unsupported version " + std::to_string(version) +
                               " (big-endian duplicate records fail version validation)"));
    }
    const std::uint32_t bone_count = read_u32_le(bytes.data() + 7);
    if (bone_count == 0 || bone_count > kSklMaxBones) {
        return JCResult<Skeleton>::err(
            skeleton_error(JCErrorCode::malformed, source, 7,
                           "implausible bone count " + std::to_string(bone_count)));
    }
    // Bound before allocation: every bone needs at least a name length word
    // plus the fixed 140-byte payload.
    if (static_cast<std::uint64_t>(bone_count) * kSklMinimumBoneBytes >
        bytes.size() - kSklHeaderBytes) {
        return JCResult<Skeleton>::err(skeleton_error(
            JCErrorCode::malformed, source, 7, "bone count exceeds the remaining record bytes"));
    }

    Skeleton skeleton;
    skeleton.bones.reserve(bone_count);
    std::size_t pos = kSklHeaderBytes;
    for (std::uint32_t index = 0; index < bone_count; ++index) {
        if (bytes.size() - pos < 4) {
            return JCResult<Skeleton>::err(
                skeleton_error(JCErrorCode::malformed, source, pos, "truncated bone name length"));
        }
        const std::uint32_t name_length = read_u32_le(bytes.data() + pos);
        if (name_length == 0 || name_length > kSklMaxNameLength) {
            return JCResult<Skeleton>::err(
                skeleton_error(JCErrorCode::malformed, source, pos,
                               "implausible bone name length " + std::to_string(name_length)));
        }
        const std::size_t name_at = pos + 4;
        const std::size_t payload_at = name_at + name_length;
        if (payload_at + kSklPayloadBytes > bytes.size()) {
            return JCResult<Skeleton>::err(
                skeleton_error(JCErrorCode::malformed, source, pos,
                               "truncated bone record (name or payload runs past the record end)"));
        }

        SkeletonBone bone;
        bone.name.assign(reinterpret_cast<const char *>(bytes.data() + name_at), name_length);
        const std::uint8_t *payload = bytes.data() + payload_at;
        bone.bind_translation = {read_f32_le(payload + kSklBindTranslationOffset),
                                 read_f32_le(payload + kSklBindTranslationOffset + 4),
                                 read_f32_le(payload + kSklBindTranslationOffset + 8)};
        if (!std::isfinite(bone.bind_translation[0]) || !std::isfinite(bone.bind_translation[1]) ||
            !std::isfinite(bone.bind_translation[2])) {
            return JCResult<Skeleton>::err(skeleton_error(
                JCErrorCode::malformed, source, payload_at + kSklBindTranslationOffset,
                "non-finite bind translation for bone \"" + bone.name + "\""));
        }
        bone.parent = static_cast<std::int32_t>(read_u32_le(payload + kSklParentOffset));
        // The inverse-bind matrix is preserved verbatim (docs section 3.1;
        // plan section 13.1): the old native parser discarded it, and this
        // reader keeps every float in stored order for the skinning step.
        for (std::size_t element = 0; element < kSklInverseBindFloats; ++element) {
            bone.inverse_bind_matrix[element] =
                read_f32_le(payload + kSklInverseBindOffset + element * 4);
        }

        if (index == 0) {
            if (bone.parent != -1) {
                return JCResult<Skeleton>::err(
                    skeleton_error(JCErrorCode::malformed, source, payload_at + kSklParentOffset,
                                   "first bone parent must be -1 (root)"));
            }
        } else if (bone.parent < -1) {
            return JCResult<Skeleton>::err(
                skeleton_error(JCErrorCode::malformed, source, payload_at + kSklParentOffset,
                               "parent index below -1 for bone \"" + bone.name + "\""));
        } else if (bone.parent >= static_cast<std::int32_t>(index)) {
            return JCResult<Skeleton>::err(skeleton_error(
                JCErrorCode::malformed, source, payload_at + kSklParentOffset,
                "parent index does not reference an earlier bone for bone \"" + bone.name + "\""));
        }
        skeleton.bones.push_back(std::move(bone));
        pos = payload_at + kSklPayloadBytes;
    }
    if (pos != bytes.size()) {
        return JCResult<Skeleton>::err(skeleton_error(JCErrorCode::malformed, source, pos,
                                                      std::to_string(bytes.size() - pos) +
                                                          " trailing bytes after the last bone"));
    }
    return JCResult<Skeleton>::ok(std::move(skeleton));
}

const SkeletonBone *jc_skeleton_find_bone(const Skeleton &skeleton,
                                          std::string_view name) noexcept {
    for (const SkeletonBone &bone : skeleton.bones) {
        if (bone.name == name) {
            return &bone;
        }
    }
    return nullptr;
}

} // namespace just_godot
