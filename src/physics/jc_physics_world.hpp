#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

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
// (The step 4 terrain heightfield body added below keeps that property: its
// description is plain float/span data; the Jolt HeightFieldShape is built
// inside the .cpp only.)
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
// Stage 2 (the PFX mapping increment, src/physics/pfx_shape_mapping.*) added
// the basic shape set (capsule, convex hull, one-level compound), the
// section 7.7 COM/shape-offset rule (shape_offset), the surface/motion
// fields and the verbatim inertia override. Still deliberately NOT here,
// deferred to later increments: storage-mesh/mesh-shape bodies, MOPP terrain
// flattening and BV child selection (reference sections 7.2-7.7; the step 4
// terrain heightfield body added below covers the height-cache terrain
// collision only), collision filters
// (section 7.6 — step 4 adds only the water-proxy exclusion below; general
// layer/group filtering stays deferred), the capsule controller (section
// 7.10), land/sea vehicles and buoyancy (sections 7.4/7.5/7.12-7.16),
// ragdolls (section 7.11), warm state / sleep serialization / checkpoints
// (section 7.9, plan section 9.2), and the Godot GDExtension wrapper.
// Bodies cannot be removed at this stage; the world lifetime is the
// simulation lifetime.
//
// Step 4 (docs/next-steps.md) added three contained pieces on top of this
// foundation: the water-proxy body flag (JCPhysicsBodyDesc::water_proxy —
// logical-world membership with Jolt collision exclusion), the pure
// stable-ordinal policy in src/physics/stable_order.hpp (the ordinal values
// stamped into the field below; this world stays the mechanical consumer of
// whatever ordinal the caller stamps) and the terrain heightfield collision
// (add_terrain_heightfield below + the pure byte/resample/placement layer in
// src/physics/terrain_collision.*; docs/handoff.md decision D1: the runtime
// collision heightfield is BYTE, docs/decoding-reference.md sections 5.1/7.7).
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

// Collision shape kinds (stage 1: boxes and spheres; stage 2 adds the basic
// PFX shape set of reference section 7.3/7.7 — capsules, convex hulls and
// one-level static-style compounds. The step 4 terrain heightfield is not a
// JCPhysicsBodyDesc kind: it is its own static-body entry point
// (add_terrain_heightfield). Storage-mesh bodies, MOPP terrain flattening,
// BV child selection, multispheres and mesh shapes remain deferred).
enum class JCPhysicsShapeKind : std::uint8_t {
    box,         // axis-aligned box in body space; uses box_half_extents
    sphere,      // sphere; uses sphere_radius
    capsule,     // Y-axis capsule; uses the capsule_* fields
    convex_hull, // convex hull; uses convex_vertices + convex_radius
    compound,    // primitive children; uses compound_children
};

// Convex-hull vertex cap: Jolt v5.7.0 ConvexHullShape::cMaxPointsInHull.
// add_body rejects beyond it; the PFX mapping layer checks the same bound.
inline constexpr std::size_t kJCPhysicsWorldMaxConvexHullPoints = 256;

// Body motion kinds. `static_` is spelled with a trailing underscore because
// `static` is a C++ keyword; it maps to Jolt's EMotionType::Static.
enum class JCPhysicsMotionKind : std::uint8_t {
    dynamic, // simulated; mass applies (stage 1: no kinematic bodies yet)
    static_, // immovable (ground placeholder); mass is ignored
};

// One body description. Contracts:
// - every float in position/rotation/mass must be finite (non-finite values
//   are rejected, never coerced); the stage 2 fields follow the same rule;
// - box bodies need all three box_half_extents > 0; sphere bodies need
//   sphere_radius > 0; capsule bodies need capsule_radius > 0 and
//   capsule_half_height > 0 (the Jolt cylinder half height; the PFX mapping
//   derives it from the authored endpoints); convex-hull bodies need
//   4..kJCPhysicsWorldMaxConvexHullPoints convex_vertices and a finite
//   convex_radius >= 0; compound bodies need at least one compound_children
//   entry and every child is a validated primitive (box/sphere/capsule;
//   nested compounds are not supported at this stage); the unused dimension
//   fields of the other shape kinds are ignored;
// - dynamic bodies need mass > 0 (kg); static_ bodies ignore mass;
// - rotation is a world-space quaternion in (x, y, z, w) order; Jolt asserts
//   unit quaternions in its rotation paths (tolerance 1e-5), so every
//   rotation (body, capsule axis, compound child) is normalized once at
//   body creation — deterministically, and bit-identical for the identity
//   quaternion; a zero-length quaternion is rejected;
// - position is the world-space body position, which in Jolt IS the center
//   of mass of the placed shape (a Jolt body position is its COM: Jolt adds
//   the shape's own center-of-mass offset to the position it is given, so
//   with shape_offset zero and a centered primitive the COM equals
//   position);
// - shape_offset is the reference section 7.7 COM/shape-offset rule: the
//   whole shape is translated by shape_offset relative to the body position
//   (the PFX mapping sets it to -c, c = decoded_com - mesh_local_centre);
//   zero leaves the shape centered on the body (the stage 1 behavior);
// - friction/restitution/linear_damping/angular_damping default to the Jolt
//   defaults so stage 1 descriptions behave exactly as before; negative
//   values are clamped to zero (labelled policy: Jolt requires non-negative
//   combine inputs);
// - linear_velocity/angular_velocity are set on the body (ignored by
//   static bodies);
// - provided_inertia false (the stage 1 default) keeps the CalculateInertia
//   path; true takes mass and the inertia_diagonal verbatim via Jolt's
//   MassAndInertiaProvided (the PFX tensor diagonal of reference section
//   7.2, M61 Unicorn trace: scalar tensor bytes reach motion verbatim). All
//   three diagonal lanes must then be finite and > 0;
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

    // --- Stage 2 additive fields (defaults preserve the stage 1 behavior) ----

    // Capsule (JCPhysicsShapeKind::capsule): the capsule is centered on
    // capsule_offset with its axis along capsule_axis_rotation * +Y; the
    // cylinder half height plus the radius bound each end.
    float capsule_radius = 0.0f;
    float capsule_half_height = 0.0f;
    std::array<float, 4> capsule_axis_rotation{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<float, 3> capsule_offset{};
    // Convex hull (JCPhysicsShapeKind::convex_hull): body-local vertices and
    // the Jolt convex radius (the PFX shape margin flows in here; the Jolt
    // default is 0.05, matching the corpus margin).
    float convex_radius = 0.05f;
    std::vector<std::array<float, 3>> convex_vertices;
    // Compound (JCPhysicsShapeKind::compound): one level of primitive
    // children, each placed by offset/rotation in body space.
    struct CompoundChild {
        JCPhysicsShapeKind shape = JCPhysicsShapeKind::box; // box/sphere/capsule only
        std::array<float, 3> half_extents{};
        float radius = 0.0f; // sphere radius or capsule radius
        float capsule_half_height = 0.0f;
        std::array<float, 4> capsule_axis_rotation{0.0f, 0.0f, 0.0f, 1.0f};
        std::array<float, 3> offset{};
        std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f};
        std::vector<std::array<float, 3>> convex_vertices;
        float convex_radius = 0.05f;
    };
    std::vector<CompoundChild> compound_children;
    // Reference section 7.7 COM/shape-offset rule (see the contract above).
    std::array<float, 3> shape_offset{};
    // Surface and motion (Jolt defaults; see the contract above).
    float friction = 0.2f;
    float restitution = 0.0f;
    float linear_damping = 0.05f;
    float angular_damping = 0.05f;
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    // Verbatim inertia override (see the contract above).
    bool provided_inertia = false;
    std::array<float, 3> inertia_diagonal{};

    // --- Step 4 additive fields (defaults preserve the earlier behaviour) ---

    // Water proxy (docs/next-steps.md step 4; docs/implementation-plan.md
    // section 7.2, M75: "Water proxy filtering differs between the main
    // collision world and the Jolt copy"): the body exists in the logical
    // world — it gets a handle, its transform stays queryable and the
    // broadphase still tracks it — but it is placed on a dedicated Jolt
    // object layer that the world's pair filter excludes from every
    // collision pair, so no body ever rests on it (a hull must not rest on
    // a solid sea plane). The flag changes nothing else: mass, surface and
    // motion fields still apply, and a non-water body collides exactly as
    // before. Buoyancy itself (reference sections 7.5/7.15/7.16) is a
    // later increment; this flag only removes the body from Jolt
    // collision. Default false preserves the stage 1/2 behaviour.
    bool water_proxy = false;
};

// One body transform snapshot. `position` is the world-space center of mass
// position; `rotation` is the world-space orientation in (x, y, z, w) order.
// Doubles coming out of Jolt (RVec3) are narrowed to float once, here; the
// narrowing is deterministic (same Jolt state -> same float bits).
struct JCPhysicsBodyTransform {
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
};

// Terrain heightfield cap: the maximum nodes per axis of a terrain
// heightfield body. The decoded island resample is 1023x1023 (512x512 at
// 64 m -> 2x -> 32 m nodes, decoding-reference sections 5.1/7.7); this cap
// leaves headroom for a future 2x (2045) without approaching Jolt's
// sub-shape-id limit (~32767) or overflowing the size check on 32-bit
// size_t. Later increments that need more raise it deliberately.
inline constexpr std::uint32_t kJCPhysicsWorldMaxTerrainHeightfieldSamples = 4096;

// One terrain heightfield collision body (step 4, docs/next-steps.md;
// docs/handoff.md decision D1: the runtime collision heightfield is BYTE —
// the samples below are the dequantized byte grid produced by
// src/physics/terrain_collision.*). Contracts:
// - samples is the row-major [j * sample_count + i] grid of world heights in
//   metres (the byte-dequantized collision heights); every sample must be
//   finite (never coerced); samples.size() must equal sample_count *
//   sample_count;
// - sample_count is the nodes-per-axis of the square grid and must be >= 2
//   and <= kJCPhysicsWorldMaxTerrainHeightfieldSamples (Jolt's heightfield
//   needs at least 2 samples per axis);
// - node_spacing is the metres between neighbouring nodes (> 0, finite; 32 m
//   for the decoded 64 m analytic grid resampled 2x, decoding-reference
//   section 7.7);
// - position is the body position = the section 1007 terrain Jolt offset
//   `terrain.origin - scene_origin` including `-scene_origin.y`
//   (decoding-reference section 1007; terrain_collision produces it from the
//   terrain data). HeightFieldShape's center of mass is zero, so the body
//   position IS the shape origin: node (i, j) lands at position +
//   (i * node_spacing, sample, j * node_spacing);
// - friction is the terrain surface friction (Jolt combine rule applies;
//   negative values clamp to zero, the same labelled policy as
//   JCPhysicsBodyDesc); the heightfield carries no per-quad material list at
//   this stage (Jolt's default surface material);
// - stable_ordinal is stamped into the patched Jolt body field exactly as for
//   JCPhysicsBodyDesc; callers place the terrain body on the terrain stable
//   slot (jc_stable_class_base(JCPhysicsBodyClass::terrain) = 0x100000,
//   decoding-reference section 7.9).
// The body is created static and active on the default collision object
// layer (it collides with everything; the water-proxy exclusion of step 4
// applies to water_proxy bodies only, and the general layer/group filter of
// reference section 7.6 stays deferred).
struct JCPhysicsTerrainDesc {
    std::span<const float> samples;
    std::uint32_t sample_count = 0;
    float node_spacing = 0.0f;
    std::array<float, 3> position{};
    float friction = 0.2f; // the JCPhysicsBodyDesc default friction
    std::uint32_t stable_ordinal = 0;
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
    // mapping (collision filters are deferred, reference section 7.6 —
    // except the step 4 water-proxy object layer, which the pair filter
    // excludes from every collision pair) and gravity
    // kJCPhysicsWorldDefaultGravity. Infallible.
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

    // Adds one static terrain heightfield collision body per the
    // JCPhysicsTerrainDesc contract and returns its handle (same handle
    // rules as add_body: the body counts toward kJCPhysicsWorldMaxBodies,
    // handles stay valid for the world lifetime). The heightfield is the
    // step 4 terrain collision surface (docs/next-steps.md step 4,
    // docs/handoff.md decision D1 byte resolution): bodies placed above it
    // collide with the ground through Jolt's heightfield narrow phase. The
    // samples are consumed once at creation (Jolt quantizes them internally
    // — see the .cpp for the labelled 16-bit substrate choice), so the
    // caller's buffer may be released right after the call.
    // Errors (invalid_argument): non-finite floats, sample_count < 2 or
    // > kJCPhysicsWorldMaxTerrainHeightfieldSamples, a samples/span size
    // mismatch (not sample_count * sample_count), or a full body pool;
    // (unsupported): Jolt rejected the shape or body despite valid inputs.
    // The description is never mutated.
    [[nodiscard]] JCResult<std::uint32_t> add_terrain_heightfield(const JCPhysicsTerrainDesc &desc);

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
