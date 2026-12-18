// Spawn bridge planning-seam tests (docs/next-steps.md step 1, the deferred
// Godot wiring named in src/runtime/spawn_realizer.hpp): the pure
// JCSpawnResult -> actor placement mapping (jc_spawn_placement). Synthetic
// JCSpawnResult structs only — no engine, no Godot, no corpus, no wall
// clock, no randomness, no original assets. The Godot-facing
// JCSpawnBridge (node creation through JCActorBridge) is covered by the
// extension smoke test; these tests only call the pure seam and never touch
// the engine interface (that would crash without a running Godot).
#include "extension/spawn_bridge.hpp"
#include "runtime/spawn_realizer.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <numbers>
#include <string>

using namespace just_godot;
using Catch::Approx;

namespace {

// A synthetic spawned JCSpawnResult with the fields the placement mapping
// reads (identity, transform, epe name). Everything else stays default.
JCSpawnResult make_result(ActorKind kind, std::uint64_t spawn_index, std::string epe_name,
                          bool transform_authored) {
    JCSpawnResult result;
    result.kind = kind;
    result.spawn_index = static_cast<SpawnIndex>(spawn_index);
    result.epe_name = std::move(epe_name);
    result.transform_authored = transform_authored;
    if (transform_authored) {
        result.position = MissionVec3{10.5f, 2.0f, -4.25f};
        result.yaw = std::atan2(1.0f, 0.0f); // +pi/2 radians
        result.transform_values = {1, 0, 0, 0, 1, 0, 0, 0, 1, 10.5f, 2.0f, -4.25f};
    }
    return result;
}

} // namespace

TEST_CASE("placement position and yaw map verbatim (yaw radians -> degrees)", "[spawn_bridge]") {
    const JCSpawnResult result = make_result(ActorKind::agent, 3, "HERO.epe", true);
    const JcSpawnPlacement placement = jc_spawn_placement(result);

    // Position verbatim (float -> double is exact).
    REQUIRE(placement.position[0] == Approx(10.5));
    REQUIRE(placement.position[1] == Approx(2.0));
    REQUIRE(placement.position[2] == Approx(-4.25));

    // MissionTransform.yaw is radians (atan2 of the authored forward row);
    // the actor bridge places with degrees around +Y: pi/2 -> 90.
    REQUIRE(placement.yaw_degrees == Approx(90.0));
    REQUIRE(placement.yaw_degrees ==
            Approx(static_cast<double>(result.yaw) * 180.0 / std::numbers::pi_v<double>));
}

TEST_CASE("placement kind is the registry label of the result kind", "[spawn_bridge]") {
    const JcSpawnPlacement agent =
        jc_spawn_placement(make_result(ActorKind::agent, 1, "H.EPE", true));
    REQUIRE(agent.kind == "agent");

    const JcSpawnPlacement vehicle =
        jc_spawn_placement(make_result(ActorKind::vehicle, 2, "J.EPE", true));
    REQUIRE(vehicle.kind == "vehicle");

    // Object spawns never reach a result, but the mapping stays total.
    const JcSpawnPlacement object =
        jc_spawn_placement(make_result(ActorKind::object, 3, "O.EPE", true));
    REQUIRE(object.kind == "object");
}

TEST_CASE("placement actor name is the epe basename plus the stable spawn index",
          "[spawn_bridge]") {
    // "HERO.epe" -> "HERO_3".
    REQUIRE(jc_spawn_placement(make_result(ActorKind::agent, 3, "HERO.epe", true)).actor_name ==
            "HERO_3");
    // Case is preserved (the name is caller data, not a lookup key).
    REQUIRE(
        jc_spawn_placement(make_result(ActorKind::agent, 7, "JEEPVehicle.epe", true)).actor_name ==
        "JEEPVehicle_7");
    // An epe name without a dot keeps its whole text.
    REQUIRE(jc_spawn_placement(make_result(ActorKind::agent, 1, "HERO", true)).actor_name ==
            "HERO_1");
    // An empty epe name falls back to "actor_<spawn_index>".
    REQUIRE(jc_spawn_placement(make_result(ActorKind::agent, 5, std::string(), true)).actor_name ==
            "actor_5");
}

TEST_CASE("a non-authored point keeps zero placement values, never guessed", "[spawn_bridge]") {
    // transform_authored false: the realizer stored zeros; the mapping must
    // copy them verbatim, not invent a placement.
    const JCSpawnResult result = make_result(ActorKind::agent, 4, "HERO.epe", false);
    REQUIRE_FALSE(result.transform_authored);
    const JcSpawnPlacement placement = jc_spawn_placement(result);
    REQUIRE(placement.position[0] == Approx(0.0));
    REQUIRE(placement.position[1] == Approx(0.0));
    REQUIRE(placement.position[2] == Approx(0.0));
    REQUIRE(placement.yaw_degrees == Approx(0.0));
    // Identity still maps (the name/kind do not depend on the transform).
    REQUIRE(placement.actor_name == "HERO_4");
    REQUIRE(placement.kind == "agent");
}

TEST_CASE("placement is deterministic for identical inputs", "[spawn_bridge]") {
    const JCSpawnResult a = make_result(ActorKind::vehicle, 9, "JEEP.epe", true);
    const JCSpawnResult b = make_result(ActorKind::vehicle, 9, "JEEP.epe", true);
    const JcSpawnPlacement pa = jc_spawn_placement(a);
    const JcSpawnPlacement pb = jc_spawn_placement(b);
    REQUIRE(pa.position == pb.position);
    REQUIRE(pa.yaw_degrees == Approx(pb.yaw_degrees));
    REQUIRE(pa.actor_name == pb.actor_name);
    REQUIRE(pa.kind == pb.kind);
}
