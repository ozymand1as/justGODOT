#include "assets/anim_reader.hpp"

#include <algorithm>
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
// (docs section 3.2: ANIM v2 is a little-endian record).
std::uint16_t read_u16_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(p[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8));
}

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

float read_f16_le(const std::uint8_t *p) noexcept {
    return jc_f16_to_f32(read_u16_le(p));
}

JCError anim_error(JCErrorCode code, std::string_view source, JCOffset offset, std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string("ANIM") : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// Bounded read cursor over one ANIM entry. Every read is preceded by a
// bounds check in the parser; the cursor itself never faults.
class AnimCursor {
public:
    explicit AnimCursor(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

    std::size_t offset() const noexcept { return offset_; }
    std::size_t remaining() const noexcept { return bytes_.size() - offset_; }
    bool has(std::size_t count) const noexcept { return count <= bytes_.size() - offset_; }

    std::uint16_t u16() noexcept {
        const std::uint16_t value = read_u16_le(bytes_.data() + offset_);
        offset_ += 2;
        return value;
    }

    std::uint32_t u32() noexcept {
        const std::uint32_t value = read_u32_le(bytes_.data() + offset_);
        offset_ += 4;
        return value;
    }

    float f32() noexcept {
        const float value = read_f32_le(bytes_.data() + offset_);
        offset_ += 4;
        return value;
    }

    float f16() noexcept {
        const float value = read_f16_le(bytes_.data() + offset_);
        offset_ += 2;
        return value;
    }

    // Copies `length` bytes starting at the cursor into `out` and advances.
    void copy_name(std::string &out, std::uint32_t length) noexcept {
        out.assign(reinterpret_cast<const char *>(bytes_.data() + offset_), length);
        offset_ += length;
    }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t offset_ = 0;
};

// Reads one length-prefixed name. Errors (malformed): implausible length
// (zero or above the cap) or a name that runs past the record end.
JCResult<std::string> read_name(AnimCursor &cursor, std::string_view source,
                                std::string_view what) {
    if (!cursor.has(4)) {
        return JCResult<std::string>::err(anim_error(
            JCErrorCode::malformed, source, cursor.offset(), "truncated " + std::string(what)));
    }
    const std::uint32_t length = cursor.u32();
    if (length == 0 || length > kAnimMaxNameLength) {
        return JCResult<std::string>::err(
            anim_error(JCErrorCode::malformed, source, cursor.offset() - 4,
                       "implausible " + std::string(what) + " length " + std::to_string(length)));
    }
    if (!cursor.has(length)) {
        return JCResult<std::string>::err(
            anim_error(JCErrorCode::malformed, source, cursor.offset() - 4,
                       std::string(what) + " runs past the record end"));
    }
    std::string name;
    cursor.copy_name(name, length);
    return JCResult<std::string>::ok(std::move(name));
}

} // namespace

JCResult<AnimationClip> jc_parse_anim_clip(std::span<const std::uint8_t> bytes,
                                           std::string_view source) {
    if (bytes.size() < kAnimHeaderBytes) {
        return JCResult<AnimationClip>::err(
            anim_error(JCErrorCode::malformed, source, bytes.size(),
                       "record is shorter than the 20-byte ANIM header"));
    }
    if (bytes[0] != 'A' || bytes[1] != 'N' || bytes[2] != 'I' || bytes[3] != 'M') {
        return JCResult<AnimationClip>::err(
            anim_error(JCErrorCode::malformed, source, 0, "bad magic (expected \"ANIM\")"));
    }
    const std::uint32_t version = read_u32_le(bytes.data() + 4);
    if (version != kAnimVersion) {
        return JCResult<AnimationClip>::err(
            anim_error(JCErrorCode::malformed, source, 4,
                       "unsupported version " + std::to_string(version) +
                           " (big-endian duplicate records fail version validation)"));
    }

    AnimationClip clip;
    // unknown_08 is unused by the format evidence (docs section 3.2): the
    // raw value is preserved bit-for-bit and never interpreted.
    clip.unknown_08 = read_f32_le(bytes.data() + 8);
    clip.duration = read_f32_le(bytes.data() + 12);
    if (!std::isfinite(clip.duration) || clip.duration < 0.0f) {
        return JCResult<AnimationClip>::err(
            anim_error(JCErrorCode::malformed, source, 12,
                       "implausible duration " + std::to_string(clip.duration)));
    }
    const std::uint32_t track_count = read_u32_le(bytes.data() + 16);
    if (track_count == 0 || track_count > kAnimMaxTracks) {
        return JCResult<AnimationClip>::err(
            anim_error(JCErrorCode::malformed, source, 16,
                       "implausible track count " + std::to_string(track_count)));
    }
    // Bound before allocation: every track needs at least two 1-byte names,
    // both key counts, both u16 separators.
    if (static_cast<std::uint64_t>(track_count) * kAnimMinimumTrackBytes >
        bytes.size() - kAnimHeaderBytes) {
        return JCResult<AnimationClip>::err(anim_error(
            JCErrorCode::malformed, source, 16, "track count exceeds the remaining record bytes"));
    }

    AnimCursor cursor(bytes);
    cursor.u32(); // magic (validated above)
    cursor.u32(); // version (validated above)
    cursor.f32(); // unknown_08 (preserved above)
    cursor.f32(); // duration (validated above)
    cursor.u32(); // track count (validated above)

    clip.tracks.reserve(track_count);
    for (std::uint32_t track_index = 0; track_index < track_count; ++track_index) {
        AnimationTrack track;
        auto name = read_name(cursor, source, "track name");
        if (!name) {
            return JCResult<AnimationClip>::err(std::move(name.error()));
        }
        track.name = std::move(name.value());

        // The record stores the name twice; both copies must agree.
        auto duplicate = read_name(cursor, source, "duplicate track name");
        if (!duplicate) {
            return JCResult<AnimationClip>::err(std::move(duplicate.error()));
        }
        if (duplicate.value() != track.name) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, cursor.offset(),
                           "track name copies disagree (\"" + track.name + "\" vs \"" +
                               duplicate.value() + "\")"));
        }

        // Rotation channel: rotation_count × 10-byte keys, no separators.
        if (!cursor.has(4)) {
            return JCResult<AnimationClip>::err(anim_error(
                JCErrorCode::malformed, source, cursor.offset(), "truncated rotation key count"));
        }
        const std::uint32_t rotation_count = cursor.u32();
        if (rotation_count > kAnimMaxRotationKeys) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, cursor.offset() - 4,
                           "implausible rotation key count " + std::to_string(rotation_count)));
        }
        if (static_cast<std::uint64_t>(rotation_count) * kAnimRotationKeyBytes >
            cursor.remaining()) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, cursor.offset() - 4,
                           "rotation key count exceeds the remaining record bytes"));
        }
        track.rotations.reserve(rotation_count);
        for (std::uint32_t key_index = 0; key_index < rotation_count; ++key_index) {
            if (!cursor.has(kAnimRotationKeyBytes)) {
                return JCResult<AnimationClip>::err(anim_error(
                    JCErrorCode::malformed, source, cursor.offset(), "truncated rotation key"));
            }
            AnimationRotationKey key;
            key.time = cursor.f16();
            key.quaternion = {cursor.f16(), cursor.f16(), cursor.f16(), cursor.f16()};
            if (!std::isfinite(key.time) || !std::isfinite(key.quaternion[0]) ||
                !std::isfinite(key.quaternion[1]) || !std::isfinite(key.quaternion[2]) ||
                !std::isfinite(key.quaternion[3])) {
                return JCResult<AnimationClip>::err(anim_error(
                    JCErrorCode::malformed, source, cursor.offset() - kAnimRotationKeyBytes,
                    "non-finite rotation key value on track \"" + track.name + "\""));
            }
            track.rotations.push_back(key);
        }
        // Wrapped bind keys can occur last; stable-sort so the timeline is
        // monotonic and equal-time keys keep their file order (docs 3.2).
        std::stable_sort(track.rotations.begin(), track.rotations.end(),
                         [](const AnimationRotationKey &a, const AnimationRotationKey &b) {
            return a.time < b.time;
        });

        // Translation channel: u16 zero, translation_count × 8-byte keys,
        // u16 zero (docs section 3.2).
        if (!cursor.has(4)) {
            return JCResult<AnimationClip>::err(anim_error(JCErrorCode::malformed, source,
                                                           cursor.offset(),
                                                           "truncated translation key count"));
        }
        const std::uint32_t translation_count = cursor.u32();
        if (translation_count > kAnimMaxTranslationKeys) {
            return JCResult<AnimationClip>::err(anim_error(
                JCErrorCode::malformed, source, cursor.offset() - 4,
                "implausible translation key count " + std::to_string(translation_count)));
        }
        if (static_cast<std::uint64_t>(translation_count) * kAnimTranslationKeyBytes + 4 >
            cursor.remaining()) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, cursor.offset() - 4,
                           "translation key count exceeds the remaining record bytes"));
        }
        if (!cursor.has(2)) {
            return JCResult<AnimationClip>::err(anim_error(JCErrorCode::malformed, source,
                                                           cursor.offset(),
                                                           "truncated translation separator"));
        }
        if (cursor.u16() != 0) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, cursor.offset() - 2,
                           "non-zero translation separator before the keys"));
        }
        track.translations.reserve(translation_count);
        for (std::uint32_t key_index = 0; key_index < translation_count; ++key_index) {
            if (!cursor.has(kAnimTranslationKeyBytes)) {
                return JCResult<AnimationClip>::err(anim_error(
                    JCErrorCode::malformed, source, cursor.offset(), "truncated translation key"));
            }
            AnimationTranslationKey key;
            key.translation = {cursor.f16(), cursor.f16(), cursor.f16()};
            key.time = cursor.f16();
            if (!std::isfinite(key.time) || !std::isfinite(key.translation[0]) ||
                !std::isfinite(key.translation[1]) || !std::isfinite(key.translation[2])) {
                return JCResult<AnimationClip>::err(anim_error(
                    JCErrorCode::malformed, source, cursor.offset() - kAnimTranslationKeyBytes,
                    "non-finite translation key value on track \"" + track.name + "\""));
            }
            track.translations.push_back(key);
        }
        std::stable_sort(track.translations.begin(), track.translations.end(),
                         [](const AnimationTranslationKey &a, const AnimationTranslationKey &b) {
            return a.time < b.time;
        });
        if (!cursor.has(2)) {
            return JCResult<AnimationClip>::err(anim_error(JCErrorCode::malformed, source,
                                                           cursor.offset(),
                                                           "truncated translation separator"));
        }
        if (cursor.u16() != 0) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, cursor.offset() - 2,
                           "non-zero translation separator after the keys"));
        }
        clip.tracks.push_back(std::move(track));
    }

    // Shipped clips end with up to a few zero padding bytes; anything else
    // after the last track is malformed.
    if (cursor.remaining() > kAnimMaxTrailingBytes) {
        return JCResult<AnimationClip>::err(anim_error(
            JCErrorCode::malformed, source, cursor.offset(),
            std::to_string(cursor.remaining()) + " trailing bytes after the last track"));
    }
    for (std::size_t at = cursor.offset(); at < bytes.size(); ++at) {
        if (bytes[at] != 0) {
            return JCResult<AnimationClip>::err(
                anim_error(JCErrorCode::malformed, source, at, "non-zero trailing padding"));
        }
    }
    return JCResult<AnimationClip>::ok(std::move(clip));
}

} // namespace just_godot
