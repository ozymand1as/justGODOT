#pragma once

#include "assets/anim_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "assets/skeleton_reader.hpp"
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
// Skinning / rig seam — deterministic reconstruction of the humanoid rig and
// skinned-vertex computation (M5, docs/implementation-plan.md section 6.6).
//
// Pure C++20 domain code: no Godot, no engine singletons, no file I/O. This
// is the seam between the read-only readers (SKL v1, ANIM v2, RBMDL skin
// stream) and any later Skeleton3D/Skin wiring, which is deliberately NOT
// implemented here (see "Deferred" below).
//
// Format evidence: docs/decoding-reference.md section 3.3 (reconstructed
// humanoid rig and the skinning formulas), section 2.2 (skin stream and
// vertex skinning), section 3.1 (shipped SKL v1) and section 3.2 (ANIM v2).
//
// The §3.3 formulas (all matrices column-major, bind globals
// translation-only):
//
//   local(bone,t) = T(bind_translation) * R(sampled_rotation)
//   global(bone)  = global(parent) * local(bone)
//   bind_global   = parent_bind_global * T(bind_translation)
//   skin(bone)    = global(bone) * inverse(bind_global)
//   vertex        = sum(normalized_weight_i * skin(bone_i) * bind_vertex)
//
// Uniform player scale applies AFTER skinning (jc_skin_mesh_options::
// uniform_scale).
//
// Provenance (docs/implementation-plan.md section 1.3):
// - The reconstructed 21-slot order and the inferred anatomical parent links
//   are a native approximation: jc_provenance::native on the rig and the
//   slot table. The slot order is INJECTED by the caller (from palettes,
//   animation names and weighted centroids, per the docs); re-deriving it is
//   deferred, and tests inject synthetic orders.
// - The skinning formulas, the sampled rotations/translations and the skin
//   stream resolution follow decoded data: jc_provenance::decoded.
// - The missing-bone weight redistribution to the nearest shipped ancestor
//   is a documented native simplification: jc_provenance::native.
//
// Determinism: every function is pure — no wall clock, no randomness, no
// hidden globals, no platform-endian assumptions (matrices are plain float
// arrays in a fixed column-major order). Identical inputs produce
// bit-identical transforms and skinned vertices; jc_skin_pose_hash() and
// jc_skin_mesh_hash() give a canonical FNV-1a hash over the float bit
// patterns for determinism gates.
//
// Deferred (NOT implemented here, by design):
// - Godot Skeleton3D / Skin / Animation / AnimationTree wiring.
// - IK, the original blend graph, vehicle socket solve, lower-body guard.
// - Attachment-seat solving beyond the injected slot order seam.
// - `.as` animation sets (docs/decoding-reference.md section 3.4).
// - Animation pausing/resuming and one-shot event replay (M5 runtime).
// - Re-deriving the slot order from palettes/animation names/centroids.
// ---------------------------------------------------------------------------

// --- Column-major 4x4 matrix utility (docs/decoding-reference.md section 3.3)

// Column-major 4x4 matrix: element (row r, column c) is m[c * 4 + r];
// m[12..14] is the translation. Plain float storage in a fixed order, so the
// layout is platform-independent and hashable.
struct JcMat4 {
    std::array<float, 16> m{};
};

// 3-component vector used for points and directions.
struct JcVec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Quaternion in x, y, z, w stored order (matches AnimationRotationKey).
using JcQuat = std::array<float, 4>;

inline constexpr JcMat4 kJcMat4Identity = {{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f,
                                            0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f}};

inline constexpr JcQuat kJcQuatIdentity = {{0.0f, 0.0f, 0.0f, 1.0f}};

// Returns the product a * b (apply b first, then a), column-major. Pure; no
// errors.
[[nodiscard]] JcMat4 jc_mat4_multiply(const JcMat4 &a, const JcMat4 &b) noexcept;

// Returns the translation matrix for (x, y, z). Pure; no errors.
[[nodiscard]] JcMat4 jc_mat4_translation(float x, float y, float z) noexcept;

// Returns the rotation matrix of the quaternion (x, y, z, w). A non-unit or
// zero quaternion is normalized first (shortest path: the formula is exact
// for unit quaternions and well-defined otherwise). Pure; no errors.
[[nodiscard]] JcMat4 jc_mat4_from_quaternion(JcQuat quaternion) noexcept;

// Transforms a point by the matrix (full affine, including translation).
// Pure; no errors.
[[nodiscard]] JcVec3 jc_mat4_transform_point(const JcMat4 &matrix, JcVec3 point) noexcept;

// Transforms a direction by the matrix linear part (translation ignored).
// Pure; no errors.
[[nodiscard]] JcVec3 jc_mat4_transform_direction(const JcMat4 &matrix, JcVec3 direction) noexcept;

// Inverts an affine matrix (identity bottom row, invertible 3x3 linear
// part). Errors (invalid_argument): a singular or non-finite linear part.
// Translation-only matrices invert exactly (negated translation), which is
// what the bind globals need (docs/decoding-reference.md section 3.3).
[[nodiscard]] JCResult<JcMat4> jc_mat4_inverse(const JcMat4 &matrix);

// --- Quaternion sampling helpers (docs/decoding-reference.md section 3.2) ---

// Normalizes a quaternion; a zero-length quaternion maps to the identity.
// Pure; no errors.
[[nodiscard]] JcQuat jc_quat_normalize(JcQuat quaternion) noexcept;

// Shortest-sign normalized lerp (the ANIM v2 sampling rule, docs section
// 3.2): if dot(a, b) < 0 the b terms are negated first, the components are
// lerped by t in [0, 1] (t is clamped), and the result is normalized. A
// degenerate result falls back to the normalized a. Pure; no errors.
[[nodiscard]] JcQuat jc_quat_nlerp(JcQuat a, JcQuat b, float t) noexcept;

// --- Reconstructed humanoid rig (docs/decoding-reference.md section 3.3) ----

// One row of the reconstructed slot table: the slot name as documented in
// section 3.3 and the parent SLOT index (-1 for the root). The table order is
// the documented 21-slot order; the parent links are the inferred
// anatomical hierarchy (native approximation).
struct JcRigSlotDef {
    std::string_view name;
    std::int32_t parent_slot = -1;
};

// The documented 21-slot humanoid order (section 3.3), rows 0..20:
// root(-1), pelvis(0), left/right hip/knee/ankle, spine_1/spine_2/neck/head,
// left/right clavicle/upperarm/elbow/wrist, helper_16 (attach_left in the
// full Rico rig). Slot 16 is named helper_16 in the base table because the
// shipped name is not established by the docs; the caller injects the real
// name. Provenance: native.
std::span<const JcRigSlotDef> jc_humanoid_slot_table() noexcept;

// The documented Rico extra slots (section 3.3): attach_right(20),
// chain_1(9), chain_2(22), crusifix(23). The four kavaj_* pairs are also
// parented to spine_2 but their exact names are not established by the docs,
// so they are NOT in this table; callers inject their real names through the
// slot order. Provenance: native.
std::span<const JcRigSlotDef> jc_rico_extra_slots() noexcept;

// One bone of the reconstructed rig.
struct JcRigBone {
    // Resolved skeleton bone name (verbatim from the SKL record).
    std::string name;
    // Index into the skeleton's bone vector this rig bone came from.
    std::int32_t skeleton_index = -1;
    // Parent index into the rig's own bone vector; -1 marks a root.
    std::int32_t parent = -1;
    // Bind translation in the bone's parent space (decoded SKL +60 or a
    // bind-clip time-zero key; never guessed).
    std::array<float, 3> bind_translation{{0.0f, 0.0f, 0.0f}};
    // True when the parent link came from the inferred anatomical slot
    // table (native) rather than the skeleton's decoded parent (decoded).
    bool parent_inferred = false;
};

// The reconstructed rig: bones in the injected slot order, each bound to a
// skeleton bone by NAME (never slot position, docs/decoding-reference.md
// section 3.1).
struct JcRig {
    std::vector<JcRigBone> bones;
    // Evidence label for the hierarchy: the slot order and inferred parent
    // links are a native approximation (docs/implementation-plan.md
    // section 1.3). Bind translations are decoded either way.
    JCProvenance provenance = JCProvenance::native;
};

// Reconstructs the rig for one skeleton. Inputs: the parsed SKL skeleton and
// the injected slot order (bone names in slot order; the caller derives it
// from palettes, animation names and weighted centroids — re-deriving it is
// deferred). Each slot name must resolve to a skeleton bone by name (first
// match; duplicates in the slot order are rejected). Parent links: when a
// slot name matches the documented humanoid table and its parent slot name
// is also present in the slot order, the anatomical parent wins (native,
// parent_inferred = true); otherwise the skeleton's decoded parent link
// wins when that parent name is present in the slot order (decoded). Any
// other bone roots at -1. Bind translations come from the skeleton's
// decoded SKL bind translations; jc_rig_apply_bind_clip() can replace them
// with the bind ANIM clip's time-zero keys. Errors (malformed): empty slot
// order, duplicate slot names, a slot name absent from the skeleton, a
// non-finite bind translation. Provenance: native (hierarchy).
[[nodiscard]] JCResult<JcRig> jc_build_humanoid_rig(const Skeleton &skeleton,
                                                    std::span<const std::string> slot_order);

// Replaces each rig bone's bind translation with the bind ANIM clip's
// time-zero translation key for the same bone name (docs/decoding-reference.md
// sections 3.2/3.3: time-zero translation keys are the local bind
// translations; wrapped bind keys can occur last and the reader stable-sorts
// by time, so the FIRST time-zero key wins). Bones without a matching
// time-zero key keep their decoded skeleton bind translation. Inputs: the
// rig and the bind clip. Errors (malformed): a non-finite key value.
// Provenance: decoded (the keys are shipped bytes).
[[nodiscard]] JCResult<JcRig> jc_rig_apply_bind_clip(const JcRig &rig,
                                                     const AnimationClip &bind_clip);

// --- Sampled bone transforms (docs/decoding-reference.md section 3.3) -------

// How a bone's translation channel is resolved (section 3.3: "Seated poses
// need authored-translation mode; locomotion normally binds translations and
// suppresses pelvis motion").
enum class JcBoneTranslationMode : std::uint8_t {
    // Locomotion default (native choice, documented): every bone uses its
    // bind translation, which suppresses pelvis motion; only rotations are
    // sampled from the clip.
    Bind,
    // Seated/authored poses: translations are sampled from the clip's
    // translation tracks (time-zero keys are the bind translations).
    Authored,
};

// Options for jc_sample_skin_pose().
struct JcSkinPoseOptions {
    // Sample time in seconds. Wrapped into [0, duration) when the clip has a
    // positive duration (looping); NaN/inf and negative-unwrapped times are
    // rejected.
    float time = 0.0f;
    // Translation channel mode (see JcBoneTranslationMode).
    JcBoneTranslationMode translation_mode = JcBoneTranslationMode::Bind;
    // TravelFrame (section 3.3): preserves the root translation for stride
    // but suppresses the visual root rotation. The root bone then samples its
    // translation track (with root-motion fitting: wrapped time-zero keys are
    // dropped when animated keys exist, section 3.2) and uses the identity
    // rotation; the resulting frame is reported in JcSkinPose::travel.
    bool travel_frame = false;
};

// One bone's transform set (all column-major, docs/decoding-reference.md
// section 3.3).
struct JcBonePose {
    // local = T(bind_translation) * R(sampled_rotation).
    JcMat4 local{};
    // global = global(parent) * local (root: global = local).
    JcMat4 global{};
    // bind_global = parent_bind_global * T(bind_translation); translation-
    // only by construction (bind rotations are identity).
    JcMat4 bind_global{};
    // skin = global * inverse(bind_global).
    JcMat4 skin{};
};

// TravelFrame result (section 3.3): root translation preserved for stride,
// visual root rotation suppressed.
struct JcTravelFrame {
    // False when travel_frame was not requested.
    bool active = false;
    // Root displacement (the sampled root translation).
    JcVec3 translation{};
    // The visual root rotation: always the identity while a TravelFrame is
    // active (suppressed by contract); kept as a field so later increments
    // can A/B it against the raw root rotation.
    JcQuat visual_rotation = kJcQuatIdentity;
};

// The full sampled pose: one JcBonePose per rig bone, in rig order.
struct JcSkinPose {
    std::vector<JcBonePose> bones;
    // TravelFrame state (inactive unless options.travel_frame).
    JcTravelFrame travel{};
    // Evidence label for the transforms: the §3.3 formulas and the sampled
    // key data are decoded; the Bind translation mode and the TravelFrame
    // root-rotation suppression are the documented native choices.
    JCProvenance provenance = JCProvenance::decoded;
};

// Samples the translation track at time t (keys stable-sorted by time by the
// reader). Before the first key the first key wins; after the last key the
// last key wins; between keys the pair is lerped. A track with no keys
// yields the zero vector. Pure; no errors.
[[nodiscard]] JcVec3 jc_anim_sample_translation(const AnimationTrack &track, float time) noexcept;

// Samples the rotation track at time t with the shortest-sign normalized
// lerp (section 3.2). Before the first key the first key wins; after the
// last key the last key wins. A track with no keys yields the identity.
// Pure; no errors.
[[nodiscard]] JcQuat jc_anim_sample_rotation(const AnimationTrack &track, float time) noexcept;

// Samples the full pose. Inputs: the rig, the clip and the options. For each
// rig bone the track is found BY NAME (never slot position); a missing track
// samples the identity rotation (and the bind translation in Bind mode).
// Time wrapping: t is wrapped into [0, duration) for positive durations, so
// looping clips sample deterministically. Root-motion fitting (section 3.2):
// in travel_frame mode the root translation drops wrapped time-zero keys
// when animated (time > 0) keys exist. Errors (invalid_argument): non-finite
// time. Provenance: decoded (formulas + key data).
[[nodiscard]] JCResult<JcSkinPose> jc_sample_skin_pose(const JcRig &rig, const AnimationClip &clip,
                                                       const JcSkinPoseOptions &options = {});

// --- Skinned vertices (docs/decoding-reference.md sections 2.2 and 3.3) -----

// Options for jc_skin_mesh().
struct JcSkinMeshOptions {
    // Uniform player scale, applied AFTER skinning (section 3.3). Must be
    // finite and greater than zero.
    float uniform_scale = 1.0f;
};

// Skinned output: positions (and normals when bind normals are supplied),
// already scaled. Provenance fields split the evidence.
struct JcSkinnedMesh {
    std::vector<JcVec3> positions;
    // Skinned normals (rotated by the skin matrices' linear part and
    // renormalized); empty when no bind normals were supplied.
    std::vector<JcVec3> normals;
    // The §3.3 skinning formula and the §2.2 skin stream are decoded.
    JCProvenance provenance = JCProvenance::decoded;
    // The missing-bone redistribution to the nearest shipped ancestor is a
    // documented native simplification (section 3.1: "missing names
    // redistribute weight to the nearest shipped ancestor"); this label is
    // native whenever any influence was actually redistributed.
    JCProvenance remap_provenance = JCProvenance::native;
    // True when at least one weighted slot referenced a bone absent from the
    // rig and its weight was redistributed to a shipped ancestor.
    bool remapped = false;
};

// Computes skinned vertices. Inputs:
// - pose: the sampled bone poses (rig order; built from the same rig).
// - rig: the rig the poses came from; its bone names drive the by-name remap.
// - skeleton: the SKL skeleton the influences were resolved against; its
//   decoded parent links drive the missing-bone ancestor walk.
// - influences: the §2.2 skin stream (per-vertex u8 weights and palette
//   indices already resolved to global skeleton bone indices with
//   normalized weights by the RBMDL reader; zero-weight slots ignored).
// - bind_positions / bind_normals: SoA float3 streams (bind_normals may be
//   empty).
// - options: uniform scale applied after skinning.
//
// Per vertex: vertex = sum(normalized_weight_i * skin(bone_i) *
// bind_vertex), with weights renormalized after redistribution so they sum
// to 1.0 even when slots were dropped. Name-based remap (section 3.1, never
// slot position): each influence bone index is mapped to the rig bone with
// the same NAME; a bone absent from the rig walks up the skeleton's decoded
// parent chain to the nearest shipped ancestor (documented simplification;
// when no ancestor is shipped the weight is dropped and renormalized).
// Errors (malformed): pose bone count != rig bone count is the caller's
// invariant (pose is built from the rig), influence/position count mismatch,
// an influence bone index outside the skeleton, a non-finite bind value, a
// non-finite or non-positive uniform_scale. Provenance: decoded formulas +
// native remap flag.
[[nodiscard]] JCResult<JcSkinnedMesh>
jc_skin_mesh(const JcSkinPose &pose, const JcRig &rig, const Skeleton &skeleton,
             std::span<const RbmSkinInfluence> influences, std::span<const float> bind_positions,
             std::span<const float> bind_normals, const JcSkinMeshOptions &options = {});

// --- Determinism hashes (canonical FNV-1a over float bit patterns) ----------

// Canonical hash of a pose: FNV-1a 64 over the little-endian bit patterns of
// every float of every matrix, in rig order. Identical inputs hash
// bit-identically on every platform (no padding bytes: the matrices are
// std::array<float, 16>).
[[nodiscard]] std::uint64_t jc_skin_pose_hash(const JcSkinPose &pose) noexcept;

// Canonical hash of a skinned mesh: FNV-1a 64 over the bit patterns of every
// output float (positions then normals), plus the remapped flag.
[[nodiscard]] std::uint64_t jc_skin_mesh_hash(const JcSkinnedMesh &mesh) noexcept;

} // namespace just_godot
