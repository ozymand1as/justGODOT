#pragma once

#include "assets/anim_reader.hpp"
#include "assets/skeleton_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Character animation bridge — the Godot-facing seam over the SKL/ANIM
// readers: SKL v1 bytes become a Skeleton3D, ANIM v2 bytes become an
// Animation resource.
//
// Provenance (docs/implementation-plan.md sections 1.3 and 6.6): SKL and ANIM
// are DECODED shipped formats (docs/decoding-reference.md sections 3.1/3.2);
// the skeleton and animation data below comes straight from jc_parse_skeleton
// and jc_parse_anim_clip — nothing here re-parses bytes, invents a field or
// coerces a name. jc_skinning (src/runtime/skinning.hpp) already owns the
// native §3.3 pose math; this bridge only maps decoded data onto Godot
// resources.
//
// Layering (same pattern as the mission bridge):
//
// - A pure seam (namespace just_godot, no Godot types): jc_character_skeleton
//   and jc_character_animation parse one record each and produce an
//   engine-neutral intermediate (bone list with name/parent/bind transform;
//   animation tracks with key times and quaternion/translation values). It is
//   unit-tested without a running engine (tests/cpp/test_character_bridge.cpp).
// - The Godot-facing JCCharacterBridge class: stateless RefCounted builder
//   methods that map the intermediate onto Skeleton3D / Animation resources
//   and return structured result Dictionaries. Covered by the headless
//   extension smoke.
//
// Determinism: both methods are pure functions of the input bytes — no wall
// clock, no randomness, no hidden globals, no map-iteration-order dependence.
// Identical bytes produce an identical resource structure. Main-thread only
// (Godot resource creation is not thread-safe); the seam itself is thread-safe
// pure C++.
//
// Errors: the only fallible steps are the two parses plus the Skeleton3D bone
// name validation (Skeleton3D cannot represent an empty bone name, a name
// containing ':' or '/', or duplicate names; the seam rejects those with
// invalid_argument so build_skeleton never hits an add_bone failure). Every
// failure is a structured JCError surfaced as {code, source, offset, reason,
// formatted}; malformed bytes never crash.
//
// Mapping conventions (docs/decoding-reference.md sections 3.1/3.3):
//
// - Skeleton3D rest pose: one bone per SKL bone, in record order; parent via
//   the decoded parent index; rest = translation(bind_translation) with an
//   identity basis. The §3.3 bind globals are translation-only by
//   construction, and the SKL inverse-bind matrix keeps an unestablished
//   row/column-major convention (skeleton_reader.hpp), so the matrix is
//   preserved in the intermediate for the later skinning step and is NOT
//   applied to the rest pose here.
// - Animation tracks: per ANIM track, a TYPE_ROTATION_3D track for the
//   rotation keys and a TYPE_POSITION_3D track for the translation keys, at
//   the decoded key times. Track path = ":" + track name: the Godot 4
//   Skeleton3D bone convention (a self-relative NodePath whose single subname
//   is the bone name; AnimationMixer resolves it against the Skeleton3D when
//   the AnimationPlayer is its child). Quaternion components keep the ANIM
//   stored order x, y, z, w (Godot Quaternion order). Animation length = the
//   decoded duration (docs 3.2: the last key time is the loop duration) and
//   the loop mode is linear. Interpolation stays at the Godot defaults; the
//   ANIM v2 nlerp sampling rule (docs 3.2) belongs to the runtime pose
//   sampler, not to resource construction.
//
// Deferred (NOT implemented here, by design): Skin/SkinnedMesh wiring (the
// inverse-bind matrix and jc_skinning land there), AnimationPlayer/
// AnimationTree playback setup, IK, `.as` animation sets (docs section 3.4)
// and attachment-bone track filtering (track names are preserved verbatim).
// ---------------------------------------------------------------------------

namespace just_godot {

// --- Pure seam: SKL -> engine-neutral bone list ------------------------------

// One bone of the character-skeleton intermediate. Fields are copied verbatim
// from the parsed SKL record (skeleton_reader.hpp); no field is invented or
// dropped.
struct JCCharacterBone {
    // Bone name as shipped, verbatim; authoritative for animation track
    // matching (docs/decoding-reference.md section 3.1: remap is by name).
    std::string name;
    // Parent bone index into the skeleton's bone list; -1 marks a root. The
    // SKL reader guarantees the parent references an earlier bone.
    std::int32_t parent = -1;
    // Bind translation in the bone's parent space (SKL payload +60).
    std::array<float, 3> bind_translation{{0.0f, 0.0f, 0.0f}};
    // Inverse-bind matrix, 16 floats in stored order (SKL payload +76..139).
    // Preserved for the later skinning step; the row/column-major convention
    // is not established by the docs and is never guessed here.
    std::array<float, kSklInverseBindFloats> inverse_bind_matrix{};
};

// The parsed SKL v1 record as an engine-neutral bone list.
struct JCCharacterSkeleton {
    std::vector<JCCharacterBone> bones;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete SKL v1 record and maps it onto the intermediate.
// Inputs: the record bytes and an optional `source` label for errors
// (defaults to "SKL"; callers pass the pc.tab record id or file name).
// Outputs: JCCharacterSkeleton in record order, provenance decoded. Errors:
// every jc_parse_skeleton failure (bad magic, unsupported version, malformed
// records — see skeleton_reader.hpp), plus invalid_argument when a bone name
// cannot exist in a Godot Skeleton3D: empty, containing ':' or '/', or
// duplicate (shipped rigs carry unique names, docs section 3.1). The error
// offset is 0 for the name validation (the record itself decoded fine);
// parse errors carry the reader's byte offset. Provenance: decoded.
[[nodiscard]] JCResult<JCCharacterSkeleton>
jc_character_skeleton(std::span<const std::uint8_t> bytes, std::string_view source = "SKL");

// --- Pure seam: ANIM -> engine-neutral track list -----------------------------

// One animation track of the character intermediate. Fields are copied
// verbatim from the parsed ANIM track (anim_reader.hpp); keys keep the
// reader's stable time order.
struct JCCharacterAnimationTrack {
    // Track (bone) name as shipped, verbatim, including attachment names.
    std::string name;
    // Godot Animation track path for this track's bones: ":" + name (the
    // Skeleton3D bone convention documented on this header).
    std::string path;
    // Rotation keys {time, quaternion x/y/z/w}, stable-sorted by time.
    std::vector<AnimationRotationKey> rotations;
    // Translation keys {time, x/y/z}, stable-sorted by time; the time-zero
    // keys are the local bind translations (docs section 3.2).
    std::vector<AnimationTranslationKey> translations;
};

// The parsed ANIM v2 record as an engine-neutral track list.
struct JCCharacterAnimation {
    std::vector<JCCharacterAnimationTrack> tracks;
    // Clip duration in seconds; the last key time is the loop duration
    // (docs section 3.2). The raw unknown_08 word is not part of the
    // intermediate: it is unused by the format evidence and never interpreted.
    float duration = 0.0f;
    // Evidence label for the whole record: shipped bytes, decoded.
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete ANIM v2 record and maps it onto the intermediate.
// Inputs: the entry bytes and an optional `source` label for errors (defaults
// to "ANIM"; callers pass the SARC entry name or record id). Outputs:
// JCCharacterAnimation with the duration and every track name and both key
// channels preserved. Errors: every jc_parse_anim_clip failure (bad magic,
// unsupported version, malformed records — see anim_reader.hpp). Provenance:
// decoded. Testable from byte vectors; no file I/O.
[[nodiscard]] JCResult<JCCharacterAnimation>
jc_character_animation(std::span<const std::uint8_t> bytes, std::string_view source = "ANIM");

} // namespace just_godot

namespace godot {

// Godot-facing character animation bridge: stateless builders that turn one
// SKL record into a Skeleton3D and one ANIM record into an Animation. Every
// method is main-thread only and creates Godot resources; identical input
// bytes produce an identical resource structure.
//
// Result Dictionary shape (same error convention as the other bridges):
//
// - build_skeleton: {"disposition": "ok"|"error", "skeleton": Skeleton3D or
//   null, "bone_count": int, "error": Dictionary}. On success `skeleton` is
//   the built Skeleton3D and `bone_count` its bone count; on failure
//   `skeleton` is null and `error` carries {code, source, offset, reason,
//   formatted}. The Skeleton3D is a Node, not a RefCounted resource: the
//   caller owns it (add it to the scene tree or free() it); the bridge never
//   attaches it to anything.
// - build_animation: {"disposition": "ok"|"error", "animation": Animation or
//   null, "track_count": int, "duration": float, "error": Dictionary}. On
//   success `animation` is the built Animation and `track_count` the number
//   of Animation tracks (a track with both key channels contributes one
//   rotation and one position track); `duration` is the clip length. On
//   failure `animation` is null and `error` carries the structured failure.
class JCCharacterBridge : public RefCounted {
    GDCLASS(JCCharacterBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Parses one complete SKL v1 record and builds a Skeleton3D from it: one
    // bone per record bone in record order, parent links from the decoded
    // parent indices, and a rest pose of translation(bind_translation) with
    // an identity basis (see the header for the inverse-bind convention).
    // bytes: the whole record payload. Returns the result Dictionary above;
    // malformed or unmappable bytes never crash. The returned Skeleton3D is
    // caller-owned (see the class comment). Provenance: decoded.
    Dictionary build_skeleton(const PackedByteArray &bytes);

    // Parses one complete ANIM v2 record and builds an Animation from it: one
    // TYPE_ROTATION_3D track per rotation channel and one TYPE_POSITION_3D
    // track per translation channel, at the decoded key times, with path
    // ":" + track name, length = duration and linear looping (see the header
    // for the track conventions). bytes: the whole entry payload. Returns the
    // result Dictionary above; malformed bytes never crash. Provenance:
    // decoded.
    Dictionary build_animation(const PackedByteArray &bytes);
};

} // namespace godot
