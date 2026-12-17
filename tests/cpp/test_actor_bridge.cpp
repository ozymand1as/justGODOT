// Actor bridge seam tests: the monotonic handle allocator and the
// spawn-transform finiteness gate, exercised without a running Godot. No
// fixtures, no corpus, no engine, no wall clock.
//
// actor_bridge.cpp also contains the Godot-facing JCActorBridge class; these
// tests link godot-cpp (plus the mesh bridge its Godot half calls) but only
// call the pure seam functions. Any Godot Variant call without a running
// engine would crash, so none is made here. The Godot-facing spawn/despawn
// behaviour (nodes, meshes, placement, handles) is covered by the extension
// smoke test.

#include "extension/actor_bridge.hpp"

#include <catch2/catch_test_macros.hpp>

#include <limits>

using namespace just_godot;

TEST_CASE("JcActorHandleTable allocates monotonic handles from 1", "[actor_bridge]") {
    JcActorHandleTable table;
    REQUIRE(table.count() == 0);
    REQUIRE(not table.contains(1));
    REQUIRE(table.allocate() == 1);
    REQUIRE(table.allocate() == 2);
    REQUIRE(table.allocate() == 3);
    REQUIRE(table.count() == 3);
    REQUIRE(table.contains(1));
    REQUIRE(table.contains(2));
    REQUIRE(table.contains(3));
    REQUIRE(not table.contains(4));
}

TEST_CASE("JcActorHandleTable release drops liveness without reuse", "[actor_bridge]") {
    JcActorHandleTable table;
    const int64_t first = table.allocate();
    const int64_t second = table.allocate();
    REQUIRE(first == 1);
    REQUIRE(second == 2);

    table.release(second);
    REQUIRE(table.count() == 1);
    REQUIRE(not table.contains(second));
    REQUIRE(table.contains(first));

    // A released handle is never reused: the next allocation is fresh.
    REQUIRE(table.allocate() == 3);
    REQUIRE(table.count() == 2);

    // Releasing an already-released handle is a no-op.
    table.release(second);
    REQUIRE(table.count() == 2);

    // Releasing a never-allocated handle is ignored.
    table.release(99);
    table.release(0);
    table.release(-1);
    REQUIRE(table.count() == 2);
}

TEST_CASE("JcActorHandleTable instances are independent", "[actor_bridge]") {
    JcActorHandleTable first;
    JcActorHandleTable second;
    REQUIRE(first.allocate() == 1);
    REQUIRE(first.allocate() == 2);
    REQUIRE(second.allocate() == 1);
    REQUIRE(first.count() == 2);
    REQUIRE(second.count() == 1);
    first.release(1);
    REQUIRE(first.contains(1) == false);
    REQUIRE(second.contains(1) == true);
}

TEST_CASE("spawn transform finiteness gate", "[actor_bridge]") {
    const JcActorSpawnTransform identity;
    REQUIRE(jc_actor_spawn_transform_is_finite(identity));
    REQUIRE(identity.yaw_degrees == 0.0);

    JcActorSpawnTransform transform;
    transform.position = {1.0, 2.0, 3.0};
    transform.yaw_degrees = 90.0;
    REQUIRE(jc_actor_spawn_transform_is_finite(transform));

    const double quietNaN = std::numeric_limits<double>::quiet_NaN();
    const double infinity = std::numeric_limits<double>::infinity();
    for (std::size_t slot = 0; slot < 3; ++slot) {
        JcActorSpawnTransform bad = transform;
        bad.position[slot] = quietNaN;
        REQUIRE(jc_actor_spawn_transform_is_finite(bad) == false);
        bad.position[slot] = infinity;
        REQUIRE(jc_actor_spawn_transform_is_finite(bad) == false);
        bad.position[slot] = -infinity;
        REQUIRE(jc_actor_spawn_transform_is_finite(bad) == false);
    }

    JcActorSpawnTransform bad_yaw = transform;
    bad_yaw.yaw_degrees = quietNaN;
    REQUIRE(jc_actor_spawn_transform_is_finite(bad_yaw) == false);
    bad_yaw.yaw_degrees = -infinity;
    REQUIRE(jc_actor_spawn_transform_is_finite(bad_yaw) == false);
}
