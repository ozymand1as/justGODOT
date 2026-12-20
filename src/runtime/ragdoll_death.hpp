#pragma once

#include "assets/skeleton_reader.hpp"
#include "physics/ragdoll.hpp"
#include "runtime/combat.hpp"
#include "runtime/entity_registry.hpp"

#include <array>
#include <cstdint>

namespace just_godot {

// ---------------------------------------------------------------------------
// Ragdoll death (docs/playability-plan.md W6.6): wire the pure ragdoll model
// (src/physics/ragdoll.hpp, the decoded 11-part / 10-joint topology) to agent
// death, keep the PURE pose state in C++ (deterministic, checkpointable) and
// capture it into the existing versioned JCRagdollWarmState so a restored run
// continues matching.
//
// What is DECODED:
//  - the 11-part / 10-joint topology, the part shape classes and the stable
//    ordinal ranges (src/physics/ragdoll.hpp; decoding-reference section
//    7.11);
//  - the warm-state slot list (section 7.9) and its versioned blob format
//    (JCRagdollWarmState, magic "JCRW").
//
// What is NATIVE and labelled here (never presented as decoded):
//  - the pose solver: a position-based integration of the 11 part centres
//    under world gravity with the model rest offsets as joint targets. The
//    original solves the ragdoll through Havok/Jolt constraints; this pure
//    solver exists so the authoritative pose is process-independent and
//    checkpointable. JCPhysicsWorld::add_ragdoll mirrors the same model with
//    real Jolt bodies at a main-thread boundary (the session hook), but the
//    pure state below is the authority for determinism and saves;
//  - the death impulse scale, angular spread stream, ground friction and
//    damping constants (no shipped rig values; ragdoll.hpp labels the same
//    defaults native);
//  - the skeleton mapping: the skinned character skeleton supplies the
//    initial part placement and uniform scale when available (bone heads
//    accumulated from the decoded bind translations), else the documented
//    minimal 11-part model table is used. The solver's rest targets stay the
//    native model table either way.
//
// Determinism: fixed dt (the capsule fixed tick), fixed iteration order
// (parts 0..10, joints 0..9), fixed iteration count, splitmix64 angular spread
// from the caller seed. No wall clock, no map iteration, no Jolt ids in the
// state. Identical inputs produce bit-identical pose hashes.
// ---------------------------------------------------------------------------

// Native solver defaults (labelled; see the file comment).
inline constexpr float kJcRagdollDeathGravity = kJCCapsuleGravity; // world gravity
inline constexpr float kJcRagdollDeathLinearDamping = 0.05f;
inline constexpr float kJcRagdollDeathAngularDamping = 0.1f;
inline constexpr int kJcRagdollDeathConstraintIterations = 4;
inline constexpr float kJcRagdollDeathConstraintStiffness = 0.5f;
inline constexpr float kJcRagdollDeathGroundFriction = 0.6f;
inline constexpr float kJcRagdollDeathImpulseScale = 0.2f;
// Pelvis height above the feet at rest (derived from the native part table:
// the lowest leg part centre is -0.62 with a 0.16 capsule half height + 0.05
// radius, so the feet are -0.83 below the pelvis).
inline constexpr float kJcRagdollPelvisHeight = 0.83f;

struct JcRagdollDeathConfig {
    float gravity = kJcRagdollDeathGravity;
    float linear_damping = kJcRagdollDeathLinearDamping;
    float angular_damping = kJcRagdollDeathAngularDamping;
    int constraint_iterations = kJcRagdollDeathConstraintIterations;
    float constraint_stiffness = kJcRagdollDeathConstraintStiffness;
    float ground_friction = kJcRagdollDeathGroundFriction;
    float impulse_scale = kJcRagdollDeathImpulseScale;
};

// One part's pure pose state -- exactly the fields the warm state carries, so
// capture/restore is lossless for the solver.
struct JcRagdollPartState {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    bool active = true;
};

// One ragdoll death instance. `logical_index` is the stable ragdoll slot (the
// warm state's identity field); the session derives it from the agent's spawn
// index, so a restored warm state maps back to the same agent. `ticks` is an
// informational counter -- the warm state has no slot for it and the solver
// never reads it, so it cannot make a restored run diverge.
struct JcRagdollInstance {
    std::uint32_t logical_index = 0;
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    bool active = false;
    std::uint32_t ticks = 0;
    std::array<JcRagdollPartState, kJCRagdollPartCount> parts{};
};

// One death spawn description. `feet` is the agent's feet position, `yaw` the
// death facing, `velocity` the inherited body velocity, `impulse` the killing
// shot direction scaled by the config. `skeleton` is optional: when non-null
// and usable it supplies the initial part placement/scale (native mapping,
// see the file comment). `seed` drives the deterministic limb spread.
struct JcRagdollDeathSpawn {
    JcCombatVec3 feet{};
    float yaw = 0.0f;
    JcCombatVec3 velocity{};
    JcCombatVec3 impulse{};
    float scale = 1.0f;
    std::uint64_t seed = 0;
    const Skeleton *skeleton = nullptr;
};

// Initializes one ragdoll from a death. The parts start at the rest layout
// (skeleton-derived when available, else the model table), rotated by yaw,
// with the inherited velocity plus the impulse and a splitmix64 angular
// spread. An invalid (non-finite) spawn keeps the model rest pose and zero
// motion -- never NaN state.
JcRagdollInstance jc_ragdoll_death_init(std::uint32_t logical_index, SpawnIndex spawn_index,
                                        const JcRagdollDeathSpawn &spawn,
                                        const JcRagdollDeathConfig &config = {});

// Advances one fixed tick: ballistic integration of every active part,
// `constraint_iterations` position passes over the 10 joints (rest offset from
// the model table, inverse-mass weighted), then the terrain/ground plane
// clamp with friction. Pure function of the instance, the terrain and the
// config; the caller owns the terrain field.
void jc_ragdoll_death_step(JcRagdollInstance &instance, const TerrainHeightfield *terrain,
                           TerrainSourceSlot slot,
                           const JcRagdollDeathConfig &config = {}) noexcept;

// Captures the pure pose into the versioned warm state (previous_dt = the
// fixed tick; per-part pose/velocity/active; joint lambdas zero -- the pure
// solver has no constraint impulses to report; reserved slots zero).
JCRagdollWarmState jc_ragdoll_death_capture(const JcRagdollInstance &instance) noexcept;

// Restores a captured warm state: the logical index must match, every float
// must be finite and every active flag 0/1, else nothing is applied and false
// is returned. On success the parts are replaced exactly (the solver state is
// fully carried by the warm state, so a restored run continues matching).
bool jc_ragdoll_death_restore(JcRagdollInstance &instance,
                              const JCRagdollWarmState &state) noexcept;

// Canonical pose hash: the warm state's canonical hash (identical poses ->
// identical hashes; process-local ids never enter it).
std::uint64_t jc_ragdoll_pose_hash(const JcRagdollInstance &instance) noexcept;

// Derives the part rest offsets/scale from a skinned character skeleton
// (native mapping: bone heads accumulate the decoded parent-space bind
// translations; each part picks the first bone whose lowercased name contains
// one of its tokens; scale = skeleton height / model height clamped to
// [0.5, 2]). Returns false and leaves the outputs untouched when the skeleton
// has fewer than three usable bones -- the caller then uses the model table.
bool jc_ragdoll_layout_from_skeleton(const Skeleton &skeleton,
                                     std::array<std::array<float, 3>, kJCRagdollPartCount> &offsets,
                                     float &scale) noexcept;

} // namespace just_godot
