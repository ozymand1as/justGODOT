#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Step 4 remainder (docs/next-steps.md "Physics simulation integration"):
// the ragdoll piece — an 11-part / 10-joint Jolt ragdoll model with NATIVE
// masses/damping, a per-instance GroupFilterTable that disables only
// self-collision between the ragdoll's own parts, and the warm state as a
// SEPARATE VERSIONED data structure (never Jolt IDs, never Jolt SaveState
// streams). This is the pure, engine-independent seam: the model tables, the
// build description, the group-filter decision policy and the versioned warm
// state + its deterministic (de)serialization and canonical hash. The Jolt
// wiring lives in JCPhysicsWorld::add_ragdoll / capture_ragdoll_warm_state /
// restore_ragdoll_warm_state (jc_physics_world is the only translation unit
// that includes Jolt headers); this library links jc_core only.
//
// Provenance (docs/implementation-plan.md section 1.3 evidence vocabulary;
// docs/decoding-reference.md sections 7.9/7.11):
//
// DECODED (the shipped-original evidence exists in the repository):
// - the 11-part / 10-joint topology and the part shape classes: pelvis/torso
//   boxes, head sphere, upper/lower arm and leg capsules, swing-twist per
//   non-root part, per-ragdoll GroupFilterTable disabling only self-collision
//   (section 7.11: "N10.8 Jolt death ragdoll (11 parts, 10 joints: ...
//   swing-twist per non-root part, per-ragdoll GroupFilterTable disabling
//   only self-collision)"). The shipped assets contain NO ragdoll constraint
//   set, so the constraint set itself is runtime policy (section 7.11) — the
//   topology above is the decoded shape of that policy, the values below are
//   native.
// - the stable ordinal ranges for ragdoll parts (0x200000 + logical*64 +
//   part) and ragdoll joints (0x400000 + logical*64 + joint) and the logical
//   bound < 0x8000 (section 7.9; implemented by src/physics/stable_order.hpp).
// - the warm-state slot list: "joint point/motor lambdas, contact manifolds
//   and friction lambdas, sleep spheres/timers, previous dt, kinematic capsule
//   previous transforms, ... vehicle controller history, canonical
//   stable-ordinal recreation including reversed creation order" (section
//   7.9 warm-start coverage). The slots below mirror that list.
// - the bit-exactness requirement: "recreated and permuted ragdolls are
//   bit-exact over 85 steps including inter-ragdoll contacts" (section 7.9
//   results); the tests gate exactly that.
//
// NATIVE (deliberate approximation — labelled, never presented as decoded):
// - the concrete masses, damping, friction and restitution: section 7.11 is
//   explicit ("Masses/damping/friction/restitution are labelled defaults, not
//   decoded rig values"). The tables below are the labelled defaults.
// - the concrete rest-pose layout (part offsets/sizes), the joint pivots,
//   twist/plane axes and the joint limits: runtime policy values (section
//   7.11: construction is runtime policy); they follow the upright-Y-up
//   convention of the world (gravity (0, -22, 0), sections 7.8/7.10).
// - the group-filter scope: the plan bullet says the GroupFilterTable
//   "disables only self-collision"; this seam reads "self-collision" as EVERY
//   pair of the ragdoll's own parts (the task contract: "each ragdoll
//   instance ignores collisions with its own parts but collides with
//   everything else"), which is wider than the shipped Jolt parent-child-only
//   variant (Jolt's RagdollSettings::DisableParentChildCollisions). Labelled
//   native interpretation.
// - the warm-state slots the pinned Jolt v5.7.0 public API does NOT expose
//   (contact manifolds, sleep-test spheres/timers, the kinematic-capsule and
//   vehicle histories): the SLOTS exist and are versioned (the plan's slot
//   list is decoded; the pinned library simply cannot fill them — the
//   original covered them through Jolt SaveState streams, which this seam
//   must never produce), zero-filled, and labelled reserved. Filling them
//   needs a Jolt patch (deferred, see the deferred list in the report).
// - joint point/motor lambdas, previous dt and the per-part pose/velocity/
//   activation ARE exposed by the pinned Jolt public API
//   (SwingTwistConstraint::GetTotalLambdaPosition/Twist/SwingY/SwingZ/Motor,
//   BodyInterface::GetCenterOfMassPosition/GetRotation/GetLinearVelocity/
//   GetAngularVelocity/IsActive) and are captured/restored for real.
//
// Deferred (documented, not invented here): ragdoll-driven animation
// blending; NPC integration; ragdoll<->vehicle history beyond the warm-state
// slot; per-body material assignment; writing joint lambdas back on restore
// (the pinned Jolt exposes no lambda setter — restore fails closed on a
// lambda mismatch instead of diverging silently); contact-manifold /
// sleep-sphere capture (needs a Jolt patch; the slots stay reserved).
//
// Determinism: no wall clock, no randomness, no map-iteration order (every
// container below is a fixed-size array). Identical inputs produce identical
// bytes, identical hashes and — through JCPhysicsWorld — bit-identical
// simulation state.
// ---------------------------------------------------------------------------

// The ragdoll part count (decoded topology, section 7.11).
inline constexpr std::size_t kJCRagdollPartCount = 11;
// The ragdoll joint count (decoded topology, section 7.11: one swing-twist
// per non-root part; the root is the pelvis).
inline constexpr std::size_t kJCRagdollJointCount = 10;

// The ragdoll part identities (decoded topology, section 7.11: pelvis/torso
// boxes, head sphere, upper/lower arm and leg capsules). The order is the
// part-lane order: stable ordinal = 0x200000 + logical*64 + part index
// (section 7.9), so the order is part of the decoded contract.
enum class JCRagdollPartKind : std::uint8_t {
    pelvis = 0,      // the ragdoll root (no joint attaches to it)
    torso = 1,       // spine joint -> pelvis
    head = 2,        // neck joint -> torso
    upper_arm_l = 3, // shoulder_l joint -> torso
    upper_arm_r = 4, // shoulder_r joint -> torso
    lower_arm_l = 5, // elbow_l joint -> upper_arm_l
    lower_arm_r = 6, // elbow_r joint -> upper_arm_r
    upper_leg_l = 7, // hip_l joint -> pelvis
    upper_leg_r = 8, // hip_r joint -> pelvis
    lower_leg_l = 9, // knee_l joint -> upper_leg_l
    lower_leg_r = 10 // knee_r joint -> upper_leg_r
};

// The ragdoll joint identities (decoded topology, section 7.11). The order
// is the joint-lane order: stable ordinal = 0x400000 + logical*64 + joint
// index (section 7.9); the joint priority AND the stamped constraint ordinal
// both derive from it, so the solver order is permutation-stable.
enum class JCRagdollJointKind : std::uint8_t {
    spine = 0,      // torso -> pelvis
    neck = 1,       // head -> torso
    shoulder_l = 2, // upper_arm_l -> torso
    shoulder_r = 3, // upper_arm_r -> torso
    elbow_l = 4,    // lower_arm_l -> upper_arm_l
    elbow_r = 5,    // lower_arm_r -> upper_arm_r
    hip_l = 6,      // upper_leg_l -> pelvis
    hip_r = 7,      // upper_leg_r -> pelvis
    knee_l = 8,     // lower_leg_l -> upper_leg_l
    knee_r = 9      // lower_leg_r -> upper_leg_r
};

// The part shape kinds the ragdoll model uses (a subset of the world's
// JCPhysicsShapeKind — this library stays independent of jc_physics_world).
// The world maps these onto JCPhysicsShapeKind at build time.
enum class JCRagdollShapeKind : std::uint8_t {
    box,
    sphere,
    capsule,
};

// One part of the native model (all values NATIVE labelled defaults —
// section 7.11: "Masses/damping/friction/restitution are labelled defaults,
// not decoded rig values"; the shape KIND is decoded, the concrete numbers
// are not). Contracts: half_extents/radius/capsule_half_height > 0 per kind;
// mass > 0; damping/friction/restitution >= 0; every float finite.
struct JCRagdollPartModel {
    JCRagdollPartKind kind = JCRagdollPartKind::pelvis;
    JCRagdollShapeKind shape = JCRagdollShapeKind::box;
    std::array<float, 3> half_extents{}; // box only
    float radius = 0.0f;                 // sphere/capsule
    float capsule_half_height = 0.0f;    // capsule (Jolt cylinder half height)
    std::array<float, 3> local_offset{}; // the part COM in root-local rest pose
    float mass = 1.0f;
    float linear_damping = 0.05f;
    float angular_damping = 0.05f;
    float friction = 0.2f;
    float restitution = 0.0f;
};

// One joint of the native model (NATIVE labelled policy: the swing-twist
// constraint KIND is decoded, section 7.11; the concrete pivot/axes/limits
// are runtime-policy values). The constraint frames follow the world-space
// shared-pivot convention of the pinned Jolt's own ragdoll loader
// (RagdollLoader: mPosition1 == mPosition2, one twist axis for both bodies):
// the pivot/twist/plane axes are ROOT-LOCAL at rest; JCPhysicsWorld rotates
// them by the root rotation at build time. Contracts: child/parent in
// 0..kJCRagdollPartCount-1; twist/plane axes unit and orthogonal;
// twist_min <= twist_max, both in [-pi, pi]; cone/plane half angles in
// [0, pi/2]; every float finite.
struct JCRagdollJointModel {
    JCRagdollJointKind kind = JCRagdollJointKind::spine;
    std::uint32_t child_part = 0;
    std::uint32_t parent_part = 1;
    std::array<float, 3> pivot_local{};                      // the shared joint pivot, root-local
    std::array<float, 3> twist_axis_local{0.0f, 1.0f, 0.0f}; // the limb long axis
    std::array<float, 3> plane_axis_local{0.0f, 0.0f, 1.0f}; // forward
    float twist_min = -1.5707963f;                           // rad (-90 degrees, native default)
    float twist_max = 1.5707963f;                            // rad (+90 degrees, native default)
    float normal_half_cone = 1.3962634f;                     // rad (~80 degrees, native default)
    float plane_half_cone = 0.0872665f;                      // rad (~5 degrees, native default)
};

// The native part model table, indexed by part (0..kJCRagdollPartCount-1,
// the decoded lane order above). Deterministic; no iteration order.
[[nodiscard]] const JCRagdollPartModel &jc_ragdoll_part_model(std::size_t part) noexcept;
// The native joint model table, indexed by joint (0..kJCRagdollJointCount-1,
// the decoded lane order above). Deterministic; no iteration order.
[[nodiscard]] const JCRagdollJointModel &jc_ragdoll_joint_model(std::size_t joint) noexcept;

// One ragdoll build description (pure data; JCPhysicsWorld::add_ragdoll
// consumes it). Contracts:
// - root_position is the world-space pelvis COM; root_rotation is the
//   world-space root orientation in (x, y, z, w) order and must be non-zero
//   (the world normalizes it once, the same deterministic rule as
//   JCPhysicsBodyDesc rotations);
// - linear_velocity/angular_velocity are the initial velocities of ALL
//   eleven parts (m/s, rad/s);
// - logical_index is the ragdoll's stable logical slot: it drives the stable
//   ordinals (part: 0x200000 + logical*64 + part, joint: 0x400000 +
//   logical*64 + joint, section 7.9) and identifies the ragdoll inside the
//   versioned warm state. It must be < 0x8000 (section 7.9) and unique per
//   world (JCPhysicsWorld enforces both);
// - collision_group_id is the Jolt collision-group identity of the instance:
//   every part of one ragdoll carries it, parts of DIFFERENT ragdolls must
//   carry different ids (JCPhysicsWorld enforces uniqueness within the
//   world), and it must not be 0xFFFFFFFF (Jolt's cInvalidGroup, which would
//   bypass the group filter). Parts with the same group id and the same
//   group-filter table consult the table; the table disables every
//   intra-instance pair, so the instance ignores collisions with its own
//   parts while colliding with everything else (the group filter of
//   section 7.11).
struct JCRagdollDesc {
    std::array<float, 3> root_position{};
    std::array<float, 4> root_rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    std::uint32_t logical_index = 0;
    std::uint32_t collision_group_id = 0;
};

// Jolt's CollisionGroup::cInvalidGroup value (the "no group" sentinel): a
// body on it always collides (the group filter is bypassed). The ragdoll
// seam rejects it as a collision_group_id (the filter must apply).
inline constexpr std::uint32_t kJCRagdollNoCollisionGroup = 0xFFFFFFFFu;

// The pure group-filter decision policy (the decision the per-instance
// JPH::GroupFilterTable + per-part collision groups implement, modelled
// without Jolt so it is unit-testable). `group_*` is the ragdoll instance's
// collision-group id (kJCRagdollNoCollisionGroup for a groupless body —
// every non-ragdoll body); `sub_*` is the part-lane index of the body.
// Rules (matching Jolt's GroupFilterTable::CanCollide for the arrangement
// this seam builds):
// - a body without a group (kJCRagdollNoCollisionGroup) always collides;
// - bodies in different ragdoll instances collide (inter-ragdoll contacts
//   ARE simulated, section 7.9);
// - bodies in the same instance and the same part lane never collide (Jolt's
//   rule; a body never pairs with itself anyway);
// - bodies in the same instance, different part lanes: the instance's table
//   disables EVERY intra-instance part pair (the native "self-collision"
//   scope above), so they never collide.
[[nodiscard]] inline bool jc_ragdoll_group_pair_can_collide(std::uint32_t group_a,
                                                            std::uint32_t sub_a,
                                                            std::uint32_t group_b,
                                                            std::uint32_t sub_b) noexcept {
    if (group_a == kJCRagdollNoCollisionGroup || group_b == kJCRagdollNoCollisionGroup)
        return true;
    if (group_a != group_b)
        return true;
    if (sub_a == sub_b)
        return false;
    // The per-instance GroupFilterTable disables every intra-instance pair.
    return false;
}

// ---------------------------------------------------------------------------
// The versioned warm state (docs/next-steps.md step 4: "warm state (contacts,
// joint lambdas, sleep spheres/timers, previous dt, kinematic capsule history,
// vehicle history) as separate versioned data — never Jolt IDs/SaveState
// streams"). A SEPARATE, self-contained, versioned structure: fixed-size
// plain data, a version tag, its own magic + payload hash, deterministic
// little-endian (de)serialization and a canonical hash. It carries NO Jolt
// type, NO BodyID, NO handle and NO SaveState stream: the ragdoll is
// identified by its logical_index (the stable slot, section 7.9), parts by
// their part-lane index, joints by their joint-lane index. That is what makes
// it cross-process stable: two processes that built the same ragdoll from the
// same description produce bit-identical blobs even though their process-
// local Jolt body ids/handles differ.
//
// Slot coverage (the decoded slot list of section 7.9, mapped to what the
// pinned Jolt v5.7.0 public API exposes):
// - per part: pose (COM position + rotation), linear/angular velocity and
//   the activation (sleep) state — captured and restored for real;
// - per joint: the point/swing/twist/motor Lagrange multipliers
//   (SwingTwistConstraint::GetTotalLambdaPosition/Twist/SwingY/SwingZ/Motor)
//   — captured for real; restore FAILS CLOSED on a mismatch (the pinned
//   library exposes no lambda setter; writing them back needs a Jolt patch,
//   deferred);
// - previous_dt — captured for real (the world's fixed step);
// - contact manifolds + friction lambdas, sleep-test spheres/timers,
//   kinematic-capsule previous transforms and the vehicle controller
//   history: the SLOTS exist and are versioned; the pinned Jolt public API
//   does not expose them (the original covered them through Jolt SaveState
//   streams, which this seam never produces), so they are zero-filled and
//   labelled reserved. Filling them needs a Jolt patch (deferred).
// ---------------------------------------------------------------------------

// The warm-state blob magic "JCRW" (stored little-endian) and format version.
// Appending a schema bumps kJCRagdollWarmStateFormatVersion and the size
// constants; older versions stay readable by the reader (the version check
// below accepts every version this library knows).
inline constexpr std::uint32_t kJCRagdollWarmStateMagic = 0x5752434Au; // "JCRW"
inline constexpr std::uint16_t kJCRagdollWarmStateFormatVersion = 1;
// Header layout (little-endian, 24 bytes):
//   0   4   magic (kJCRagdollWarmStateMagic)
//   4   2   format_version (kJCRagdollWarmStateFormatVersion)
//   6   2   reserved (must be 0)
//   8   4   payload_size (bytes after the header; must equal
//           kJCRagdollWarmStatePayloadBytes for the version)
//   12  8   payload_hash (FNV-1a over the payload bytes)
//   20  4   reserved (must be 0)
inline constexpr std::size_t kJCRagdollWarmStateHeaderBytes = 24;

// The reserved-slot caps (NATIVE labels: fixed caps keep the layout
// versioned and fixed-size; the pinned Jolt exposes no contact/sleep data to
// fill them with, so they stay zero in this increment).
inline constexpr std::uint32_t kJCRagdollWarmStateMaxContacts = 16;
inline constexpr std::uint32_t kJCRagdollWarmStateCapsuleHistorySlots = 2;

// One part's warm-state record. The pose/velocity/activation fields are
// captured for real; the sleep-test sphere/timer fields are reserved (zero;
// the pinned Jolt does not expose them — section 7.9 lists them as warm-state
// slots, the slot exists so a future Jolt patch can fill it without a format
// change).
struct JCRagdollWarmStatePart {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    std::uint32_t active = 0; // 1 = active, 0 = sleeping (the Jolt activation state)
    std::array<std::array<float, 3>, 3> sleep_spheres{}; // reserved (zero; not exposed)
    float sleep_timer = 0.0f;                            // reserved (zero; not exposed)
};

// One joint's warm-state record: the Lagrange multipliers of the last
// physics update (the "joint point/motor lambdas" of section 7.9). Captured
// for real via the pinned Jolt public API; restore fails closed on a
// mismatch (no public setter — deferred Jolt patch).
struct JCRagdollWarmStateJoint {
    std::array<float, 3> point_lambda{}; // the point-constraint impulse
    float twist_lambda = 0.0f;           // the twist-limit impulse
    float swing_y_lambda = 0.0f;         // the swing-Y-limit impulse
    float swing_z_lambda = 0.0f;         // the swing-Z-limit impulse
    std::array<float, 3> motor_lambda{}; // the motor impulses (motors off: zero)
};

// One contact-manifold warm-state record (RESERVED: zero-filled; the pinned
// Jolt v5.7.0 public API exposes no contact manifolds — section 7.9 lists
// them as warm-state slots and the original covered them through Jolt
// SaveState streams, which this seam never produces). The body/sub-shape
// fields are LANE indices (part-lane 0..10), never Jolt ids/sub-shape ids.
struct JCRagdollWarmStateContact {
    std::uint16_t part_a = 0;
    std::uint16_t part_b = 0;
    std::uint32_t sub_shape_a = 0;
    std::uint32_t sub_shape_b = 0;
    std::array<float, 3> normal{};
    std::array<float, 3> point{};
    float separation = 0.0f;
    std::array<float, 3> lambda{}; // the friction/normal lambdas
};

// The kinematic-capsule history slot (RESERVED: zero-filled; the player
// capsule is a separate system — section 7.9 lists "kinematic capsule
// previous transforms" as warm-state slots; the slots exist so the integration
// can fill them without a format change). Two previous (position, rotation)
// pairs, most recent last.
struct JCRagdollWarmStateCapsuleHistorySlot {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
};

// The vehicle-history slot (RESERVED: zero-filled; "ragdoll<->vehicle history
// beyond the warm-state slot" is deferred by the increment contract — section
// 7.9 lists "vehicle controller history" as a warm-state slot). The fields
// mirror the world's vehicle readback so a future integration can fill them
// without a format change.
struct JCRagdollWarmStateVehicleHistory {
    float engine_rpm = 0.0f;
    float clutch_slip_rpm = 0.0f;
    float clutch_transmitted_torque = 0.0f;
    std::int32_t current_gear = 0;
    std::array<std::array<float, 4>, 4> wheel_state{}; // contact, suspension, omega, steer
    float axle_force = 0.0f;
    float engine_omega = 0.0f;
};

// The full versioned warm state of one ragdoll. Fixed-size plain data (no
// vectors, no iteration order): identical simulation state -> identical
// struct -> identical serialized bytes -> identical canonical hash.
struct JCRagdollWarmState {
    std::uint32_t logical_index = 0; // the ragdoll's stable slot (section 7.9)
    float previous_dt = 0.0f;        // the dt the capture was taken under
    std::array<JCRagdollWarmStatePart, kJCRagdollPartCount> parts{};
    std::array<JCRagdollWarmStateJoint, kJCRagdollJointCount> joints{};
    std::uint32_t contact_count = 0; // reserved (zero in this increment)
    std::array<JCRagdollWarmStateContact, kJCRagdollWarmStateMaxContacts> contacts{};
    std::array<JCRagdollWarmStateCapsuleHistorySlot, kJCRagdollWarmStateCapsuleHistorySlots>
        capsule_history{};
    JCRagdollWarmStateVehicleHistory vehicle_history{};
};

// The serialized payload size in bytes for the current format version
// (derived, not hard-coded: the layout constants below are the single source
// of truth; the serializer/validator enforce them).
inline constexpr std::size_t kJCRagdollWarmStatePartRecordBytes =
    3 * 4 + 4 * 4 + 3 * 4 + 3 * 4 + 4 + 3 * 3 * 4 + 4;                                        // 96
inline constexpr std::size_t kJCRagdollWarmStateJointRecordBytes = 3 * 4 + 4 + 4 + 4 + 3 * 4; // 36
inline constexpr std::size_t kJCRagdollWarmStateContactRecordBytes =
    2 + 2 + 4 + 4 + 3 * 4 + 3 * 4 + 4 + 3 * 4;                                      // 52
inline constexpr std::size_t kJCRagdollWarmStateCapsuleRecordBytes = 3 * 4 + 4 * 4; // 28
inline constexpr std::size_t kJCRagdollWarmStatePayloadBytes =
    4 + 4 + kJCRagdollPartCount * kJCRagdollWarmStatePartRecordBytes +
    kJCRagdollJointCount * kJCRagdollWarmStateJointRecordBytes + 4 +
    kJCRagdollWarmStateMaxContacts * kJCRagdollWarmStateContactRecordBytes +
    kJCRagdollWarmStateCapsuleHistorySlots * kJCRagdollWarmStateCapsuleRecordBytes + 4 * 4 +
    4 * 4 * 4 + 4 + 4; // header fields + parts + joints + contacts + capsule + vehicle
inline constexpr std::size_t kJCRagdollWarmStateBlobBytes =
    kJCRagdollWarmStateHeaderBytes + kJCRagdollWarmStatePayloadBytes;

// Serialize one warm state to its versioned blob (magic + version + sizes +
// payload hash + payload; all integers little-endian, floats by IEEE-754 bit
// pattern — the same encoding rule as the save system). Inputs: the warm
// state. Outputs: the blob bytes (exactly kJCRagdollWarmStateBlobBytes).
// Errors (invalid_argument): a non-finite float anywhere in the state (never
// coerced, rejected). Deterministic: identical states produce identical
// bytes. The blob carries no Jolt id/handle (the logical/part/joint lane
// indices are the only identities), so it is cross-process stable.
JCResult<std::vector<std::uint8_t>>
jc_ragdoll_warm_state_serialize(const JCRagdollWarmState &state);

// Validate + deserialize one blob, in that order: every structural check
// (magic, format version, reserved fields, payload size, payload hash, exact
// consumption) and the finiteness of every float run BEFORE the struct is
// produced, so a rejected blob cannot touch caller state. Inputs: the blob
// bytes. Outputs: the decoded warm state. Errors (malformed): the named
// reasons below, greppable lowercase. Deterministic.
//   bad magic | unknown format version | reserved field nonzero |
//   payload size mismatch | truncated data | hash mismatch | trailing bytes |
//   non-finite value
JCResult<JCRagdollWarmState> jc_ragdoll_warm_state_deserialize(std::span<const std::uint8_t> bytes);

// The canonical 64-bit hash of one warm state: FNV-1a over the serialized
// payload bytes in fixed field order (the same bytes the blob's payload_hash
// covers). Identical states -> identical hash; no iteration-order dependence
// (fixed array order throughout). Used by the determinism gates.
std::uint64_t jc_ragdoll_warm_state_hash(const JCRagdollWarmState &state) noexcept;

// Rotate one root-local vector by a (x, y, z, w) quaternion (the standard
// formula, plain float: deterministic, same input -> same bits; the identity
// quaternion returns the input unchanged). Used by JCPhysicsWorld to place
// the rest-pose joint pivots/axes in world space. Inputs: q (any length —
// the result scales with it; callers pass the normalized root rotation), v.
[[nodiscard]] inline std::array<float, 3>
jc_ragdoll_rotate_by_rotation(const std::array<float, 4> &q,
                              const std::array<float, 3> &v) noexcept {
    const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    // t = 2 * cross(q.xyz, v); v' = v + qw * t + cross(q.xyz, t)
    const float tx = 2.0f * (qy * v[2] - qz * v[1]);
    const float ty = 2.0f * (qz * v[0] - qx * v[2]);
    const float tz = 2.0f * (qx * v[1] - qy * v[0]);
    return {v[0] + qw * tx + (qy * tz - qz * ty), v[1] + qw * ty + (qz * tx - qx * tz),
            v[2] + qw * tz + (qx * ty - qy * tx)};
}

} // namespace just_godot
