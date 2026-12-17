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
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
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

} // namespace

struct JCPhysicsWorld::Impl {
    // Declared before the PhysicsSystem so the interfaces outlive it:
    // PhysicsSystem::Init stores references to them and members are
    // destroyed in reverse declaration order (physics first).
    JcAllBroadPhaseLayerInterface broadphase_layers;
    JPH::ObjectVsBroadPhaseLayerFilter object_vs_broadphase; // default: collide all
    JPH::ObjectLayerPairFilter object_pair_filter;           // default: collide all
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

    if (!all_finite(desc.position) || !all_finite(desc.rotation) || !std::isfinite(desc.mass))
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
    default:
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "unknown shape kind"));
    }

    if (desc.motion == JCPhysicsMotionKind::dynamic && !(desc.mass > 0.0f))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "dynamic body mass must be > 0"));

    if (impl.handles.size() >= kJCPhysicsWorldMaxBodies)
        return JCResult<std::uint32_t>::err(make_error(
            JCErrorCode::invalid_argument, "body pool is full (kJCPhysicsWorldMaxBodies reached)"));

    JPH::BodyCreationSettings settings;
    if (desc.shape == JCPhysicsShapeKind::box) {
        JPH::RefConst<JPH::BoxShape> shape = new JPH::BoxShape(to_jolt_vec(desc.box_half_extents));
        settings.SetShape(shape);
    } else {
        JPH::RefConst<JPH::SphereShape> shape = new JPH::SphereShape(desc.sphere_radius);
        settings.SetShape(shape);
    }
    settings.mPosition = to_jolt_rvec(desc.position);
    settings.mRotation = to_jolt_quat(desc.rotation);
    settings.mMotionType = desc.motion == JCPhysicsMotionKind::dynamic ? JPH::EMotionType::Dynamic
                                                                       : JPH::EMotionType::Static;
    settings.mObjectLayer = 0;
    // The stable-ordering patch field: stamped ordinals drive contact sort
    // keys, pair orientation and CCD tie-breaks instead of BodyIDs
    // (reference section 7.9). 0 keeps the upstream legacy ordering.
    settings.mStableOrdinal = desc.stable_ordinal;
    if (desc.motion == JCPhysicsMotionKind::dynamic) {
        // CalculateInertia takes the mass from the override and scales the
        // shape-derived inertia to it (stage 1 has no authored inertia).
        settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
        settings.mMassPropertiesOverride.mMass = desc.mass;
    }

    JPH::BodyID body_id =
        impl.physics.GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::Activate);
    if (body_id.IsInvalid()) // v5.7.0 BodyID exposes IsInvalid(), not IsValid()
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::unsupported, "Jolt rejected the body despite valid inputs"));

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
    // GetCenterOfMassPosition returns the body position); the offset-COM
    // mapping of reference section 7.7 lands with the PFX step.
    transform.position = from_jolt_rvec(body_interface.GetCenterOfMassPosition(body_id));
    transform.rotation = from_jolt_quat(body_interface.GetRotation(body_id));
    return JCResult<JCPhysicsBodyTransform>::ok(transform);
}

} // namespace just_godot
