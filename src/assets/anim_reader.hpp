#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// ANIM v2 animation reader — M5/PR4.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. The parser
// consumes one complete `.anim` entry payload as a byte span and returns
// immutable typed data; the importer (a later layer) locates the entry
// through jc_archive and builds `Animation` resources from it.
//
// Format evidence: docs/decoding-reference.md section 3.2 (ANIM v2).
// Repository layout: docs/implementation-plan.md section 3.2 (assets/),
// section 6.6 (animation), section 10 (byte tests plus the optional corpus),
// section 13 (contracts, one-term-per-thing, raw fields preserved) and
// milestone M5.
//
// Conventions:
// - ANIM v2 is a little-endian record: "ANIM" magic, u32le version (2),
//   f32 unknown_08, f32 duration_seconds, u32le track_count, then one track
//   per record: u32le name_len + name, u32le name_len + the same name,
//   u32le rotation_count with rotation_count × 10-byte keys {f16 time,
//   f16 qx, qy, qz, qw}, u32le translation_count, u16 zero, translation_count
//   × 8-byte keys {f16 x, y, z, time}, u16 zero. Every integer read goes
//   through explicit little-endian assembly; the host byte order is never
//   assumed. Big-endian duplicate records fail version validation (the
//   swapped version word reads back as 0x02000000).
// - Key floats are IEEE-754 binary16 (half precision); jc_f16_to_f32 and
//   jc_f32_to_f16 implement the exact conversion (subnormals, infinities,
//   NaN and sign included) and are exposed so tests pin their values.
// - Time-zero translation keys are the local bind translations; wrapped bind
//   keys can occur last, so both channels are stable-sorted by time here.
//   Stable sorting keeps the file order of equal-time keys (docs 3.2).
// - unknown_08 is unused (two shipped clips contain ≈±0.033333); the raw
//   value is preserved and never interpreted or coerced (docs 3.2, plan
//   section 13.1).
// - Character clips commonly carry 33 sorted tracks including attachment
//   bones; track names are preserved verbatim (including attachment names)
//   for the later by-name remap.
// - Caps bound every allocation before stream bytes are inspected (track,
//   key and name counts are checked against the remaining bytes before the
//   vectors are filled). The format has no recursion.
// - Shipped clips end with up to a few zero padding bytes; trailing bytes
//   must all be zero and at most 4 in count, anything else is malformed.
// - All decoded fields carry JCProvenance::decoded.
// ---------------------------------------------------------------------------

// --- Record identity and caps (docs section 3.2) ----------------------------

inline constexpr std::uint32_t kAnimVersion = 2;
inline constexpr std::size_t kAnimHeaderBytes =
    0x14; // magic + version + unknown_08 + duration + count
inline constexpr std::size_t kAnimMinimumTrackBytes = 26; // two 1-byte names + counts + separators
inline constexpr std::size_t kAnimRotationKeyBytes = 10;
inline constexpr std::size_t kAnimTranslationKeyBytes = 8;
inline constexpr std::uint32_t kAnimMaxTracks = 4096;
inline constexpr std::uint32_t kAnimMaxNameLength = 256;
inline constexpr std::uint32_t kAnimMaxRotationKeys = 1u << 20;
inline constexpr std::uint32_t kAnimMaxTranslationKeys = 65536;
inline constexpr std::size_t kAnimMaxTrailingBytes = 4;

// --- IEEE-754 half precision conversion (docs section 3.2) -------------------

// Converts one IEEE-754 binary16 value to float exactly (docs section 3.2:
// ANIM key floats are half precision). Inputs: the 16 stored bits. Handles
// subnormals, infinities, NaN and the sign bit; every finite half maps to the
// identical float. No errors; pure bit conversion, no host-endian assumptions.
[[nodiscard]] inline float jc_f16_to_f32(std::uint16_t half) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(half & 0x8000u) << 16;
    const std::uint32_t exponent = (half >> 10) & 0x1fu;
    const std::uint32_t mantissa = half & 0x3ffu;
    std::uint32_t bits = 0;
    if (exponent == 0u) {
        if (mantissa == 0u) {
            bits = sign; // ±0
        } else {
            // Subnormal half: normalise the mantissa into a float.
            std::uint32_t float_exponent = 127u - 15u + 1u;
            std::uint32_t float_mantissa = mantissa;
            while ((float_mantissa & 0x400u) == 0u) {
                float_mantissa <<= 1;
                --float_exponent;
            }
            float_mantissa &= 0x3ffu;
            bits = sign | (float_exponent << 23) | (float_mantissa << 13);
        }
    } else if (exponent == 31u) {
        bits = sign | 0x7f800000u | (mantissa << 13); // ±inf or NaN
    } else {
        bits = sign | ((exponent + 127u - 15u) << 23) | (mantissa << 13);
    }
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Converts one float to IEEE-754 binary16 with round-to-nearest, ties-to-even
// (docs section 3.2: the inverse of jc_f16_to_f32). Inputs: the float value.
// Overflow beyond the maximum half (65504) yields ±inf; f32 subnormals yield
// ±0; NaN yields a quiet half NaN preserving the sign (payload is not kept);
// ±0 keeps its sign. Every finite half round-trips exactly through
// jc_f16_to_f32. No errors; pure bit conversion, no host-endian assumptions.
[[nodiscard]] inline std::uint16_t jc_f32_to_f16(float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000u);
    const std::uint32_t f32_exponent = (bits >> 23) & 0xffu;
    const std::uint32_t f32_mantissa = bits & 0x7fffffu;

    // Infinity and NaN: keep the sign; NaN becomes a quiet half NaN.
    if (f32_exponent == 0xffu) {
        return static_cast<std::uint16_t>(sign | (f32_mantissa != 0u ? 0x7e00u : 0x7c00u));
    }
    // f32 subnormals are far below the half range and round to zero.
    if (f32_exponent == 0u) {
        return sign;
    }

    // Significant with the implicit bit at bit 23, and the half exponent.
    const std::uint32_t significant = f32_mantissa | 0x800000u;
    std::int32_t exponent = static_cast<std::int32_t>(f32_exponent) - 127 + 15;

    if (exponent >= 1) {
        // Magnitudes at or above 2^16 overflow the half range outright.
        if (exponent >= 31) {
            return static_cast<std::uint16_t>(sign | 0x7c00u);
        }
        // Normal half: keep 10 mantissa bits, round to nearest even.
        std::uint32_t mantissa = significant >> 13; // [0x400, 0x7ff], implicit bit included
        const std::uint32_t guard = (significant >> 12) & 1u;
        const std::uint32_t sticky = (significant & 0x0fffu) != 0u;
        if (guard != 0u && (sticky || (mantissa & 1u) != 0u)) {
            ++mantissa;
        }
        if (mantissa == 0x800u) { // carry into the next exponent
            ++exponent;
            if (exponent >= 31) {
                return static_cast<std::uint16_t>(sign | 0x7c00u); // overflow to ±inf
            }
            mantissa = 0x400u; // 1.0 at the new exponent
        }
        return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exponent) << 10) |
                                          (mantissa & 0x3ffu));
    }

    // Subnormal half (or zero): round to a multiple of 2^-24.
    if (exponent < -10) {
        return sign; // below the smallest roundable magnitude
    }
    const std::uint32_t shift = static_cast<std::uint32_t>(14 - exponent);
    std::uint32_t mantissa = significant >> shift;
    const std::uint32_t rest = significant & ((1u << shift) - 1u);
    const std::uint32_t midpoint = 1u << (shift - 1);
    if (rest > midpoint || (rest == midpoint && (mantissa & 1u) != 0u)) {
        ++mantissa;
    }
    // mantissa may reach 0x400, which is exactly the smallest normal half
    // (2^-14); the bit pattern is continuous across that boundary.
    return static_cast<std::uint16_t>(sign | mantissa);
}

// --- One parsed key (docs section 3.2) ----------------------------------------

struct AnimationRotationKey {
    float time = 0.0f;
    // Quaternion components x, y, z, w in stored order.
    std::array<float, 4> quaternion{{0.0f, 0.0f, 0.0f, 0.0f}};
};

struct AnimationTranslationKey {
    float time = 0.0f;
    // Translation components x, y, z in stored order.
    std::array<float, 3> translation{{0.0f, 0.0f, 0.0f}};
};

// --- One parsed track (docs section 3.2) --------------------------------------

struct AnimationTrack {
    // Track (bone) name as shipped, verbatim; the second name copy must
    // equal it. Attachment-bone names are preserved, never coerced.
    std::string name;
    // Rotation keys, stable-sorted by time (wrapped time-zero keys move to
    // the front; equal-time keys keep their file order).
    std::vector<AnimationRotationKey> rotations;
    // Translation keys, stable-sorted by time. Time-zero keys are the local
    // bind translations (docs section 3.2).
    std::vector<AnimationTranslationKey> translations;
};

// --- One parsed ANIM v2 record ------------------------------------------------

struct AnimationClip {
    // Raw header word at +0x08. Unused by the format evidence (two shipped
    // clips contain ≈±0.033333); preserved bit-for-bit, never interpreted.
    float unknown_08 = 0.0f;
    // Clip duration in seconds; the last key time is the loop duration.
    float duration = 0.0f;
    std::vector<AnimationTrack> tracks;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete ANIM v2 entry. Inputs: the entry bytes and an optional
// `source` label for errors (defaults to "ANIM"; callers pass the SARC entry
// name or record id). Outputs: AnimationClip with the duration, every track
// name and both key channels preserved and stable-sorted by time. Errors
// (malformed): bad magic, unsupported version (big-endian duplicates fail
// here), an implausible track/key/name count, truncated names, keys or
// separators, disagreeing track name copies, non-zero u16 separators,
// non-finite key values or trailing bytes that are not zero padding.
// Provenance: decoded. Testable from byte vectors; no file I/O.
[[nodiscard]] JCResult<AnimationClip> jc_parse_anim_clip(std::span<const std::uint8_t> bytes,
                                                         std::string_view source = "ANIM");

} // namespace just_godot
