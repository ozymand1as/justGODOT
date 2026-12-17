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

// Jolt.h must come first: the Jolt headers assume Core.h (and its warning/
// export macros) are already included — Jolt's own build hides this behind
// its precompiled header, downstream users include the umbrella header.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Math/Mat44.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/CompoundShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MutableCompoundShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/EActivation.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include <cmath>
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

struct JCPhysicsWorld::Impl {
    // Declared before the PhysicsSystem so the interfaces outlive it:
    // PhysicsSystem::Init stores references to them and members are
    // destroyed in reverse declaration order (physics first).
    JcAllBroadPhaseLayerInterface broadphase_layers;
    JPH::ObjectVsBroadPhaseLayerFilter object_vs_broadphase; // default: collide all
    JcWaterAwarePairFilter object_pair_filter;               // step 4: excludes water-proxy pairs
    JPH::JobSystemSingleThreaded jobs;
    JPH::TempAllocatorImpl temp_allocator;
    JPH::PhysicsSystem physics;
    // Handle -> Jolt body id, in creation order. Handles are stable because
    // stage 1 has no body removal.
    std::vector<JPH::BodyID> handles;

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
    bool finite_floats = all_finite(desc.position) && all_finite(desc.rotation) &&
                         std::isfinite(desc.mass) && all_finite(desc.shape_offset) &&
                         all_finite(desc.capsule_axis_rotation) &&
                         all_finite(desc.capsule_offset) && std::isfinite(desc.capsule_radius) &&
                         std::isfinite(desc.capsule_half_height) &&
                         std::isfinite(desc.convex_radius) && std::isfinite(desc.friction) &&
                         std::isfinite(desc.restitution) && std::isfinite(desc.linear_damping) &&
                         std::isfinite(desc.angular_damping) && all_finite(desc.linear_velocity) &&
                         all_finite(desc.angular_velocity) && all_finite(desc.inertia_diagonal);
    for (const std::array<float, 3> &vertex : desc.convex_vertices) {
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

bool JCPhysicsWorld::step() {
    const JPH::EPhysicsUpdateError err =
        impl_->physics.Update(kJCPhysicsWorldDefaultDt, 1 /* one collision substep */,
                              &impl_->temp_allocator, &impl_->jobs);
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

} // namespace just_godot
