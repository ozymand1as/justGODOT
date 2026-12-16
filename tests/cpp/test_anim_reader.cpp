// ANIM v2 animation reader tests: synthetic byte fixtures only, so the suite
// is CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md section 3.2 (ANIM v2), including the IEEE-754
// half-precision key floats. The optional corpus check is an opt-in TEST_CASE
// at the bottom that skips itself when JC_GAME_ROOT is unset; it reads the
// installation read-only and commits nothing.
#include "archive/archive_reader.hpp"
#include "assets/anim_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <array>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) -------------------------

void append_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

void append_u32(Bytes &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
}

void append_f32_bits(Bytes &out, std::uint32_t bits) {
    append_u32(out, bits);
}

void append_f16_bits(Bytes &out, std::uint16_t bits) {
    append_u16(out, bits);
}

void append_name(Bytes &out, std::string_view name) {
    append_u32(out, static_cast<std::uint32_t>(name.size()));
    out.insert(out.end(), name.begin(), name.end());
}

// Writes raw bits at an absolute offset, extending the record with zeros.
void write_u32_at(Bytes &out, std::size_t at, std::uint32_t value) {
    if (out.size() < at + 4) {
        out.resize(at + 4, 0);
    }
    out[at + 0] = static_cast<std::uint8_t>(value & 0xffu);
    out[at + 1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    out[at + 2] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
    out[at + 3] = static_cast<std::uint8_t>((value >> 24) & 0xffu);
}

void write_u16_at(Bytes &out, std::size_t at, std::uint16_t value) {
    if (out.size() < at + 2) {
        out.resize(at + 2, 0);
    }
    out[at] = static_cast<std::uint8_t>(value & 0xffu);
    out[at + 1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
}

// --- exact IEEE-754 half-precision pins (docs section 3.2) ---------------------

constexpr std::uint16_t kHalfZero = 0x0000;              // +0
constexpr std::uint16_t kHalfNegZero = 0x8000;           // -0
constexpr std::uint16_t kHalfHalf = 0x3800;              // 0.5
constexpr std::uint16_t kHalfNegHalf = 0xB800;           // -0.5
constexpr std::uint16_t kHalfOne = 0x3C00;               // 1
constexpr std::uint16_t kHalfNegOne = 0xBC00;            // -1
constexpr std::uint16_t kHalfTwo = 0x4000;               // 2
constexpr std::uint16_t kHalfPoint75 = 0x3A00;           // 0.75
constexpr std::uint16_t kHalfPoint15625 = 0x3100;        // 0.15625
constexpr std::uint16_t kHalfThirty3rd = 0x2844;         // 0.0333251953125 (~1/30)
constexpr std::uint16_t kHalfNegThirty3rd = 0xA844;      // -0.0333251953125
constexpr std::uint16_t kHalfSmallestSubnormal = 0x0001; // 2^-24
constexpr std::uint16_t kHalfLargestSubnormal = 0x03FF;  // 1023 * 2^-24
constexpr std::uint16_t kHalfMaxFinite = 0x7BFF;         // 65504
constexpr std::uint16_t kHalfInf = 0x7C00;               // +inf
constexpr std::uint16_t kHalfNegInf = 0xFC00;            // -inf
constexpr std::uint16_t kHalfNaN = 0x7E00;               // quiet NaN

// --- clip fixture builder ------------------------------------------------------

struct AnimRotKeyFixture {
    std::uint16_t time = 0;
    std::array<std::uint16_t, 4> quaternion{{0, 0, 0, 0}}; // qx, qy, qz, qw
};

struct AnimTransKeyFixture {
    std::array<std::uint16_t, 3> translation{{0, 0, 0}}; // x, y, z
    std::uint16_t time = 0;
};

struct AnimTrackFixture {
    std::string name;
    std::vector<AnimRotKeyFixture> rotations;
    std::vector<AnimTransKeyFixture> translations;
};

// Offsets inside one single-track record, for malformed-input mutation.
struct AnimLayout {
    std::size_t duplicate_name_at = 0;
    std::size_t rotation_count_at = 0;
    std::size_t rotation_keys_at = 0;
    std::size_t translation_count_at = 0;
    std::size_t leading_separator_at = 0;
    std::size_t translation_keys_at = 0;
    std::size_t trailing_separator_at = 0;
    std::size_t end = 0;
};

Bytes make_anim(const std::vector<AnimTrackFixture> &tracks, float duration,
                std::uint32_t unknown_08_bits = 0, std::size_t trailing_zeros = 2,
                std::uint32_t version = kAnimVersion,
                std::optional<std::uint32_t> track_count_override = std::nullopt,
                AnimLayout *layout = nullptr) {
    Bytes out;
    out.insert(out.end(), {'A', 'N', 'I', 'M'});
    append_u32(out, version);
    append_f32_bits(out, unknown_08_bits);
    append_f32_bits(out, std::bit_cast<std::uint32_t>(duration));
    append_u32(out, track_count_override.value_or(static_cast<std::uint32_t>(tracks.size())));
    for (std::size_t index = 0; index < tracks.size(); ++index) {
        const AnimTrackFixture &track = tracks[index];
        AnimLayout *spot = (layout != nullptr && index == 0) ? layout : nullptr;
        append_name(out, track.name);
        if (spot != nullptr) {
            spot->duplicate_name_at = out.size();
        }
        append_name(out, track.name);
        if (spot != nullptr) {
            spot->rotation_count_at = out.size();
        }
        append_u32(out, static_cast<std::uint32_t>(track.rotations.size()));
        if (spot != nullptr) {
            spot->rotation_keys_at = out.size();
        }
        for (const AnimRotKeyFixture &key : track.rotations) {
            append_f16_bits(out, key.time);
            for (const std::uint16_t component : key.quaternion) {
                append_f16_bits(out, component);
            }
        }
        if (spot != nullptr) {
            spot->translation_count_at = out.size();
        }
        append_u32(out, static_cast<std::uint32_t>(track.translations.size()));
        if (spot != nullptr) {
            spot->leading_separator_at = out.size();
        }
        append_u16(out, 0);
        if (spot != nullptr) {
            spot->translation_keys_at = out.size();
        }
        for (const AnimTransKeyFixture &key : track.translations) {
            for (const std::uint16_t component : key.translation) {
                append_f16_bits(out, component);
            }
            append_f16_bits(out, key.time);
        }
        if (spot != nullptr) {
            spot->trailing_separator_at = out.size();
        }
        append_u16(out, 0);
        if (spot != nullptr) {
            spot->end = out.size();
        }
    }
    out.insert(out.end(), trailing_zeros, 0);
    return out;
}

// A minimal valid single-track record for mutation tests.
Bytes make_one_track(AnimLayout &layout, std::size_t trailing_zeros = 2) {
    AnimTrackFixture track;
    track.name = "pelvis";
    track.rotations.push_back({kHalfOne, {0, 0, 0, kHalfOne}});
    track.translations.push_back({{0, kHalfPoint15625, 0}, kHalfHalf});
    return make_anim({track}, 1.0f, 0, trailing_zeros, kAnimVersion, std::nullopt, &layout);
}

} // namespace

// --- f16 <-> f32 converter pins (docs section 3.2) ------------------------------

TEST_CASE("f16 to f32 converts exact values", "[anim][f16]") {
    SECTION("zeros and signed zeros") {
        REQUIRE(jc_f16_to_f32(kHalfZero) == 0.0f);
        REQUIRE(!std::signbit(jc_f16_to_f32(kHalfZero)));
        REQUIRE(jc_f16_to_f32(kHalfNegZero) == 0.0f);
        REQUIRE(std::signbit(jc_f16_to_f32(kHalfNegZero)));
    }

    SECTION("normals") {
        REQUIRE(jc_f16_to_f32(kHalfOne) == 1.0f);
        REQUIRE(jc_f16_to_f32(kHalfNegOne) == -1.0f);
        REQUIRE(jc_f16_to_f32(kHalfTwo) == 2.0f);
        REQUIRE(jc_f16_to_f32(kHalfHalf) == 0.5f);
        REQUIRE(jc_f16_to_f32(kHalfNegHalf) == -0.5f);
        REQUIRE(jc_f16_to_f32(kHalfPoint75) == 0.75f);
        REQUIRE(jc_f16_to_f32(kHalfPoint15625) == 0.15625f);
        REQUIRE(jc_f16_to_f32(kHalfNegHalf) == -0.5f);
        REQUIRE(jc_f16_to_f32(0x4E00) == 24.0f); // exponent 19, mantissa 0.5
    }

    SECTION("shipped-ish one-third-thirtieth values") {
        REQUIRE(jc_f16_to_f32(kHalfThirty3rd) == 0.0333251953125f);
        REQUIRE(jc_f16_to_f32(kHalfNegThirty3rd) == -0.0333251953125f);
    }

    SECTION("subnormals") {
        REQUIRE(jc_f16_to_f32(kHalfSmallestSubnormal) == 5.960464477539063e-08f); // 2^-24
        REQUIRE(jc_f16_to_f32(kHalfLargestSubnormal) == 6.097555160522461e-05f);  // 1023 * 2^-24
        REQUIRE(jc_f16_to_f32(0x0200) == 3.0517578125e-05f);                      // 2^-15
        REQUIRE(jc_f16_to_f32(0x8001) == -5.960464477539063e-08f); // negative subnormal
    }

    SECTION("infinities and NaN") {
        REQUIRE(std::isinf(jc_f16_to_f32(kHalfInf)));
        REQUIRE(jc_f16_to_f32(kHalfInf) > 0.0f);
        REQUIRE(std::isinf(jc_f16_to_f32(kHalfNegInf)));
        REQUIRE(jc_f16_to_f32(kHalfNegInf) < 0.0f);
        REQUIRE(std::isnan(jc_f16_to_f32(kHalfNaN)));
        REQUIRE(std::isnan(jc_f16_to_f32(0x7FFF)));
        REQUIRE(std::isnan(jc_f16_to_f32(0xFE00)));
        REQUIRE(std::signbit(jc_f16_to_f32(0xFE00)));
        REQUIRE(jc_f16_to_f32(kHalfMaxFinite) == 65504.0f);
    }
}

TEST_CASE("f32 to f16 converts with round-to-nearest-even", "[anim][f16]") {
    SECTION("zeros, normals and the half maximum") {
        REQUIRE(jc_f32_to_f16(0.0f) == kHalfZero);
        REQUIRE(jc_f32_to_f16(-0.0f) == kHalfNegZero);
        REQUIRE(jc_f32_to_f16(1.0f) == kHalfOne);
        REQUIRE(jc_f32_to_f16(-1.0f) == kHalfNegOne);
        REQUIRE(jc_f32_to_f16(2.0f) == kHalfTwo);
        REQUIRE(jc_f32_to_f16(0.5f) == kHalfHalf);
        REQUIRE(jc_f32_to_f16(1.5f) == 0x3E00);
        REQUIRE(jc_f32_to_f16(0.75f) == kHalfPoint75);
        REQUIRE(jc_f32_to_f16(0.15625f) == kHalfPoint15625);
        REQUIRE(jc_f32_to_f16(65504.0f) == kHalfMaxFinite);
    }

    SECTION("shipped-ish one-third-thirtieth values") {
        REQUIRE(jc_f32_to_f16(1.0f / 30.0f) == kHalfThirty3rd);
        REQUIRE(jc_f32_to_f16(-1.0f / 30.0f) == kHalfNegThirty3rd);
        REQUIRE(jc_f32_to_f16(0.1f) == 0x2E66); // 0.0999755859375
    }

    SECTION("overflow yields infinity") {
        REQUIRE(jc_f32_to_f16(65520.0f) == kHalfInf); // exact tie, even inf wins
        REQUIRE(jc_f32_to_f16(70000.0f) == kHalfInf);
        REQUIRE(jc_f32_to_f16(65519.0f) == kHalfMaxFinite);
        REQUIRE(jc_f32_to_f16(-70000.0f) == kHalfNegInf);
    }

    SECTION("subnormal boundaries round to nearest even") {
        REQUIRE(jc_f32_to_f16(std::ldexp(1.0f, -24)) == kHalfSmallestSubnormal);
        REQUIRE(jc_f32_to_f16(std::ldexp(1.0f, -25)) == kHalfZero); // tie -> even zero
        REQUIRE(jc_f32_to_f16(-std::ldexp(1.0f, -25)) == kHalfNegZero);
        REQUIRE(jc_f32_to_f16(std::ldexp(3.0f, -26)) == kHalfSmallestSubnormal);
        REQUIRE(jc_f32_to_f16(std::ldexp(1.0f, -40)) == kHalfZero); // far below range
        REQUIRE(jc_f32_to_f16(1e-40f) == kHalfZero);                // f32 subnormal -> zero
        REQUIRE(jc_f32_to_f16(-1e-40f) == kHalfNegZero);
    }

    SECTION("infinities and NaN") {
        REQUIRE(jc_f32_to_f16(std::numeric_limits<float>::infinity()) == kHalfInf);
        REQUIRE(jc_f32_to_f16(-std::numeric_limits<float>::infinity()) == kHalfNegInf);
        REQUIRE(jc_f32_to_f16(std::numeric_limits<float>::quiet_NaN()) == kHalfNaN);
        REQUIRE(jc_f32_to_f16(-std::numeric_limits<float>::quiet_NaN()) == 0xFE00);
    }
}

TEST_CASE("f16 and f32 round-trip across the whole half range", "[anim][f16]") {
    // Every finite, subnormal and infinite half round-trips exactly. NaN
    // halves collapse to the quiet NaN 0x7E00 (payload is not preserved).
    for (std::uint32_t bits = 0; bits <= 0xffffu; ++bits) {
        const auto half = static_cast<std::uint16_t>(bits);
        const std::uint32_t exponent = (half >> 10) & 0x1fu;
        const std::uint32_t mantissa = half & 0x3ffu;
        const float value = jc_f16_to_f32(half);
        CAPTURE(static_cast<std::uint32_t>(half));
        if (exponent == 31u && mantissa != 0u) {
            REQUIRE(std::isnan(value));
            REQUIRE(jc_f32_to_f16(value) == static_cast<std::uint16_t>((half & 0x8000u) | 0x7e00u));
        } else {
            REQUIRE(jc_f32_to_f16(value) == half);
        }
    }
}

// --- Header validation (docs section 3.2) ---------------------------------------

TEST_CASE("ANIM rejects a truncated header", "[anim]") {
    AnimLayout layout;
    const Bytes valid = make_one_track(layout);
    for (std::size_t size = 0; size < kAnimHeaderBytes; ++size) {
        CAPTURE(size);
        const Bytes truncated(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(size));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == size);
    }
}

TEST_CASE("ANIM rejects bad magic", "[anim]") {
    AnimLayout layout;
    Bytes wrong = make_one_track(layout);
    wrong[0] = 'X';
    auto result = jc_parse_anim_clip(wrong);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().offset == 0);
}

TEST_CASE("ANIM rejects unsupported version", "[anim]") {
    for (const std::uint32_t version :
         {std::uint32_t{0}, std::uint32_t{1}, std::uint32_t{3}, std::uint32_t{0xffffffffu}}) {
        CAPTURE(version);
        auto result = jc_parse_anim_clip(make_anim({}, 1.0f, 0, 2, version));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 4);
        REQUIRE(result.error().reason.find("version") != std::string::npos);
    }
}

TEST_CASE("ANIM big-endian duplicate fails version validation", "[anim]") {
    // A big-endian v2 record stores the version word as 00 00 00 02; read
    // little-endian it is 0x02000000, which must fail version validation.
    AnimLayout layout;
    Bytes big_endian = make_one_track(layout);
    // Bytes 00 00 00 02 at +0x04: the big-endian spelling of version 2.
    write_u32_at(big_endian, 4, 0x02000000u);
    auto result = jc_parse_anim_clip(big_endian);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().offset == 4);
}

TEST_CASE("ANIM rejects implausible track count", "[anim]") {
    SECTION("zero tracks") {
        auto result = jc_parse_anim_clip(make_anim({}, 1.0f));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 16);
    }

    SECTION("above the cap") {
        AnimLayout layout;
        Bytes record = make_one_track(layout);
        write_u32_at(record, 16, kAnimMaxTracks + 1);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 16);
        REQUIRE(result.error().reason.find("implausible track count") != std::string::npos);
    }

    SECTION("count exceeds the remaining record bytes") {
        // Bound before allocation: one track cannot back 1000 tracks.
        AnimLayout layout;
        Bytes record = make_one_track(layout);
        write_u32_at(record, 16, 1000);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == 16);
        REQUIRE(result.error().reason.find("exceeds the remaining record bytes") !=
                std::string::npos);
    }
}

TEST_CASE("ANIM rejects implausible duration", "[anim]") {
    AnimLayout layout;
    Bytes record = make_one_track(layout);
    write_u32_at(record, 12, std::bit_cast<std::uint32_t>(-1.0f));
    auto result = jc_parse_anim_clip(record);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().offset == 12);

    write_u32_at(record, 12, std::bit_cast<std::uint32_t>(std::numeric_limits<float>::quiet_NaN()));
    result = jc_parse_anim_clip(record);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
}

// --- Preservation (docs section 3.2; plan section 13.1) --------------------------

TEST_CASE("ANIM preserves unknown_08 and duration raw", "[anim]") {
    const float thirtieth = 1.0f / 30.0f;
    AnimTrackFixture track;
    track.name = "pelvis";
    track.rotations.push_back({kHalfZero, {0, 0, 0, kHalfOne}});

    SECTION("±0.033333-style unknown_08 values are preserved, not interpreted") {
        auto positive =
            jc_parse_anim_clip(make_anim({track}, 1.0f, std::bit_cast<std::uint32_t>(thirtieth)));
        REQUIRE(positive.has_value());
        REQUIRE(std::bit_cast<std::uint32_t>(positive.value().unknown_08) ==
                std::bit_cast<std::uint32_t>(thirtieth));

        auto negative =
            jc_parse_anim_clip(make_anim({track}, 1.0f, std::bit_cast<std::uint32_t>(-thirtieth)));
        REQUIRE(negative.has_value());
        REQUIRE(std::bit_cast<std::uint32_t>(negative.value().unknown_08) ==
                std::bit_cast<std::uint32_t>(-thirtieth));
    }

    SECTION("a NaN unknown_08 is preserved without interpretation") {
        const std::uint32_t nan_bits = 0x7fc00000u;
        auto result = jc_parse_anim_clip(make_anim({track}, 1.0f, nan_bits));
        REQUIRE(result.has_value());
        REQUIRE(std::isnan(result.value().unknown_08));
        REQUIRE(std::bit_cast<std::uint32_t>(result.value().unknown_08) == nan_bits);
    }

    SECTION("duration is preserved exactly") {
        auto result = jc_parse_anim_clip(make_anim({track}, 1.2333f));
        REQUIRE(result.has_value());
        REQUIRE(result.value().duration == 1.2333f);
        REQUIRE(result.value().provenance == JCProvenance::decoded);
    }
}

// --- Valid clip parsing ----------------------------------------------------------

TEST_CASE("ANIM parses a valid clip with sorted channels", "[anim]") {
    // Two tracks; the pelvis channel carries a wrapped time-zero bind key
    // LAST in file order, exactly like shipped clips (docs section 3.2).
    AnimTrackFixture pelvis;
    pelvis.name = "pelvis";
    pelvis.rotations.push_back({kHalfHalf, {0, 0, 0, kHalfOne}});           // t=0.5
    pelvis.rotations.push_back({kHalfOne, {0, kHalfHalf, 0, kHalfHalf}});   // t=1.0
    pelvis.rotations.push_back({kHalfZero, {0, 0, 0, kHalfOne}});           // wrapped bind, last
    pelvis.translations.push_back({{0, kHalfPoint15625, 0}, kHalfPoint75}); // t=0.75
    pelvis.translations.push_back({{0, 0, 0}, kHalfZero});                  // wrapped bind, last

    AnimTrackFixture head;
    head.name = "head";
    head.rotations.push_back({kHalfZero, {0, 0, 0, kHalfOne}});

    auto result = jc_parse_anim_clip(make_anim({pelvis, head}, 1.2333f));
    REQUIRE(result.has_value());
    const AnimationClip &clip = result.value();
    REQUIRE(clip.provenance == JCProvenance::decoded);
    REQUIRE(clip.duration == 1.2333f);
    REQUIRE(clip.tracks.size() == 2);
    REQUIRE(clip.tracks[0].name == "pelvis");
    REQUIRE(clip.tracks[1].name == "head");

    SECTION("rotation keys keep their stored values after stable sort") {
        const auto &rotations = clip.tracks[0].rotations;
        REQUIRE(rotations.size() == 3);
        // Wrapped time-zero key sorted to the front.
        REQUIRE(rotations[0].time == 0.0f);
        REQUIRE(rotations[0].quaternion[3] == 1.0f);
        REQUIRE(rotations[1].time == 0.5f);
        REQUIRE(rotations[1].quaternion[0] == 0.0f);
        REQUIRE(rotations[1].quaternion[3] == 1.0f);
        REQUIRE(rotations[2].time == 1.0f);
        REQUIRE(rotations[2].quaternion[1] == 0.5f);
        REQUIRE(rotations[2].quaternion[3] == 0.5f);
    }

    SECTION("translation keys keep their stored values after stable sort") {
        const auto &translations = clip.tracks[0].translations;
        REQUIRE(translations.size() == 2);
        // Time-zero translation key is the local bind translation.
        REQUIRE(translations[0].time == 0.0f);
        REQUIRE(translations[0].translation[0] == 0.0f);
        REQUIRE(translations[0].translation[1] == 0.0f);
        REQUIRE(translations[1].time == 0.75f);
        REQUIRE(translations[1].translation[1] == 0.15625f);
    }

    SECTION("a track without translation keys still parses") {
        REQUIRE(clip.tracks[1].rotations.size() == 1);
        REQUIRE(clip.tracks[1].translations.empty());
    }
}

TEST_CASE("ANIM stable-sorts equal-time keys in file order", "[anim]") {
    AnimTrackFixture track;
    track.name = "spine_1";
    // File order: 0.5(A), 0.0(B), 0.0(C), 0.5(D). Sorted: 0.0(B), 0.0(C),
    // 0.5(A), 0.5(D) — equal times keep their file order (stable sort).
    // A/B/C/D carry distinct exact half values in qx.
    track.rotations.push_back({kHalfHalf, {kHalfHalf, 0, 0, 0}});       // A, t=0.5, qx=0.5
    track.rotations.push_back({kHalfZero, {kHalfPoint75, 0, 0, 0}});    // B, t=0.0, qx=0.75
    track.rotations.push_back({kHalfZero, {kHalfPoint15625, 0, 0, 0}}); // C, t=0.0, qx=0.15625
    track.rotations.push_back({kHalfHalf, {kHalfOne, 0, 0, 0}});        // D, t=0.5, qx=1.0
    track.translations.push_back({{kHalfHalf, 0, 0}, kHalfHalf});       // A, t=0.5
    track.translations.push_back({{kHalfPoint75, 0, 0}, kHalfZero});    // B, t=0.0
    track.translations.push_back({{kHalfPoint15625, 0, 0}, kHalfZero}); // C, t=0.0

    auto result = jc_parse_anim_clip(make_anim({track}, 1.0f));
    REQUIRE(result.has_value());
    const auto &rotations = result.value().tracks[0].rotations;
    REQUIRE(rotations.size() == 4);
    REQUIRE(rotations[0].time == 0.0f);
    REQUIRE(rotations[0].quaternion[0] == 0.75f); // B before C
    REQUIRE(rotations[1].time == 0.0f);
    REQUIRE(rotations[1].quaternion[0] == 0.15625f);
    REQUIRE(rotations[2].time == 0.5f);
    REQUIRE(rotations[2].quaternion[0] == 0.5f); // A before D
    REQUIRE(rotations[3].time == 0.5f);
    REQUIRE(rotations[3].quaternion[0] == 1.0f);

    const auto &translations = result.value().tracks[0].translations;
    REQUIRE(translations.size() == 3);
    REQUIRE(translations[0].time == 0.0f);
    REQUIRE(translations[0].translation[0] == 0.75f);
    REQUIRE(translations[1].time == 0.0f);
    REQUIRE(translations[1].translation[0] == 0.15625f);
    REQUIRE(translations[2].time == 0.5f);
    REQUIRE(translations[2].translation[0] == 0.5f);
}

TEST_CASE("ANIM accepts zero to four trailing zero padding bytes", "[anim]") {
    AnimLayout layout;
    for (std::size_t trailing = 0; trailing <= kAnimMaxTrailingBytes; ++trailing) {
        CAPTURE(trailing);
        auto result = jc_parse_anim_clip(make_one_track(layout, trailing));
        REQUIRE(result.has_value());
        REQUIRE(result.value().tracks.size() == 1);
    }
}

// --- Malformed records -----------------------------------------------------------

TEST_CASE("ANIM rejects disagreeing track name copies", "[anim]") {
    AnimLayout layout;
    Bytes record = make_one_track(layout);
    // Overwrite the duplicate name ("pelvis" -> "PELVIS").
    record[layout.duplicate_name_at + 4] = 'P';
    record[layout.duplicate_name_at + 5] = 'E';
    auto result = jc_parse_anim_clip(record);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    REQUIRE(result.error().reason.find("name copies disagree") != std::string::npos);
}

TEST_CASE("ANIM rejects implausible name lengths", "[anim]") {
    SECTION("zero-length name") {
        AnimLayout layout;
        Bytes record = make_one_track(layout);
        write_u32_at(record, kAnimHeaderBytes, 0);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().offset == kAnimHeaderBytes);
    }

    SECTION("name length above the cap") {
        AnimLayout layout;
        Bytes record = make_one_track(layout);
        write_u32_at(record, kAnimHeaderBytes, kAnimMaxNameLength + 1);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("name length overflows the record") {
        AnimLayout layout;
        Bytes record = make_one_track(layout);
        write_u32_at(record, kAnimHeaderBytes, 0xfffffff0u);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("ANIM rejects truncated records", "[anim]") {
    AnimLayout layout;
    const Bytes valid = make_one_track(layout);

    SECTION("track name is cut") {
        Bytes truncated(valid.begin(),
                        valid.begin() + static_cast<std::ptrdiff_t>(kAnimHeaderBytes + 3));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("duplicate name is cut") {
        Bytes truncated(valid.begin(),
                        valid.begin() + static_cast<std::ptrdiff_t>(layout.duplicate_name_at + 3));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("rotation key count is cut") {
        Bytes truncated(valid.begin(),
                        valid.begin() + static_cast<std::ptrdiff_t>(layout.rotation_count_at + 2));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("rotation key is cut mid-stride") {
        // One 10-byte rotation key exists; keep 5 bytes of it. The count
        // bound (before allocation) rejects the truncated record.
        Bytes truncated(valid.begin(),
                        valid.begin() + static_cast<std::ptrdiff_t>(layout.rotation_keys_at + 5));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("exceeds the remaining record bytes") !=
                std::string::npos);
    }

    SECTION("leading translation separator is cut") {
        Bytes truncated(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(
                                                           layout.leading_separator_at + 1));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("translation key is cut mid-stride") {
        // The count bound (before allocation) rejects the truncated record.
        Bytes truncated(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(
                                                           layout.translation_keys_at + 4));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("exceeds the remaining record bytes") !=
                std::string::npos);
    }

    SECTION("trailing translation separator is cut") {
        Bytes truncated(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(
                                                           layout.trailing_separator_at + 1));
        auto result = jc_parse_anim_clip(truncated);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("ANIM rejects non-zero u16 separators", "[anim]") {
    AnimLayout layout;

    SECTION("before the translation keys") {
        Bytes record = make_one_track(layout);
        write_u16_at(record, layout.leading_separator_at, 1);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("separator") != std::string::npos);
    }

    SECTION("after the translation keys") {
        Bytes record = make_one_track(layout);
        write_u16_at(record, layout.trailing_separator_at, 0x8000);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("separator") != std::string::npos);
    }
}

TEST_CASE("ANIM rejects implausible key counts", "[anim]") {
    AnimLayout layout;

    SECTION("rotation count above the cap") {
        Bytes record = make_one_track(layout);
        write_u32_at(record, layout.rotation_count_at, kAnimMaxRotationKeys + 1);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("implausible rotation key count") != std::string::npos);
    }

    SECTION("rotation count exceeds the remaining bytes") {
        // Bound before allocation: the record cannot back 1000 keys.
        Bytes record = make_one_track(layout);
        write_u32_at(record, layout.rotation_count_at, 1000);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("exceeds the remaining record bytes") !=
                std::string::npos);
    }

    SECTION("translation count above the cap") {
        Bytes record = make_one_track(layout);
        write_u32_at(record, layout.translation_count_at, kAnimMaxTranslationKeys + 1);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("implausible translation key count") !=
                std::string::npos);
    }

    SECTION("translation count exceeds the remaining bytes") {
        Bytes record = make_one_track(layout);
        write_u32_at(record, layout.translation_count_at, 1000);
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("exceeds the remaining record bytes") !=
                std::string::npos);
    }
}

TEST_CASE("ANIM rejects non-finite key values", "[anim]") {
    AnimTrackFixture track;
    track.name = "pelvis";

    SECTION("NaN rotation component") {
        auto fixture = track;
        fixture.rotations.push_back({kHalfZero, {0, kHalfNaN, 0, kHalfOne}});
        auto result = jc_parse_anim_clip(make_anim({fixture}, 1.0f));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("non-finite rotation key") != std::string::npos);
    }

    SECTION("infinite rotation time") {
        auto fixture = track;
        fixture.rotations.push_back({kHalfInf, {0, 0, 0, kHalfOne}});
        auto result = jc_parse_anim_clip(make_anim({fixture}, 1.0f));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }

    SECTION("infinite translation component") {
        auto fixture = track;
        fixture.translations.push_back({{0, kHalfInf, 0}, kHalfZero});
        auto result = jc_parse_anim_clip(make_anim({fixture}, 1.0f));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("non-finite translation key") != std::string::npos);
    }

    SECTION("NaN translation time") {
        auto fixture = track;
        fixture.translations.push_back({{0, 0, 0}, kHalfNaN});
        auto result = jc_parse_anim_clip(make_anim({fixture}, 1.0f));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
    }
}

TEST_CASE("ANIM rejects bad trailing bytes", "[anim]") {
    AnimLayout layout;

    SECTION("more than four trailing bytes") {
        auto result = jc_parse_anim_clip(make_one_track(layout, kAnimMaxTrailingBytes + 1));
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("trailing bytes") != std::string::npos);
    }

    SECTION("non-zero trailing padding") {
        Bytes record = make_one_track(layout, 2);
        record[layout.end] = 0x01;
        auto result = jc_parse_anim_clip(record);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason.find("non-zero trailing padding") != std::string::npos);
        REQUIRE(result.error().offset == layout.end);
    }
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: shipped ANIM clips parse when JC_GAME_ROOT is set", "[anim][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    // Rico locomotion clips from the shipped animation set (docs section
    // 3.4 names the same entries). Zero parse failures is the gate.
    const char *clip_names[] = {"mhstd.anim", "wk_fwd.anim", "sprnt_fwd.anim"};
    for (const char *name : clip_names) {
        CAPTURE(name);
        const std::vector<SarcMatch> matches = reader.value().find_entries(name);
        REQUIRE_FALSE(matches.empty());
        auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
        REQUIRE(payload);
        auto clip = jc_parse_anim_clip(payload.value(), matches.front().name);
        if (!clip.has_value()) {
            INFO(clip.error().format());
        }
        REQUIRE(clip.has_value());
        REQUIRE_FALSE(clip.value().tracks.empty());
        REQUIRE(std::isfinite(clip.value().duration));
        // Both channels stay stable-sorted by time (docs section 3.2).
        for (const AnimationTrack &track : clip.value().tracks) {
            for (std::size_t index = 1; index < track.rotations.size(); ++index) {
                REQUIRE(track.rotations[index - 1].time <= track.rotations[index].time);
            }
            for (std::size_t index = 1; index < track.translations.size(); ++index) {
                REQUIRE(track.translations[index - 1].time <= track.translations[index].time);
            }
        }
        INFO(name << ": " << clip.value().tracks.size() << " tracks, duration "
                  << clip.value().duration << " s");
    }
}
