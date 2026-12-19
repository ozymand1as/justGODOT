#pragma once

#include "assets/anim_reader.hpp"
#include "assets/skeleton_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include "runtime/skinning.hpp"

#include <godot_cpp/classes/animation_player.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
// Deferred (NOT implemented here, by design): IK, `.as` animation sets
// (docs section 3.4), attachment-bone track filtering (track names are
// preserved verbatim) and the W3.3 simulation-side animation state machine.
// W3.1/W3.2 landed: the Skin/SkinnedMesh wiring (jc_character_skinning,
// build_character) and the AnimationPlayer playback setup (manual advance
// at the fixed simulation delta; the simulation owns the cursor).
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

// --- Pure seam: SKL + skinned RBMDL -> skinning intermediate (W3.1) ----------

// One decoded skinned surface of the character-skinning intermediate. The
// vertex positions are the jc_skinning output at the sampled pose (the
// identity bind pose by default), computed in pure C++ per the §3.3 formula
// vertex = sum(normalized_weight_i * skin(bone_i) * bind_vertex); the
// topology (indices) and the texture coordinates stay verbatim from the
// decoded RBMDL material. influences keeps the decoded §2.2 skin stream
// (weights already normalized by the RBMDL reader).
struct JCCharacterSkinSurface {
    // RBM material name, verbatim.
    std::string material_name;
    // Skinned positions (SoA, 3N floats) at the sampled pose.
    std::vector<float> positions;
    // Skinned normals (SoA, 3N); empty when the material carries no normal.
    std::vector<float> normals;
    // Texture coordinates (2N); empty when the family has no UV stream.
    std::vector<float> uvs;
    // Source indices preserved verbatim (docs section 2.4).
    std::vector<std::uint16_t> indices;
    // Decoded skin stream, parallel to positions (one RbmSkinInfluence per
    // vertex; palette already resolved to global skeleton indices).
    std::vector<RbmSkinInfluence> influences;
    std::uint32_t vertex_count = 0;
    std::uint32_t index_count = 0;
    // jc_skin_mesh_hash of this surface's skinned output (canonical FNV-1a).
    std::uint64_t mesh_hash = 0;
};

// The skinned-character intermediate: the rig (skeleton record order), one
// inverse-bind matrix per skeleton bone and the decoded skinned surfaces.
struct JCCharacterSkinning {
    // Rig bone names in slot order, which is the skeleton record order
    // (see jc_character_rig). Godot Skin binds use these names.
    std::vector<std::string> bone_names;
    // The §3.3 rig the pose and vertices were computed from (skeleton
    // record order, decoded parents — see jc_character_rig). Kept so the
    // pure seek path (jc_character_seek) samples exactly this rig.
    JcRig rig;
    // Per skeleton bone: inverse(bind_global) at the identity bind pose, 16
    // floats in jc_mat4 column-major order. These are the Godot Skin bind
    // poses (bind pose = inverse of the bone's global transform at bind
    // time), computed from the decoded SKL bind translations through the
    // §3.3 formulas — the SKL's stored inverse-bind payload is NOT used
    // (its row/column-major convention is not established by the docs).
    std::vector<std::array<float, 16>> inverse_binds;
    std::vector<JCCharacterSkinSurface> surfaces;
    // jc_skin_pose_hash at the sampled (bind) pose.
    std::uint64_t pose_hash = 0;
    // Canonical FNV-1a combine of every surface's mesh_hash, in surface
    // order (native combine; each surface hash itself is jc_skin_mesh_hash).
    std::uint64_t mesh_hash = 0;
    // True when jc_skin_mesh redistributed at least one influence to a
    // shipped ancestor (docs section 3.1 simplification).
    bool remapped = false;
    // Structured skip: the RBMDL payload was empty or decoded to no
    // skinned material (a non-skinned material is never skinned here —
    // the existing JCMeshBridge behavior). surfaces is empty and
    // skip_reason says why; not an error.
    bool skipped = false;
    std::string skip_reason;
    // Skin stream + formulas: decoded. remap_provenance: native whenever
    // any influence was redistributed (jc_skin_mesh's label).
    JCProvenance provenance = JCProvenance::decoded;
    JCProvenance remap_provenance = JCProvenance::native;
};

// Builds the §3.3 rig for one SKL record with the slot order set to the
// skeleton record order. jc_build_humanoid_rig may infer anatomical parents
// for names on the humanoid slot table (native); this seam overrides every
// rig parent back to the decoded SKL parent link, because the skinned mesh
// must deform exactly the Skeleton3D that build_skeleton builds from the
// decoded parents (the bind pose must match the rest pose). Provenance of
// the returned rig: decoded hierarchy. Errors: every jc_parse_skeleton
// failure plus every jc_build_humanoid_rig failure (duplicate names).
[[nodiscard]] JCResult<JcRig> jc_character_rig(std::span<const std::uint8_t> bytes,
                                               std::string_view source = "SKL");

// Parses one complete SKL v1 record plus one skinned RBMDL entry and computes
// the skinned intermediate: the rig in skeleton record order, the inverse
// binds at the identity bind pose (jc_mat4_inverse of the §3.3 bind globals)
// and every skinned material's vertices through jc_skin_mesh at that pose
// (uniform scale 1). Inputs: the two record payloads and an optional source
// label for errors. An empty RBMDL payload or a parsed RBMDL without a
// skinned material yields a structured skip (skipped = true, empty surfaces),
// never an error — the missing skin stream is the existing JCMeshBridge
// skip behavior. Errors: every jc_parse_skeleton / jc_parse_rbm /
// jc_build_humanoid_rig / jc_sample_skin_pose / jc_skin_mesh failure
// (an influence bone index outside the skeleton is malformed, for example).
// Provenance: decoded (skin stream + formulas); remap_provenance per
// jc_skin_mesh.
[[nodiscard]] JCResult<JCCharacterSkinning>
jc_character_skinning(std::span<const std::uint8_t> bytes_skl,
                      std::span<const std::uint8_t> bytes_rbm, std::string_view source = "SKL");

// --- Pure seam: deterministic playback cursor (W3.2) -------------------------

// One seek result: the sampled pose at a fixed playback position plus its
// canonical pose hash. The simulation owns the cursor (docs section 3.3);
// this helper is the pure sampling seam a state machine (W3.3) drives:
// seek(t) is a pure function of (rig, clip, t) — no wall clock, no state.
struct JCCharacterSeekSample {
    JcSkinPose pose;
    std::uint64_t pose_hash = 0;
    float time = 0.0f;
};

// Samples the clip at `time` and hashes the pose (jc_sample_skin_pose +
// jc_skin_pose_hash). time is wrapped into [0, duration) for a positive
// duration (looping), matching the Godot AnimationPlayer loop behavior at
// the cursor boundary. Errors: every jc_sample_skin_pose failure
// (non-finite time). Provenance: decoded (formulas + key data).
[[nodiscard]] JCResult<JCCharacterSeekSample>
jc_character_seek(const JcRig &rig, const AnimationClip &clip, float time,
                  JcBoneTranslationMode mode = JcBoneTranslationMode::Bind);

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
//
// - build_character (W3.1 + W3.2): {"disposition": "ok"|"error",
//   "skeleton": Skeleton3D or null, "player": AnimationPlayer or null,
//   "skinned": MeshInstance3D or null, "skin": Skin or null,
//   "animations": PackedStringArray, "report": Dictionary, "error":
//   Dictionary}. On success the returned Skeleton3D owns the other nodes
//   (the AnimationPlayer and the skinned MeshInstance3D are its children —
//   freeing the skeleton frees them; the caller adds the skeleton to the
//   scene tree or free()s it, the same contract as build_skeleton). The
//   AnimationPlayer carries every clip in a default library and is set to
//   MANUAL process callback: playback advances only through the bridge's
//   advance(delta), which game_root drives from the fixed simulation tick
//   (120 Hz contract: no wall clock, speed_scale stays 1.0). The
//   MeshInstance3D is bound to the skeleton (skeleton NodePath "..") with a
//   Skin resource whose bind poses are the jc_skinning inverse binds; when
//   the RBMDL payload decodes no skinned material the build still succeeds
//   with skinned = null and report.skinned_disposition = "skipped". report
//   carries the provenance labels (skin stream + formulas decoded; Godot
//   mapping, playback wiring, root-motion integration, remap policy and the
//   clip loop mode native), counts, hashes (jc_skinning pose/surface hashes)
//   and per-clip {duration, loop} facts. On failure every node handle is
//   null and `error` carries the structured failure; no node is created
//   before every parse step succeeded.
//
// - Playback passthroughs (play/stop/pause/advance/seek/playback_position/
//   root_motion): operate on the AnimationPlayer cached by the last
//   build_character on this bridge instance (the bridge is otherwise
//   stateless; the playback target makes it a thin controller, the same
//   statefulness pattern as JCActorBridge). Every method returns
//   {"disposition": "ok"|"error", ...; "error": Dictionary} and never
//   crashes: playing an unknown clip or advancing before any
//   build_character is a structured invalid_argument.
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

    // W3.1 + W3.2: builds the whole character. bytes_skl: one complete SKL v1
    // record. clips: an Array of Dictionary {"name": String (clip name for
    // the AnimationPlayer; must be non-empty and unique), "bytes":
    // PackedByteArray (one complete ANIM v2 record)}; ANIM v2 carries no
    // clip name, so the caller names the clips. bytes_rbm_skinned: one
    // complete RBMDL entry with "*Skinned*" materials (an empty payload or a
    // non-skinned RBMDL is a structured skip, not an error). Returns the
    // build_character Dictionary above; every parse step runs before any
    // node is created, so a malformed input never leaves partial nodes.
    // Provenance: skeleton/animation/skin stream/formulas decoded; Godot
    // mapping, playback wiring, root-motion integration and remap policy
    // native (labels in the report).
    Dictionary build_character(const PackedByteArray &bytes_skl, const Array &clips,
                               const PackedByteArray &bytes_rbm_skinned);

    // Plays the named clip (cached player). Returns the passthrough
    // Dictionary; an unknown clip name is a structured invalid_argument.
    Dictionary play(const String &clip_name);

    // Stops playback (cached player, keep_state = false).
    Dictionary stop();

    // Pauses playback (cached player).
    Dictionary pause();

    // Advances the cached player by `delta` seconds (AnimationPlayer::
    // advance) and applies the pose. The fixed-delta contract: game_root
    // calls this from the simulation tick (1/120 s), never wall clock;
    // delta must be finite and >= 0.
    Dictionary advance(double delta);

    // Sets the playback cursor to `seconds` and applies the pose
    // immediately (seek with update = true) — the deterministic seam the
    // simulation cursor drives (seek(t) -> fixed pose, no wall clock).
    Dictionary seek(double seconds);

    // Reports the cached player's current playback position in seconds.
    Dictionary playback_position() const;

    // Samples one cached clip's root-bone translation at `seconds` with the
    // TravelFrame root-motion fitting (jc_character_seek with
    // travel_frame): {"disposition": "ok"|"error", "translation": Vector3,
    // "present": bool, "time": float, "error": Dictionary}. present is
    // false when the clip has no track for the skeleton's root bone
    // (translation is then the zero vector). The simulation owns the
    // cursor and the movement integration; this method only reads the
    // decoded root track (docs section 3.2: raw root ramp -Z). The
    // integration that turns the translation into motion is native (W3.3).
    Dictionary root_motion(const String &clip_name, double seconds);

private:
    // The playback target cached by build_character, held as an ObjectID and
    // resolved on every call: the caller owns the returned Skeleton3D and may
    // free it at any time, and freeing the skeleton frees the player — a
    // raw pointer cache would dangle. A freed target reads as a structured
    // "no live playback target" error, never a crash.
    int64_t player_id_ = 0;

    // Resolves the cached playback target; null when nothing was built or
    // the cached player was freed with its skeleton.
    AnimationPlayer *cached_player() const;

    // The rig of the cached build_character (the pure seek path's rig).
    just_godot::JcRig rig_;
    // Cached pure clip data for root_motion: clip name -> parsed clip.
    std::vector<std::pair<std::string, just_godot::AnimationClip>> clips_;
    // The skeleton's root bone name (decoded SKL bone 0) for root_motion.
    std::string root_bone_name_;
};

} // namespace godot
