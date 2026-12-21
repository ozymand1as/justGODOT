// M8 physics foundation (stage 1): JCPhysicsWorld over the pinned, patched
// JoltPhysics v5.7.0. See src/physics/jc_physics_world.hpp for the substrate
// decision, the determinism contract and the deferred scope
// (docs/implementation-plan.md sections 7.1/7.3/7.9,
// docs/decoding-reference.md sections 7.7/7.9).
//
// This translation unit is the only place that includes Jolt headers. The
// world runs single-threaded (JPH::JobSystemSingleThreaded executes jobs
// inline) so every simulation result is a pure function of the body
// descriptions, the stamped stable ordinals and the step count.

#include "physics/jc_physics_world.hpp"

#include "physics/ragdoll.hpp"
#include "physics/stable_order.hpp"

// Jolt.h must come first: the Jolt headers assume Core.h (and its warning/
// export macros) are already included — Jolt's own build hides this behind
// its precompiled header, downstream users include the umbrella header.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/RTTI.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Math/Mat44.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/GroupFilterTable.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/CompoundShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/MutableCompoundShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/EActivation.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Vehicle/VehicleCollisionTester.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace just_godot {
namespace {

// Stage 1 system limits. The body cap is the public kJCPhysicsWorldMaxBodies;
// the pair/contact caps are sized far above any stage 1 scene (they only bound
// Jolt's scratch buffers) and the temp allocator is sized for the same caps.
// Later increments that raise the body cap must raise these deliberately.
constexpr JPH::uint kMaxBodyPairs = 8192;
constexpr JPH::uint kMaxContactConstraints = 8192;
constexpr std::size_t kTempAllocatorBytes = 16ull * 1024ull * 1024ull;

// Broadphase mapping: one broadphase layer, every object layer maps to it and
// every pair collides (collision filters are deferred, reference section
// 7.6). JPH::ObjectVsBroadPhaseLayerFilter and JPH::ObjectLayerPairFilter
// already default to "collide", so only the layer interface needs a body.
class JcAllBroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 1; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer) const override {
        return JPH::BroadPhaseLayer(0);
    }
    // Pure virtual in the base only when Jolt profiling is enabled (the
    // guard must match the base declaration exactly); our Debug/Release
    // presets always define JPH_PROFILE_ENABLED, but track it anyway so a
    // profiler-off configuration stays compilable.
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char *GetBroadPhaseLayerName(JPH::BroadPhaseLayer) const override { return "jc"; }
#else
    const char *GetBroadPhaseLayerName(JPH::BroadPhaseLayer) const { return "jc"; }
#endif
};

// Water-proxy object layers (docs/next-steps.md step 4;
// docs/implementation-plan.md section 7.2, M75: water-proxy filtering
// differs between the main collision world and the Jolt copy). Water-proxy
// bodies live on kJcWaterObjectLayer; JcWaterAwarePairFilter excludes that
// layer from every collision pair, so the body exists in the logical world
// (the broadphase still tracks it and its transform stays queryable) but no
// body ever rests on it — BroadPhase::FindCollidingPairs consults the pair
// filter before any narrow-phase contact, so the exclusion happens with no
// solver cost. Non-water bodies stay on kJcDefaultObjectLayer, so every
// pre-existing pair keeps colliding exactly as before.
constexpr JPH::ObjectLayer kJcDefaultObjectLayer = 0;
constexpr JPH::ObjectLayer kJcWaterObjectLayer = 1;

class JcWaterAwarePairFilter final : public JPH::ObjectLayerPairFilter {
public:
    // Returns false for any pair touching the water layer (step 4 water
    // proxy: hulls must not rest on a solid sea plane); every other pair
    // collides (the general layer/group filter of reference section 7.6
    // stays deferred).
    bool ShouldCollide(JPH::ObjectLayer layer1, JPH::ObjectLayer layer2) const override {
        return layer1 != kJcWaterObjectLayer && layer2 != kJcWaterObjectLayer;
    }
};

JPH::Vec3 to_jolt_vec(const std::array<float, 3> &v) {
    return JPH::Vec3(v[0], v[1], v[2]);
}
JPH::RVec3 to_jolt_rvec(const std::array<float, 3> &v) {
    return JPH::RVec3(v[0], v[1], v[2]);
}
JPH::Quat to_jolt_quat(const std::array<float, 4> &q) {
    return JPH::Quat(q[0], q[1], q[2], q[3]);
}

std::array<float, 3> from_jolt_vec(const JPH::Vec3 &v) {
    return {v.GetX(), v.GetY(), v.GetZ()};
}

std::array<float, 3> from_jolt_rvec(const JPH::RVec3 &v) {
    return {static_cast<float>(v.GetX()), static_cast<float>(v.GetY()),
            static_cast<float>(v.GetZ())};
}

std::array<float, 4> from_jolt_quat(const JPH::Quat &q) {
    return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()};
}

bool all_finite(const std::array<float, 3> &v) {
    for (float f : v) {
        if (!std::isfinite(f))
            return false;
    }
    return true;
}

bool all_finite(const std::array<float, 4> &v) {
    for (float f : v) {
        if (!std::isfinite(f))
            return false;
    }
    return true;
}

JCError make_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "jc_physics_world";
    error.offset = 0; // no byte stream: validation failures carry no offset
    error.reason = std::move(reason);
    return error;
}

// Jolt v5.7.0 debug builds assert unit quaternions in the rotation paths
// (Quat IsNormalized, tolerance 1e-5), so every rotation handed to Jolt is
// normalized once here — deterministically (same input -> same float bits).
// A zero-length quaternion is rejected; an already-unit quaternion divides
// by its own length and stays bit-identical for the identity case.
JCResult<std::array<float, 4>> normalize_rotation(const std::array<float, 4> &q) {
    const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (!(length > 0.0f))
        return JCResult<std::array<float, 4>>::err(
            make_error(JCErrorCode::invalid_argument, "rotation quaternion has zero length"));
    return JCResult<std::array<float, 4>>::ok(
        {q[0] / length, q[1] / length, q[2] / length, q[3] / length});
}

// Hamilton product (x, y, z, w): the rotation of `b` followed by `a`.
std::array<float, 4> quat_multiply(const std::array<float, 4> &a,
                                   const std::array<float, 4> &b) noexcept {
    return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
            a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
            a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
            a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}

// Maps a Jolt ShapeResult error onto the world's structured error (the
// stage 2 shape kinds can fail at creation: degenerate convex hulls, too
// many hull points, an invalid placement wrapper).
JCResult<JPH::RefConst<JPH::Shape>> shape_result(const JPH::Shape::ShapeResult &result,
                                                 const char *what) {
    if (!result.IsValid())
        return JCResult<JPH::RefConst<JPH::Shape>>::err(
            make_error(JCErrorCode::unsupported, std::string(what) + ": Jolt rejected the shape: " +
                                                     std::string(result.GetError().c_str())));
    return JCResult<JPH::RefConst<JPH::Shape>>::ok(result.Get());
}

// One primitive Jolt shape without placement (stage 2 shape kinds).
JCResult<JPH::RefConst<JPH::Shape>>
make_primitive_shape(JCPhysicsShapeKind kind, const std::array<float, 3> &half_extents,
                     float radius, float capsule_half_height,
                     const std::vector<std::array<float, 3>> &convex_vertices,
                     float convex_radius) {
    switch (kind) {
    case JCPhysicsShapeKind::box:
        return JCResult<JPH::RefConst<JPH::Shape>>::ok(
            JPH::RefConst<JPH::Shape>(new JPH::BoxShape(to_jolt_vec(half_extents))));
    case JCPhysicsShapeKind::sphere:
        return JCResult<JPH::RefConst<JPH::Shape>>::ok(
            JPH::RefConst<JPH::Shape>(new JPH::SphereShape(radius)));
    case JCPhysicsShapeKind::capsule:
        // Jolt capsules are Y-axis cylinders: the cylinder half height plus
        // the radius bound each end (the PFX mapping derives both from the
        // authored endpoints A/B, reference section 7.7).
        return JCResult<JPH::RefConst<JPH::Shape>>::ok(
            JPH::RefConst<JPH::Shape>(new JPH::CapsuleShape(capsule_half_height, radius)));
    case JCPhysicsShapeKind::convex_hull: {
        std::vector<JPH::Vec3> points;
        points.reserve(convex_vertices.size());
        for (const std::array<float, 3> &vertex : convex_vertices)
            points.push_back(to_jolt_vec(vertex));
        JPH::ConvexHullShapeSettings settings(points.data(), static_cast<int>(points.size()),
                                              convex_radius);
        return shape_result(settings.Create(), "convex hull");
    }
    case JCPhysicsShapeKind::compound:
        break; // handled by the caller
    case JCPhysicsShapeKind::mesh:
        break; // handled by make_body_shape (the static mesh collider)
    }
    return JCResult<JPH::RefConst<JPH::Shape>>::err(
        make_error(JCErrorCode::invalid_argument, "unknown shape kind"));
}

// Applies the stage 2 placement: an identity translation + identity rotation
// returns the shape unchanged (the stage 1 path stays bit-identical);
// otherwise the shape is wrapped in Jolt's RotatedTranslatedShape. The same
// wrapper carries the reference section 7.7 COM/shape-offset translation.
// The rotation is normalized here (the single choke point for every
// placement rotation: Jolt asserts unit quaternions in its rotation paths).
JCResult<JPH::RefConst<JPH::Shape>> place_shape(JPH::RefConst<JPH::Shape> shape,
                                                const std::array<float, 3> &translation,
                                                const std::array<float, 4> &rotation) {
    JCResult<std::array<float, 4>> normalized = normalize_rotation(rotation);
    if (!normalized)
        return JCResult<JPH::RefConst<JPH::Shape>>::err(std::move(normalized.error()));
    const std::array<float, 4> &q = normalized.value();
    const bool identity = translation[0] == 0.0f && translation[1] == 0.0f &&
                          translation[2] == 0.0f && q[0] == 0.0f && q[1] == 0.0f && q[2] == 0.0f &&
                          q[3] == 1.0f;
    if (identity)
        return JCResult<JPH::RefConst<JPH::Shape>>::ok(std::move(shape));
    JPH::RotatedTranslatedShapeSettings settings(to_jolt_vec(translation), to_jolt_quat(q),
                                                 shape.GetPtr());
    return shape_result(settings.Create(), "shape placement");
}

// Builds one compound child shape (primitive + its own placement). Compound
// children are validated primitives at this stage (no nested compounds).
JCResult<JPH::RefConst<JPH::Shape>>
make_compound_child_shape(const JCPhysicsBodyDesc::CompoundChild &child) {
    JCResult<JPH::RefConst<JPH::Shape>> primitive =
        make_primitive_shape(child.shape, child.half_extents, child.radius,
                             child.capsule_half_height, child.convex_vertices, child.convex_radius);
    if (!primitive)
        return primitive;
    if (child.shape == JCPhysicsShapeKind::capsule) {
        // The capsule axis rotation composes with the child placement
        // rotation (the PFX layer folds the endpoint midpoint into offset).
        return place_shape(std::move(primitive.value()), child.offset,
                           quat_multiply(child.rotation, child.capsule_axis_rotation));
    }
    return place_shape(std::move(primitive.value()), child.offset, child.rotation);
}

// Builds the body's final Jolt shape from a validated description (stage 2):
// primitives get an optional placement wrapper; compounds build their
// children and take the section 7.7 shape-offset wrapper as a whole. The
// identity placement returns the shape unchanged, so stage 1 descriptions
// stay on the exact stage 1 code path (bit-identical results).
JCResult<JPH::RefConst<JPH::Shape>> make_body_shape(const JCPhysicsBodyDesc &desc) {
    if (desc.shape == JCPhysicsShapeKind::compound) {
        // Jolt v5.7.0: CompoundShape is the abstract base; MutableCompoundShape
        // is the concrete dynamic-body compound (StaticCompoundShape serves
        // static bodies, which the motion-byte mapping does not produce yet).
        JPH::Ref<JPH::MutableCompoundShape> compound = new JPH::MutableCompoundShape();
        for (const JCPhysicsBodyDesc::CompoundChild &child : desc.compound_children) {
            JCResult<JPH::RefConst<JPH::Shape>> child_shape = make_compound_child_shape(child);
            if (!child_shape)
                return child_shape;
            compound->AddShape(to_jolt_vec(child.offset), to_jolt_quat(child.rotation),
                               child_shape.value());
        }
        return place_shape(JPH::RefConst<JPH::Shape>(compound), desc.shape_offset,
                           {0.0f, 0.0f, 0.0f, 1.0f});
    }

    if (desc.shape == JCPhysicsShapeKind::mesh) {
        // Step 4 remainder: the static triangle-soup collider (the decoded
        // storage-mesh geometry, docs section 7.7: static storage mesh ->
        // MeshShape). The authored per-triangle material bytes stay preserved
        // in the desc for provenance but are NOT instantiated as Jolt
        // materials at this stage: the Jolt material list stays empty and
        // every triangle uses material index 0 (a labelled native choice —
        // the authored bytes index the mesh's own material table, not Jolt
        // PhysicsMaterials). Jolt validates the soup at Create() (whole
        // triples, indices within the vertex list, non-degenerate triangles)
        // and its rejection surfaces as an unsupported error. The section 7.7
        // COM/shape-offset rule wraps the mesh like every other shape kind.
        JPH::VertexList vertices; // JPH::Float3 lanes (the mesh vertex type)
        vertices.reserve(static_cast<JPH::uint>(desc.mesh_vertices.size()));
        for (const std::array<float, 3> &vertex : desc.mesh_vertices)
            vertices.push_back(JPH::Float3(vertex[0], vertex[1], vertex[2]));
        JPH::IndexedTriangleList triangles;
        triangles.reserve(static_cast<JPH::uint>(desc.mesh_indices.size() / 3));
        for (std::size_t i = 0; i + 2 < desc.mesh_indices.size(); i += 3) {
            triangles.push_back(JPH::IndexedTriangle(desc.mesh_indices[i], desc.mesh_indices[i + 1],
                                                     desc.mesh_indices[i + 2], 0));
        }
        JPH::MeshShapeSettings settings(std::move(vertices), std::move(triangles));
        JCResult<JPH::RefConst<JPH::Shape>> shape = shape_result(settings.Create(), "mesh");
        if (!shape)
            return shape;
        return place_shape(std::move(shape.value()), desc.shape_offset, {0.0f, 0.0f, 0.0f, 1.0f});
    }

    // The primitive radius is per-kind: sphere_radius for a sphere,
    // capsule_radius for a capsule (passing the wrong lane built a
    // CapsuleShape with radius 0 and tripped Jolt's debug assert).
    const float primitive_radius =
        desc.shape == JCPhysicsShapeKind::capsule ? desc.capsule_radius : desc.sphere_radius;
    JCResult<JPH::RefConst<JPH::Shape>> shape =
        make_primitive_shape(desc.shape, desc.box_half_extents, primitive_radius,
                             desc.capsule_half_height, desc.convex_vertices, desc.convex_radius);
    if (!shape)
        return shape;
    if (desc.shape == JCPhysicsShapeKind::capsule) {
        // The capsule is centred on capsule_offset with its axis along
        // capsule_axis_rotation * +Y (the PFX mapping derives both from the
        // authored endpoints A/B, reference section 7.7).
        JCResult<JPH::RefConst<JPH::Shape>> placed =
            place_shape(std::move(shape.value()), desc.capsule_offset, desc.capsule_axis_rotation);
        if (!placed)
            return placed;
        shape = std::move(placed);
    }
    // The section 7.7 COM/shape-offset rule: translate the whole shape
    // relative to the body position (-c, c = decoded_com -
    // mesh_local_centre; the PFX mapping sets shape_offset).
    return place_shape(std::move(shape.value()), desc.shape_offset, {0.0f, 0.0f, 0.0f, 1.0f});
}

} // namespace

std::uint64_t
jc_count_physics_islands(std::size_t body_count, std::span<const std::uint8_t> dynamic,
                         std::span<const std::pair<std::uint32_t, std::uint32_t>> edges) noexcept {
    if (dynamic.size() != body_count)
        return 0;
    std::vector<std::uint32_t> parent(body_count);
    for (std::size_t i = 0; i < body_count; ++i) {
        parent[i] = static_cast<std::uint32_t>(i);
    }
    const auto find = [&parent](std::uint32_t index) noexcept {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    };
    // Deterministic union: the smaller handle index becomes the root.
    const auto unite = [&](std::uint32_t first, std::uint32_t second) noexcept {
        if (first >= body_count || second >= body_count || dynamic[first] == 0 ||
            dynamic[second] == 0) {
            return;
        }
        const std::uint32_t a = find(first);
        const std::uint32_t b = find(second);
        if (a == b)
            return;
        if (a < b)
            parent[b] = a;
        else
            parent[a] = b;
    };
    for (const std::pair<std::uint32_t, std::uint32_t> &edge : edges) {
        unite(edge.first, edge.second);
    }
    std::uint64_t islands = 0;
    for (std::size_t i = 0; i < body_count; ++i) {
        if (dynamic[i] != 0 && find(static_cast<std::uint32_t>(i)) == i) {
            ++islands;
        }
    }
    return islands;
}

// One land vehicle record (step 8 part 2). The constraint is held by shared
// Ref: PhysicsSystem::AddConstraint stores it in the ConstraintManager as a
// Ref<Constraint>, so the manager and this record share ownership and the
// refcount settles at zero when both are gone (the record is declared after
// the PhysicsSystem, so the record's Ref releases first and the manager's
// releases during the PhysicsSystem teardown — the Constraint destructor
// never touches the system). The controller pointer is owned by the
// constraint (WheeledVehicleController constructed from the settings). The
// PostCollide callback (native drive mode) re-indexes impl->vehicles by
// handle on every step, so vector growth never invalidates it.
struct VehicleRecord {
    JPH::BodyID chassis_id;
    // The wheel collision tester (Jolt does not create one in the
    // VehicleConstraint constructor and does not take ownership: the record
    // owns it for the constraint's lifetime). The ray tester casts against
    // the default object layer — the same layer the chassis and the static
    // ground live on (the general layer/group filter stays deferred, stage 1).
    JPH::Ref<JPH::VehicleCollisionTester> collision_tester;
    JPH::Ref<JPH::VehicleConstraint> constraint;
    JPH::WheeledVehicleController *controller = nullptr;
    JCPhysicsVehicleDriveMode drive_mode = JCPhysicsVehicleDriveMode::native;
    JCPhysicsVehicleInput input{};
    JCVehicleEngineState engine_state{};
    JCPhysicsVehicleEngineOutput engine_output{};
    std::array<float, 4> wheel_radius{};
    std::array<std::size_t, 2> driven_wheels{}; // differential left/right indices
    std::array<float, 4> suspension_frequency_hz{};
    std::array<float, 4> suspension_damping_ratio{};
    float clutch_strength = 0.0f;         // configured Jolt clutch strength
    float clutch_strength_derived = 0.0f; // M34 linear viscous equivalent
    float clutch_slip_rpm = 0.0f;         // authored slip RPM
};

// One ragdoll record (step 4 remainder). The constraints are held by shared
// Ref (PhysicsSystem::AddConstraint stores them in the ConstraintManager as
// Ref<Constraint>, so the manager and this record share ownership — the same
// arrangement as VehicleRecord). The GroupFilterTable is owned by BOTH this
// record and Impl::ragdoll_group_filters (declared before the PhysicsSystem,
// so the table outlives every body whose CollisionGroup references it by raw
// pointer). The part ids index impl.handles through the add_body path.
struct RagdollRecord {
    std::array<JPH::BodyID, kJCRagdollPartCount> part_ids{};
    std::array<JPH::Ref<JPH::SwingTwistConstraint>, kJCRagdollJointCount> joints{};
    JPH::Ref<JPH::GroupFilterTable> group_filter; // per instance; disables self-collision
    std::uint32_t logical_index = 0;              // the stable logical slot (section 7.9)
    std::uint32_t collision_group_id = 0;         // unique per instance within the world
};

struct JCPhysicsWorld::Impl {
    // Declared before the PhysicsSystem so the interfaces outlive it:
    // PhysicsSystem::Init stores references to them and members are
    // destroyed in reverse declaration order (physics first).
    JcAllBroadPhaseLayerInterface broadphase_layers;
    JPH::ObjectVsBroadPhaseLayerFilter object_vs_broadphase; // default: collide all
    JcWaterAwarePairFilter object_pair_filter;               // step 4: excludes water-proxy pairs
    JPH::JobSystemSingleThreaded jobs;
    JPH::TempAllocatorImpl temp_allocator;
    // Step 4 remainder: the per-ragdoll-instance GroupFilterTables, in
    // creation order. Declared BEFORE the PhysicsSystem so the tables
    // outlive every body that references them through its CollisionGroup
    // raw pointer (members are destroyed in reverse declaration order: the
    // ragdoll records below release their refs first, and these keep the
    // tables alive through the PhysicsSystem teardown — no dangling window).
    std::vector<JPH::Ref<JPH::GroupFilterTable>> ragdoll_group_filters;
    // W14.6: island count of the last step (deterministic union-find over
    // the dynamic bodies' world-space AABBs plus the ragdoll joint edges).
    std::uint64_t last_islands = 0;
    JPH::PhysicsSystem physics;
    // Handle -> Jolt body id, in creation order. Handles are stable because
    // stage 1 has no body removal.
    std::vector<JPH::BodyID> handles;
    // Step 8 part 2: vehicle records, in creation order (vehicle handles).
    // Declared before the ragdoll records so the ragdoll constraints are
    // destroyed before the PhysicsSystem (PhysicsSystem's destructor only
    // deletes its broadphase; it never touches step listeners or constraints,
    // so the teardown order is safe — the same reasoning as VehicleRecord).
    std::vector<VehicleRecord> vehicles;
    // Step 4 remainder: ragdoll records, in creation order (ragdoll handles).
    std::vector<RagdollRecord> ragdolls;

    Impl() : temp_allocator(kTempAllocatorBytes) {
        jobs.Init(JPH::cMaxPhysicsJobs);
        physics.Init(kJCPhysicsWorldMaxBodies, 0 /* auto-detect mutexes */, kMaxBodyPairs,
                     kMaxContactConstraints, broadphase_layers, object_vs_broadphase,
                     object_pair_filter);
        physics.SetGravity(to_jolt_vec(kJCPhysicsWorldDefaultGravity));
    }
};

JCPhysicsWorld::JCPhysicsWorld() {
    // One-time Jolt process initialization (HelloWorld does the same at its
    // startup): the allocator entry points (JPH::Allocate & friends) are null
    // until RegisterDefaultAllocator() runs — every Jolt allocation, starting
    // with the Impl's temp allocator, goes through them; RegisterTypes()
    // installs the CollisionDispatch handlers the first body contact needs
    // and dereferences the Factory unconditionally, so a Factory instance
    // must exist first. The function-local static runs exactly once per
    // process (magic statics, thread-safe) no matter how many worlds are
    // built; the order matters. The Factory is deliberately kept for the
    // process lifetime: it is Jolt-global registration state, a static lib
    // cannot own the application shutdown, and HelloWorld/jcause-rework only
    // delete it because they own the whole process lifecycle.
    static const bool s_jolt_registered = [] {
        JPH::RegisterDefaultAllocator();
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
        return true;
    }();
    (void)s_jolt_registered;
    impl_ = std::make_unique<Impl>();
}

JCPhysicsWorld::~JCPhysicsWorld() = default;

JCPhysicsWorld::JCPhysicsWorld(JCPhysicsWorld &&) noexcept = default;

JCPhysicsWorld &JCPhysicsWorld::operator=(JCPhysicsWorld &&) noexcept = default;

void JCPhysicsWorld::set_gravity(const std::array<float, 3> &gravity) {
    impl_->physics.SetGravity(to_jolt_vec(gravity));
}

std::array<float, 3> JCPhysicsWorld::gravity() const noexcept {
    return from_jolt_vec(impl_->physics.GetGravity());
}

JCResult<std::uint32_t> JCPhysicsWorld::add_body(const JCPhysicsBodyDesc &desc) {
    Impl &impl = *impl_;

    // Finiteness gate (stage 1 fields + the stage 2 additions). The stage 2
    // floats follow the same never-coerce rule; the sign/range policies
    // below reject what finiteness alone cannot catch.
    bool finite_floats =
        all_finite(desc.position) && all_finite(desc.rotation) && std::isfinite(desc.mass) &&
        all_finite(desc.shape_offset) && all_finite(desc.capsule_axis_rotation) &&
        all_finite(desc.capsule_offset) && std::isfinite(desc.capsule_radius) &&
        std::isfinite(desc.capsule_half_height) && std::isfinite(desc.convex_radius) &&
        std::isfinite(desc.friction) && std::isfinite(desc.restitution) &&
        std::isfinite(desc.linear_damping) && std::isfinite(desc.angular_damping) &&
        all_finite(desc.linear_velocity) && all_finite(desc.angular_velocity) &&
        all_finite(desc.inertia_diagonal) && std::isfinite(desc.gravity_factor) &&
        all_finite(desc.center_of_mass_offset);
    for (const std::array<float, 3> &vertex : desc.convex_vertices) {
        if (!all_finite(vertex)) {
            finite_floats = false;
            break;
        }
    }
    for (const std::array<float, 3> &vertex : desc.mesh_vertices) {
        if (!all_finite(vertex)) {
            finite_floats = false;
            break;
        }
    }
    for (const JCPhysicsBodyDesc::CompoundChild &child : desc.compound_children) {
        if (!all_finite(child.half_extents) || !std::isfinite(child.radius) ||
            !std::isfinite(child.capsule_half_height) || !all_finite(child.capsule_axis_rotation) ||
            !all_finite(child.offset) || !all_finite(child.rotation) ||
            !std::isfinite(child.convex_radius)) {
            finite_floats = false;
            break;
        }
        for (const std::array<float, 3> &vertex : child.convex_vertices) {
            if (!all_finite(vertex)) {
                finite_floats = false;
                break;
            }
        }
        if (!finite_floats)
            break;
    }
    if (!finite_floats)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "body description contains a non-finite float"));

    switch (desc.shape) {
    case JCPhysicsShapeKind::box:
        for (float extent : desc.box_half_extents) {
            if (!(extent > 0.0f))
                return JCResult<std::uint32_t>::err(
                    make_error(JCErrorCode::invalid_argument, "box half extents must be > 0"));
        }
        break;
    case JCPhysicsShapeKind::sphere:
        if (!(desc.sphere_radius > 0.0f))
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "sphere radius must be > 0"));
        break;
    case JCPhysicsShapeKind::capsule:
        if (!(desc.capsule_radius > 0.0f))
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "capsule radius must be > 0"));
        if (!(desc.capsule_half_height > 0.0f))
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "capsule half height must be > 0"));
        break;
    case JCPhysicsShapeKind::convex_hull:
        if (desc.convex_vertices.size() < 4)
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "convex hull needs at least 4 vertices"));
        if (desc.convex_vertices.size() > kJCPhysicsWorldMaxConvexHullPoints)
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument,
                           "convex hull exceeds kJCPhysicsWorldMaxConvexHullPoints vertices"));
        if (!(desc.convex_radius >= 0.0f))
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "convex radius must be >= 0"));
        break;
    case JCPhysicsShapeKind::mesh:
        // Step 4 remainder: the static triangle-soup collider (contract
        // above). Dynamic storage meshes never reach this path — the PFX
        // mapping sends them to the convex-hull shape (section 7.7: Jolt
        // MeshShape has no mass properties) — so a dynamic mesh here is a
        // contract violation, rejected rather than silently rebuilt.
        if (desc.motion != JCPhysicsMotionKind::static_)
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::invalid_argument, "mesh shape is a static collider (dynamic storage "
                                               "meshes map to the convex-hull path)"));
        if (desc.mesh_vertices.size() < 3)
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "mesh needs at least 3 vertices"));
        if (desc.mesh_indices.size() < 3 || desc.mesh_indices.size() % 3 != 0)
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::invalid_argument,
                "mesh indices must form whole triangle triples (at least one triangle)"));
        for (std::uint32_t index : desc.mesh_indices) {
            if (index >= desc.mesh_vertices.size())
                return JCResult<std::uint32_t>::err(
                    make_error(JCErrorCode::invalid_argument, "mesh index beyond the vertex list"));
        }
        break;
    case JCPhysicsShapeKind::compound:
        if (desc.compound_children.empty())
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument, "compound needs at least one child"));
        for (const JCPhysicsBodyDesc::CompoundChild &child : desc.compound_children) {
            switch (child.shape) {
            case JCPhysicsShapeKind::box:
                for (float extent : child.half_extents) {
                    if (!(extent > 0.0f))
                        return JCResult<std::uint32_t>::err(
                            make_error(JCErrorCode::invalid_argument,
                                       "compound child box half extents must be > 0"));
                }
                break;
            case JCPhysicsShapeKind::sphere:
                if (!(child.radius > 0.0f))
                    return JCResult<std::uint32_t>::err(make_error(
                        JCErrorCode::invalid_argument, "compound child sphere radius must be > 0"));
                break;
            case JCPhysicsShapeKind::capsule:
                if (!(child.radius > 0.0f) || !(child.capsule_half_height > 0.0f))
                    return JCResult<std::uint32_t>::err(
                        make_error(JCErrorCode::invalid_argument,
                                   "compound child capsule needs radius > 0 and half height > 0"));
                break;
            case JCPhysicsShapeKind::convex_hull:
                if (child.convex_vertices.size() < 4 ||
                    child.convex_vertices.size() > kJCPhysicsWorldMaxConvexHullPoints)
                    return JCResult<std::uint32_t>::err(make_error(
                        JCErrorCode::invalid_argument,
                        "compound child convex hull needs 4.." +
                            std::to_string(kJCPhysicsWorldMaxConvexHullPoints) + " vertices"));
                if (!(child.convex_radius >= 0.0f))
                    return JCResult<std::uint32_t>::err(
                        make_error(JCErrorCode::invalid_argument,
                                   "compound child convex radius must be >= 0"));
                break;
            default:
                return JCResult<std::uint32_t>::err(
                    make_error(JCErrorCode::invalid_argument,
                               "compound child must be a primitive shape (no nested compounds)"));
            }
        }
        break;
    default:
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "unknown shape kind"));
    }

    if (desc.motion == JCPhysicsMotionKind::dynamic && !(desc.mass > 0.0f))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "dynamic body mass must be > 0"));

    if (desc.provided_inertia) {
        // The verbatim path (reference section 7.2, M61 Unicorn trace): the
        // tensor diagonal reaches motion as authored. A degenerate diagonal
        // (any lane <= 0) is rejected here; the PFX mapping layer only sets
        // the flag for a usable diagonal and otherwise leaves the world on
        // its CalculateInertia path.
        for (float lane : desc.inertia_diagonal) {
            if (!(lane > 0.0f))
                return JCResult<std::uint32_t>::err(make_error(
                    JCErrorCode::invalid_argument, "provided inertia diagonal lanes must be > 0"));
        }
    }

    if (impl.handles.size() >= kJCPhysicsWorldMaxBodies)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "body pool is full (kJCPhysicsWorldMaxBodies reached)"));

    // Shape construction (stage 2): see make_body_shape.
    JCResult<JPH::RefConst<JPH::Shape>> shape = make_body_shape(desc);
    if (!shape)
        return JCResult<std::uint32_t>::err(std::move(shape.error()));
    if (desc.center_of_mass_offset_enabled) {
        // W8.1 sea chassis (reference section 7.16): OffsetCenterOfMassShape
        // shifts the reported COM without moving the collision geometry.
        JPH::OffsetCenterOfMassShapeSettings com_settings(to_jolt_vec(desc.center_of_mass_offset),
                                                          shape.value().GetPtr());
        JCResult<JPH::RefConst<JPH::Shape>> wrapped =
            shape_result(com_settings.Create(), "center-of-mass offset");
        if (!wrapped)
            return JCResult<std::uint32_t>::err(std::move(wrapped.error()));
        shape = std::move(wrapped);
    }

    // The body rotation is normalized once (Jolt asserts unit quaternions in
    // its rotation paths; see normalize_rotation).
    JCResult<std::array<float, 4>> rotation = normalize_rotation(desc.rotation);
    if (!rotation)
        return JCResult<std::uint32_t>::err(std::move(rotation.error()));

    JPH::BodyCreationSettings settings;
    settings.SetShape(shape.value());
    // No COM compensation here: Jolt adds the placed shape's own
    // center-of-mass offset to mPosition, so with shape_offset zero and a
    // centered primitive the body COM equals desc.position (the stage 1
    // behavior); with a shape offset the COM follows the placed shape, which
    // is the reference section 7.7 rule.
    settings.mPosition = to_jolt_rvec(desc.position);
    settings.mRotation = to_jolt_quat(rotation.value());
    settings.mMotionType = desc.motion == JCPhysicsMotionKind::dynamic ? JPH::EMotionType::Dynamic
                                                                       : JPH::EMotionType::Static;
    // Step 4 water proxy: water-proxy bodies get their own object layer and
    // the pair filter above excludes them from every collision pair; every
    // other body stays on the default layer (stage 1/2 behaviour).
    settings.mObjectLayer = desc.water_proxy ? kJcWaterObjectLayer : kJcDefaultObjectLayer;
    // The stable-ordering patch field: stamped ordinals drive contact sort
    // keys, pair orientation and CCD tie-breaks instead of BodyIDs
    // (reference section 7.9). 0 keeps the upstream legacy ordering.
    settings.mStableOrdinal = desc.stable_ordinal;
    if (desc.motion == JCPhysicsMotionKind::dynamic) {
        if (desc.provided_inertia) {
            // Verbatim mass + tensor diagonal (reference section 7.2): the
            // diagonal lands on the Mat44 diagonal with the Jolt convention
            // mInertia(3, 3) = 1.0 (sScale does exactly that).
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
            settings.mMassPropertiesOverride.mMass = desc.mass;
            settings.mMassPropertiesOverride.mInertia =
                JPH::Mat44::sScale(to_jolt_vec(desc.inertia_diagonal));
        } else {
            // CalculateInertia takes the mass from the override and scales the
            // shape-derived inertia to it (stage 1 behavior; the labelled
            // fallback for degenerate authored tensors).
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = desc.mass;
        }
    }
    // Surface and motion (stage 2). Negative values clamp to zero (labelled
    // policy: Jolt requires non-negative combine inputs); the defaults equal
    // the Jolt defaults, so stage 1 descriptions behave exactly as before.
    settings.mFriction = std::max(0.0f, desc.friction);
    settings.mRestitution = std::max(0.0f, desc.restitution);
    settings.mLinearDamping = std::max(0.0f, desc.linear_damping);
    settings.mAngularDamping = std::max(0.0f, desc.angular_damping);
    settings.mLinearVelocity = to_jolt_vec(desc.linear_velocity);
    settings.mAngularVelocity = to_jolt_vec(desc.angular_velocity);
    // W8.1: per-body gravity multiplier (Jolt default 1.0 when unset).
    settings.mGravityFactor = desc.gravity_factor;

    JPH::BodyID body_id =
        impl.physics.GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::Activate);
    if (body_id.IsInvalid()) // v5.7.0 BodyID exposes IsInvalid(), not IsValid()
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::unsupported, "Jolt rejected the body despite valid inputs"));

    impl.handles.push_back(body_id);
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(impl.handles.size() - 1));
}

JCResult<std::uint32_t> JCPhysicsWorld::add_terrain_heightfield(const JCPhysicsTerrainDesc &desc) {
    Impl &impl = *impl_;

    // Validation (the JCPhysicsTerrainDesc contract): finiteness first, then
    // the grid/spacing/position policies. The size check runs before any
    // Jolt call; the square overflow guard rides on the cap
    // (kJCPhysicsWorldMaxTerrainHeightfieldSamples keeps
    // count*count inside size_t on every supported target).
    bool finite = all_finite(desc.position) && std::isfinite(desc.node_spacing) &&
                  std::isfinite(desc.friction);
    for (float sample : desc.samples) {
        if (!std::isfinite(sample)) {
            finite = false;
            break;
        }
    }
    if (!finite)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "terrain description contains a non-finite float"));

    if (desc.sample_count < 2)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument,
                       "terrain heightfield needs at least 2 samples per axis"));
    if (desc.sample_count > kJCPhysicsWorldMaxTerrainHeightfieldSamples)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument,
                       "terrain heightfield exceeds kJCPhysicsWorldMaxTerrainHeightfieldSamples"));
    const std::size_t expected_samples =
        static_cast<std::size_t>(desc.sample_count) * static_cast<std::size_t>(desc.sample_count);
    if (desc.samples.size() != expected_samples)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument,
                       "terrain samples size must be sample_count * sample_count"));
    if (!(desc.node_spacing > 0.0f))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "terrain node spacing must be > 0"));

    if (impl.handles.size() >= kJCPhysicsWorldMaxBodies)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "body pool is full (kJCPhysicsWorldMaxBodies reached)"));

    // The Jolt heightfield shape (the only Jolt type this step adds; the
    // surface is offset + scale * (x, sample, y) with the samples already in
    // world metres, so the scale carries only the node spacing on X/Z).
    JPH::HeightFieldShapeSettings settings(desc.samples.data(), JPH::Vec3::sZero(),
                                           JPH::Vec3(desc.node_spacing, 1.0f, desc.node_spacing),
                                           desc.sample_count);
    // Substrate note (labelled native, decoding-reference section 7.7 is
    // silent on Jolt's internal compression): Jolt stores heightfield
    // samples compressed — first globally to 16 bits (step =
    // height_range/65534, <= 0.02724 m over the decoded 1785 m domain),
    // then per block to mBitsPerSample bits relative to the block range.
    // The step 4 collision resolution is the BYTE grid fed in here (D1,
    // section 5.1); the compression is kept at the maximum precision so the
    // collision surface stays within substrate epsilon (<= ~0.03 m over the
    // decoded domain) of the byte grid instead of adding a second audible
    // quantization on top of it. Deterministic: the compression is a pure
    // function of the samples.
    settings.mBitsPerSample = JPH::HeightFieldShapeConstants::cMaxBitsPerSample;
    // No per-quad material list at this stage (the MOPP/material-index work
    // stays deferred): Jolt's default surface material applies and the
    // body friction below combines with it.
    JPH::Shape::ShapeResult shape_result_value = settings.Create();
    JCResult<JPH::RefConst<JPH::Shape>> shape =
        shape_result(shape_result_value, "terrain heightfield");
    if (!shape)
        return JCResult<std::uint32_t>::err(std::move(shape.error()));

    JPH::BodyCreationSettings body_settings;
    body_settings.SetShape(shape.value());
    // The section 1007 placement: the body position IS the terrain Jolt
    // offset `terrain.origin - scene_origin` including `-scene_origin.y`
    // (HeightFieldShape's center of mass is zero, so the shape origin and
    // the body position coincide; node (i, j) lands at position +
    // (i * node_spacing, sample, j * node_spacing)).
    body_settings.mPosition = to_jolt_rvec(desc.position);
    body_settings.mRotation = JPH::Quat::sIdentity();
    body_settings.mMotionType = JPH::EMotionType::Static;
    // The terrain collides with everything (default object layer): the step
    // 4 water-proxy exclusion applies to water_proxy bodies only, and the
    // JcWaterAwarePairFilter above still keeps water-proxy pairs out.
    body_settings.mObjectLayer = kJcDefaultObjectLayer;
    body_settings.mStableOrdinal = desc.stable_ordinal;
    body_settings.mFriction = std::max(0.0f, desc.friction);

    JPH::BodyID body_id =
        impl.physics.GetBodyInterface().CreateAndAddBody(body_settings, JPH::EActivation::Activate);
    if (body_id.IsInvalid()) // v5.7.0 BodyID exposes IsInvalid(), not IsValid()
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::unsupported, "Jolt rejected the terrain body despite valid inputs"));

    impl.handles.push_back(body_id);
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(impl.handles.size() - 1));
}

std::size_t JCPhysicsWorld::body_count() const noexcept {
    return impl_->handles.size();
}

JCPhysicsWorldStats JCPhysicsWorld::stats() const noexcept {
    // W13.2: bodies from the handle table (the world's own truth), active
    // bodies from Jolt's body manager. W14.6: islands is the world's own
    // deterministic union-find count from the last step (see step()); Jolt's
    // public API exposes no island count.
    JCPhysicsWorldStats stats;
    stats.bodies = static_cast<std::uint64_t>(impl_->handles.size());
    stats.active_bodies =
        static_cast<std::uint64_t>(impl_->physics.GetNumActiveBodies(JPH::EBodyType::RigidBody));
    stats.islands = impl_->last_islands;
    return stats;
}

bool JCPhysicsWorld::step() {
    Impl &impl = *impl_;
    const JPH::EPhysicsUpdateError err = impl.physics.Update(
        kJCPhysicsWorldDefaultDt, 1 /* one collision substep */, &impl.temp_allocator, &impl.jobs);

    // W14.6 island count: one island is one connected component of dynamic
    // bodies. Edges come from the world-space AABB overlap of the dynamic
    // bodies after the step (a deterministic sweep over broad-phase bounds,
    // static bodies never join islands) plus the joint edges of every ragdoll
    // (its parts are jointed even when they do not touch). This is the
    // world's own native count: Jolt's island builder is internal and its
    // contact callbacks stop for sleeping pairs, so the count is derived
    // from the bodies' bounds instead. Vehicle wheels are virtual (ray-cast,
    // not bodies), so a vehicle constraint adds no edge.
    struct IslandBody {
        std::uint32_t handle = 0;
        std::array<float, 3> min{};
        std::array<float, 3> max{};
    };
    const JPH::BodyLockInterface &lock_interface = impl.physics.GetBodyLockInterface();
    const std::size_t body_count = impl.handles.size();
    std::vector<std::uint8_t> dynamic(body_count, 0);
    std::vector<IslandBody> island_bodies;
    island_bodies.reserve(body_count);
    for (std::size_t i = 0; i < body_count; ++i) {
        const JPH::BodyLockRead lock(lock_interface, impl.handles[i]);
        if (!lock.Succeeded())
            continue;
        const JPH::Body &body = lock.GetBody();
        if (body.GetMotionType() != JPH::EMotionType::Dynamic)
            continue;
        dynamic[i] = 1;
        const JPH::AABox &box = body.GetWorldSpaceBounds();
        IslandBody entry;
        entry.handle = static_cast<std::uint32_t>(i);
        entry.min = {box.mMin.GetX(), box.mMin.GetY(), box.mMin.GetZ()};
        entry.max = {box.mMax.GetX(), box.mMax.GetY(), box.mMax.GetZ()};
        island_bodies.push_back(entry);
    }
    // Sweep and prune on X (tie-break on handle: deterministic order).
    std::sort(island_bodies.begin(), island_bodies.end(),
              [](const IslandBody &lhs, const IslandBody &rhs) {
        if (lhs.min[0] != rhs.min[0])
            return lhs.min[0] < rhs.min[0];
        return lhs.handle < rhs.handle;
    });
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;
    for (std::size_t a = 0; a < island_bodies.size(); ++a) {
        const IslandBody &left = island_bodies[a];
        for (std::size_t b = a + 1; b < island_bodies.size(); ++b) {
            const IslandBody &right = island_bodies[b];
            if (right.min[0] > left.max[0])
                break;
            if (right.min[1] > left.max[1] || right.max[1] < left.min[1] ||
                right.min[2] > left.max[2] || right.max[2] < left.min[2]) {
                continue;
            }
            edges.emplace_back(left.handle, right.handle);
        }
    }
    // Ragdoll parts share joint constraints, so each ragdoll is one island.
    // The ragdoll record holds Jolt ids; the handle index order matches
    // creation order, so map each part id to its handle once.
    for (const RagdollRecord &ragdoll : impl.ragdolls) {
        std::uint32_t first = 0;
        bool have_first = false;
        for (const JPH::BodyID &part : ragdoll.part_ids) {
            for (std::size_t i = 0; i < body_count; ++i) {
                if (impl.handles[i] == part) {
                    if (!have_first) {
                        first = static_cast<std::uint32_t>(i);
                        have_first = true;
                    } else {
                        edges.emplace_back(first, static_cast<std::uint32_t>(i));
                    }
                    break;
                }
            }
        }
    }
    impl.last_islands = jc_count_physics_islands(body_count, dynamic, edges);
    return err == JPH::EPhysicsUpdateError::None;
}

JCResult<JCPhysicsBodyTransform> JCPhysicsWorld::get_transform(std::uint32_t handle) const {
    // unique_ptr::operator* on a const unique_ptr still yields Impl& (the
    // pointee is not const), so the read-only Jolt queries below are allowed.
    Impl &impl = *impl_;
    if (handle >= impl.handles.size())
        return JCResult<JCPhysicsBodyTransform>::err(
            make_error(JCErrorCode::out_of_range, "handle out of range"));

    const JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    const JPH::BodyID body_id = impl.handles[handle];

    JCPhysicsBodyTransform transform;
    // Jolt body positions ARE center-of-mass positions (Body::
    // GetCenterOfMassPosition returns the body position, which includes the
    // placed shape's own center-of-mass offset); the reference section 7.7
    // COM/shape-offset rule is applied through JCPhysicsBodyDesc::
    // shape_offset at creation time.
    transform.position = from_jolt_rvec(body_interface.GetCenterOfMassPosition(body_id));
    transform.rotation = from_jolt_quat(body_interface.GetRotation(body_id));
    return JCResult<JCPhysicsBodyTransform>::ok(transform);
}

// --- W8.1 sea chassis -------------------------------------------------------

JCResult<std::uint32_t> JCPhysicsWorld::add_sea_chassis(const JCPhysicsSeaChassisDesc &desc) {
    // Validate the sea-chassis contract before add_body sees the composed desc
    // (nothing mutates on rejection).
    if (!std::isfinite(desc.mass) || !(desc.mass > 0.0f))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "sea chassis mass must be > 0 and finite"));
    for (const float lane : desc.inertia_diagonal) {
        if (!std::isfinite(lane) || !(lane > 0.0f))
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::invalid_argument,
                           "sea chassis inertia diagonal lanes must be > 0 and finite"));
    }
    for (const float lane : desc.shape_center_of_mass) {
        if (!std::isfinite(lane))
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::invalid_argument, "sea chassis shape center of mass must be finite"));
    }
    if (!std::isfinite(desc.gravity_factor) || !(desc.gravity_factor > 0.0f))
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "sea chassis gravity factor must be > 0 and finite"));

    // The decoded sea-chassis body (section 7.16): dynamic, the payload mass
    // and tensor verbatim, the COM offset from the hull's own COM.
    JCPhysicsBodyDesc body = desc.hull;
    body.motion = JCPhysicsMotionKind::dynamic;
    body.mass = desc.mass;
    body.provided_inertia = true;
    body.inertia_diagonal = desc.inertia_diagonal;
    body.position = desc.position;
    body.rotation = desc.rotation;
    body.gravity_factor = desc.gravity_factor;
    body.center_of_mass_offset_enabled = true;
    body.center_of_mass_offset = {-desc.shape_center_of_mass[0], -desc.shape_center_of_mass[1],
                                  -desc.shape_center_of_mass[2]};
    body.friction = desc.friction;
    body.restitution = desc.restitution;
    body.linear_damping = desc.linear_damping;
    body.angular_damping = desc.angular_damping;
    body.stable_ordinal = desc.stable_ordinal;
    return add_body(body);
}

JCResult<float> JCPhysicsWorld::body_gravity_factor(std::uint32_t handle) const {
    Impl &impl = *impl_;
    if (handle >= impl.handles.size())
        return JCResult<float>::err(make_error(JCErrorCode::out_of_range, "handle out of range"));
    const JPH::BodyLockRead lock(impl.physics.GetBodyLockInterface(), impl.handles[handle]);
    if (!lock.Succeeded())
        return JCResult<float>::err(
            make_error(JCErrorCode::out_of_range, "Jolt body is no longer present"));
    return JCResult<float>::ok(lock.GetBody().GetMotionProperties()->GetGravityFactor());
}

JCResult<float> JCPhysicsWorld::body_mass(std::uint32_t handle) const {
    Impl &impl = *impl_;
    if (handle >= impl.handles.size())
        return JCResult<float>::err(make_error(JCErrorCode::out_of_range, "handle out of range"));
    const JPH::BodyLockRead lock(impl.physics.GetBodyLockInterface(), impl.handles[handle]);
    if (!lock.Succeeded())
        return JCResult<float>::err(
            make_error(JCErrorCode::out_of_range, "Jolt body is no longer present"));
    const float inverse_mass = lock.GetBody().GetMotionProperties()->GetInverseMassUnchecked();
    return JCResult<float>::ok(inverse_mass > 0.0f ? 1.0f / inverse_mass : 0.0f);
}

// --- Step 8 part 2: the Jolt VehicleConstraint backend -----------------------

namespace {

// Validates one wheel description (the JCPhysicsVehicleWheelDesc contract).
// Returns nullptr when valid, else the rejection reason. Deterministic.
const char *validate_vehicle_wheel(const JCPhysicsVehicleWheelDesc &wheel) {
    const float floats[] = {wheel.position[0],
                            wheel.position[1],
                            wheel.position[2],
                            wheel.suspension_direction[0],
                            wheel.suspension_direction[1],
                            wheel.suspension_direction[2],
                            wheel.suspension_force_point_offset[0],
                            wheel.suspension_force_point_offset[1],
                            wheel.suspension_force_point_offset[2],
                            wheel.radius,
                            wheel.width,
                            wheel.suspension_min_length,
                            wheel.suspension_max_length,
                            wheel.suspension_strength_kn_per_m,
                            wheel.suspension_damping_kn_s_per_m,
                            wheel.brake_torque,
                            wheel.handbrake_torque,
                            wheel.max_steer_angle,
                            wheel.tire_friction,
                            wheel.tire_max_friction,
                            wheel.wheel_mass,
                            wheel.wheel_angular_damping};
    for (const float value : floats) {
        if (!std::isfinite(value))
            return "wheel description contains a non-finite float";
    }
    if (!(wheel.radius > 0.0f))
        return "wheel radius must be > 0";
    if (wheel.width < 0.0f)
        return "wheel width must be >= 0";
    if (!(wheel.suspension_min_length > 0.0f) ||
        wheel.suspension_max_length < wheel.suspension_min_length)
        return "wheel suspension lengths must satisfy 0 < min <= max";
    if (!(wheel.suspension_strength_kn_per_m > 0.0f))
        return "wheel suspension strength must be > 0";
    if (wheel.suspension_damping_kn_s_per_m < 0.0f)
        return "wheel suspension damping must be >= 0";
    if (wheel.brake_torque < 0.0f || wheel.handbrake_torque < 0.0f)
        return "wheel brake torques must be >= 0";
    if (wheel.tire_friction < 0.0f || wheel.tire_max_friction < 0.0f)
        return "wheel tyre friction coefficients must be >= 0";
    if (wheel.wheel_mass < 0.0f || wheel.wheel_angular_damping < 0.0f)
        return "wheel mass/damping must be >= 0";
    const double direction_length = std::sqrt(
        static_cast<double>(wheel.suspension_direction[0]) * wheel.suspension_direction[0] +
        static_cast<double>(wheel.suspension_direction[1]) * wheel.suspension_direction[1] +
        static_cast<double>(wheel.suspension_direction[2]) * wheel.suspension_direction[2]);
    if (!(direction_length > 1.0e-6))
        return "wheel suspension direction must be non-zero";
    return nullptr;
}

// Validates the vehicle engine description (the JCPhysicsVehicleEngineDesc
// contract). Returns nullptr when valid, else the rejection reason.
// Deterministic.
const char *validate_vehicle_engine(const JCPhysicsVehicleEngineDesc &engine) {
    const float floats[] = {
        engine.peak_torque,       engine.torque_at_min,     engine.torque_at_max,
        engine.resistance_at_min, engine.resistance_at_opt, engine.resistance_at_max,
        engine.rpm_min,           engine.rpm_opt,           engine.rpm_max,
        engine.clutch_slip_rpm,   engine.primary_ratio,     engine.reverse_ratio,
        engine.upshift_rpm,       engine.downshift_rpm,     engine.clutch_delay};
    for (const float value : floats) {
        if (!std::isfinite(value))
            return "engine description contains a non-finite float";
    }
    if (!(engine.peak_torque > 0.0f) || !(engine.rpm_min > 0.0f) ||
        !(engine.clutch_slip_rpm > 0.0f) || !(engine.primary_ratio > 0.0f))
        return "engine peak torque / rpm min / clutch slip / primary ratio must be > 0";
    if (engine.gear_count == 0 || engine.gear_count > kJCVehicleMaxGears)
        return "engine gear count outside 1..kJCVehicleMaxGears";
    for (std::uint32_t i = 0; i < engine.gear_count; ++i) {
        const float ratio = engine.gear_ratios[i];
        if (!std::isfinite(ratio) || !(ratio > 0.0f))
            return "engine gear ratio must be finite and positive";
    }
    if (engine.reverse_ratio < 0.0f || engine.upshift_rpm < 0.0f || engine.downshift_rpm < 0.0f ||
        engine.clutch_delay < 0.0f)
        return "engine reverse/upshift/downshift/clutch-delay must be >= 0";
    return nullptr;
}

// The murmur-style 64-bit finalizer shared by the canonical vehicle hashes
// (the reference vehicle_dynamics_hash pattern).
std::uint64_t jc_vehicle_mix(std::uint64_t value) noexcept {
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    value ^= value >> 33;
    value *= 0xc4ceb9fe1a85ec53ull;
    value ^= value >> 33;
    return value;
}

std::uint64_t jc_vehicle_mix_float(std::uint64_t hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return jc_vehicle_mix(hash ^ bits);
}

} // namespace

JCResult<std::uint32_t> JCPhysicsWorld::add_vehicle(const JCPhysicsVehicleDesc &desc) {
    Impl &impl = *impl_;

    // --- Validation (the JCPhysicsVehicleDesc contract) ----------------------
    const bool frame_finite =
        all_finite(desc.up) && all_finite(desc.forward) && std::isfinite(desc.max_pitch_roll_angle);
    if (!frame_finite)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "vehicle frame contains a non-finite float"));
    const double up_length = std::sqrt(static_cast<double>(desc.up[0]) * desc.up[0] +
                                       static_cast<double>(desc.up[1]) * desc.up[1] +
                                       static_cast<double>(desc.up[2]) * desc.up[2]);
    const double forward_length = std::sqrt(static_cast<double>(desc.forward[0]) * desc.forward[0] +
                                            static_cast<double>(desc.forward[1]) * desc.forward[1] +
                                            static_cast<double>(desc.forward[2]) * desc.forward[2]);
    if (!(up_length > 1.0e-6) || !(forward_length > 1.0e-6))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "vehicle up/forward must be non-zero"));
    if (!(desc.max_pitch_roll_angle > 0.0f) || desc.max_pitch_roll_angle > JPH::JPH_PI)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "vehicle max pitch/roll angle must lie in (0, pi]"));
    if (desc.chassis.motion != JCPhysicsMotionKind::dynamic)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "vehicle chassis must be dynamic"));
    std::size_t driven_count = 0;
    for (std::size_t i = 0; i < desc.wheels.size(); ++i) {
        if (const char *reason = validate_vehicle_wheel(desc.wheels[i]))
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::invalid_argument, "wheel " + std::to_string(i) + ": " + reason));
        if (desc.wheels[i].driven)
            ++driven_count;
    }
    if (driven_count != 2)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "vehicle needs exactly two driven wheels"));
    if (const char *reason = validate_vehicle_engine(desc.engine))
        return JCResult<std::uint32_t>::err(make_error(JCErrorCode::invalid_argument, reason));

    // --- Chassis body through the existing add_body path (step 8 plan:
    // "reuse the existing static-collider/dynamic-body path") ---------------
    const JCResult<std::uint32_t> chassis_handle = add_body(desc.chassis);
    if (!chassis_handle)
        return JCResult<std::uint32_t>::err(std::move(chassis_handle.error()));
    const JPH::BodyID chassis_id = impl.handles[chassis_handle.value()];

    // --- Labelled clutch mapping (section 7.12 "Jolt clutch final policy") --
    // The M34 crawl-point derivation: T_net(min) from the authored curves at
    // rpm_min, divided by the authored slip RPM in rad/s; the stand-in floor
    // max(derived, 100) applies in jolt_engine mode. In native mode the Jolt
    // clutch is disengaged (the engine model owns the clutch; a live Jolt
    // clutch would double-count and drag the wheels back toward the muted
    // engine speed) — the derived value and the stand-in stay reported.
    JCVehicleEngineCurves curves{};
    curves.peak_torque = desc.engine.peak_torque;
    curves.torque_at_min = desc.engine.torque_at_min;
    curves.torque_at_max = desc.engine.torque_at_max;
    curves.resistance_at_min = desc.engine.resistance_at_min;
    curves.resistance_at_opt = desc.engine.resistance_at_opt;
    curves.resistance_at_max = desc.engine.resistance_at_max;
    curves.rpm_min = desc.engine.rpm_min;
    curves.rpm_opt = desc.engine.rpm_opt;
    curves.rpm_max = desc.engine.rpm_max;
    curves.clutch_slip_rpm = desc.engine.clutch_slip_rpm;
    curves.primary_ratio = desc.engine.primary_ratio;
    curves.reverse_ratio = desc.engine.reverse_ratio;
    curves.upshift_rpm = desc.engine.upshift_rpm;
    curves.downshift_rpm = desc.engine.downshift_rpm;
    curves.clutch_delay = desc.engine.clutch_delay;
    curves.wheel_radius = desc.wheels[2].radius;
    curves.gear_count = desc.engine.gear_count;
    for (std::uint32_t i = 0; i < desc.engine.gear_count; ++i)
        curves.gear_ratios[i] = desc.engine.gear_ratios[i];
    const float net_torque_at_min = jc_vehicle_engine_net_torque(curves, curves.rpm_min);
    const float clutch_derived =
        jc_vehicle_clutch_strength_derived(net_torque_at_min, desc.engine.clutch_slip_rpm);
    const float clutch_stand_in = jc_vehicle_clutch_stand_in_strength(clutch_derived);
    // Jolt asserts the clutch strength is > 0 (WheeledVehicleController
    // constructor), so the native mode disengages the Jolt clutch with a
    // labelled near-zero epsilon instead of 0: at 1e-6 the viscous clutch
    // torque (S * d_omega, N m) stays below 0.03 N m against the ~1000 N m
    // wheel torques — numerically inert, and the engine model owns the
    // clutch. The solve has no division by the strength (the linear system
    // takes S as a coefficient), so the epsilon is solver-safe.
    constexpr float kNativeClutchEpsilon = 1.0e-6f;
    const float clutch_strength = desc.drive_mode == JCPhysicsVehicleDriveMode::native
                                      ? kNativeClutchEpsilon
                                      : clutch_stand_in;

    // --- Spring mapping (section 7.12, labelled) ------------------------------
    // Authored kN/m and kN·s/m over the quarter mass, scaled by
    // max(1, |g| / 9.81) clamped to [1, 3] to compensate the scene gravity
    // 22 (the labelled arcade-gravity compensation; the derived frequency
    // and damping ratio are reported through the state readback).
    const float gravity = impl.physics.GetGravity().GetY();
    const float gravity_scale = std::clamp(std::abs(gravity) / 9.81f, 1.0f, 3.0f);
    const float quarter_mass = std::max(desc.chassis.mass, 0.0f) / 4.0f;

    JPH::VehicleConstraintSettings vehicle_settings;
    vehicle_settings.mUp = to_jolt_vec(desc.up).Normalized();
    vehicle_settings.mForward = to_jolt_vec(desc.forward).Normalized();
    vehicle_settings.mMaxPitchRollAngle = desc.max_pitch_roll_angle;
    vehicle_settings.mWheels.resize(4);
    std::array<float, 4> spring_hz{};
    std::array<float, 4> spring_ratio{};
    std::size_t driven_slots[2] = {0, 0};
    std::size_t driven_found = 0;
    for (std::size_t i = 0; i < desc.wheels.size(); ++i) {
        const JCPhysicsVehicleWheelDesc &wheel = desc.wheels[i];
        JPH::Ref<JPH::WheelSettingsWV> settings = new JPH::WheelSettingsWV();
        settings->mPosition = to_jolt_vec(wheel.position);
        settings->mSuspensionDirection = to_jolt_vec(wheel.suspension_direction).Normalized();
        settings->mSuspensionMinLength = wheel.suspension_min_length;
        settings->mSuspensionMaxLength = wheel.suspension_max_length;
        settings->mSuspensionPreloadLength = 0.0f;
        // The authored spring literals -> Jolt frequency + damping ratio
        // (the reference unit mapping, labelled; see the header comment).
        float frequency = 2.2f;
        float damping_ratio = 0.55f;
        float stiffness = 0.0f;
        if (quarter_mass > 0.0f) {
            stiffness = wheel.suspension_strength_kn_per_m * 1000.0f * gravity_scale;
            if (std::isfinite(stiffness) && stiffness > 0.0f) {
                frequency =
                    std::clamp(std::sqrt(stiffness / quarter_mass) / 6.2831853f, 0.4f, 4.0f);
                const float critical = 2.0f * std::sqrt(stiffness * quarter_mass);
                const float damping = wheel.suspension_damping_kn_s_per_m * 1000.0f * gravity_scale;
                if (critical > 1.0e-3f && damping > 0.0f)
                    damping_ratio = std::clamp(damping / critical, 0.05f, 1.5f);
            }
        }
        settings->mSuspensionSpring.mMode = JPH::ESpringMode::FrequencyAndDamping;
        settings->mSuspensionSpring.mFrequency = frequency;
        settings->mSuspensionSpring.mDamping = damping_ratio;
        spring_hz[i] = frequency;
        spring_ratio[i] = damping_ratio;
        // The suspension force point (the reference maps it to the hardpoint
        // plus the offset with mEnableSuspensionForcePoint on: forces apply
        // at a fixed body point, which keeps the chassis stable).
        settings->mEnableSuspensionForcePoint = true;
        settings->mSuspensionForcePoint =
            to_jolt_vec(wheel.position) + to_jolt_vec(wheel.suspension_force_point_offset);
        settings->mRadius = wheel.radius;
        settings->mWidth = wheel.width;
        // Authored tyre friction: the Jolt curve's Y axis is the coefficient,
        // so the authored peak maps directly (clamped); the slip-ratio/
        // slip-angle X points stay Jolt's documented defaults (reference).
        if (wheel.tire_friction > 0.0f) {
            const float peak = std::clamp(wheel.tire_friction, 0.2f, 4.0f);
            settings->mLongitudinalFriction.Clear();
            settings->mLongitudinalFriction.AddPoint(0.0f, 0.0f);
            settings->mLongitudinalFriction.AddPoint(0.06f, peak);
            settings->mLongitudinalFriction.AddPoint(0.2f, peak * 0.85f);
            settings->mLateralFriction.Clear();
            settings->mLateralFriction.AddPoint(0.0f, 0.0f);
            settings->mLateralFriction.AddPoint(3.0f, peak);
            settings->mLateralFriction.AddPoint(20.0f, peak * 0.85f);
        }
        // tire_max_friction stays raw: the reference keeps an authored max
        // below the working coefficient visible in diagnostics but maps the
        // working coefficient (documented, not applied here either).
        if (wheel.wheel_mass > 0.0f)
            settings->mInertia = 0.5f * wheel.wheel_mass * wheel.radius * wheel.radius;
        settings->mMaxSteerAngle =
            wheel.steerable ? std::clamp(wheel.max_steer_angle, 0.05f, 1.2f) : 0.0f;
        settings->mMaxBrakeTorque = wheel.brake_torque;
        settings->mMaxHandBrakeTorque = wheel.handbrake ? wheel.handbrake_torque : 0.0f;
        settings->mAngularDamping = wheel.wheel_angular_damping;
        vehicle_settings.mWheels[i] = settings;
        if (wheel.driven) {
            driven_slots[driven_found] = i;
            ++driven_found;
        }
    }

    // --- Controller (engine / transmission / differential mapping) -----------
    JPH::Ref<JPH::WheeledVehicleControllerSettings> controller_settings =
        new JPH::WheeledVehicleControllerSettings();
    // Engine (section 7.4/7.12 mapping, reference policy). NATIVE: engine
    // inertia 0.5 is the Jolt default, not authored. In native drive mode the
    // engine torque is muted (labelled NATIVE override: the engine model's
    // axle_force is the sole drive torque).
    controller_settings->mEngine.mMaxTorque = desc.drive_mode == JCPhysicsVehicleDriveMode::native
                                                  ? 0.0f
                                                  : std::max(desc.engine.peak_torque, 1.0f);
    controller_settings->mEngine.mMinRPM = std::max(desc.engine.rpm_min, 100.0f);
    controller_settings->mEngine.mMaxRPM =
        std::max(desc.engine.rpm_max, controller_settings->mEngine.mMinRPM + 100.0f);
    controller_settings->mEngine.mInertia = 0.5f; // NATIVE Jolt default
    controller_settings->mEngine.mNormalizedTorque.Clear();
    {
        const float span =
            controller_settings->mEngine.mMaxRPM - controller_settings->mEngine.mMinRPM;
        const float optimal = std::clamp(
            (desc.engine.rpm_opt - controller_settings->mEngine.mMinRPM) / std::max(span, 1.0f),
            0.0f, 1.0f);
        controller_settings->mEngine.mNormalizedTorque.AddPoint(
            0.0f, std::clamp(desc.engine.torque_at_min, 0.05f, 1.0f));
        if (optimal > 0.01f && optimal < 0.99f)
            controller_settings->mEngine.mNormalizedTorque.AddPoint(optimal, 1.0f);
        controller_settings->mEngine.mNormalizedTorque.AddPoint(
            1.0f, std::clamp(desc.engine.torque_at_max, 0.05f, 1.0f));
    }
    // Transmission (section 7.4/7.12). The clutch strength is the labelled
    // stand-in max(derived, 100) in jolt_engine mode (section 7.12 "Jolt
    // clutch final policy"; five derived forms failed — do NOT refit without
    // Havok evidence); the torque cap stays disabled (mMaxClutchTorque = 0,
    // the vendored M36 patch field) and the lock-up branch stays off
    // (mClutchLockSlipOmega = 0, M38). The authored clutch delay is mapped
    // by Jolt but unused by the native shift logic (section 7.12).
    controller_settings->mTransmission.mMode = JPH::ETransmissionMode::Auto;
    controller_settings->mTransmission.mGearRatios.clear();
    for (std::uint32_t i = 0; i < desc.engine.gear_count; ++i)
        controller_settings->mTransmission.mGearRatios.push_back(desc.engine.gear_ratios[i]);
    if (desc.engine.reverse_ratio > 0.0f) {
        controller_settings->mTransmission.mReverseGearRatios.clear();
        controller_settings->mTransmission.mReverseGearRatios.push_back(-desc.engine.reverse_ratio);
    }
    if (desc.engine.upshift_rpm > 0.0f)
        controller_settings->mTransmission.mShiftUpRPM = desc.engine.upshift_rpm;
    if (desc.engine.downshift_rpm > 0.0f)
        controller_settings->mTransmission.mShiftDownRPM = desc.engine.downshift_rpm;
    if (desc.engine.clutch_delay > 0.0f)
        controller_settings->mTransmission.mClutchReleaseTime = desc.engine.clutch_delay;
    controller_settings->mTransmission.mClutchStrength = clutch_strength;
    controller_settings->mTransmission.mMaxClutchTorque = 0.0f;     // cap disabled (labelled)
    controller_settings->mTransmission.mClutchLockSlipOmega = 0.0f; // lock-up off (labelled)
    // Differential: the reference binds the two driven wheels and sets the
    // differential ratio to primary / first-gear, so the total first-gear
    // ratio equals the authored primary ratio (the M36 conversion note).
    controller_settings->mDifferentials.resize(1);
    controller_settings->mDifferentials[0].mLeftWheel = static_cast<JPH::uint>(driven_slots[0]);
    controller_settings->mDifferentials[0].mRightWheel = static_cast<JPH::uint>(driven_slots[1]);
    controller_settings->mDifferentials[0].mDifferentialRatio =
        desc.engine.primary_ratio / desc.engine.gear_ratios[0];
    controller_settings->mDifferentials[0].mEngineTorqueRatio = 1.0f;
    vehicle_settings.mController = controller_settings;
    // Solver overrides (the reference policy for the land chassis).
    vehicle_settings.mNumVelocityStepsOverride = 20;
    vehicle_settings.mNumPositionStepsOverride = 4;

    // --- Constraint creation + registration ----------------------------------
    JPH::Body *chassis = impl.physics.GetBodyLockInterfaceNoLock().TryGetBody(chassis_id);
    if (chassis == nullptr)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::unsupported, "Jolt lost the chassis body"));
    JPH::Ref<JPH::VehicleConstraint> constraint =
        new JPH::VehicleConstraint(*chassis, vehicle_settings);
    JPH::WheeledVehicleController *controller =
        JPH::StaticCast<JPH::WheeledVehicleController>(constraint->GetController());
    if (controller == nullptr)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::unsupported, "Jolt built no wheeled controller"));
    // The wheel ground query (the four-wheel ray-cast suspension of section
    // 7.12): Jolt ships the ray tester; world up is +Y (the scene gravity is
    // (0, -22, 0)) and the 80-degree slope limit keeps the wheels off
    // vertical walls (the Jolt default). The record owns the tester for the
    // constraint's lifetime (Jolt does not take ownership).
    JPH::Ref<JPH::VehicleCollisionTester> collision_tester =
        new JPH::VehicleCollisionTesterRay(kJcDefaultObjectLayer);
    constraint->SetVehicleCollisionTester(collision_tester.GetPtr());

    const std::size_t vehicle_handle = impl.vehicles.size();
    VehicleRecord record;
    record.chassis_id = chassis_id;
    record.collision_tester = std::move(collision_tester);
    record.constraint = std::move(constraint);
    record.controller = controller;
    record.drive_mode = desc.drive_mode;
    record.engine_state = jc_vehicle_engine_initial_state(curves);
    for (std::size_t i = 0; i < desc.wheels.size(); ++i)
        record.wheel_radius[i] = desc.wheels[i].radius;
    record.driven_wheels[0] = driven_slots[0];
    record.driven_wheels[1] = driven_slots[1];
    record.suspension_frequency_hz = spring_hz;
    record.suspension_damping_ratio = spring_ratio;
    record.clutch_strength = clutch_strength;
    record.clutch_strength_derived = clutch_derived;
    record.clutch_slip_rpm = desc.engine.clutch_slip_rpm;

    // Native drive wiring (step 8: "wire the engine model's axle_force/omega
    // into a Jolt vehicle constraint"): the PostCollide callback (section
    // 7.12 hook: fires after the wheel collision checks, before the
    // controller's engine/brake solve) applies the stored axle force as wheel
    // torque, half per driven wheel ("Each rear wheel receives half the axle
    // force", section 7.12). The callback re-indexes impl->vehicles by handle
    // each step, so vector growth never invalidates it. jolt_engine mode sets
    // no callback (the Jolt engine drives there).
    if (desc.drive_mode == JCPhysicsVehicleDriveMode::native) {
        Impl *impl_ptr = &impl;
        record.constraint->SetPostCollideCallback(
            [impl_ptr, vehicle_handle](JPH::VehicleConstraint &in_vehicle,
                                       const JPH::PhysicsStepListenerContext &in_context) {
            VehicleRecord &rec = impl_ptr->vehicles[vehicle_handle];
            const float force = rec.engine_output.axle_force;
            if (force == 0.0f)
                return;
            for (std::size_t k = 0; k < 2; ++k) {
                const std::size_t wheel_index = rec.driven_wheels[k];
                auto *wheel = JPH::StaticCast<JPH::WheelWV>(
                    in_vehicle.GetWheel(static_cast<JPH::uint>(wheel_index)));
                if (wheel == nullptr)
                    continue;
                const float torque = force * rec.wheel_radius[wheel_index] * 0.5f;
                wheel->ApplyTorque(torque, in_context.mDeltaTime);
            }
        });
    }

    impl.physics.AddConstraint(record.constraint.GetPtr());
    impl.physics.AddStepListener(record.constraint.GetPtr());
    impl.vehicles.push_back(std::move(record));
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(vehicle_handle));
}

std::size_t JCPhysicsWorld::vehicle_count() const noexcept {
    return impl_->vehicles.size();
}

void JCPhysicsWorld::set_vehicle_input(std::uint32_t handle, const JCPhysicsVehicleInput &input) {
    Impl &impl = *impl_;
    if (handle >= impl.vehicles.size())
        return; // documented no-op (the contract states it)
    VehicleRecord &record = impl.vehicles[handle];

    // Sanitise (labelled policy: Jolt input ranges; a non-finite component
    // is zeroed, never sent to the solver).
    JCPhysicsVehicleInput safe;
    safe.throttle = std::isfinite(input.throttle) ? std::clamp(input.throttle, -1.0f, 1.0f) : 0.0f;
    safe.steering = std::isfinite(input.steering) ? std::clamp(input.steering, -1.0f, 1.0f) : 0.0f;
    safe.brake = std::isfinite(input.brake) ? std::clamp(input.brake, 0.0f, 1.0f) : 0.0f;
    safe.handbrake = input.handbrake;
    record.input = safe;

    // Any nonzero input wakes a sleeping chassis (the M30 precedent, section
    // 7.12: a sleeping chassis ignores driver input; zero input on a parked
    // vehicle leaves it asleep).
    const bool nonzero =
        safe.throttle != 0.0f || safe.steering != 0.0f || safe.brake != 0.0f || safe.handbrake;
    JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    if (nonzero && !body_interface.IsActive(record.chassis_id))
        body_interface.ActivateBody(record.chassis_id);

    // The steering sign is negated at THIS call site only (section 7.12:
    // "negate steering only at the Jolt call site" — every backend keeps the
    // native +1 = right convention; the M33 measurement: without the negation
    // a full-left command yawed the Jolt vehicle right).
    record.controller->SetDriverInput(safe.throttle, -safe.steering, safe.brake,
                                      safe.handbrake ? 1.0f : 0.0f);
}

void JCPhysicsWorld::set_vehicle_engine_state(std::uint32_t handle,
                                              const JCVehicleEngineState &state) {
    Impl &impl = *impl_;
    if (handle >= impl.vehicles.size())
        return; // documented no-op
    // The engine model guarantees finite state (its step rejects non-finite
    // input/state); the value is carried verbatim as checkpoint state.
    impl.vehicles[handle].engine_state = state;
}

void JCPhysicsWorld::set_vehicle_engine_output(std::uint32_t handle,
                                               const JCPhysicsVehicleEngineOutput &output) {
    Impl &impl = *impl_;
    if (handle >= impl.vehicles.size())
        return; // documented no-op
    JCPhysicsVehicleEngineOutput safe;
    // Labelled policy: non-finite values are zeroed (never reach the solver).
    safe.axle_force = std::isfinite(output.axle_force) ? output.axle_force : 0.0f;
    safe.engine_omega = std::isfinite(output.engine_omega) ? output.engine_omega : 0.0f;
    VehicleRecord &record = impl.vehicles[handle];
    record.engine_output = safe;
    // A nonzero axle force is drive input: it wakes a sleeping chassis
    // (the same policy as the driver input — a sleeping body ignores the
    // wheel torque the PostCollide callback would apply).
    if (safe.axle_force != 0.0f && !impl.physics.GetBodyInterface().IsActive(record.chassis_id))
        impl.physics.GetBodyInterface().ActivateBody(record.chassis_id);
}

JCResult<JCPhysicsVehicleState> JCPhysicsWorld::get_vehicle_state(std::uint32_t handle) const {
    Impl &impl = *impl_;
    if (handle >= impl.vehicles.size())
        return JCResult<JCPhysicsVehicleState>::err(
            make_error(JCErrorCode::out_of_range, "vehicle handle out of range"));
    const VehicleRecord &record = impl.vehicles[handle];

    JCPhysicsVehicleState state;
    const JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    state.transform.position =
        from_jolt_rvec(body_interface.GetCenterOfMassPosition(record.chassis_id));
    state.transform.rotation = from_jolt_quat(body_interface.GetRotation(record.chassis_id));
    state.linear_velocity = from_jolt_vec(body_interface.GetLinearVelocity(record.chassis_id));
    state.chassis_active = body_interface.IsActive(record.chassis_id);

    const JPH::VehicleConstraint &constraint = *record.constraint;
    std::uint32_t grounded = 0;
    for (std::size_t i = 0; i < state.wheels.size(); ++i) {
        const JPH::Wheel &wheel = *constraint.GetWheel(static_cast<JPH::uint>(i));
        JCPhysicsVehicleWheelState &wheel_state = state.wheels[i];
        wheel_state.contact = wheel.HasContact();
        wheel_state.suspension_length = wheel.GetSuspensionLength();
        wheel_state.angular_velocity = wheel.GetAngularVelocity();
        wheel_state.steer_angle = wheel.GetSteerAngle();
        state.suspension_frequency_hz[i] = record.suspension_frequency_hz[i];
        state.suspension_damping_ratio[i] = record.suspension_damping_ratio[i];
        if (wheel_state.contact)
            ++grounded;
    }
    state.grounded_wheels = grounded;
    state.engine_state = record.engine_state;
    state.engine_output = record.engine_output;
    state.drive_mode = record.drive_mode;
    state.clutch_strength = record.clutch_strength;
    state.clutch_strength_derived = record.clutch_strength_derived;
    state.clutch_slip_rpm = record.clutch_slip_rpm;
    return JCResult<JCPhysicsVehicleState>::ok(std::move(state));
}

void JCPhysicsWorld::restore_vehicle_state(std::uint32_t handle,
                                           const JCPhysicsBodyTransform &transform,
                                           const std::array<float, 3> &linear_velocity,
                                           const JCVehicleEngineState &engine_state) {
    Impl &impl = *impl_;
    if (handle >= impl.vehicles.size())
        return; // documented no-op
    VehicleRecord &record = impl.vehicles[handle];
    JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    bool pose_finite = true;
    for (const float value : transform.position)
        pose_finite = pose_finite && std::isfinite(value);
    for (const float value : transform.rotation)
        pose_finite = pose_finite && std::isfinite(value);
    if (pose_finite) {
        body_interface.SetPositionAndRotation(record.chassis_id, to_jolt_vec(transform.position),
                                              to_jolt_quat(transform.rotation),
                                              JPH::EActivation::Activate);
    }
    std::array<float, 3> safe_velocity{};
    for (std::size_t i = 0; i < linear_velocity.size(); ++i)
        safe_velocity[i] = std::isfinite(linear_velocity[i]) ? linear_velocity[i] : 0.0f;
    body_interface.SetLinearVelocity(record.chassis_id, to_jolt_vec(safe_velocity));
    record.engine_state = engine_state;
}

std::uint64_t jc_vehicle_state_hash(std::uint64_t seed,
                                    const JCPhysicsVehicleState &state) noexcept {
    // Fixed field order (no iteration-order dependence): transform, wheels,
    // spring readback, engine state (via the engine-model hash), engine
    // output, grounded count, chassis_active, drive mode, clutch readback.
    std::uint64_t hash = seed;
    for (const float value : state.transform.position)
        hash = jc_vehicle_mix_float(hash, value);
    for (const float value : state.transform.rotation)
        hash = jc_vehicle_mix_float(hash, value);
    for (const JCPhysicsVehicleWheelState &wheel : state.wheels) {
        hash = jc_vehicle_mix_float(hash, wheel.suspension_length);
        hash = jc_vehicle_mix_float(hash, wheel.angular_velocity);
        hash = jc_vehicle_mix_float(hash, wheel.steer_angle);
        hash = jc_vehicle_mix(hash ^ (wheel.contact ? 1ull : 0ull));
    }
    for (const float value : state.suspension_frequency_hz)
        hash = jc_vehicle_mix_float(hash, value);
    for (const float value : state.suspension_damping_ratio)
        hash = jc_vehicle_mix_float(hash, value);
    hash = jc_vehicle_engine_state_hash(hash, state.engine_state);
    hash = jc_vehicle_mix_float(hash, state.engine_output.axle_force);
    hash = jc_vehicle_mix_float(hash, state.engine_output.engine_omega);
    hash = jc_vehicle_mix(hash ^ static_cast<std::uint64_t>(state.grounded_wheels));
    hash = jc_vehicle_mix(hash ^ (state.chassis_active ? 1ull : 0ull));
    hash = jc_vehicle_mix(hash ^ static_cast<std::uint64_t>(state.drive_mode));
    hash = jc_vehicle_mix_float(hash, state.clutch_strength);
    hash = jc_vehicle_mix_float(hash, state.clutch_strength_derived);
    hash = jc_vehicle_mix_float(hash, state.clutch_slip_rpm);
    // W7.3 additive tail: the chassis linear velocity.
    for (const float value : state.linear_velocity)
        hash = jc_vehicle_mix_float(hash, value);
    return hash;
}

// --- Step 4 remainder: the ragdoll piece ------------------------------------
//
// The 11-part/10-joint model, the native masses/damping and the provenance
// labels live in src/physics/ragdoll.hpp; this translation unit is the Jolt
// wiring (the only place that includes Jolt headers). The parts go through
// the existing add_body path (dynamic bodies, native surface/motion fields,
// stable ordinals from the decoded section 7.9 ranges) and the joints through
// the existing constraint registration path (PhysicsSystem::AddConstraint —
// the same path the vehicle constraint uses). Each instance gets its own
// JPH::GroupFilterTable with every intra-instance part pair disabled: the
// instance ignores collisions with its own parts (self-collision) while
// colliding with everything else — different instances have different group
// ids (Jolt: different groups collide) and every non-ragdoll body is on
// Jolt's cInvalidGroup (Jolt: a groupless body always collides).

namespace {

// Maps one native part model onto a JCPhysicsBodyDesc at its rest-pose world
// position (root pose rotated by the normalized root rotation). The shape
// kind mapping is total (box/sphere/capsule are the model's only kinds).
JCPhysicsBodyDesc make_ragdoll_part_desc(const JCRagdollPartModel &model,
                                         const std::array<float, 3> &root_position,
                                         const std::array<float, 4> &root_rotation,
                                         const std::array<float, 3> &linear_velocity,
                                         const std::array<float, 3> &angular_velocity,
                                         std::uint32_t stable_ordinal) {
    JCPhysicsBodyDesc desc;
    switch (model.shape) {
    case JCRagdollShapeKind::box:
        desc.shape = JCPhysicsShapeKind::box;
        desc.box_half_extents = model.half_extents;
        break;
    case JCRagdollShapeKind::sphere:
        desc.shape = JCPhysicsShapeKind::sphere;
        desc.sphere_radius = model.radius;
        break;
    case JCRagdollShapeKind::capsule:
        desc.shape = JCPhysicsShapeKind::capsule;
        desc.capsule_radius = model.radius;
        desc.capsule_half_height = model.capsule_half_height;
        // The capsule axis stays the body +Y (the rest-pose limbs hang along
        // Y; the root rotation carries the pose).
        desc.capsule_axis_rotation = {0.0f, 0.0f, 0.0f, 1.0f};
        break;
    }
    desc.motion = JCPhysicsMotionKind::dynamic;
    const std::array<float, 3> rotated =
        jc_ragdoll_rotate_by_rotation(root_rotation, model.local_offset);
    desc.position = {root_position[0] + rotated[0], root_position[1] + rotated[1],
                     root_position[2] + rotated[2]};
    desc.rotation = root_rotation;
    desc.mass = model.mass;
    desc.linear_damping = model.linear_damping;
    desc.angular_damping = model.angular_damping;
    desc.friction = model.friction;
    desc.restitution = model.restitution;
    desc.linear_velocity = linear_velocity;
    desc.angular_velocity = angular_velocity;
    desc.stable_ordinal = stable_ordinal;
    return desc;
}

} // namespace

JCResult<std::uint32_t> JCPhysicsWorld::add_ragdoll(const JCRagdollDesc &desc) {
    Impl &impl = *impl_;

    // --- Validation (the JCRagdollDesc contract) -----------------------------
    const bool finite_floats = all_finite(desc.root_position) && all_finite(desc.root_rotation) &&
                               all_finite(desc.linear_velocity) &&
                               all_finite(desc.angular_velocity);
    if (!finite_floats)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "ragdoll description contains a non-finite float"));
    if (desc.logical_index >= kJCStableRagdollLogicalMax)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "ragdoll logical index must be < 0x8000 (section 7.9)"));
    if (desc.collision_group_id == kJCRagdollNoCollisionGroup)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument,
                       "ragdoll collision group id must not be Jolt's cInvalidGroup"));
    for (const RagdollRecord &existing : impl.ragdolls) {
        if (existing.collision_group_id == desc.collision_group_id)
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::invalid_argument,
                "ragdoll collision group id is already used by another ragdoll in this world"));
    }
    // The pool is checked BEFORE any body is created: a rejected call creates
    // nothing (the world has no removal API, so a partial build could not be
    // rolled back).
    if (impl.handles.size() + kJCRagdollPartCount > kJCPhysicsWorldMaxBodies)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "body pool is full (kJCPhysicsWorldMaxBodies reached)"));

    // The root rotation is normalized once (the same deterministic rule as
    // JCPhysicsBodyDesc rotations; Jolt asserts unit quaternions).
    JCResult<std::array<float, 4>> root_rotation = normalize_rotation(desc.root_rotation);
    if (!root_rotation)
        return JCResult<std::uint32_t>::err(std::move(root_rotation.error()));
    const std::array<float, 4> &rotation = root_rotation.value();

    // --- Stable ordinals (decoded section 7.9 ranges) ------------------------
    // Part: 0x200000 + logical*64 + part; joint: 0x400000 + logical*64 +
    // joint. Pure functions of (logical, lane): recreation/permutation with
    // the same logical indices reproduces the same ordinals (the patch's
    // contact sort keys and constraint tie-breaks consume them).
    std::array<std::uint32_t, kJCRagdollPartCount> part_ordinals{};
    std::array<std::uint32_t, kJCRagdollJointCount> joint_ordinals{};
    for (std::size_t i = 0; i < kJCRagdollPartCount; ++i) {
        const JCResult<std::uint32_t> ordinal = jc_stable_ordinal(
            JCPhysicsBodyClass::ragdoll_part,
            desc.logical_index * kJCStableRagdollSubPerLogical + static_cast<std::uint32_t>(i));
        if (!ordinal)
            return JCResult<std::uint32_t>::err(std::move(ordinal.error()));
        part_ordinals[i] = ordinal.value();
    }
    for (std::size_t j = 0; j < kJCRagdollJointCount; ++j) {
        const JCResult<std::uint32_t> ordinal = jc_stable_ordinal(
            JCPhysicsBodyClass::ragdoll_joint,
            desc.logical_index * kJCStableRagdollSubPerLogical + static_cast<std::uint32_t>(j));
        if (!ordinal)
            return JCResult<std::uint32_t>::err(std::move(ordinal.error()));
        joint_ordinals[j] = ordinal.value();
    }

    // --- The per-instance GroupFilterTable (section 7.11) --------------------
    // One table per ragdoll instance; every intra-instance part pair is
    // disabled (the native "self-collision" scope of the ragdoll.hpp label).
    // Different instances carry different group ids, so Jolt collides them
    // without consulting the tables; groupless bodies (everything else in
    // the world) always collide.
    JPH::Ref<JPH::GroupFilterTable> group_filter =
        new JPH::GroupFilterTable(static_cast<JPH::uint>(kJCRagdollPartCount));
    for (std::size_t a = 0; a < kJCRagdollPartCount; ++a) {
        for (std::size_t b = a + 1; b < kJCRagdollPartCount; ++b)
            group_filter->DisableCollision(static_cast<std::uint32_t>(a),
                                           static_cast<std::uint32_t>(b));
    }

    // --- The eleven part bodies through the existing add_body path -----------
    RagdollRecord record;
    record.logical_index = desc.logical_index;
    record.collision_group_id = desc.collision_group_id;
    record.group_filter = group_filter;
    for (std::size_t i = 0; i < kJCRagdollPartCount; ++i) {
        const JCRagdollPartModel &model = jc_ragdoll_part_model(i);
        const JCPhysicsBodyDesc part_desc =
            make_ragdoll_part_desc(model, desc.root_position, rotation, desc.linear_velocity,
                                   desc.angular_velocity, part_ordinals[i]);
        const JCResult<std::uint32_t> handle = add_body(part_desc);
        if (!handle)
            return JCResult<std::uint32_t>::err(std::move(handle.error()));
        const JPH::BodyID body_id = impl.handles[handle.value()];
        record.part_ids[i] = body_id;
        // The collision group is assigned between creation and the first step
        // (no pair query has run yet, so the assignment cannot race a broad
        // phase pass; the group is consulted per pair during pair detection).
        // Single-threaded job system: the unlocked TryGetBody read/write here
        // follows the vehicle path's precedent.
        JPH::Body *body = impl.physics.GetBodyLockInterfaceNoLock().TryGetBody(body_id);
        if (body == nullptr)
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::unsupported, "Jolt lost the ragdoll part body"));
        JPH::CollisionGroup &collision_group = body->GetCollisionGroup();
        collision_group.SetGroupFilter(group_filter.GetPtr());
        collision_group.SetGroupID(desc.collision_group_id);
        collision_group.SetSubGroupID(static_cast<std::uint32_t>(i));
    }

    // --- The ten swing-twist joints through the constraint path --------------
    // The joint frames follow the pinned Jolt's own ragdoll-loader convention
    // (world-space shared pivot, one twist axis for both bodies): the
    // rest-pose pivot/axes are root-local in the native model and rotated by
    // the root rotation here. The constraint priority AND the stamped
    // constraint ordinal are the decoded ragdoll-joint stable ordinals, so
    // the solver order is total and permutation-stable (the patch orders
    // same-priority constraints by stamped ordinal; the priority itself keeps
    // ragdoll joints deterministically ordered against unstamped ones).
    for (std::size_t j = 0; j < kJCRagdollJointCount; ++j) {
        const JCRagdollJointModel &model = jc_ragdoll_joint_model(j);
        const JPH::BodyID parent_id = record.part_ids[model.parent_part];
        const JPH::BodyID child_id = record.part_ids[model.child_part];
        JPH::Body *parent = impl.physics.GetBodyLockInterfaceNoLock().TryGetBody(parent_id);
        JPH::Body *child = impl.physics.GetBodyLockInterfaceNoLock().TryGetBody(child_id);
        if (parent == nullptr || child == nullptr)
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::unsupported, "Jolt lost a ragdoll joint body"));

        JPH::SwingTwistConstraintSettings settings;
        settings.mSpace = JPH::EConstraintSpace::WorldSpace;
        const std::array<float, 3> pivot_world =
            jc_ragdoll_rotate_by_rotation(rotation, model.pivot_local);
        settings.mPosition1 = to_jolt_rvec({desc.root_position[0] + pivot_world[0],
                                            desc.root_position[1] + pivot_world[1],
                                            desc.root_position[2] + pivot_world[2]});
        settings.mPosition2 = settings.mPosition1;
        const std::array<float, 3> twist_world =
            jc_ragdoll_rotate_by_rotation(rotation, model.twist_axis_local);
        const std::array<float, 3> plane_world =
            jc_ragdoll_rotate_by_rotation(rotation, model.plane_axis_local);
        settings.mTwistAxis1 = to_jolt_vec(twist_world);
        settings.mTwistAxis2 = settings.mTwistAxis1;
        settings.mPlaneAxis1 = to_jolt_vec(plane_world);
        settings.mPlaneAxis2 = settings.mPlaneAxis1;
        settings.mNormalHalfConeAngle = model.normal_half_cone;
        settings.mPlaneHalfConeAngle = model.plane_half_cone;
        settings.mTwistMinAngle = model.twist_min;
        settings.mTwistMaxAngle = model.twist_max;
        settings.mMaxFrictionTorque = 0.0f; // native default (motors off)
        settings.mConstraintPriority = joint_ordinals[j];

        // Body1 is the parent, Body2 the child (TwoBodyConstraint's
        // convention: "Body1 is usually considered the parent").
        JPH::Ref<JPH::SwingTwistConstraint> constraint =
            new JPH::SwingTwistConstraint(*parent, *child, settings);
        constraint->SetStableOrdinal(joint_ordinals[j]);
        impl.physics.AddConstraint(constraint.GetPtr());
        record.joints[j] = std::move(constraint);
    }

    // The table is owned by the record AND by impl.ragdoll_group_filters
    // (declared before the PhysicsSystem, so it outlives every body whose
    // CollisionGroup references it — no dangling window at teardown).
    impl.ragdoll_group_filters.push_back(group_filter);
    const std::size_t ragdoll_handle = impl.ragdolls.size();
    impl.ragdolls.push_back(std::move(record));
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(ragdoll_handle));
}

std::size_t JCPhysicsWorld::ragdoll_count() const noexcept {
    return impl_->ragdolls.size();
}

JCResult<JCRagdollWarmState>
JCPhysicsWorld::capture_ragdoll_warm_state(std::uint32_t handle) const {
    // unique_ptr::operator* on a const unique_ptr still yields Impl& (the
    // pointee is not const), so the read-only Jolt queries below are allowed
    // (the get_transform precedent).
    Impl &impl = *impl_;
    if (handle >= impl.ragdolls.size())
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::out_of_range, "ragdoll handle out of range"));
    const RagdollRecord &record = impl.ragdolls[handle];

    JCRagdollWarmState state;
    state.logical_index = record.logical_index;
    // previous_dt: the world's only fixed step (the slot exists per the
    // section 7.9 warm-start list; a variable-dt future fills the real value).
    state.previous_dt = kJCPhysicsWorldDefaultDt;

    const JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    for (std::size_t i = 0; i < kJCRagdollPartCount; ++i) {
        const JPH::BodyID body_id = record.part_ids[i];
        JCRagdollWarmStatePart &part = state.parts[i];
        part.position = from_jolt_rvec(body_interface.GetCenterOfMassPosition(body_id));
        part.rotation = from_jolt_quat(body_interface.GetRotation(body_id));
        const JPH::Vec3 linear = body_interface.GetLinearVelocity(body_id);
        part.linear_velocity = {linear.GetX(), linear.GetY(), linear.GetZ()};
        const JPH::Vec3 angular = body_interface.GetAngularVelocity(body_id);
        part.angular_velocity = {angular.GetX(), angular.GetY(), angular.GetZ()};
        part.active = body_interface.IsActive(body_id) ? 1u : 0u;
        // sleep_spheres/sleep_timer: reserved zero (the pinned Jolt v5.7.0
        // public API does not expose them — ragdoll.hpp slot-coverage note).
    }
    for (std::size_t j = 0; j < kJCRagdollJointCount; ++j) {
        const JPH::SwingTwistConstraint &constraint = *record.joints[j];
        JCRagdollWarmStateJoint &joint = state.joints[j];
        const JPH::Vec3 point = constraint.GetTotalLambdaPosition();
        joint.point_lambda = {point.GetX(), point.GetY(), point.GetZ()};
        joint.twist_lambda = constraint.GetTotalLambdaTwist();
        joint.swing_y_lambda = constraint.GetTotalLambdaSwingY();
        joint.swing_z_lambda = constraint.GetTotalLambdaSwingZ();
        const JPH::Vec3 motor = constraint.GetTotalLambdaMotor();
        joint.motor_lambda = {motor.GetX(), motor.GetY(), motor.GetZ()};
    }
    // contacts/capsule_history/vehicle_history: reserved zero (ragdoll.hpp).
    return JCResult<JCRagdollWarmState>::ok(std::move(state));
}

JCResult<std::size_t> JCPhysicsWorld::restore_ragdoll_warm_state(std::uint32_t handle,
                                                                 const JCRagdollWarmState &state) {
    Impl &impl = *impl_;
    if (handle >= impl.ragdolls.size())
        return JCResult<std::size_t>::err(
            make_error(JCErrorCode::out_of_range, "ragdoll handle out of range"));
    const RagdollRecord &record = impl.ragdolls[handle];
    if (state.logical_index != record.logical_index)
        return JCResult<std::size_t>::err(make_error(
            JCErrorCode::invalid_argument,
            "ragdoll warm state logical index mismatch (the state belongs to another ragdoll)"));

    // Finiteness/range gate on the APPLIED fields (the reserved slots are
    // not applied and need no gate; the serializer validates everything for
    // the blob path).
    bool applied_finite = std::isfinite(state.previous_dt);
    for (std::size_t i = 0; i < kJCRagdollPartCount && applied_finite; ++i) {
        const JCRagdollWarmStatePart &part = state.parts[i];
        applied_finite = all_finite(part.position) && all_finite(part.rotation) &&
                         all_finite(part.linear_velocity) && all_finite(part.angular_velocity) &&
                         part.active <= 1u;
    }
    if (!applied_finite)
        return JCResult<std::size_t>::err(make_error(
            JCErrorCode::invalid_argument, "ragdoll warm state contains a non-finite float"));

    // Fail-closed lambda check (the contract above): the pinned Jolt exposes
    // no lambda setter, so a state whose joint lambdas differ from the live
    // solver (the world stepped between capture and restore) cannot be
    // applied bit-exactly. Compare every multiplier exactly; reject on any
    // difference BEFORE touching any body (atomic: nothing applied).
    for (std::size_t j = 0; j < kJCRagdollJointCount; ++j) {
        const JPH::SwingTwistConstraint &constraint = *record.joints[j];
        const JCRagdollWarmStateJoint &joint = state.joints[j];
        const JPH::Vec3 point = constraint.GetTotalLambdaPosition();
        const JPH::Vec3 motor = constraint.GetTotalLambdaMotor();
        const bool same =
            point.GetX() == joint.point_lambda[0] && point.GetY() == joint.point_lambda[1] &&
            point.GetZ() == joint.point_lambda[2] &&
            constraint.GetTotalLambdaTwist() == joint.twist_lambda &&
            constraint.GetTotalLambdaSwingY() == joint.swing_y_lambda &&
            constraint.GetTotalLambdaSwingZ() == joint.swing_z_lambda &&
            motor.GetX() == joint.motor_lambda[0] && motor.GetY() == joint.motor_lambda[1] &&
            motor.GetZ() == joint.motor_lambda[2];
        if (!same)
            return JCResult<std::size_t>::err(make_error(
                JCErrorCode::invalid_argument,
                "ragdoll_warm_state_lambda_mismatch: joint " + std::to_string(j) +
                    " lambda differs from the live solver (the world stepped between capture and "
                    "restore; the pinned Jolt exposes no lambda setter — restore from a capture "
                    "taken at the current step instead)"));
    }

    // Apply (the ordering keeps the sleep-timer invariant: a part captured
    // sleeping is never woken — waking resets the sleep timer and would
    // diverge from the uninterrupted world; a part captured active is never
    // deactivated).
    JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    for (std::size_t i = 0; i < kJCRagdollPartCount; ++i) {
        const JPH::BodyID body_id = record.part_ids[i];
        const JCRagdollWarmStatePart &part = state.parts[i];
        const bool want_active = part.active != 0u;
        const bool now_active = body_interface.IsActive(body_id);
        if (!want_active) {
            // Zero the velocities FIRST: Jolt wakes a body on a non-zero
            // velocity set, and the pose/velocity sets below must not wake a
            // part that was sleeping at capture.
            body_interface.SetLinearVelocity(body_id, JPH::Vec3::sZero());
            body_interface.SetAngularVelocity(body_id, JPH::Vec3::sZero());
        }
        body_interface.SetPositionAndRotationWhenChanged(body_id, to_jolt_rvec(part.position),
                                                         to_jolt_quat(part.rotation),
                                                         JPH::EActivation::DontActivate);
        body_interface.SetLinearVelocity(body_id, to_jolt_vec(part.linear_velocity));
        body_interface.SetAngularVelocity(body_id, to_jolt_vec(part.angular_velocity));
        if (want_active && !now_active)
            body_interface.ActivateBody(body_id); // defensive: needs no step to reach
        if (!want_active && now_active)
            body_interface.DeactivateBody(body_id); // a mutate woke it; put it back
    }
    return JCResult<std::size_t>::ok(kJCRagdollPartCount);
}

void JCPhysicsWorld::set_body_linear_velocity(std::uint32_t handle,
                                              const std::array<float, 3> &velocity) {
    Impl &impl = *impl_;
    if (handle >= impl.handles.size())
        return; // documented no-op (the contract states it)
    std::array<float, 3> safe{};
    for (std::size_t i = 0; i < velocity.size(); ++i)
        safe[i] = std::isfinite(velocity[i]) ? velocity[i] : 0.0f; // labelled policy
    // Any nonzero component wakes a sleeping body (the Jolt rule; the same
    // policy as the vehicle setters).
    impl.physics.GetBodyInterface().SetLinearVelocity(impl.handles[handle], to_jolt_vec(safe));
}

void JCPhysicsWorld::set_body_angular_velocity(std::uint32_t handle,
                                               const std::array<float, 3> &velocity) {
    Impl &impl = *impl_;
    if (handle >= impl.handles.size())
        return; // documented no-op
    std::array<float, 3> safe{};
    for (std::size_t i = 0; i < velocity.size(); ++i)
        safe[i] = std::isfinite(velocity[i]) ? velocity[i] : 0.0f; // labelled policy
    impl.physics.GetBodyInterface().SetAngularVelocity(impl.handles[handle], to_jolt_vec(safe));
}

void JCPhysicsWorld::set_body_transform(std::uint32_t handle,
                                        const JCPhysicsBodyTransform &transform) {
    Impl &impl = *impl_;
    if (handle >= impl.handles.size())
        return; // documented no-op
    for (const float value : transform.position)
        if (!std::isfinite(value))
            return; // documented no-op: a non-finite pose never reaches the solver
    for (const float value : transform.rotation)
        if (!std::isfinite(value))
            return;
    const JPH::BodyID body = impl.handles[handle];
    JPH::BodyInterface &body_interface = impl.physics.GetBodyInterface();
    // The same wake rule as the velocity setters: the pose of a sleeping body
    // is ignored until it is activated.
    body_interface.SetPositionAndRotation(body, to_jolt_vec(transform.position),
                                          to_jolt_quat(transform.rotation),
                                          JPH::EActivation::Activate);
}

} // namespace just_godot
