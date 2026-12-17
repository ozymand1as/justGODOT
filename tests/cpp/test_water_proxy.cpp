// Step 4 (docs/next-steps.md): water-proxy tests — a body flagged water
// proxy is kept in the logical world (handle, transform, broadphase
// tracking) but filtered out of the Jolt collision world, so no body ever
// rests on it (docs/implementation-plan.md section 7.2, M75: "Water proxy
// filtering differs between the main collision world and the Jolt copy, as
// measured by M75"; docs/decoding-reference.md section 7.6). Synthetic
// scenes only — no corpus, no Godot, no clock, no file I/O.
//
// Gates (bit-exact is the gate):
// - a water-proxy body exists in the logical world: body_count includes it
//   and its authored transform stays queryable;
// - control: an unflagged static box DOES support a falling dynamic box
//   (the scene below rests on it);
// - the same scene with water_proxy = true does NOT support the falling
//   box: it passes through the sea plane;
// - the strongest gate: a world with the water proxy steps the dynamic box
//   bit-identically to a world WITHOUT the water body (the filtered body
//   changes no dynamic result, not even by one ULP);
// - non-water bodies still collide with each other around the water proxy.

#include "physics/jc_physics_world.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace just_godot;

namespace {

// 240 ticks = 2 s at the fixed 1/120 s dt: the control box has settled,
// the filtered box has fallen far below the sea plane.
constexpr int kStepCount = 240;

// The sea plane: a static box whose top surface is at y = 0 (centre
// y = -0.5, half height 0.5). Stable ordinal 0x110000 (statics base).
JCPhysicsBodyDesc make_sea_plane(bool water_proxy) {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::box;
    desc.motion = JCPhysicsMotionKind::static_;
    desc.box_half_extents = {64.0f, 0.5f, 64.0f};
    desc.position = {0.0f, -0.5f, 0.0f}; // top surface at y = 0
    desc.stable_ordinal = 0x110000;
    desc.water_proxy = water_proxy;
    return desc;
}

// The hull: a dynamic box dropped from y = 2 onto the sea plane.
JCPhysicsBodyDesc make_hull() {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::box;
    desc.motion = JCPhysicsMotionKind::dynamic;
    desc.box_half_extents = {0.5f, 0.5f, 0.5f};
    desc.position = {0.0f, 2.0f, 0.0f};
    desc.mass = 5.0f;
    desc.stable_ordinal = 0x150000;
    return desc;
}

float hull_y(const JCPhysicsWorld &world, std::uint32_t handle) {
    const JCResult<JCPhysicsBodyTransform> transform = world.get_transform(handle);
    REQUIRE(transform.has_value());
    return transform.value().position[1];
}

} // namespace

TEST_CASE("water-proxy body exists in the logical world") {
    // The filtered body still gets a handle and its authored transform is
    // readable: logical-world membership is untouched by the collision
    // filter.
    JCPhysicsWorld world;
    REQUIRE(world.add_body(make_sea_plane(true)).has_value());
    REQUIRE(world.add_body(make_hull()).has_value());
    CHECK(world.body_count() == 2);

    const JCResult<JCPhysicsBodyTransform> sea = world.get_transform(0);
    REQUIRE(sea.has_value());
    CHECK(sea.value().position[0] == 0.0f);
    CHECK(sea.value().position[1] == -0.5f);
    CHECK(sea.value().position[2] == 0.0f);
    CHECK(sea.value().rotation[3] == 1.0f);
}

TEST_CASE("control: an unflagged static box supports a falling body") {
    // Baseline for the filter gate: without the water flag the sea plane
    // is a normal static body and the hull rests on it (top surface
    // y = 0 -> hull centre settles near y = 0.5, above the plane).
    JCPhysicsWorld world;
    REQUIRE(world.add_body(make_sea_plane(false)).has_value());
    REQUIRE(world.add_body(make_hull()).has_value());

    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    const float y = hull_y(world, 1);
    CHECK(y > 0.0f);                    // supported: never sinks below the sea plane
    CHECK(std::fabs(y - 0.5f) < 0.05f); // settled near the expected rest height

    // At rest: further steps do not move it (bit-exact stillness).
    const JCResult<JCPhysicsBodyTransform> before = world.get_transform(1);
    REQUIRE(before.has_value());
    for (int i = 0; i < 10; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsBodyTransform> after = world.get_transform(1);
    REQUIRE(after.has_value());
    CHECK(std::memcmp(&before.value(), &after.value(), sizeof(before.value())) == 0);
}

TEST_CASE("water-proxy sea plane does not support a falling body") {
    // The same scene with water_proxy = true: the hull passes through the
    // sea plane and keeps falling (no contact is ever generated for the
    // water layer).
    JCPhysicsWorld world;
    REQUIRE(world.add_body(make_sea_plane(true)).has_value());
    REQUIRE(world.add_body(make_hull()).has_value());

    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    const float y = hull_y(world, 1);
    CHECK(y < -10.0f); // fell far below the sea plane (2 s at -22 m/s^2)

    // Still falling: the state changes between steps (no rest).
    const JCResult<JCPhysicsBodyTransform> before = world.get_transform(1);
    REQUIRE(before.has_value());
    for (int i = 0; i < 10; ++i)
        REQUIRE(world.step());
    const JCResult<JCPhysicsBodyTransform> after = world.get_transform(1);
    REQUIRE(after.has_value());
    CHECK(std::memcmp(&before.value(), &after.value(), sizeof(before.value())) != 0);

    // The water body itself is untouched (static, exactly as authored).
    const JCResult<JCPhysicsBodyTransform> sea = world.get_transform(0);
    REQUIRE(sea.has_value());
    CHECK(sea.value().position[1] == -0.5f);
}

TEST_CASE("water proxy changes no dynamic result: bit-exact vs water-free world") {
    // The strongest gate: the filtered body must not influence the dynamic
    // simulation at all. World A = hull only; world B = water-proxy sea
    // plane + identical hull. After the fixed steps the hull transforms
    // are bit-identical (raw bytes, not tolerance).
    JCPhysicsWorld world_a;
    REQUIRE(world_a.add_body(make_hull()).has_value());

    JCPhysicsWorld world_b;
    REQUIRE(world_b.add_body(make_sea_plane(true)).has_value());
    REQUIRE(world_b.add_body(make_hull()).has_value());

    for (int i = 0; i < kStepCount; ++i) {
        REQUIRE(world_a.step());
        REQUIRE(world_b.step());
    }

    const JCResult<JCPhysicsBodyTransform> ta = world_a.get_transform(0);
    const JCResult<JCPhysicsBodyTransform> tb = world_b.get_transform(1);
    REQUIRE(ta.has_value());
    REQUIRE(tb.has_value());
    CHECK(std::memcmp(&ta.value(), &tb.value(), sizeof(ta.value())) == 0);
}

TEST_CASE("non-water bodies still collide around the water proxy") {
    // The exclusion is layer-scoped, not world-wide: a dynamic box rests
    // on a normal (unflagged) static box next to the water proxy.
    JCPhysicsWorld world;
    REQUIRE(world.add_body(make_sea_plane(true)).has_value()); // water, filtered

    JCPhysicsBodyDesc pedestal;
    pedestal.shape = JCPhysicsShapeKind::box;
    pedestal.motion = JCPhysicsMotionKind::static_;
    pedestal.box_half_extents = {2.0f, 0.5f, 2.0f};
    pedestal.position = {4.0f, -0.5f, 0.0f}; // top surface at y = 0
    pedestal.stable_ordinal = 0x110001;
    REQUIRE(world.add_body(pedestal).has_value());

    JCPhysicsBodyDesc cargo = make_hull();
    cargo.position = {4.0f, 3.0f, 0.0f};
    REQUIRE(world.add_body(cargo).has_value());

    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    const float y = hull_y(world, 2);
    CHECK(y > 0.0f);                    // supported by the pedestal
    CHECK(std::fabs(y - 0.5f) < 0.05f); // settled on its top surface
}
