// Character bridge seam tests: synthetic SKL/ANIM byte fixtures only, so the
// suite is CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md sections 3.1/3.2 (same builders as the reader
// tests). The Godot-facing JCCharacterBridge resource mapping is covered by
// the headless extension smoke test.
#include "extension/character_bridge.hpp"

#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include "runtime/anim_state.hpp"
#include "runtime/player_controller.hpp"
#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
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

// --- W3.1: skinned-mesh seam (jc_character_skinning) --------------------------

// One skinned RBMDL fixture, same §2.1/§2.2 layout as the rbm reader tests'
// make_rbm_skinned: 49-byte header, one *Skinned* material, SoA positions,
// 28-byte attribute records, the bone stream and the 21-word palette.
struct CharacterSkinnedSpec {
    // Global skeleton indices the single palette entry maps to.
    std::vector<std::uint32_t> palette = {2};
    std::array<std::array<std::uint8_t, 4>, 4> weights = {{
        {{0, 0, 255, 0}},
        {{0, 0, 255, 0}},
        {{0, 0, 255, 0}},
        {{0, 0, 255, 0}},
    }};
};

void append_u8(Bytes &out, std::uint8_t value) {
    out.push_back(value);
}

Bytes make_rbm_skinned(const CharacterSkinnedSpec &spec,
                       std::string_view name = "ShirtSkinnedBump") {
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes out;
    // Header: version u32, magic, lod, flags, unknown_11, bounds, count.
    append_u32(out, 5);
    out.insert(out.end(), {'R', 'B', 'M', 'D', 'L'});
    append_u32(out, 1); // lod
    append_u32(out, 3); // flags
    append_u32(out, 1); // unknown_11
    for (float value : {-1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f}) {
        append_f32(out, value);
    }
    append_u32(out, 1); // material_count
    append_name(out, name);
    append_name(out, "a.dds");
    append_name(out, "");
    append_name(out, "");
    append_name(out, "");
    for (int i = 0; i < 12; ++i) {
        append_f32(out, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
    }
    append_f32(out, 1.0f); // opacity
    // Skinned SoA block (family word 3), four vertices.
    append_u32(out, 3);
    append_u32(out, 4);
    for (const auto &position : std::array<std::array<float, 3>, 4>{{{{0.0f, 0.0f, 0.0f}},
                                                                     {{1.0f, 0.0f, 0.0f}},
                                                                     {{1.0f, 1.0f, 0.0f}},
                                                                     {{0.0f, 1.0f, 0.0f}}}}) {
        append_f32(out, position[0]);
        append_f32(out, position[1]);
        append_f32(out, position[2]);
    }
    append_u32(out, 4); // repeated count
    for (int i = 0; i < 4; ++i) {
        out.insert(out.end(), {255, 127, 127, 128}); // encoded normal
        out.insert(out.end(), {127, 127, 255, 128}); // tangent
        out.insert(out.end(), {127, 255, 127, 128}); // bitangent
        append_f32(out, 0.25f * static_cast<float>(i));
        append_f32(out, 0.5f); // uv0@12
        append_f32(out, 0.25f * static_cast<float>(i));
        append_f32(out, 0.5f); // uv1@20
    }
    // Bone stream: repeated count, weights + palette indices, palette block.
    append_u32(out, 4);
    for (int i = 0; i < 4; ++i) {
        for (int slot = 0; slot < 4; ++slot) {
            append_u8(out,
                      spec.weights[static_cast<std::size_t>(i)][static_cast<std::size_t>(slot)]);
        }
        for (int slot = 0; slot < 4; ++slot) {
            append_u8(out, 0); // palette_index (single-entry palette: slot 0)
        }
    }
    append_u32(out, 1); // palette flag
    append_u32(out, 4); // palette count (0 would mean the vertex count)
    append_u32(out, 0);
    for (std::size_t entry = 0; entry < 18; ++entry) {
        if (entry < spec.palette.size()) {
            append_u32(out, spec.palette[entry]);
        } else {
            append_u32(out, 0xffffffffu);
        }
    }
    // Index block + sentinel.
    append_u32(out, static_cast<std::uint32_t>(kIndices.size()));
    for (std::uint16_t index : kIndices) {
        append_u16(out, index);
    }
    append_u32(out, 0x89abcdefu);
    return out;
}

// A non-skinned Generic24 quad (docs family Interleaved24), for the skip path.
Bytes make_rbm_diffuse() {
    Bytes out;
    append_u32(out, 5);
    out.insert(out.end(), {'R', 'B', 'M', 'D', 'L'});
    append_u32(out, 1);
    append_u32(out, 3);
    append_u32(out, 1);
    for (float value : {-1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f}) {
        append_f32(out, value);
    }
    append_u32(out, 1);
    append_name(out, "Diffuse");
    append_name(out, "a.dds");
    append_name(out, "");
    append_name(out, "");
    append_name(out, "");
    for (int i = 0; i < 12; ++i) {
        append_f32(out, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
    }
    append_f32(out, 1.0f);
    append_u32(out, 3); // primitive
    append_u32(out, 4);
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
        append_f32(out, 0.0f);
        append_f32(out, 0.0f);
        out.insert(out.end(), {255, 128, 0, 0}); // encoded normal
        append_f32(out, 0.25f + 0.25f * static_cast<float>(i));
        append_f32(out, 0.5f);
    }
    append_u32(out, 0xdeadbeefu); // material tail word
    append_u32(out, 6);
    for (std::uint16_t index : {0u, 1u, 2u, 0u, 2u, 3u}) {
        append_u16(out, index);
    }
    append_u32(out, 0x89abcdefu);
    return out;
}

TEST_CASE(
    "jc_character_skinning computes the skinned intermediate from synthetic SKL + skinned RBMDL") {
    const Bytes skl = make_skl(make_fixture_bones());
    const Bytes rbm = make_rbm_skinned(CharacterSkinnedSpec{});

    const JCResult<JCCharacterSkinning> parsed = jc_character_skinning(skl, rbm, "fixture");
    REQUIRE(parsed.has_value());
    const JCCharacterSkinning &skinning = parsed.value();

    // Bone list: the skeleton record order (the rig slot order), names
    // verbatim; the Godot Skin binds resolve by these names.
    REQUIRE(skinning.bone_names.size() == 3);
    CHECK(skinning.bone_names[0] == "root_bone");
    CHECK(skinning.bone_names[1] == "child_a");
    CHECK(skinning.bone_names[2] == "child_b");

    // Inverse binds at the identity bind pose = inverse(translation-only
    // bind globals): identity for the root, negated composed bind globals
    // for the children (child_b's global = parent T(1,0.5,0.25) * own
    // T(-1,0.75,0.5) = T(0,1.25,0.75)). Column-major: m[12..14].
    REQUIRE(skinning.inverse_binds.size() == 3);
    const std::array<float, 3> expected_translation[3] = {
        {0.0f, 0.0f, 0.0f}, {-1.0f, -0.5f, -0.25f}, {-0.0f, -1.25f, -0.75f}};
    for (std::size_t bone = 0; bone < skinning.inverse_binds.size(); ++bone) {
        const std::array<float, 16> &m = skinning.inverse_binds[bone];
        CHECK(m[0] == 1.0f);
        CHECK(m[5] == 1.0f);
        CHECK(m[10] == 1.0f);
        CHECK(m[15] == 1.0f);
        CHECK(m[12] == expected_translation[bone][0]);
        CHECK(m[13] == expected_translation[bone][1]);
        CHECK(m[14] == expected_translation[bone][2]);
    }

    // One decoded surface: 4 vertices, weights normalized to sum 1 with the
    // whole weight in the palette-mapped slot (global skeleton bone 2).
    REQUIRE(skinning.surfaces.size() == 1);
    const JCCharacterSkinSurface &surface = skinning.surfaces.front();
    CHECK(surface.material_name == "ShirtSkinnedBump");
    CHECK(surface.vertex_count == 4);
    CHECK(surface.index_count == 6);
    REQUIRE(surface.influences.size() == 4);
    for (const RbmSkinInfluence &influence : surface.influences) {
        CHECK(influence.total_weight() == 255);
        CHECK(influence.bone[2] == 2);
        CHECK(influence.normalized_weight[2] == Catch::Approx(1.0f));
        float sum = 0.0f;
        for (std::size_t slot = 0; slot < 4; ++slot) {
            sum += influence.normalized_weight[slot];
        }
        CHECK(sum == Catch::Approx(1.0f));
    }

    // Skinned vertices at the identity bind pose equal the bind positions
    // (the §3.3 skin matrix is the identity for every bone at the bind pose).
    REQUIRE(surface.positions.size() == 12);
    const std::array<std::array<float, 3>, 4> kBindPositions = {
        {{{0.0f, 0.0f, 0.0f}}, {{1.0f, 0.0f, 0.0f}}, {{1.0f, 1.0f, 0.0f}}, {{0.0f, 1.0f, 0.0f}}}};
    for (std::size_t vertex = 0; vertex < 4; ++vertex) {
        CHECK(surface.positions[vertex * 3 + 0] == kBindPositions[vertex][0]);
        CHECK(surface.positions[vertex * 3 + 1] == kBindPositions[vertex][1]);
        CHECK(surface.positions[vertex * 3 + 2] == kBindPositions[vertex][2]);
    }
    // Decoded normals/uvs/indices preserved through the skinning step.
    CHECK(surface.normals.size() == 12);
    CHECK(surface.uvs.size() == 8);
    REQUIRE(surface.indices.size() == 6);
    CHECK(surface.indices[0] == 0);
    CHECK(surface.indices[1] == 1);
    CHECK(surface.indices[5] == 3);

    // No redistribution happened (every influence bone exists in the rig).
    CHECK_FALSE(skinning.remapped);
    CHECK(skinning.remap_provenance == JCProvenance::decoded);
    CHECK_FALSE(skinning.skipped);
    CHECK(skinning.skip_reason.empty());

    // The pose hash matches a pure seek at t=0 through the same rig.
    const JCResult<JcRig> rig = jc_character_rig(skl);
    REQUIRE(rig.has_value());
    const JCResult<AnimationClip> clip =
        jc_parse_anim_clip(make_anim(make_fixture_tracks(), 1.0f), "clip.sob");
    REQUIRE(clip.has_value());
    const JCResult<JCCharacterSeekSample> seek = jc_character_seek(rig.value(), clip.value(), 0.0f);
    REQUIRE(seek.has_value());
    CHECK(seek.value().pose_hash == skinning.pose_hash);
}

TEST_CASE("jc_character_skinning is deterministic across repeated parses") {
    const Bytes skl = make_skl(make_fixture_bones());
    const Bytes rbm = make_rbm_skinned(CharacterSkinnedSpec{});

    const JCResult<JCCharacterSkinning> first = jc_character_skinning(skl, rbm, "fixture");
    const JCResult<JCCharacterSkinning> second = jc_character_skinning(skl, rbm, "fixture");
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    CHECK(first.value().pose_hash == second.value().pose_hash);
    CHECK(first.value().mesh_hash == second.value().mesh_hash);
    CHECK(first.value().inverse_binds == second.value().inverse_binds);
    REQUIRE(first.value().surfaces.size() == second.value().surfaces.size());
    for (std::size_t surface = 0; surface < first.value().surfaces.size(); ++surface) {
        CHECK(first.value().surfaces[surface].mesh_hash ==
              second.value().surfaces[surface].mesh_hash);
        CHECK(first.value().surfaces[surface].positions ==
              second.value().surfaces[surface].positions);
    }
}

TEST_CASE("jc_character_skinning: structured skip for a non-skinned RBMDL and an empty payload") {
    const Bytes skl = make_skl(make_fixture_bones());
    {
        // Empty payload: no mesh requested — a skip, not an error.
        const JCResult<JCCharacterSkinning> parsed = jc_character_skinning(skl, {}, "fixture");
        REQUIRE(parsed.has_value());
        CHECK(parsed.value().skipped);
        CHECK(parsed.value().skip_reason == "no RBMDL payload provided");
        CHECK(parsed.value().surfaces.empty());
        // The skeleton-side facts stay available (pose hash, inverse binds).
        CHECK(parsed.value().inverse_binds.size() == 3);
        CHECK(parsed.value().pose_hash != 0);
    }
    {
        // A parsed RBMDL whose materials carry no skin stream: same skip.
        const JCResult<JCCharacterSkinning> parsed =
            jc_character_skinning(skl, make_rbm_diffuse(), "fixture");
        REQUIRE(parsed.has_value());
        CHECK(parsed.value().skipped);
        CHECK(parsed.value().skip_reason == "RBM decoded no skinned material");
        CHECK(parsed.value().surfaces.empty());
    }
}

TEST_CASE("jc_character_skinning: structured errors, never crashes") {
    const Bytes skl = make_skl(make_fixture_bones());
    {
        // A palette entry resolving to a bone outside the 3-bone skeleton.
        CharacterSkinnedSpec spec;
        spec.palette = {5};
        const JCResult<JCCharacterSkinning> parsed =
            jc_character_skinning(skl, make_rbm_skinned(spec), "fixture");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().code == JCErrorCode::malformed);
        // jc_skin_mesh labels its own errors with the "skin" source; the
        // seam passes them through verbatim.
        CHECK(parsed.error().source == "skin");
        CHECK(parsed.error().reason.find("outside the skeleton") != std::string::npos);
    }
    {
        // A malformed SKL record (bad magic) fails with the reader's error.
        Bytes bad_skl = make_skl(make_fixture_bones());
        bad_skl[0] = 'X';
        const JCResult<JCCharacterSkinning> parsed =
            jc_character_skinning(bad_skl, make_rbm_skinned(CharacterSkinnedSpec{}), "rig.skl");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().source == "rig.skl");
    }
    {
        // A malformed RBMDL (bad magic) fails with the reader's error.
        Bytes bad_rbm = make_rbm_skinned(CharacterSkinnedSpec{});
        bad_rbm[4] = 'X'; // the magic starts after the version word
        const JCResult<JCCharacterSkinning> parsed =
            jc_character_skinning(skl, bad_rbm, "model.rbm");
        REQUIRE_FALSE(parsed.has_value());
        CHECK(parsed.error().source == "model.rbm");
    }
    {
        // A malformed ANIM record makes the seek path fail, not crash.
        const JCResult<JcRig> rig = jc_character_rig(skl);
        REQUIRE(rig.has_value());
        AnimationClip empty_clip;
        const JCResult<JCCharacterSeekSample> seek =
            jc_character_seek(rig.value(), empty_clip, 0.0f);
        REQUIRE(seek.has_value());
        // Non-finite seek times are rejected with a structured error.
        const JCResult<JCCharacterSeekSample> bad_seek =
            jc_character_seek(rig.value(), empty_clip, std::numeric_limits<float>::quiet_NaN());
        REQUIRE_FALSE(bad_seek.has_value());
        CHECK(bad_seek.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("jc_character_rig keeps the decoded parents over the anatomical table") {
    // A skeleton whose names sit on the humanoid slot table but whose
    // decoded parent links disagree with it: bone 0 "left_hip" (root) and
    // bone 1 "pelvis" (parent 0). jc_build_humanoid_rig alone would infer
    // pelvis -> root, left_hip -> pelvis; the seam restores the decoded
    // links so the bind pose matches build_skeleton's Skeleton3D rest
    // hierarchy (bind globals: left_hip T(1,0,0), pelvis T(3,0,0)).
    SklFixtureBone hip;
    hip.name = "left_hip";
    hip.parent = -1;
    hip.bind_translation = {1.0f, 0.0f, 0.0f};
    SklFixtureBone pelvis;
    pelvis.name = "pelvis";
    pelvis.parent = 0;
    pelvis.bind_translation = {2.0f, 0.0f, 0.0f};

    const Bytes skl = make_skl({hip, pelvis});
    const JCResult<JcRig> rig = jc_character_rig(skl);
    REQUIRE(rig.has_value());
    REQUIRE(rig.value().bones.size() == 2);
    CHECK(rig.value().bones[0].parent == -1);
    CHECK(rig.value().bones[1].parent == 0);
    CHECK_FALSE(rig.value().bones[0].parent_inferred);
    CHECK_FALSE(rig.value().bones[1].parent_inferred);

    const JCResult<JCCharacterSkinning> parsed = jc_character_skinning(skl, {}, "fixture");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed.value().inverse_binds.size() == 2);
    // pelvis's inverse bind reflects the decoded parent chain: -(3,0,0).
    CHECK(parsed.value().inverse_binds[1][12] == -3.0f);
    CHECK(parsed.value().inverse_binds[0][12] == -1.0f);
}

TEST_CASE("jc_character_seek is a deterministic pure playback cursor") {
    const Bytes skl = make_skl(make_fixture_bones());
    const JCResult<JcRig> rig = jc_character_rig(skl);
    REQUIRE(rig.has_value());
    const JCResult<AnimationClip> clip =
        jc_parse_anim_clip(make_anim(make_fixture_tracks(), 1.0f), "clip.sob");
    REQUIRE(clip.has_value());

    // seek(t) is a pure function of (rig, clip, t): the same t twice gives
    // the same pose hash, and returning to t restores the earlier pose.
    const JCResult<JCCharacterSeekSample> at_zero_first =
        jc_character_seek(rig.value(), clip.value(), 0.0f);
    const JCResult<JCCharacterSeekSample> at_zero_again =
        jc_character_seek(rig.value(), clip.value(), 0.0f);
    REQUIRE(at_zero_first.has_value());
    REQUIRE(at_zero_again.has_value());
    CHECK(at_zero_first.value().pose_hash == at_zero_again.value().pose_hash);

    const JCResult<JCCharacterSeekSample> at_half =
        jc_character_seek(rig.value(), clip.value(), 0.5f);
    REQUIRE(at_half.has_value());
    CHECK(at_half.value().pose_hash != at_zero_first.value().pose_hash);

    const JCResult<JCCharacterSeekSample> back_to_zero =
        jc_character_seek(rig.value(), clip.value(), 0.0f);
    REQUIRE(back_to_zero.has_value());
    CHECK(back_to_zero.value().pose_hash == at_zero_first.value().pose_hash);

    // A positive duration wraps the cursor into [0, duration): 1.5 s into a
    // 1.0 s loop samples the same pose as 0.5 s.
    const JCResult<JCCharacterSeekSample> wrapped =
        jc_character_seek(rig.value(), clip.value(), 1.5f);
    REQUIRE(wrapped.has_value());
    CHECK(wrapped.value().pose_hash == at_half.value().pose_hash);

    // Authored-translation mode samples the translation channel, so the
    // same cursor under Bind vs Authored poses differs deterministically.
    const JCResult<JCCharacterSeekSample> at_half_authored =
        jc_character_seek(rig.value(), clip.value(), 0.5f, JcBoneTranslationMode::Authored);
    REQUIRE(at_half_authored.has_value());
    CHECK(at_half_authored.value().pose_hash != at_half.value().pose_hash);
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) ---------------------------

TEST_CASE("corpus: real skinned character builds when JC_GAME_ROOT is set", "[character][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10): KC_001.skl
    // (record 0x35e3e18b, 33 bones) + kc_003_lod1.rbm (six *Skinned*
    // materials) + mhstd.anim. Skips itself when JC_GAME_ROOT is unset.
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

    // The shipped KC_001.skl by record id (the same gate as the skeleton
    // reader corpus test; the record is a plain pc.tab payload).
    const auto skl_record = reader.value().find_record(0x35e3e18bu);
    REQUIRE(skl_record.has_value());
    auto skl_bytes = reader.value().read_payload(*skl_record);
    REQUIRE(skl_bytes);

    // The shipped skinned RBMDL by entry name.
    const std::vector<SarcMatch> rbm_matches = reader.value().find_entries("kc_003_lod1.rbm");
    REQUIRE_FALSE(rbm_matches.empty());
    auto rbm_bytes =
        reader.value().read_entry(rbm_matches.front().record, rbm_matches.front().name);
    REQUIRE(rbm_bytes);

    // A shipped Rico locomotion clip by entry name (docs section 3.4).
    const std::vector<SarcMatch> anim_matches = reader.value().find_entries("mhstd.anim");
    REQUIRE_FALSE(anim_matches.empty());
    auto anim_bytes =
        reader.value().read_entry(anim_matches.front().record, anim_matches.front().name);
    REQUIRE(anim_bytes);

    // The full skinned build: 33 bones, 6 surfaces, 6663 skinned vertices
    // (1977+1416+1176+1953+72+69), no redistribution (every palette bone
    // exists in the rig).
    const JCResult<JCCharacterSkinning> skinning =
        jc_character_skinning(skl_bytes.value(), rbm_bytes.value(), "kc_003_lod1.rbm");
    if (!skinning.has_value()) {
        INFO(skinning.error().format());
    }
    REQUIRE(skinning.has_value());
    const JCCharacterSkinning &built = skinning.value();
    CHECK(built.bone_names.size() == 33);
    CHECK(built.inverse_binds.size() == 33);
    CHECK_FALSE(built.skipped);
    REQUIRE(built.surfaces.size() == 6);
    std::size_t vertex_count = 0;
    std::uint64_t surface_vertex_total = 0;
    for (const JCCharacterSkinSurface &surface : built.surfaces) {
        vertex_count += surface.vertex_count;
        surface_vertex_total += surface.positions.size() / 3;
        CHECK(surface.positions.size() == surface.vertex_count * 3);
    }
    CHECK(vertex_count == 6663);
    CHECK(surface_vertex_total == vertex_count);
    CHECK_FALSE(built.remapped);
    CHECK(built.provenance == JCProvenance::decoded);

    // Hashes are deterministic across repeated builds.
    const JCResult<JCCharacterSkinning> again =
        jc_character_skinning(skl_bytes.value(), rbm_bytes.value(), "kc_003_lod1.rbm");
    REQUIRE(again.has_value());
    CHECK(again.value().pose_hash == built.pose_hash);
    CHECK(again.value().mesh_hash == built.mesh_hash);

    // The decoded clip seeks deterministically: the same cursor twice gives
    // the same pose hash, and wrapping past the loop duration reproduces the
    // wrapped pose.
    auto clip = jc_parse_anim_clip(anim_bytes.value(), "mhstd.anim");
    if (!clip.has_value()) {
        INFO(clip.error().format());
    }
    REQUIRE(clip.has_value());
    CHECK(std::isfinite(clip.value().duration));
    CHECK(clip.value().duration > 0.0f);
    auto rig = jc_character_rig(skl_bytes.value());
    REQUIRE(rig.has_value());
    auto at_start = jc_character_seek(rig.value(), clip.value(), 0.0f);
    auto at_start_again = jc_character_seek(rig.value(), clip.value(), 0.0f);
    auto at_mid = jc_character_seek(rig.value(), clip.value(), clip.value().duration * 0.5f);
    auto at_mid_again = jc_character_seek(rig.value(), clip.value(), clip.value().duration * 0.5f);
    auto wrapped = jc_character_seek(rig.value(), clip.value(), clip.value().duration + 0.25f);
    auto at_quarter = jc_character_seek(rig.value(), clip.value(), 0.25f);
    REQUIRE(at_start.has_value());
    REQUIRE(at_start_again.has_value());
    REQUIRE(at_mid.has_value());
    REQUIRE(at_mid_again.has_value());
    REQUIRE(wrapped.has_value());
    REQUIRE(at_quarter.has_value());
    CHECK(at_start.value().pose_hash == at_start_again.value().pose_hash);
    CHECK(at_mid.value().pose_hash == at_mid_again.value().pose_hash);
    CHECK(wrapped.value().pose_hash == at_quarter.value().pose_hash);
    CHECK(at_start.value().pose_hash != at_mid.value().pose_hash);

    INFO("kc_003_lod1: " << built.bone_names.size() << " bones, " << built.surfaces.size()
                         << " skinned surfaces, " << vertex_count
                         << " skinned vertices, pose_hash 0x" << std::hex << built.pose_hash
                         << ", mesh_hash 0x" << built.mesh_hash);
    INFO("mhstd.anim: " << clip.value().tracks.size() << " tracks, duration "
                        << clip.value().duration << " s");
}

// --- W3.3 opt-in corpus: the animation cursor drives the verified pair -------

TEST_CASE("corpus: the W3.3 animation cursor drives the skinned character through states",
          "[character][corpus]") {
    // Opt-in corpus gate: the W3.2-verified pair (KC_001.skl record
    // 0x35e3e18b + kc_003_lod1.rbm) plus wk_fwd.anim; the sim cursor
    // (anim_state.hpp) picks the clip positions and jc_character_seek
    // samples them. Skips itself when JC_GAME_ROOT is unset.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);

    const auto skl_record = reader.value().find_record(0x35e3e18bu);
    REQUIRE(skl_record.has_value());
    auto skl_bytes = reader.value().read_payload(*skl_record);
    REQUIRE(skl_bytes);
    const std::vector<SarcMatch> rbm_matches = reader.value().find_entries("kc_003_lod1.rbm");
    REQUIRE_FALSE(rbm_matches.empty());
    auto rbm_bytes =
        reader.value().read_entry(rbm_matches.front().record, rbm_matches.front().name);
    REQUIRE(rbm_bytes);
    const std::vector<SarcMatch> anim_matches = reader.value().find_entries("wk_fwd.anim");
    REQUIRE_FALSE(anim_matches.empty());
    auto anim_bytes =
        reader.value().read_entry(anim_matches.front().record, anim_matches.front().name);
    REQUIRE(anim_bytes);

    auto rig = jc_character_rig(skl_bytes.value());
    REQUIRE(rig.has_value());
    auto clip = jc_parse_anim_clip(anim_bytes.value(), "wk_fwd.anim");
    REQUIRE(clip.has_value());

    // Drive the sim cursor through walk (25 ticks), jump (20), fall (10),
    // land (25): every state's pose samples on the stand-in rig with the
    // expected state at each phase boundary.
    JcAnimCursor cursor;
    std::size_t sampled = 0;
    for (std::size_t i = 0; i < 80; ++i) {
        JCPlayerState player;
        player.position = {0.0f, 0.9f, 0.0f};
        player.velocity = {0.0f, 0.0f, 0.0f};
        player.grounded = true;
        JcAnimInput input;
        if (i < 25) {
            player.velocity = {kJCCapsuleWalkSpeed, 0.0f, 0.0f};
        } else if (i < 45) {
            player.grounded = false;
            player.velocity = {kJCCapsuleWalkSpeed, 7.5f, 0.0f};
        } else if (i < 55) {
            player.grounded = false;
            player.velocity = {0.0f, -5.0f, 0.0f};
        } else {
            input.time_in_state = cursor.time_in_state; // the Land one-shot gate
        }
        cursor = jc_anim_cursor_advance(cursor, player, input);
        auto pose = jc_character_seek(rig.value(), clip.value(), cursor.time_in_state);
        if (!pose.has_value()) {
            INFO(pose.error().format());
        }
        REQUIRE(pose.has_value());
        // The sampled pose carries the whole stand-in rig (33 bones).
        CHECK(pose.value().pose.bones.size() == rig.value().bones.size());
        ++sampled;
        if (i == 24) {
            CHECK(cursor.state == JcAnimState::Walk);
        }
        if (i == 44) {
            CHECK(cursor.state == JcAnimState::Jump);
        }
        if (i == 54) {
            CHECK(cursor.state == JcAnimState::Fall);
        }
        if (i == 79) {
            CHECK(cursor.state == JcAnimState::Land);
        }
    }
    CHECK(sampled == 80);
    CHECK(cursor.tick == 80);
    INFO("corpus cursor drive: " << sampled << " ticks, final state "
                                 << jc_anim_state_name(cursor.state));
}
