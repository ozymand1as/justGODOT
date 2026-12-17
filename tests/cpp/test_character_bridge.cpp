// Character bridge seam tests: synthetic SKL/ANIM byte fixtures only, so the
// suite is CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md sections 3.1/3.2 (same builders as the reader
// tests). The Godot-facing JCCharacterBridge resource mapping is covered by
// the headless extension smoke test.
#include "extension/character_bridge.hpp"

#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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

void append_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}

// Key floats are IEEE-754 binary16 (docs section 3.2); the reader exposes the
// exact conversion, so fixtures write through jc_f32_to_f16.
void append_f16(Bytes &out, float value) {
    append_u16(out, jc_f32_to_f16(value));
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

// --- SKL v1 fixture builder (docs section 3.1) --------------------------------

struct SklFixtureBone {
    std::string name;
    std::int32_t parent = -1;
    std::array<float, 3> bind_translation{{0.0f, 0.0f, 0.0f}};
    std::array<float, kSklInverseBindFloats> inverse_bind_matrix{};
};

Bytes make_skl(const std::vector<SklFixtureBone> &bones, std::uint32_t version = kSklVersion) {
    Bytes out;
    out.insert(out.end(), {'S', 'K', 'L'});
    append_u32(out, version);
    append_u32(out, static_cast<std::uint32_t>(bones.size()));
    for (const SklFixtureBone &bone : bones) {
        append_name(out, bone.name);
        const std::size_t payload_at = out.size();
        out.resize(payload_at + kSklPayloadBytes, 0);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &bone.bind_translation[axis], sizeof(bits));
            write_u32_at(out, payload_at + kSklBindTranslationOffset + axis * 4, bits);
        }
        write_u32_at(out, payload_at + kSklParentOffset, static_cast<std::uint32_t>(bone.parent));
        for (std::size_t element = 0; element < kSklInverseBindFloats; ++element) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &bone.inverse_bind_matrix[element], sizeof(bits));
            write_u32_at(out, payload_at + kSklInverseBindOffset + element * 4, bits);
        }
    }
    return out;
}

// A three-bone rig: root, two parented children (docs section 3.1: shipped
// rigs root at slot 0; parents reference earlier bones).
std::vector<SklFixtureBone> make_fixture_bones() {
    SklFixtureBone root;
    root.name = "root_bone";
    root.parent = -1;
    root.bind_translation = {0.0f, 0.0f, 0.0f};

    SklFixtureBone child_a;
    child_a.name = "child_a";
    child_a.parent = 0;
    child_a.bind_translation = {1.0f, 0.5f, 0.25f};

    SklFixtureBone child_b;
    child_b.name = "child_b";
    child_b.parent = 1;
    child_b.bind_translation = {-1.0f, 0.75f, 0.5f};

    return {root, child_a, child_b};
}

// Identifiable inverse-bind floats so preservation is testable (exact f32).
std::array<float, kSklInverseBindFloats> make_inverse_bind(std::size_t salt) {
    std::array<float, kSklInverseBindFloats> matrix{};
    for (std::size_t element = 0; element < matrix.size(); ++element) {
        matrix[element] = static_cast<float>(element + 1 + salt) * 0.25f;
    }
    return matrix;
}

// --- ANIM v2 fixture builder (docs section 3.2) --------------------------------

struct AnimFixtureRotationKey {
    std::array<float, 4> quaternion{{0.0f, 0.0f, 0.0f, 1.0f}}; // qx, qy, qz, qw
    float time = 0.0f;
};

struct AnimFixtureTranslationKey {
    std::array<float, 3> translation{{0.0f, 0.0f, 0.0f}}; // x, y, z
    float time = 0.0f;
};

struct AnimFixtureTrack {
    std::string name;
    std::vector<AnimFixtureRotationKey> rotations;
    std::vector<AnimFixtureTranslationKey> translations;
    // When set, the duplicated name copy differs (malformed-input mutation).
    std::string duplicate_name_override;
};

Bytes make_anim(const std::vector<AnimFixtureTrack> &tracks, float duration,
                std::uint32_t version = kAnimVersion) {
    Bytes out;
    out.insert(out.end(), {'A', 'N', 'I', 'M'});
    append_u32(out, version);
    append_f32(out, 0.0f); // unknown_08 (preserved, never interpreted)
    append_f32(out, duration);
    append_u32(out, static_cast<std::uint32_t>(tracks.size()));
    for (const AnimFixtureTrack &track : tracks) {
        append_name(out, track.name);
        append_name(out, track.duplicate_name_override.empty() ? track.name
                                                               : track.duplicate_name_override);
        append_u32(out, static_cast<std::uint32_t>(track.rotations.size()));
        for (const AnimFixtureRotationKey &key : track.rotations) {
            append_f16(out, key.time);
            for (const float component : key.quaternion) {
                append_f16(out, component);
            }
        }
        append_u32(out, static_cast<std::uint32_t>(track.translations.size()));
        append_u16(out, 0); // separator before the keys
        for (const AnimFixtureTranslationKey &key : track.translations) {
            for (const float component : key.translation) {
                append_f16(out, component);
            }
            append_f16(out, key.time);
        }
        append_u16(out, 0); // separator after the keys
    }
    return out;
}

// The shared synthetic clip: one track with both channels and one
// translation-only track. All key values are exact half-precision values so
// the decoded floats pin exactly.
std::vector<AnimFixtureTrack> make_fixture_tracks() {
    AnimFixtureTrack child_a;
    child_a.name = "child_a";
    child_a.rotations = {
        {{0.0f, 0.0f, 0.0f, 1.0f}, 0.0f}, // identity at t=0
        {{0.0f, 0.5f, 0.0f, 0.5f}, 0.5f}, // exact-half quaternion at t=0.5
    };
    child_a.translations = {
        {{1.0f, 0.5f, 0.25f}, 0.0f}, // the local bind translation at t=0
        {{-1.0f, 0.75f, 0.5f}, 1.0f},
    };

    AnimFixtureTrack child_b;
    child_b.name = "child_b";
    child_b.translations = {{{0.0f, 0.0f, 0.0f}, 0.0f}};

    return {child_a, child_b};
}

} // namespace

// --- Skeleton mapping ---------------------------------------------------------

TEST_CASE("jc_character_skeleton maps a synthetic SKL record onto the intermediate") {
    const std::vector<SklFixtureBone> bones = make_fixture_bones();
    std::vector<SklFixtureBone> with_matrices = bones;
    with_matrices[1].inverse_bind_matrix = make_inverse_bind(0);
    with_matrices[2].inverse_bind_matrix = make_inverse_bind(100);
    const Bytes bytes = make_skl(with_matrices);

    const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes);
    REQUIRE(parsed.has_value());
    const JCCharacterSkeleton &skeleton = parsed.value();
    CHECK(skeleton.provenance == JCProvenance::decoded);
    REQUIRE(skeleton.bones.size() == 3);

    CHECK(skeleton.bones[0].name == "root_bone");
    CHECK(skeleton.bones[0].parent == -1);
    CHECK(skeleton.bones[0].bind_translation[0] == 0.0f);
    CHECK(skeleton.bones[0].bind_translation[1] == 0.0f);
    CHECK(skeleton.bones[0].bind_translation[2] == 0.0f);

    CHECK(skeleton.bones[1].name == "child_a");
    CHECK(skeleton.bones[1].parent == 0);
    CHECK(skeleton.bones[1].bind_translation[0] == 1.0f);
    CHECK(skeleton.bones[1].bind_translation[1] == 0.5f);
    CHECK(skeleton.bones[1].bind_translation[2] == 0.25f);
    // The inverse-bind matrix is preserved verbatim in stored order.
    CHECK(skeleton.bones[1].inverse_bind_matrix == make_inverse_bind(0));

    CHECK(skeleton.bones[2].name == "child_b");
    CHECK(skeleton.bones[2].parent == 1);
    CHECK(skeleton.bones[2].bind_translation[0] == -1.0f);
    CHECK(skeleton.bones[2].bind_translation[1] == 0.75f);
    CHECK(skeleton.bones[2].bind_translation[2] == 0.5f);
    CHECK(skeleton.bones[2].inverse_bind_matrix == make_inverse_bind(100));
}

TEST_CASE("jc_character_skeleton rejects bone names a Skeleton3D cannot represent") {
    // Empty name: the SKL reader itself rejects it before the seam's
    // Skeleton3D name rule applies (implausible bone name length).
    {
        SklFixtureBone bone;
        bone.name = "";
        const Bytes bytes = make_skl({bone});
        const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("bone name length") != std::string::npos);
    }
    // Name containing ':' (would corrupt the ":bone" track path convention).
    {
        SklFixtureBone bone;
        bone.name = "bad:name";
        const Bytes bytes = make_skl({bone});
        const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::invalid_argument);
        CHECK(parsed.error().reason.find("':' or '/'") != std::string::npos);
    }
    // Duplicate names (shipped rigs carry unique names, docs section 3.1).
    {
        SklFixtureBone first;
        first.name = "dup";
        first.parent = -1;
        SklFixtureBone second;
        second.name = "dup";
        second.parent = 0;
        const Bytes bytes = make_skl({first, second});
        const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes, "rig.skl");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::invalid_argument);
        CHECK(parsed.error().source == "rig.skl");
        CHECK(parsed.error().offset == 0);
        CHECK(parsed.error().reason.find("duplicate bone name") != std::string::npos);
    }
}

// --- Animation mapping ----------------------------------------------------------

TEST_CASE("jc_character_animation maps a synthetic ANIM clip onto the intermediate") {
    const Bytes bytes = make_anim(make_fixture_tracks(), 1.0f);

    const JCResult<JCCharacterAnimation> parsed = jc_character_animation(bytes);
    REQUIRE(parsed.has_value());
    const JCCharacterAnimation &animation = parsed.value();
    CHECK(animation.provenance == JCProvenance::decoded);
    CHECK(animation.duration == 1.0f);
    REQUIRE(animation.tracks.size() == 2);

    CHECK(animation.tracks[0].name == "child_a");
    CHECK(animation.tracks[0].path == ":child_a");
    REQUIRE(animation.tracks[0].rotations.size() == 2);
    CHECK(animation.tracks[0].rotations[0].time == 0.0f);
    CHECK(animation.tracks[0].rotations[0].quaternion ==
          std::array<float, 4>{{0.0f, 0.0f, 0.0f, 1.0f}});
    CHECK(animation.tracks[0].rotations[1].time == 0.5f);
    CHECK(animation.tracks[0].rotations[1].quaternion ==
          std::array<float, 4>{{0.0f, 0.5f, 0.0f, 0.5f}});
    REQUIRE(animation.tracks[0].translations.size() == 2);
    CHECK(animation.tracks[0].translations[0].time == 0.0f);
    CHECK(animation.tracks[0].translations[0].translation ==
          std::array<float, 3>{{1.0f, 0.5f, 0.25f}});
    CHECK(animation.tracks[0].translations[1].time == 1.0f);
    CHECK(animation.tracks[0].translations[1].translation ==
          std::array<float, 3>{{-1.0f, 0.75f, 0.5f}});

    CHECK(animation.tracks[1].name == "child_b");
    CHECK(animation.tracks[1].path == ":child_b");
    CHECK(animation.tracks[1].rotations.empty());
    REQUIRE(animation.tracks[1].translations.size() == 1);
    CHECK(animation.tracks[1].translations[0].time == 0.0f);
}

TEST_CASE("jc_character_animation keeps the reader's stable key order") {
    // A wrapped time-zero key stored last is stable-sorted to the front by
    // the reader (docs section 3.2); the seam must preserve that order.
    AnimFixtureTrack track;
    track.name = "child_a";
    track.translations = {
        {{0.0f, 0.0f, 1.0f}, 1.0f},  // animated key first
        {{1.0f, 0.5f, 0.25f}, 0.0f}, // wrapped bind key last in the file
    };
    const Bytes bytes = make_anim({track}, 1.0f);

    const JCResult<JCCharacterAnimation> parsed = jc_character_animation(bytes);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed.value().tracks.size() == 1);
    const auto &keys = parsed.value().tracks[0].translations;
    REQUIRE(keys.size() == 2);
    CHECK(keys[0].time == 0.0f);
    CHECK(keys[0].translation == std::array<float, 3>{{1.0f, 0.5f, 0.25f}});
    CHECK(keys[1].time == 1.0f);
}

// --- Malformed inputs -----------------------------------------------------------

TEST_CASE("jc_character_skeleton rejects malformed records with structured errors") {
    // Bad magic.
    {
        Bytes bytes = make_skl(make_fixture_bones());
        bytes[0] = 'X';
        const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes, "rig.skl");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().source == "rig.skl");
        CHECK(parsed.error().offset == 0);
        CHECK(!parsed.error().format().empty());
    }
    // Truncated bone payload.
    {
        Bytes bytes = make_skl(make_fixture_bones());
        bytes.resize(bytes.size() - 16);
        const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
    }
    // Parent index that does not reference an earlier bone.
    {
        std::vector<SklFixtureBone> bones = make_fixture_bones();
        bones[1].parent = 2;
        const Bytes bytes = make_skl(bones);
        const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(bytes);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("earlier bone") != std::string::npos);
    }
}

TEST_CASE("jc_character_animation rejects malformed records with structured errors") {
    // Bad magic.
    {
        Bytes bytes = make_anim(make_fixture_tracks(), 1.0f);
        bytes[0] = 'X';
        const JCResult<JCCharacterAnimation> parsed = jc_character_animation(bytes, "clip.sob");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().source == "clip.sob");
    }
    // Truncated key body.
    {
        Bytes bytes = make_anim(make_fixture_tracks(), 1.0f);
        bytes.resize(bytes.size() - 8);
        const JCResult<JCCharacterAnimation> parsed = jc_character_animation(bytes);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
    }
    // Disagreeing track name copies.
    {
        std::vector<AnimFixtureTrack> tracks = make_fixture_tracks();
        tracks[0].duplicate_name_override = "other";
        const Bytes bytes = make_anim(tracks, 1.0f);
        const JCResult<JCCharacterAnimation> parsed = jc_character_animation(bytes);
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        CHECK(parsed.error().reason.find("copies disagree") != std::string::npos);
    }
}

// --- Determinism ------------------------------------------------------------------

TEST_CASE("identical SKL/ANIM bytes produce an identical intermediate structure") {
    const Bytes skl = make_skl(make_fixture_bones());
    const Bytes anim = make_anim(make_fixture_tracks(), 1.0f);

    const JCResult<JCCharacterSkeleton> first = jc_character_skeleton(skl);
    const JCResult<JCCharacterSkeleton> second = jc_character_skeleton(skl);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE(first.value().bones.size() == second.value().bones.size());
    for (std::size_t index = 0; index < first.value().bones.size(); ++index) {
        CHECK(first.value().bones[index].name == second.value().bones[index].name);
        CHECK(first.value().bones[index].parent == second.value().bones[index].parent);
        CHECK(first.value().bones[index].bind_translation ==
              second.value().bones[index].bind_translation);
        CHECK(first.value().bones[index].inverse_bind_matrix ==
              second.value().bones[index].inverse_bind_matrix);
    }

    const JCResult<JCCharacterAnimation> first_anim = jc_character_animation(anim);
    const JCResult<JCCharacterAnimation> second_anim = jc_character_animation(anim);
    REQUIRE(first_anim.has_value());
    REQUIRE(second_anim.has_value());
    CHECK(first_anim.value().duration == second_anim.value().duration);
    REQUIRE(first_anim.value().tracks.size() == second_anim.value().tracks.size());
    for (std::size_t index = 0; index < first_anim.value().tracks.size(); ++index) {
        CHECK(first_anim.value().tracks[index].name == second_anim.value().tracks[index].name);
        CHECK(first_anim.value().tracks[index].path == second_anim.value().tracks[index].path);
        REQUIRE(first_anim.value().tracks[index].rotations.size() ==
                second_anim.value().tracks[index].rotations.size());
        for (std::size_t key = 0; key < first_anim.value().tracks[index].rotations.size(); ++key) {
            CHECK(first_anim.value().tracks[index].rotations[key].time ==
                  second_anim.value().tracks[index].rotations[key].time);
            CHECK(first_anim.value().tracks[index].rotations[key].quaternion ==
                  second_anim.value().tracks[index].rotations[key].quaternion);
        }
    }
}
