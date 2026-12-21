#pragma once

#include "core/jc_error.hpp"
#include "physics/ragdoll.hpp"
#include "physics/vehicle_engine.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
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
// fields and the verbatim inertia override. The step 4 remainder
// (docs/next-steps.md "PFX shapes -> Jolt (done) +") added the static mesh
// collider (JCPhysicsShapeKind::mesh, the decoded storage-mesh triangle
// soup) on top of that foundation; the PFX mapping resolves BV child
// selection (detailed child @0x08 for collision, bounding @0x04 broad-phase
// only) and MOPP one-leaf flattening before bodies reach this world. Still
// deliberately NOT here, deferred to later increments: multispheres and the
// hkMeshShape class (its subpart buffers are host pointers, never
// serialized), full MOPP multi-leaf expansion (reference sections 7.2-7.7;
// the step 4 terrain heightfield body added below covers the height-cache
// terrain collision only), collision filters
// (section 7.6 — step 4 adds only the water-proxy exclusion below; general
// layer/group filtering stays deferred), the capsule controller (section
// 7.10), land/sea vehicles and buoyancy (sections 7.4/7.5/7.12-7.16), and
// the Godot GDExtension wrapper. The step 4 remainder added the ragdoll
// piece below (section 7.11: the 11-part/10-joint model + the per-instance
// GroupFilterTable self-collision exclusion) and its versioned warm state
// (section 7.9 warm-start coverage; the separate versioned structure in
// src/physics/ragdoll.hpp — never Jolt IDs/SaveState streams).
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
// one-level static-style compounds; step 4 remainder adds the static mesh
// collider of the decoded storage-mesh triangle soup. The step 4 terrain
// heightfield is not a JCPhysicsBodyDesc kind: it is its own static-body
// entry point (add_terrain_heightfield). Multispheres and the hkMeshShape
// class (its subpart buffers are host pointers, never serialized) remain
// deferred; MOPP terrain arrives here as flattened primitives/meshes through
// the PFX mapping, and BV child selection is resolved in the PFX mapping).
enum class JCPhysicsShapeKind : std::uint8_t {
    box,         // axis-aligned box in body space; uses box_half_extents
    sphere,      // sphere; uses sphere_radius
    capsule,     // Y-axis capsule; uses the capsule_* fields
    convex_hull, // convex hull; uses convex_vertices + convex_radius
    compound,    // primitive children; uses compound_children
    mesh,        // static triangle soup; uses mesh_vertices + mesh_indices
                 // (+ mesh_materials, preserved verbatim; step 4 remainder)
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
//   nested compounds are not supported at this stage); mesh bodies are
//   STATIC-only (the PFX mapping sends dynamic storage meshes to the
//   convex-hull path, section 7.7: Jolt MeshShape has no mass properties),
//   need at least 3 mesh_vertices, at least 3 mesh_indices forming whole
//   triangle triples and every index within the vertex count; the unused
//   dimension fields of the other shape kinds are ignored;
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
    // --- Step 4 remainder additive fields (step 4 PFX shape classes) ----------
    //
    // Mesh (JCPhysicsShapeKind::mesh): the decoded storage-mesh triangle soup
    // as a STATIC mesh collider (docs/next-steps.md step 4 "PFX shapes ->
    // Jolt"; reference section 7.7: dynamic storage meshes become convex
    // hulls because Jolt MeshShape has no mass properties). mesh_indices are
    // triangle triples indexing mesh_vertices; mesh_materials are the authored
    // per-triangle material bytes, preserved verbatim for provenance — they
    // are NOT instantiated as Jolt materials at this stage (the Jolt material
    // list stays empty and every triangle uses material index 0; a labelled
    // native choice, since the authored bytes index the mesh's own material
    // table, not Jolt PhysicsMaterials). The shape-offset rule applies to the
    // mesh like every other shape kind.
    std::vector<std::array<float, 3>> mesh_vertices;
    std::vector<std::uint32_t> mesh_indices;
    std::vector<std::uint8_t> mesh_materials;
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

    // --- W8.1 additive fields (defaults preserve the earlier behaviour) ------
    //
    // Per-body gravity multiplier (Jolt MotionProperties::mGravityFactor via
    // BodyCreationSettings). The decoded sea chassis sets mGravityFactor =
    // 9.82/22 = 0.4464 (docs/decoding-reference.md section 7.16) so the
    // buoyancy gravity 9.82 applies against a world gravity of 22. Must be
    // finite; 1.0 (the Jolt default) preserves every earlier body exactly.
    float gravity_factor = 1.0f;
    // When true the finished shape is wrapped in Jolt's
    // OffsetCenterOfMassShape with center_of_mass_offset. This shifts the
    // reported center of mass WITHOUT moving the collision geometry (the
    // decorator contract), so a body pivot can sit at the decoded COM while
    // the hull keeps its authored mesh-local placement (reference section
    // 7.16: the sea chassis uses OffsetCenterOfMassShape(-shapeCOM) so the
    // provided tensor references the COM). Default false = unwrapped.
    bool center_of_mass_offset_enabled = false;
    std::array<float, 3> center_of_mass_offset{};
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

// --- Step 8 part 2 (docs/next-steps.md): the Jolt VehicleConstraint backend --
//
// The land-vehicle seam of docs/decoding-reference.md section 7.12 and the
// step 8 plan: a real Jolt VehicleConstraint (built through Jolt's
// WheeledVehicleController — the only supported VehicleController in
// v5.7.0) attached to a dynamic chassis body created through the existing
// add_body path, four ray-cast spring/damper wheels, the decoded engine/
// transmission curves mapped onto the Jolt controller and the native RPM/
// clutch engine model (src/physics/vehicle_engine.hpp) carried as checkpoint
// state and — in the native drive mode — applied as the drive torque.
//
// Explicit labels (docs/decoding-reference.md section 7.12, "Jolt clutch
// final policy" and the M33/M34 mapping notes):
// - steering sign is negated at the Jolt call site ONLY
//   (SetDriverInput(forward, -steering, brake, handbrake)); every backend
//   keeps the native +1 = right convention;
// - any nonzero driver input wakes a sleeping chassis;
// - the Jolt clutch strength is the labelled stand-in max(derived, 100)
//   (five derived forms failed; do NOT refit without new Havok evidence),
//   the torque cap stays disabled (mMaxClutchTorque = 0) and the lock-up
//   branch stays off (mClutchLockSlipOmega = 0);
// - springs are read as kN/m and kN·s/m and scaled by max(1, |g| / 9.81)
//   (clamped to [1, 3]) to compensate the scene gravity 22 — a labelled
//   arcade-gravity compensation, not a Havok unit claim;
// - engine inertia 0.5 is the Jolt default (NATIVE, not authored);
// - native RPM/gear/clutch-slip/torque are checkpoint state (the engine
//   model hashes exactly those fields).
//
// Provenance: the mapping policy above is decoded (section 7.12 records the
// original mapping decisions); the stand-in floor and the gravity scaling
// clamp are NATIVE labels; the VehicleConstraint substrate is the pinned
// Jolt library (plan section 7.1 option B). Deferred here (later increments):
// seats/mounts, the driving-loop integration and the shift-point refit.

// The drive mode of one vehicle (JCPhysicsVehicleDesc::drive_mode).
enum class JCPhysicsVehicleDriveMode : std::uint8_t {
    // The engine model's axle_force is the sole drive torque: the Jolt
    // controller engine is muted (mMaxTorque = 0 — labelled NATIVE override)
    // and the Jolt clutch is disengaged (mClutchStrength = 0 — the engine
    // model owns the clutch; a live Jolt clutch would double-count and drag
    // the wheels back toward the muted engine speed). This increment's
    // default: the native RPM/clutch model from step 8 wires the constraint.
    native,
    // Reference-faithful Jolt backend: Jolt's WheeledVehicleController engine
    // drives through the mapped curves and the labelled clutch stand-in
    // max(derived, 100) (section 7.12 "Jolt clutch final policy"). Kept for
    // the native-vs-Jolt A/B the plan describes; not the default here.
    jolt_engine,
};

// One wheel of the four-wheel layout (reference layout: wheels[0]/[1] front
// steerable, wheels[2]/[3] rear driven — the differential binds the two
// driven wheels). Contracts:
// - every float must be finite (never coerced);
// - radius > 0; width >= 0; suspension_min_length > 0 and
//   suspension_max_length >= suspension_min_length;
// - suspension_strength_kn_per_m > 0 and suspension_damping_kn_s_per_m >= 0
//   are the AUTHORED kN/m and kN·s/m spring literals (section 7.12: read as
//   kN/m and kN·s/m, scaled by max(1, |g|/9.81) clamped to [1, 3] — the
//   labelled gravity compensation; the derived frequency/damping ratio are
//   reported through the state readback so the mapping stays visible);
// - brake_torque >= 0, handbrake_torque >= 0 (N m);
// - max_steer_angle is the wheel's maximum steer in radians, clamped to
//   [0.05, 1.2] for steerable wheels and forced to 0 for non-steerable ones
//   (the reference clamp; the default 0.6 is the authored lave_028 steering);
// - tire_friction/tire_max_friction are the authored unitless tyre
//   coefficients (0 keeps the Jolt default curve); wheel_mass > 0 derives the
//   Jolt wheel inertia 0.5 * m * r^2 (0 keeps the Jolt default 0.9);
// - suspension_direction defaults to straight down (0, -1, 0);
//   suspension_force_point_offset places the suspension force point
//   (the reference maps it to the hardpoint + offset, default (0, -0.25, 0),
//   with mEnableSuspensionForcePoint on).
struct JCPhysicsVehicleWheelDesc {
    std::array<float, 3> position{};
    std::array<float, 3> suspension_direction{0.0f, -1.0f, 0.0f};
    std::array<float, 3> suspension_force_point_offset{0.0f, -0.25f, 0.0f};
    float radius = 0.3f;
    float width = 0.1f;
    float suspension_min_length = 0.04f;
    float suspension_max_length = 0.5f;
    float suspension_strength_kn_per_m = 30.0f;
    float suspension_damping_kn_s_per_m = 3.0f;
    bool steerable = false;
    bool driven = false;
    bool handbrake = false;
    float brake_torque = 1500.0f;
    float handbrake_torque = 4000.0f;
    float max_steer_angle = 0.6f;
    float tire_friction = 0.0f;
    float tire_max_friction = 0.0f;
    float wheel_mass = 0.0f;
    float wheel_angular_damping = 0.2f;
};

// The decoded engine/transmission curves for the Jolt controller mapping
// (docs/decoding-reference.md section 7.4 members; the same fields the pure
// engine model consumes). Contracts: every float finite; peak_torque > 0;
// rpm_min > 0; clutch_slip_rpm > 0; primary_ratio > 0; gear_count in
// 1..kJCVehicleMaxGears with every gear ratio > 0; reverse_ratio,
// upshift_rpm, downshift_rpm, clutch_delay >= 0 (0 = absent: the shift
// thresholds fall back to rpm_opt/rpm_min, section 7.12). The resistance
// fractions feed the derived clutch strength (the M34 crawl-point
// derivation) and are clamped like the engine model clamps them.
struct JCPhysicsVehicleEngineDesc {
    float peak_torque = 0.0f;
    float torque_at_min = 0.0f;
    float torque_at_max = 0.0f;
    float resistance_at_min = 0.0f;
    float resistance_at_opt = 0.0f;
    float resistance_at_max = 0.0f;
    float rpm_min = 0.0f;
    float rpm_opt = 0.0f;
    float rpm_max = 0.0f;
    float clutch_slip_rpm = 0.0f;
    float primary_ratio = 0.0f;
    float reverse_ratio = 0.0f;
    float upshift_rpm = 0.0f;
    float downshift_rpm = 0.0f;
    float clutch_delay = 0.0f;
    std::array<float, kJCVehicleMaxGears> gear_ratios{};
    std::uint32_t gear_count = 0;
};

// One vehicle. Contracts:
// - chassis is created through the existing add_body path (the step 8 plan:
//   "reuse the existing static-collider/dynamic-body path") and must be
//   dynamic with mass > 0 (add_body validates the rest); the caller stamps
//   chassis.stable_ordinal from the vehicle stable slot
//   (jc_stable_class_base(JCPhysicsBodyClass::vehicle) = 0x140000,
//   docs/decoding-reference.md section 7.9);
// - up/forward are normalized once at creation (the same deterministic rule
//   as JCPhysicsBodyDesc rotations); zero-length vectors are rejected;
// - max_pitch_roll_angle is in radians (the default is the section 7.12
//   70-degree land-chassis limiter); it must lie in (0, pi];
// - exactly two wheels must be driven (the rear pair; the differential binds
//   them in list order, left = first, right = second, the reference layout);
//   steerable wheels are optional (a non-steerable set simply drives
//   straight — the steering input then only affects wheels flagged steerable);
// - drive_mode selects the native axle-force wiring or the reference-faithful
//   Jolt engine (see JCPhysicsVehicleDriveMode);
// - the engine curves follow JCPhysicsVehicleEngineDesc.
// Errors (invalid_argument): any contract violation above; (unsupported):
// Jolt rejected the constraint despite valid inputs. The description is
// never mutated.
struct JCPhysicsVehicleDesc {
    JCPhysicsBodyDesc chassis;
    std::array<float, 3> up{0.0f, 1.0f, 0.0f};
    std::array<float, 3> forward{0.0f, 0.0f, 1.0f};
    float max_pitch_roll_angle = 1.2217304763960306f; // 70 degrees (section 7.12)
    std::array<JCPhysicsVehicleWheelDesc, 4> wheels{};
    JCPhysicsVehicleEngineDesc engine{};
    JCPhysicsVehicleDriveMode drive_mode = JCPhysicsVehicleDriveMode::native;
};

// One driver input frame. The native convention: throttle signed in [-1, 1]
// (the sign selects reverse in the engine model), steering signed in [-1, 1]
// with +1 = right (clockwise from above), brake in [0, 1]. Out-of-range and
// non-finite components are clamped/zeroed at the setter (labelled policy:
// Jolt input ranges; a non-finite component never reaches the solver).
struct JCPhysicsVehicleInput {
    float throttle = 0.0f;
    float steering = 0.0f;
    float brake = 0.0f;
    bool handbrake = false;
};

// The native engine model's outputs for one vehicle (the step 8 wiring:
// "wire the engine model's axle_force/omega into a Jolt vehicle constraint").
// `axle_force` is the signed force at the driven axle in N (the engine
// model's axle_force output); in JCPhysicsVehicleDriveMode::native it is
// applied at the next step as wheel torque, half per driven wheel (section
// 7.12 "Each rear wheel receives half the axle force"). `engine_omega` is
// the engine angular velocity in rad/s: checkpoint state only — seeding the
// Jolt wheels from it would fight the tire solver, so the wheel-side
// rotation emerges from the torque path (labelled; direct seeding deferred).
struct JCPhysicsVehicleEngineOutput {
    float axle_force = 0.0f;
    float engine_omega = 0.0f;
};

// One wheel's runtime state (readback after a step).
struct JCPhysicsVehicleWheelState {
    bool contact = false;
    float suspension_length = 0.0f; // m from the hardpoint (Jolt Wheel)
    float angular_velocity = 0.0f;  // rad/s, positive = vehicle-forward
    float steer_angle = 0.0f;       // rad, positive = left (Jolt convention)
};

// The full vehicle readback. `engine_state` is the native engine model's
// checkpoint state (carried by the vehicle record; the driving loop feeds it
// from jc_vehicle_engine_step); `engine_output` is the last wired axle
// force/omega. The clutch fields are the configured readback (the reference
// JoltVehicleProbe precedent: the mapping stays visible): `clutch_strength`
// is the Jolt clutch strength actually configured (the stand-in
// max(derived, 100) in jolt_engine mode, 0 in native mode),
// `clutch_strength_derived` is the M34 linear viscous equivalent derived
// from the curves, `clutch_slip_rpm` the authored slip RPM.
// `suspension_frequency_hz`/`suspension_damping_ratio` per wheel report the
// mapped spring (the kN/m + gravity-scale derivation of section 7.12).
struct JCPhysicsVehicleState {
    JCPhysicsBodyTransform transform{};
    // W7.3 additive: the chassis linear velocity (m/s) at readback. The
    // driving loop needs it for the engine model's wheel RPM (forward speed);
    // it is appended to the canonical hash at the tail.
    std::array<float, 3> linear_velocity{};
    std::array<JCPhysicsVehicleWheelState, 4> wheels{};
    std::array<float, 4> suspension_frequency_hz{};
    std::array<float, 4> suspension_damping_ratio{};
    std::uint32_t grounded_wheels = 0;
    bool chassis_active = false;
    JCVehicleEngineState engine_state{};
    JCPhysicsVehicleEngineOutput engine_output{};
    JCPhysicsVehicleDriveMode drive_mode = JCPhysicsVehicleDriveMode::native;
    float clutch_strength = 0.0f;
    float clutch_strength_derived = 0.0f;
    float clutch_slip_rpm = 0.0f;
};

// The canonical 64-bit hash of one vehicle readback, in fixed field order
// (transform, wheels, engine state via jc_vehicle_engine_state_hash, engine
// output, grounded count, chassis_active, clutch readback). Determinism
// gate: identical inputs -> identical state -> identical hash (the step 8
// verification contract). Deterministic; no wall clock, no iteration-order
// dependence (fixed array order throughout).
[[nodiscard]] std::uint64_t jc_vehicle_state_hash(std::uint64_t seed,
                                                  const JCPhysicsVehicleState &state) noexcept;

// --- W8.1 sea chassis (docs/playability-plan.md W8.1; docs/decoding-
// reference.md section 7.16) -------------------------------------------------
//
// The decoded sea-chassis dynamic body, created through the add_body path:
// a convex hull of the visual RBMDL when available (the PFX/storage-mesh
// vertices the caller resolves) or a box proxy, mass and payload tensor
// verbatim, the decoded COM pivot as the body position, OffsetCenterOfMassShape
// (-shape_center_of_mass) so the provided tensor references the COM, and
// mGravityFactor = 9.82/22. This is the Jolt substrate of the floating body;
// the deterministic floating-body authority (forces, damping tail, pose) is
// the pure jc_buoyancy_integration step, and the runtime synchronizes this
// body from that state (the documented determinism boundary).
//
// The SEVE_008 decoded values (section 7.16) are the defaults: mass 80,000 kg,
// tensor exactly diag(3.2e6), COM (0.001177, 0.200, 0.000012), gravity factor
// 9.82/22. The hull fields come from `hull` (shape fields only: the desc's
// motion/mass/position/rotation/inertia are overridden by the sea-chassis
// contract below).
struct JCPhysicsSeaChassisDesc {
    // Decoded sea-chassis gravity factor: mGravityFactor = 9.82/22 (section
    // 7.16; the buoyancy gravity 9.82 against the scene gravity 22). Kept as
    // the local literal here so jc_physics_world stays independent of the
    // buoyancy math library.
    static constexpr float kGravityFactor = 9.82f / 22.0f;
    // Hull shape (box, convex_hull, ...): the visual RBMDL convex hull when
    // the caller has one, a box proxy otherwise. Its motion is forced to
    // dynamic; its mass/position/rotation/inertia fields are ignored.
    JCPhysicsBodyDesc hull;
    float mass = 80000.0f;                                         // kg (section 7.16 SEVE_008)
    std::array<float, 3> inertia_diagonal{3.2e6f, 3.2e6f, 3.2e6f}; // payload tensor
    // The hull shape's own center of mass in body-local space (computed by
    // the caller from the RBMDL hull; zero for a centered proxy). The shape is
    // wrapped in OffsetCenterOfMassShape(-shape_center_of_mass), so the body
    // COM lands on the body position.
    std::array<float, 3> shape_center_of_mass{};
    // The decoded COM pivot: the body position (and rotation) of the chassis.
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    // mGravityFactor: 9.82/22 for the decoded sea chassis.
    float gravity_factor = kGravityFactor;
    float friction = 0.2f;
    float restitution = 0.0f;
    float linear_damping = 0.05f;
    float angular_damping = 0.05f;
    std::uint32_t stable_ordinal = 0; // caller stamps the vehicle stable slot
};

// W13.2 physics readback for the instrumentation registry: the deterministic
// census of the attached world (no wall clock). `bodies` counts registered
// bodies; `active_bodies` is Jolt's active rigid-body count after the last
// step; `islands` is the deterministic connected-component count over the
// dynamic bodies (contacts recorded during the last step plus ragdoll joint
// edges, native union-find — Jolt's public API exposes no island count).
// All three are plain counts, safe to hash.
struct JCPhysicsWorldStats {
    std::uint64_t bodies = 0;
    std::uint64_t active_bodies = 0;
    std::uint64_t islands = 0;

    bool operator==(const JCPhysicsWorldStats &other) const = default;
};

// Pure island count (exposed for unit tests): one island is one connected
// component of dynamic bodies. `dynamic[i] == 0` marks a static body: it is
// never an island and never merges two components. Edges reference handle
// indices; out-of-range, self-referencing or static endpoints are ignored.
// Deterministic: the union root is always the smaller handle index.
[[nodiscard]] std::uint64_t
jc_count_physics_islands(std::size_t body_count, std::span<const std::uint8_t> dynamic,
                         std::span<const std::pair<std::uint32_t, std::uint32_t>> edges) noexcept;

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
    // half extents or sphere radius, non-positive dynamic mass, a mesh body
    // that is not static_ or whose triangle indices do not form whole
    // triples within the vertex count, an unknown shape kind, or a full body
    // pool; (unsupported): Jolt rejected the body despite valid inputs (the
    // mesh path surfaces Jolt's MeshShape validation: degenerate triangles,
    // out-of-range indices). The description is never mutated.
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

    // W8.1: adds one sea-chassis dynamic body per the JCPhysicsSeaChassisDesc
    // contract through the add_body path and returns its body handle (it
    // counts toward kJCPhysicsWorldMaxBodies). The hull is the caller's
    // convex hull (or proxy), the mass/tensor are verbatim, the COM offset is
    // Jolt's OffsetCenterOfMassShape and the gravity factor is 9.82/22.
    // Errors (invalid_argument): a contract violation (non-finite float,
    // non-positive mass/inertia lane/gravity factor, bad hull shape); the
    // add_body errors forwarded verbatim; (unsupported): Jolt rejected the
    // hull despite valid inputs.
    [[nodiscard]] JCResult<std::uint32_t> add_sea_chassis(const JCPhysicsSeaChassisDesc &desc);

    // W8.1 read-backs: the Jolt MotionProperties gravity factor / mass of one
    // body. Errors (out_of_range): handle >= body_count().
    [[nodiscard]] JCResult<float> body_gravity_factor(std::uint32_t handle) const;
    [[nodiscard]] JCResult<float> body_mass(std::uint32_t handle) const;

    // Number of bodies added so far (handles 0..body_count()-1 are valid).
    [[nodiscard]] std::size_t body_count() const noexcept;

    // W13.2 physics readback: the live Jolt census after the last step. Bodies
    // is the number of registered bodies (same value as body_count()); active
    // bodies is Jolt's own active rigid-body count. W14.6: islands is the
    // world's deterministic union-find count over dynamic bodies (contact
    // pairs recorded during the last step plus ragdoll joint edges) — Jolt's
    // public API exposes no island count, so this is the native producer.
    [[nodiscard]] JCPhysicsWorldStats stats() const noexcept;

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

    // --- Step 8 part 2: the Jolt VehicleConstraint backend -------------------

    // Adds one land vehicle per the JCPhysicsVehicleDesc contract: the
    // chassis body through the existing add_body path, a real Jolt
    // VehicleConstraint (WheeledVehicleController, four ray-cast wheels)
    // registered as a constraint AND step listener, and the engine/transmission
    // curves mapped onto the controller with the labelled section 7.12 policy
    // (clutch stand-in max(derived, 100), cap disabled, lock-up off, spring
    // kN/m + gravity scaling, 70-degree pitch/roll limiter). Returns the
    // vehicle handle (an index into this world's vehicle list; separate from
    // body handles; stable for the world lifetime — there is no removal API
    // at this stage). The chassis counts toward kJCPhysicsWorldMaxBodies.
    // Errors (invalid_argument): any JCPhysicsVehicleDesc contract violation
    // or a full body pool; (unsupported): Jolt rejected the constraint or the
    // chassis despite valid inputs. The description is never mutated.
    [[nodiscard]] JCResult<std::uint32_t> add_vehicle(const JCPhysicsVehicleDesc &desc);

    // Number of vehicles added so far (handles 0..vehicle_count()-1 valid).
    [[nodiscard]] std::size_t vehicle_count() const noexcept;

    // Sets one driver input frame for one vehicle, applied immediately to the
    // Jolt controller: SetDriverInput(throttle, -steering, brake, handbrake)
    // — the steering sign is negated at this call site ONLY (section 7.12:
    // every backend keeps the native +1 = right convention). Any nonzero
    // component wakes a sleeping chassis before the input is applied (the
    // M30 precedent: a sleeping chassis ignores driver input). Components
    // are clamped to the documented ranges; non-finite components are zeroed
    // (labelled policy — never coerced silently: the contract comment states
    // it). Inputs persist on the controller until the next set (Jolt state).
    // Errors: none reported — an out-of-range handle is a documented no-op
    // (the setters mirror the reference's void input path; readbacks report
    // out_of_range for bad handles).
    void set_vehicle_input(std::uint32_t handle, const JCPhysicsVehicleInput &input);

    // Carries the native engine model's checkpoint state (RPM/gear/clutch
    // slip/torque — section 7.12: "native RPM/gear/clutch-slip/torque are
    // checkpoint state") for one vehicle. The state is stored and reported
    // through JCPhysicsVehicleState (hashable, checkpoint-ready); it does NOT
    // feed the Jolt solver directly (the drive wiring goes through
    // set_vehicle_engine_output). An out-of-range handle is a no-op.
    void set_vehicle_engine_state(std::uint32_t handle, const JCVehicleEngineState &state);

    // Wires the native engine model's outputs for one vehicle: `axle_force`
    // is applied at the next world step as wheel torque in
    // JCPhysicsVehicleDriveMode::native (half per driven wheel — section 7.12
    // "Each rear wheel receives half the axle force"; torque = force *
    // wheel radius / 2 per wheel); in jolt_engine mode the outputs are stored
    // and reported only (the Jolt engine drives there). A nonzero axle force
    // wakes a sleeping chassis (the same policy as the driver input).
    // `engine_omega` is checkpoint state (see JCPhysicsVehicleEngineOutput).
    // Non-finite values are zeroed (labelled policy). An out-of-range handle
    // is a no-op.
    void set_vehicle_engine_output(std::uint32_t handle,
                                   const JCPhysicsVehicleEngineOutput &output);

    // Returns the full vehicle readback (JCPhysicsVehicleState). Errors
    // (out_of_range): handle >= vehicle_count(). Deterministic: identical
    // simulation state -> identical snapshot bits.
    [[nodiscard]] JCResult<JCPhysicsVehicleState> get_vehicle_state(std::uint32_t handle) const;

    // Restores one vehicle's dynamic state (W7.3 checkpoint restore): the
    // chassis world transform and linear velocity through the pinned Jolt
    // public API (the body is woken), plus the native engine checkpoint state.
    // Non-finite components are ignored as a whole (the pose is restored only
    // when every float of it is finite; a non-finite velocity component is
    // zeroed, the same labelled policy as set_body_linear_velocity) and an
    // out-of-range handle is a documented no-op. The rotation must be a unit
    // quaternion (a captured pose is).
    void restore_vehicle_state(std::uint32_t handle, const JCPhysicsBodyTransform &transform,
                               const std::array<float, 3> &linear_velocity,
                               const JCVehicleEngineState &engine_state);

    // --- Step 4 remainder: the ragdoll piece (docs/next-steps.md step 4
    // "Ragdolls"; docs/decoding-reference.md section 7.11) -------------------
    //
    // The 11-part/10-joint Jolt ragdoll model with NATIVE masses/damping
    // (labelled, not decoded — the model tables and their provenance live in
    // src/physics/ragdoll.hpp) built on the existing dynamic-body path
    // (add_body per part, stable ordinals from the decoded section 7.9
    // ranges) and the existing constraint registration path (Jolt
    // SwingTwistConstraint via PhysicsSystem::AddConstraint, the same path
    // the vehicle constraint uses). Each instance gets its own Jolt
    // GroupFilterTable (owned by the world) that disables ONLY self-
    // collision between the instance's own parts: parts of one instance
    // ignore collisions with each other, parts of different instances and
    // parts against every other body collide (inter-ragdoll contacts are
    // simulated — section 7.9).
    //
    // The warm state (capture/restore below) is the separate versioned data
    // structure of src/physics/ragdoll.hpp: never Jolt IDs, never Jolt
    // SaveState streams; the ragdoll is identified by its logical_index and
    // its parts/joints by their lane indices, so the blob is cross-process
    // stable.

    // Adds one ragdoll per the JCRagdollDesc contract (src/physics/
    // ragdoll.hpp): eleven dynamic part bodies through the add_body path
    // (the native model tables; stable ordinals 0x200000 + logical*64 +
    // part, section 7.9), one per-instance JPH::GroupFilterTable disabling
    // every intra-instance part pair (the collision groups below), and ten
    // JPH::SwingTwistConstraints (the joint priority AND the stamped
    // constraint ordinal are the decoded ragdoll-joint stable ordinals
    // 0x400000 + logical*64 + joint, so the solver order is
    // permutation-stable). Returns the ragdoll handle (an index into this
    // world's ragdoll list; separate from body handles; stable for the world
    // lifetime — there is no removal API at this stage). The eleven parts
    // count toward kJCPhysicsWorldMaxBodies (the pool is checked BEFORE any
    // body is created, so a rejected call creates nothing).
    // Errors (invalid_argument): a non-finite float, a zero-length root
    // rotation, a logical_index >= 0x8000, a collision_group_id equal to
    // Jolt's cInvalidGroup (kJCRagdollNoCollisionGroup) or already used by
    // another ragdoll in this world, or a full body pool; (unsupported):
    // Jolt rejected a body or the constraint despite valid inputs (the world
    // has no removal API, so a mid-build Jolt rejection leaves the parts
    // created so far in place — labelled, the inputs are native constants
    // that cannot fail validation, so this path is not reachable in
    // practice). The description is never mutated.
    [[nodiscard]] JCResult<std::uint32_t> add_ragdoll(const JCRagdollDesc &desc);

    // Number of ragdolls added so far (handles 0..ragdoll_count()-1 valid).
    [[nodiscard]] std::size_t ragdoll_count() const noexcept;

    // Captures one ragdoll's warm state into the versioned JCRagdollWarmState
    // (src/physics/ragdoll.hpp): per part the COM pose, the linear/angular
    // velocity and the activation (sleep) state; per joint the point/
    // swing/twist/motor Lagrange multipliers of the last physics update
    // (the "joint point/motor lambdas" of section 7.9, read through the
    // pinned Jolt public API); previous_dt = the world's fixed step. The
    // contact-manifold, sleep-sphere/timer, kinematic-capsule and vehicle-
    // history slots stay zero (reserved: the pinned Jolt v5.7.0 public API
    // does not expose them — see the ragdoll.hpp slot-coverage note).
    // Errors (out_of_range): handle >= ragdoll_count(). Deterministic:
    // identical simulation state -> identical struct bits (and identical
    // serialized blob + canonical hash).
    [[nodiscard]] JCResult<JCRagdollWarmState>
    capture_ragdoll_warm_state(std::uint32_t handle) const;

    // Restores one captured warm state onto one ragdoll: the per-part pose,
    // velocities and activation (sleep) state are applied through the pinned
    // Jolt public API (a part captured sleeping is put back to sleep WITHOUT
    // waking it — the sleep-timer-reset-on-wake would diverge from the
    // uninterrupted world; a part captured active is never deactivated).
    // Restore FAILS CLOSED on a joint-lambda mismatch: the pinned Jolt
    // exposes no lambda setter, so a warm state whose lambdas differ from
    // the live solver (the world stepped between capture and restore) cannot
    // be applied bit-exactly; the call is rejected with the named reason
    // "ragdoll_warm_state_lambda_mismatch" and NOTHING is applied (the
    // supported flow is capture -> mutate/restore without stepping ->
    // continue; the tests gate exactly that). Errors (invalid_argument): a
    // non-finite float in the applied fields, an out-of-range active flag, a
    // logical_index different from the ragdoll's, or the lambda mismatch
    // above; (out_of_range): handle >= ragdoll_count(). On success returns
    // the number of parts applied (kJCRagdollPartCount). Deterministic.
    [[nodiscard]] JCResult<std::size_t> restore_ragdoll_warm_state(std::uint32_t handle,
                                                                   const JCRagdollWarmState &state);

    // Sets one body's linear velocity (m/s) through the pinned Jolt public
    // API. Any nonzero component wakes a sleeping body (the Jolt rule: a
    // sleeping body ignores non-zero velocity without a wake — the vehicle
    // setters follow the same policy). Non-finite components are zeroed
    // (labelled policy: never reaches the solver). An out-of-range handle is
    // a documented no-op (the vehicle setters mirror the same void-input
    // path). Used by the warm-state capture/mutate/restore gates and by
    // future impulse integrations.
    void set_body_linear_velocity(std::uint32_t handle, const std::array<float, 3> &velocity);

    // Sets one body's angular velocity (rad/s); the same contracts as
    // set_body_linear_velocity.
    void set_body_angular_velocity(std::uint32_t handle, const std::array<float, 3> &velocity);

    // Sets one body's world transform (position + rotation, the
    // JCPhysicsBodyTransform layout) through the pinned Jolt public API and
    // wakes the body. W7.3 uses it to restore a checkpointed vehicle chassis.
    // Non-finite components are a documented no-op (never reach the solver);
    // the rotation must already be a unit quaternion (the caller restores a
    // captured pose, which is). An out-of-range handle is a no-op (the same
    // void-input path as the velocity setters).
    void set_body_transform(std::uint32_t handle, const JCPhysicsBodyTransform &transform);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace just_godot
