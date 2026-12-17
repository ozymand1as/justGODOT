#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace just_godot {

// ---------------------------------------------------------------------------
// M8 physics foundation (stage 1): the minimal deterministic rigid-body world
// JCPhysicsWorld over the pinned JoltPhysics v5.7.0 library (tag v5.7.0,
// commit cf16769bb0ede9c45d57d06068ff0689e9702f5c) with the stable-ordering
// patch applied (docs/implementation-plan.md sections 7.1/7.3/7.9,
// docs/decoding-reference.md sections 7.7/7.9).
//
// Substrate decision (plan section 7.1, option B): a dedicated world using
// the pinned Jolt library directly; Godot nodes (a later increment) stay
// presentation wrappers and never force a second physics world. This library
// is pure C++20 — no Godot, no archive, no file I/O — so CTest runs it
// headlessly (plan section 10). The public header carries no Jolt types.
//
// Determinism (plan sections 7.3/7.9/9.3, reference section 7.9): the world
// runs single-threaded (Jolt's JobSystemSingleThreaded executes every job
// inline on the calling thread), steps at a fixed dt with fixed gravity, and
// each body is stamped with the caller's stable ordinal into the patched
// Jolt field (BodyCreationSettings::mStableOrdinal). With the patch, contact
// sort keys, pair orientation, constraint/CCD tie-breaks and captured pair
// ordering are functions of the effective stable ordinal
// (stamped ? ordinal : 0x80000000 | BodyID) instead of process-local
// BodyIDs, so recreating the world in a different body creation order but
// with the same ordinals produces bit-identical transforms; the determinism
// tests in tests/cpp/test_physics_world.cpp gate this with exact compares.
//
// Fixed simulation constants (chosen and documented here, not invented
// silently):
// - gravity (0, -22, 0) m/s^2 — the original engine gravity recorded by the
//   native solver baseline and the capsule controller
//   (docs/decoding-reference.md sections 7.8/7.10);
// - dt = 1/120 s — the original engine's fixed physics step
//   (docs/decoding-reference.md section 7.10, "Fixed 1/120 s");
// - one collision substep per tick (Jolt Update inCollisionSteps = 1).
// Provenance: the constant values are decoded (the reference documents the
// original engine's values); the world itself is native substrate (plan
// section 7.1 option B).
//
// Stage 1 scope — deliberately NOT here, deferred to later increments:
// PFX -> Jolt shape and COM mapping (reference sections 7.2-7.7; note that a
// Jolt body position IS its center of mass, so the decoded "-c" shape-offset
// rule lands with the mapping step), collision filters (section 7.6), the
// capsule controller (section 7.10), land/sea vehicles and buoyancy
// (sections 7.4/7.5/7.12-7.16), ragdolls (section 7.11), warm state / sleep
// serialization / checkpoints (section 7.9, plan section 9.2), heightfield
// terrain collision, and the Godot GDExtension wrapper. Bodies cannot be
// removed at this stage; the world lifetime is the simulation lifetime.
//
// No serialization happens here, so endianness never arises; transforms are
// plain float arrays in a fixed (x, y, z) position and (x, y, z, w)
// quaternion layout. No hidden globals: every Jolt object lives inside the
// world's private Impl.
// ---------------------------------------------------------------------------

// The fixed default gravity vector (m/s^2), applied at construction
// (docs/decoding-reference.md sections 7.8/7.10). Provenance: decoded.
inline constexpr std::array<float, 3> kJCPhysicsWorldDefaultGravity{0.0f, -22.0f, 0.0f};

// The fixed simulation timestep in seconds (docs/decoding-reference.md
// section 7.10). Provenance: decoded.
inline constexpr float kJCPhysicsWorldDefaultDt = 1.0f / 120.0f;

// Body pool cap for this stage: add_body rejects beyond it (the Jolt system
// is initialized with the same cap). Stage 1 scenes are tiny; later
// increments that need more bodies raise this deliberately.
inline constexpr std::uint32_t kJCPhysicsWorldMaxBodies = 1024;

// Collision shape kinds (stage 1 subset of the reference section 7.2/7.3
// shape set; boxes and spheres only).
enum class JCPhysicsShapeKind : std::uint8_t {
    box,    // axis-aligned box in body space; uses box_half_extents
    sphere, // sphere; uses sphere_radius
};

// Body motion kinds. `static_` is spelled with a trailing underscore because
// `static` is a C++ keyword; it maps to Jolt's EMotionType::Static.
enum class JCPhysicsMotionKind : std::uint8_t {
    dynamic, // simulated; mass applies (stage 1: no kinematic bodies yet)
    static_, // immovable (ground placeholder); mass is ignored
};

// One body description. Contracts:
// - every float in position/rotation/mass must be finite (non-finite values
//   are rejected, never coerced);
// - box bodies need all three box_half_extents > 0; sphere bodies need
//   sphere_radius > 0; the unused dimension field of the other shape is
//   ignored;
// - dynamic bodies need mass > 0 (kg); static_ bodies ignore mass;
// - rotation is a world-space quaternion in (x, y, z, w) order; it is not
//   renormalized here (Jolt accepts it as authored);
// - position is the world-space body position, which in Jolt IS the center
//   of mass (a Jolt body position is its COM; the decoded "-c" shape-offset
//   rule of reference section 7.7 lands with the PFX mapping step);
// - stable_ordinal is stamped into the patched Jolt body field; 0 means
//   unstamped and falls back to the upstream BodyID ordering (the patch's
//   legacy path). Callers that need recreation/permutation determinism stamp
//   distinct ordinals from the stable ranges of reference section 7.9.
struct JCPhysicsBodyDesc {
    JCPhysicsShapeKind shape = JCPhysicsShapeKind::box;
    JCPhysicsMotionKind motion = JCPhysicsMotionKind::dynamic;
    std::array<float, 3> box_half_extents{};
    float sphere_radius = 0.0f;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    float mass = 1.0f;
    std::uint32_t stable_ordinal = 0;
};

// One body transform snapshot. `position` is the world-space center of mass
// position; `rotation` is the world-space orientation in (x, y, z, w) order.
// Doubles coming out of Jolt (RVec3) are narrowed to float once, here; the
// narrowing is deterministic (same Jolt state -> same float bits).
struct JCPhysicsBodyTransform {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
};

// A minimal deterministic rigid-body world over the pinned, patched Jolt
// (stage 1). Move-only; non-copyable. The constructor is infallible: it
// initializes a single-threaded Jolt system with fixed limits and the
// documented default gravity, so there is no failure path to report.
class JCPhysicsWorld {
public:
    // Constructs an empty world: performs Jolt's one-time process
    // initialization (default allocator, Factory instance, type/
    // collision-dispatch registration), then a single-threaded job system,
    // fixed body/pair/contact caps, all-object/all-collision broadphase
    // mapping (collision filters are deferred, reference section 7.6) and
    // gravity kJCPhysicsWorldDefaultGravity. Infallible.
    JCPhysicsWorld();
    ~JCPhysicsWorld();

    JCPhysicsWorld(const JCPhysicsWorld &) = delete;
    JCPhysicsWorld &operator=(const JCPhysicsWorld &) = delete;

    // Moves the world (the Jolt state travels with it; handles stay valid).
    JCPhysicsWorld(JCPhysicsWorld &&) noexcept;
    JCPhysicsWorld &operator=(JCPhysicsWorld &&) noexcept;

    // Overrides the gravity vector (m/s^2). Components are used exactly as
    // passed with no validation (stage 1: callers pass authored simulation
    // state); callers must keep them finite.
    // Default: kJCPhysicsWorldDefaultGravity.
    void set_gravity(const std::array<float, 3> &gravity);

    // The current gravity vector (m/s^2).
    [[nodiscard]] std::array<float, 3> gravity() const noexcept;

    // Adds one body per the description contract and returns its handle (the
    // index into this world's body list; handles are stable for the world
    // lifetime because stage 1 has no removal API). The body is created
    // active. Errors (invalid_argument): non-finite floats, non-positive box
    // half extents or sphere radius, non-positive dynamic mass, unknown
    // shape kind, or a full body pool; (unsupported): Jolt rejected the body
    // despite valid inputs. The description is never mutated.
    [[nodiscard]] JCResult<std::uint32_t> add_body(const JCPhysicsBodyDesc &desc);

    // Number of bodies added so far (handles 0..body_count()-1 are valid).
    [[nodiscard]] std::size_t body_count() const noexcept;

    // Advances the simulation by exactly one fixed tick of
    // kJCPhysicsWorldDefaultDt with one collision substep. Returns false
    // when Jolt reported a cache-full condition (ManifoldCacheFull /
    // BodyPairCacheFull / ContactConstraintsFull — some contacts were
    // ignored); with the stage 1 caps this cannot happen in the test scenes.
    // There is no variable-dt entry point at this stage: the fixed step is
    // the determinism contract (plan sections 7.9/9.3).
    bool step();

    // Returns the transform snapshot of one body. Errors (out_of_range):
    // handle >= body_count(). The snapshot narrows Jolt's double-precision
    // position to float exactly once (see JCPhysicsBodyTransform).
    [[nodiscard]] JCResult<JCPhysicsBodyTransform> get_transform(std::uint32_t handle) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace just_godot
