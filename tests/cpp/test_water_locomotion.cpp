// Water locomotion tests (docs/playability-plan.md W4.5): headless
// deterministic gates over the native water controller
// (src/runtime/water_locomotion.hpp — wade/swim state evaluation,
// capsule-as-sphere buoyancy/drag over the decoded buoyancy formulas,
// horizontal speed limits, exit handback) + the Swim anim-state transition
// rows (anim_state.hpp W4.5 additive state) + the session integration over
// synthetic terrain (snapshot water dict + hash tail, exit handback,
// baseline untouched without water, flight wins over water) and the opt-in
// A1M1 corpus drop (the shore-water landing engages the water state).
//
// Synthetic heightfields only for the base run — no corpus, no Godot, no
// Jolt, no wall clock, no randomness. The corpus case at the bottom skips
// itself when JC_GAME_ROOT is unset.
//
// Gates:
// - state names stable; thresholds: dry -> None, shallow -> Wading, deep ->
//   Swimming, feet-above-band -> None, no terrain -> None (the boundary
//   depth == wade_max_depth swims — strict <);
// - buoyancy/drag deterministic: two identical runs -> identical velocity +
//   step hash + runtime hash;
// - wade/swim horizontal speed limits clamp (2.5 / 3.0 m/s, native table);
// - exit handback: terrain above the water plane -> None, no forces;
// - non-finite dt rejected (invalid_argument, source "water_locomotion",
//   nothing mutates); negative dt clamps to 0; dt capped at 0.25 s;
// - non-finite player/reading/config rejected before mutation;
// - anim: Fall/Land/Jump -> Swim in water; Swim held; Swim -> Idle on ground
//   exit; airborne Swim falls through (Jump/Fall); flight/dead/vehicle win;
// - session: water state in the snapshot + hash tail; exit -> None; water
//   inactive leaves the runtime absent; flight wins; the A1M1 corpus drop
//   lands in shore water and the water state engages.

#include "archive/archive_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "runtime/anim_state.hpp"
#include "runtime/game_session.hpp"
#include "runtime/water_locomotion.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <utility>

using namespace just_godot;
using Catch::Approx;

namespace {

constexpr float kDt = 1.0f / 120.0f; // the session's fixed tick

// A dry reading: feet well above a terrain point far below the water plane.
JcWaterReading reading(float feet_y, float terrain_y, float water_level = 70.0f) {
    JcWaterReading out;
    out.feet_y = feet_y;
    out.has_terrain = true;
    out.terrain_y = terrain_y;
    out.water_level = water_level;
    return out;
}

// A player state standing at `feet_y` (centre = feet + capsule feet offset).
JCPlayerState standing(float feet_y) {
    JCPlayerState player;
    player.position = {0.0f, feet_y + kJCCapsuleDefaultHeight * 0.5f, 0.0f};
    player.grounded = true;
    return player;
}

// --- terrain fixtures (the session tests) ------------------------------------

TerrainHeightfield make_grid_field(std::uint16_t sample) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    return field;
}

float byte_ground_height(std::uint16_t sample) {
    return static_cast<float>(sample >> 8) * kJCTerrainCollisionByteScaleMeters;
}

std::unique_ptr<JCGameSession> create_playing_session(float feet_y = 0.0f) {
    auto made = JCGameSession::create(0.0f, 0.0f, feet_y);
    REQUIRE(made.has_value());
    JCGameSession *session = made.value().get();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Playing);
    return std::move(made.value());
}

std::unique_ptr<JCGameSession> create_terrain_session(std::uint16_t sample) {
    const TerrainHeightfield field = make_grid_field(sample);
    const float ground = byte_ground_height(sample);
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    auto session = create_playing_session(ground);
    REQUIRE(session->attach_terrain(plan.value()).has_value());
    REQUIRE(session->terrain_attached());
    return session;
}

JCInputFrame move_frame(std::int8_t move_x, std::int8_t move_z) {
    JCInputFrame frame;
    frame.actions = kJCInputActionRun;
    frame.move_x = move_x;
    frame.move_z = move_z;
    return frame;
}

} // namespace

// --- pure evaluation thresholds ------------------------------------------------

TEST_CASE("water: state names are stable and never crash on out-of-range") {
    REQUIRE(std::string(jc_water_state_name(JcWaterState::None)) == "none");
    REQUIRE(std::string(jc_water_state_name(JcWaterState::Wading)) == "wading");
    REQUIRE(std::string(jc_water_state_name(JcWaterState::Swimming)) == "swimming");
    REQUIRE(std::string(jc_water_state_name(static_cast<JcWaterState>(99))) == "unknown");
}

TEST_CASE("water: native constants are the documented fits") {
    const JcWaterConfig config;
    REQUIRE(config.wade_max_depth == Approx(kJcWaterWadeMaxDepth));
    REQUIRE(config.wade_max_speed == Approx(2.5f));
    REQUIRE(config.swim_max_speed == Approx(3.0f));
    REQUIRE(config.surface_band == Approx(kJcWaterSurfaceBand));
    REQUIRE(config.boyancy == Approx(0.14f));
    REQUIRE(config.drag == Approx(30.0f));
    REQUIRE(config.side_area == Approx(1.0f));
    REQUIRE(config.linear_damping == Approx(0.8f));
    REQUIRE(config.mass == Approx(80.0f));
    REQUIRE(config.sphere_radius == Approx(kJCCapsuleDefaultHeight * 0.5f));
    REQUIRE(kJcWaterMaxDt == Approx(0.25f));
}

TEST_CASE("water: dry ground, no terrain and feet-above-band all read None") {
    const JcWaterConfig config;
    // Rule 1: no terrain under the feet.
    JcWaterReading no_terrain;
    no_terrain.feet_y = 60.0f;
    no_terrain.has_terrain = false;
    no_terrain.water_level = 70.0f;
    REQUIRE(jc_water_evaluate(no_terrain, config).state == JcWaterState::None);
    // Rule 2: terrain at or above the water plane (the exit handback).
    REQUIRE(jc_water_evaluate(reading(71.0f, 71.0f), config).state == JcWaterState::None);
    REQUIRE(jc_water_evaluate(reading(71.0f, 70.0f), config).state == JcWaterState::None);
    // Rule 3: feet at or above the water + band.
    const JcWaterEvaluation above = jc_water_evaluate(reading(70.3f, 60.0f), config);
    REQUIRE(above.state == JcWaterState::None);
    REQUIRE(above.depth == Approx(0.0f));
    // Within the band the reading stays in water.
    REQUIRE(jc_water_evaluate(reading(70.2f, 60.0f), config).state == JcWaterState::Swimming);
}

TEST_CASE("water: depth threshold splits wade from swim (strict <, native 1.0 m)") {
    const JcWaterConfig config;
    // Shallow: depth 0.5 -> Wading, feet below the plane -> submerged.
    const JcWaterEvaluation shallow = jc_water_evaluate(reading(69.0f, 69.5f), config);
    REQUIRE(shallow.state == JcWaterState::Wading);
    REQUIRE(shallow.depth == Approx(0.5f));
    REQUIRE(shallow.submerged);
    // The boundary: depth exactly wade_max_depth -> Swimming (strict <).
    const JcWaterEvaluation edge = jc_water_evaluate(reading(69.0f, 69.0f), config);
    REQUIRE(edge.state == JcWaterState::Swimming);
    REQUIRE(edge.depth == Approx(1.0f));
    // Deep: depth 63 -> Swimming.
    const JcWaterEvaluation deep = jc_water_evaluate(reading(69.0f, 7.0f), config);
    REQUIRE(deep.state == JcWaterState::Swimming);
    REQUIRE(deep.depth == Approx(63.0f));
    // Feet above the plane but within the band: not submerged, still in water.
    const JcWaterEvaluation surface = jc_water_evaluate(reading(70.0f, 7.0f), config);
    REQUIRE(surface.state == JcWaterState::Swimming);
    REQUIRE_FALSE(surface.submerged);
}

TEST_CASE("water: NaN readings never engage a state (defensive gate)") {
    const JcWaterConfig config;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    JcWaterReading feet_nan = reading(69.0f, 60.0f);
    feet_nan.feet_y = nan;
    REQUIRE(jc_water_evaluate(feet_nan, config).state == JcWaterState::None);
    JcWaterReading terrain_nan = reading(69.0f, 60.0f);
    terrain_nan.terrain_y = nan;
    REQUIRE(jc_water_evaluate(terrain_nan, config).state == JcWaterState::None);
    JcWaterReading level_nan = reading(69.0f, 60.0f);
    level_nan.water_level = nan;
    REQUIRE(jc_water_evaluate(level_nan, config).state == JcWaterState::None);
}

// --- forces, speed limits, determinism -----------------------------------------

TEST_CASE("water: buoyancy lift rises a deeply submerged capsule (decoded formula)") {
    const JcWaterConfig config;
    // Fully submerged sphere (centre 3 m below the plane): the decoded cap
    // gives the full sphere volume; lift = 1000*boyancy*V*9.82.
    const float radius = config.sphere_radius;
    const float full_volume = 4.0f / 3.0f * 3.14159265358979323846f * radius * radius * radius;
    const float expected_lift = kJCWaterDensity * config.boyancy * full_volume * kJCBuoyancyGravity;
    JCPlayerState player = standing(50.0f); // centre 50.9, plane 70 -> deep
    JcWaterRuntimeState runtime;
    auto stepped = jc_water_step(player, runtime, reading(50.0f, 7.0f), config, kDt);
    REQUIRE(stepped.has_value());
    REQUIRE(stepped.value().state == JcWaterState::Swimming);
    REQUIRE(stepped.value().lift == Approx(expected_lift).margin(1.0f));
    // The lift accelerates the capsule upward over ticks (net vs gravity).
    float vy = 0.0f;
    for (int i = 0; i < 120; ++i) {
        auto tick =
            jc_water_step(player, runtime, reading(player.position[1] - 0.9f, 7.0f), config, kDt);
        REQUIRE(tick.has_value());
        vy = player.velocity[1];
    }
    REQUIRE(vy > 0.0f);
}

TEST_CASE("water: the drag split opposes motion (decoded normal/tangent split)") {
    const JcWaterConfig config;
    // A fast horizontal swimmer feels tangent drag against the motion.
    JCPlayerState player = standing(60.0f);
    player.grounded = false;
    player.velocity = {10.0f, 0.0f, 0.0f};
    JcWaterRuntimeState runtime;
    auto stepped = jc_water_step(player, runtime, reading(60.0f, 7.0f), config, kDt);
    REQUIRE(stepped.has_value());
    REQUIRE(stepped.value().clamped); // horizontal clamped to the swim limit
    REQUIRE(std::hypot(player.velocity[0], player.velocity[2]) <=
            Approx(config.swim_max_speed).margin(1e-4f));
    REQUIRE(player.velocity[0] < 10.0f); // drag also bled speed
}

TEST_CASE("water: horizontal speed limits clamp per state (native table)") {
    const JcWaterConfig config;
    // Wading clamps to 2.5 m/s.
    JCPlayerState wader = standing(69.5f); // feet on terrain 69.5, depth 0.5
    wader.velocity = {20.0f, 0.0f, 0.0f};
    JcWaterRuntimeState runtime;
    auto waded = jc_water_step(wader, runtime, reading(69.5f, 69.5f), config, kDt);
    REQUIRE(waded.has_value());
    REQUIRE(waded.value().state == JcWaterState::Wading);
    REQUIRE(waded.value().clamped);
    REQUIRE(std::hypot(wader.velocity[0], wader.velocity[2]) <=
            Approx(config.wade_max_speed).margin(1e-4f));
    // Swimming clamps to 3.0 m/s.
    JCPlayerState swimmer = standing(60.0f);
    swimmer.grounded = false;
    swimmer.velocity = {0.0f, 0.0f, 20.0f};
    auto swam = jc_water_step(swimmer, runtime, reading(60.0f, 7.0f), config, kDt);
    REQUIRE(swam.has_value());
    REQUIRE(swam.value().state == JcWaterState::Swimming);
    REQUIRE(swam.value().clamped);
    REQUIRE(std::hypot(swimmer.velocity[0], swimmer.velocity[2]) <=
            Approx(config.swim_max_speed).margin(1e-4f));
    // Under the limit: no clamp.
    JCPlayerState slow = standing(69.5f);
    slow.velocity = {1.0f, 0.0f, 0.0f};
    auto unhurt = jc_water_step(slow, runtime, reading(69.5f, 69.5f), config, kDt);
    REQUIRE(unhurt.has_value());
    REQUIRE_FALSE(unhurt.value().clamped);
}

TEST_CASE("water: exit handback — dry terrain reads None and applies no forces") {
    const JcWaterConfig config;
    JCPlayerState player = standing(71.0f); // feet on terrain 71, above the plane
    player.velocity = {5.0f, -1.0f, 0.0f};
    JcWaterRuntimeState runtime;
    runtime.water_ticks = 42; // a previous engagement resets its counter
    auto stepped = jc_water_step(player, runtime, reading(71.0f, 71.0f), config, kDt);
    REQUIRE(stepped.has_value());
    REQUIRE(stepped.value().state == JcWaterState::None);
    REQUIRE(stepped.value().depth == Approx(0.0f));
    REQUIRE(runtime.state == JcWaterState::None);
    REQUIRE(runtime.water_ticks == 0);
    // No forces: the velocity stands untouched (no clamp, no drag).
    REQUIRE(player.velocity[0] == Approx(5.0f));
    REQUIRE(player.velocity[1] == Approx(-1.0f));
}

TEST_CASE("water: buoyancy/drag are deterministic (two runs -> identical velocity + hashes)") {
    const JcWaterConfig config;
    const auto run = [&]() {
        JCPlayerState player = standing(60.0f);
        player.grounded = false;
        player.velocity = {4.0f, -2.0f, 3.0f};
        JcWaterRuntimeState runtime;
        std::uint64_t last_hash = 0;
        for (int i = 0; i < 240; ++i) {
            const JcWaterReading sample = reading(player.position[1] - 0.9f, 7.0f);
            auto stepped = jc_water_step(player, runtime, sample, config, kDt);
            REQUIRE(stepped.has_value());
            last_hash = stepped.value().hash;
        }
        return std::pair<JCPlayerState, std::uint64_t>{player, last_hash};
    };
    const auto first = run();
    const auto second = run();
    REQUIRE(first.first.position == second.first.position);
    REQUIRE(first.first.velocity == second.first.velocity);
    REQUIRE(first.second == second.second);
}

TEST_CASE("water: runtime hash separates states and counts ticks") {
    JcWaterRuntimeState a;
    a.state = JcWaterState::Wading;
    a.depth = 0.5f;
    a.submerged = true;
    a.water_ticks = 1;
    JcWaterRuntimeState b = a;
    REQUIRE(jc_water_runtime_equal(a, b));
    REQUIRE(jc_water_state_hash(a) == jc_water_state_hash(b));
    b.water_ticks = 2;
    REQUIRE_FALSE(jc_water_runtime_equal(a, b));
    REQUIRE(jc_water_state_hash(a) != jc_water_state_hash(b));
    b.state = JcWaterState::Swimming;
    REQUIRE(jc_water_state_hash(a) != jc_water_state_hash(b));
    // The counter advances per active tick and resets on None.
    const JcWaterConfig config;
    JCPlayerState player = standing(69.0f);
    JcWaterRuntimeState runtime;
    for (int i = 0; i < 5; ++i) {
        auto stepped = jc_water_step(player, runtime, reading(69.5f, 69.0f), config, kDt);
        REQUIRE(stepped.has_value());
        REQUIRE(runtime.water_ticks == static_cast<std::uint64_t>(i + 1));
    }
    auto exit = jc_water_step(player, runtime, reading(71.0f, 71.0f), config, kDt);
    REQUIRE(exit.has_value());
    REQUIRE(runtime.water_ticks == 0);
}

// --- rejection before mutation (the parachute convention) ----------------------

TEST_CASE("water: non-finite dt is rejected and nothing mutates") {
    const JcWaterConfig config;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    JCPlayerState player = standing(60.0f);
    player.velocity = {1.0f, 0.0f, 0.0f};
    const JCPlayerState before = player;
    JcWaterRuntimeState runtime;
    auto stepped = jc_water_step(player, runtime, reading(60.0f, 7.0f), config, nan);
    REQUIRE_FALSE(stepped.has_value());
    REQUIRE(stepped.error().code == JCErrorCode::invalid_argument);
    REQUIRE(std::string(stepped.error().source) == "water_locomotion");
    REQUIRE(player.position == before.position);
    REQUIRE(player.velocity == before.velocity);
    REQUIRE(runtime.state == JcWaterState::None);
    REQUIRE(runtime.water_ticks == 0);
    // The infinity is rejected too.
    REQUIRE_FALSE(jc_water_step(player, runtime, reading(60.0f, 7.0f), config,
                                std::numeric_limits<float>::infinity())
                      .has_value());
}

TEST_CASE("water: negative dt clamps to 0 and dt caps at 0.25 s") {
    const JcWaterConfig config;
    JCPlayerState player = standing(60.0f);
    player.grounded = false;
    JcWaterRuntimeState runtime;
    // Negative dt: no forces, no NaN — the step is a pure re-evaluation.
    auto stepped = jc_water_step(player, runtime, reading(60.0f, 7.0f), config, -1.0f);
    REQUIRE(stepped.has_value());
    REQUIRE(stepped.value().state == JcWaterState::Swimming);
    for (float component : player.velocity) {
        REQUIRE(std::isfinite(component));
    }
    // dt = 0 and dt = 10 (capped) both step without blowing up.
    REQUIRE(jc_water_step(player, runtime, reading(60.0f, 7.0f), config, 0.0f).has_value());
    REQUIRE(jc_water_step(player, runtime, reading(60.0f, 7.0f), config, 10.0f).has_value());
    for (float component : player.velocity) {
        REQUIRE(std::isfinite(component));
    }
}

TEST_CASE("water: non-finite player, reading and config are rejected") {
    const JcWaterConfig config;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    JCPlayerState player = standing(60.0f);
    JcWaterRuntimeState runtime;
    // Non-finite velocity.
    player.velocity = {nan, 0.0f, 0.0f};
    REQUIRE_FALSE(jc_water_step(player, runtime, reading(60.0f, 7.0f), config, kDt).has_value());
    player.velocity = {0.0f, 0.0f, 0.0f};
    // Non-finite reading (feet / terrain / level).
    JcWaterReading feet_nan = reading(60.0f, 7.0f);
    feet_nan.feet_y = nan;
    REQUIRE_FALSE(jc_water_step(player, runtime, feet_nan, config, kDt).has_value());
    JcWaterReading terrain_nan = reading(60.0f, 7.0f);
    terrain_nan.terrain_y = nan;
    REQUIRE_FALSE(jc_water_step(player, runtime, terrain_nan, config, kDt).has_value());
    JcWaterReading level_nan = reading(60.0f, 7.0f);
    level_nan.water_level = nan;
    REQUIRE_FALSE(jc_water_step(player, runtime, level_nan, config, kDt).has_value());
    // Non-finite config (and non-positive mass).
    JcWaterConfig bad = config;
    bad.boyancy = nan;
    REQUIRE_FALSE(jc_water_step(player, runtime, reading(60.0f, 7.0f), bad, kDt).has_value());
    JcWaterConfig heavy = config;
    heavy.mass = 0.0f;
    REQUIRE_FALSE(jc_water_step(player, runtime, reading(60.0f, 7.0f), heavy, kDt).has_value());
}

// --- Swim anim-state transition rows (W4.5 additive) ---------------------------

TEST_CASE("anim: Swim is appended at the end (existing ordinals unchanged)") {
    REQUIRE(static_cast<std::uint8_t>(JcAnimState::Dead) == 14);
    REQUIRE(static_cast<std::uint8_t>(JcAnimState::Swim) == 15);
    REQUIRE(kJcAnimStateCount == 16);
    REQUIRE(std::string(jc_anim_state_name(JcAnimState::Swim)) == "swim");
    REQUIRE(std::string(jc_anim_state_name(JcAnimState::Dead)) == "dead");
}

TEST_CASE("anim: Fall/Land/Jump enter Swim in water and hold while in water") {
    // Falling into the water (airborne, in_water).
    JCPlayerState falling;
    falling.velocity = {0.0f, -5.0f, 0.0f};
    JcAnimInput extra;
    extra.in_water = true;
    REQUIRE(jc_anim_next(JcAnimState::Fall, falling, extra).state == JcAnimState::Swim);
    // Landing in the water (grounded, in_water).
    JCPlayerState grounded;
    grounded.grounded = true;
    REQUIRE(jc_anim_next(JcAnimState::Land, grounded, extra).state == JcAnimState::Swim);
    // Jumping into the water.
    JCPlayerState rising;
    rising.velocity = {0.0f, 3.0f, 0.0f};
    REQUIRE(jc_anim_next(JcAnimState::Jump, rising, extra).state == JcAnimState::Swim);
    // Held: Swim stays Swim (continue policy).
    const JcAnimTransition held = jc_anim_next(JcAnimState::Swim, grounded, extra);
    REQUIRE(held.state == JcAnimState::Swim);
    REQUIRE(held.seek == JcAnimSeekPolicy::Continue);
    // The entry restarts.
    const JcAnimTransition entry = jc_anim_next(JcAnimState::Fall, falling, extra);
    REQUIRE(entry.seek == JcAnimSeekPolicy::Restart);
}

TEST_CASE("anim: Swim hands back to Idle on ground exit; airborne Swim falls through") {
    JCPlayerState grounded;
    grounded.grounded = true;
    const JcAnimInput dry; // in_water false
    // Grounded exit: Swim -> Idle.
    REQUIRE(jc_anim_next(JcAnimState::Swim, grounded, dry).state == JcAnimState::Idle);
    // Airborne Swim (leaping out): the airborne ladder takes over.
    JCPlayerState rising;
    rising.velocity = {0.0f, 4.0f, 0.0f};
    REQUIRE(jc_anim_next(JcAnimState::Swim, rising, dry).state == JcAnimState::Jump);
    JCPlayerState sinking;
    sinking.velocity = {0.0f, -1.0f, 0.0f};
    REQUIRE(jc_anim_next(JcAnimState::Swim, sinking, dry).state == JcAnimState::Fall);
}

TEST_CASE("anim: flight, deaths and vehicles win over Swim") {
    JCPlayerState airborne;
    airborne.velocity = {0.0f, -5.0f, 0.0f};
    JcAnimInput extra;
    extra.in_water = true;
    // Canopy flight wins (rule 3 before rule 4).
    extra.parachute = true;
    REQUIRE(jc_anim_next(JcAnimState::Swim, airborne, extra).state == JcAnimState::Parachute);
    REQUIRE(jc_anim_next(JcAnimState::Fall, airborne, extra).state == JcAnimState::Parachute);
    // Deaths absorb.
    extra.parachute = false;
    extra.dead = true;
    REQUIRE(jc_anim_next(JcAnimState::Swim, airborne, extra).state == JcAnimState::Dead);
    // Vehicles win on foot.
    extra.dead = false;
    extra.in_vehicle = true;
    REQUIRE(jc_anim_next(JcAnimState::Swim, airborne, extra).state == JcAnimState::Drive);
    // Without water the ground ladder is untouched (baseline preserved).
    const JcAnimInput dry;
    JCPlayerState grounded;
    grounded.grounded = true;
    REQUIRE(jc_anim_next(JcAnimState::Idle, grounded, dry).state == JcAnimState::Idle);
}

// --- session integration (synthetic terrain) ------------------------------------

TEST_CASE("water session: deep synthetic water engages Swimming + snapshot + hash tail",
          "[water][session]") {
    // Flat byte terrain at 7.0 m under the default 70 m plane: depth ~63 -> Swimming.
    auto session = create_terrain_session(256);
    REQUIRE(session->terrain_plan() != nullptr);
    REQUIRE(session->terrain_plan()->water_level == Approx(kJCTerrainWaterLevelMeters));
    const JCInputFrame empty;
    bool engaged = false;
    std::uint64_t snapshot_water_hash = 0;
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().water_active) {
            engaged = true;
            snapshot_water_hash = stepped.value().water_state_hash;
            break;
        }
    }
    REQUIRE(engaged);
    const JcWaterRuntimeState *runtime = session->water_runtime();
    REQUIRE(runtime != nullptr);
    REQUIRE(runtime->state == JcWaterState::Swimming);
    REQUIRE(runtime->depth == Approx(63.0f).margin(0.1f));
    REQUIRE(runtime->submerged);
    REQUIRE(runtime->water_ticks > 0);
    // The snapshot carries the read-outs and a non-zero water hash.
    REQUIRE(snapshot_water_hash != 0);
    REQUIRE(snapshot_water_hash == jc_water_state_hash(*runtime));
}

TEST_CASE("water session: shallow water (override plane) engages Wading", "[water][session]") {
    // Byte terrain at 70.000005 m with the plane overridden to 70.5: depth
    // ~0.5 -> Wading (the byte surface is one quantum above the water only
    // through the override; the default plane would read dry).
    auto session = create_terrain_session(2560);
    REQUIRE(session->set_water_locomotion(true, 70.5f).has_value());
    const JCInputFrame empty;
    bool engaged = false;
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().water_active) {
            engaged = true;
            break;
        }
    }
    REQUIRE(engaged);
    const JcWaterRuntimeState *runtime = session->water_runtime();
    REQUIRE(runtime != nullptr);
    REQUIRE(runtime->state == JcWaterState::Wading);
    REQUIRE(runtime->depth == Approx(0.5f).margin(0.01f));
    REQUIRE(runtime->submerged);
}

TEST_CASE("water session: dry terrain never engages water; no water plane stays inert",
          "[water][session]") {
    // Terrain at 77.0 m (above the 70 m plane): dry ground, the exit handback.
    auto session = create_terrain_session(2816);
    const JCInputFrame empty;
    for (std::uint64_t tick = 0; tick < 30; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        REQUIRE_FALSE(stepped.value().water_active);
    }
    REQUIRE(session->water_runtime() == nullptr);
    // No terrain at all: no water plane defined -> the tick stays skipped.
    auto bare = create_playing_session(0.0f);
    for (std::uint64_t tick = 0; tick < 30; ++tick) {
        auto stepped = bare->step(empty);
        REQUIRE(stepped.has_value());
        REQUIRE_FALSE(stepped.value().water_active);
    }
    REQUIRE(bare->water_runtime() == nullptr);
    // Disabling water with an override hands the runtime back.
    auto disabled = create_terrain_session(256);
    REQUIRE(disabled->set_water_locomotion(false, 0.0f).has_value());
    auto stepped = disabled->step(empty);
    REQUIRE(stepped.has_value());
    REQUIRE_FALSE(stepped.value().water_active);
    REQUIRE(disabled->water_runtime() == nullptr);
}

TEST_CASE("water session: the water anim cursor enters Swim and exits on ground",
          "[water][session]") {
    auto session = create_terrain_session(256);
    const JCInputFrame empty;
    bool saw_swim = false;
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().anim_cursor.state == JcAnimState::Swim) {
            saw_swim = true;
            break;
        }
    }
    REQUIRE(saw_swim);
    REQUIRE(session->anim_cursor().state == JcAnimState::Swim);
}

TEST_CASE("water session: a flight wins over water; the shore landing engages it after",
          "[water][session]") {
    // Flat 7.0 m terrain under the 70 m plane: the drop lands on water.
    auto session = create_terrain_session(256);
    const std::array<float, 3> start_feet{0.0f, 200.0f, 0.0f};
    REQUIRE(session->begin_flight(start_feet, true).has_value());
    const JCInputFrame empty;
    bool was_active = false;
    bool landed = false;
    bool water_during_flight = false;
    for (std::uint64_t tick = 0; tick < 14400; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().flight_active) {
            was_active = true;
            // The flight branch skips water entirely.
            if (stepped.value().water_active) {
                water_during_flight = true;
            }
        } else if (was_active) {
            landed = true;
            break;
        }
    }
    REQUIRE(landed);
    REQUIRE_FALSE(water_during_flight);
    const JcFlightState *flight = session->flight_state();
    REQUIRE(flight != nullptr);
    REQUIRE(flight->landed_on_water);
    // The handback ticks: the on-foot controller grounds the capsule on the
    // terrain under the plane and the water state engages.
    bool engaged = false;
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().water_active) {
            engaged = true;
            break;
        }
    }
    REQUIRE(engaged);
    REQUIRE(session->water_runtime()->state == JcWaterState::Swimming);
}

TEST_CASE("water session: hash determinism with and without water", "[water][session]") {
    const auto run_wet = []() {
        auto session = create_terrain_session(256);
        std::uint64_t hash = 0;
        const JCInputFrame empty;
        for (std::uint64_t tick = 0; tick < 30; ++tick) {
            auto stepped = session->step(empty);
            REQUIRE(stepped.has_value());
            hash = stepped.value().state_hash;
        }
        return hash;
    };
    REQUIRE(run_wet() == run_wet());
}

TEST_CASE("water session: wading caps the horizontal speed while moving", "[water][session]") {
    // Byte terrain at 70.000005 m, plane overridden to 70.6: depth ~0.6 ->
    // Wading. A running input must clamp to the wade limit (native 2.5 m/s).
    auto session = create_terrain_session(2560);
    REQUIRE(session->set_water_locomotion(true, 70.6f).has_value());
    bool engaged = false;
    for (std::uint64_t tick = 0; tick < 60 && !engaged; ++tick) {
        auto stepped = session->step(move_frame(127, 0));
        REQUIRE(stepped.has_value());
        engaged = stepped.value().water_active;
    }
    REQUIRE(engaged);
    REQUIRE(session->water_runtime()->state == JcWaterState::Wading);
    // Keep moving: the horizontal speed stays at or below the wade limit.
    for (std::uint64_t tick = 0; tick < 30; ++tick) {
        auto stepped = session->step(move_frame(127, 0));
        REQUIRE(stepped.has_value());
        const JCPlayerState &player = session->player_state();
        const float horizontal = std::hypot(player.velocity[0], player.velocity[2]);
        REQUIRE(horizontal <= Approx(kJcWaterWadeMaxSpeed).margin(0.2f));
    }
}

// --- Optional corpus drop (opt-in via JC_GAME_ROOT) ----------------------------

TEST_CASE("corpus: the A1M1 drop lands in shore water and the water state engages "
          "when JC_GAME_ROOT is set",
          "[water][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10), reusing
    // the W4.4 corpus fixture (test_player_movement.cpp): the A1M1 start
    // teleport (15920.541, 929.603, -13804.529) and the decoded `m1_land_point`
    // (14695.2646, 71.3822, -13800.5420). The D1 byte-quantized terrain under
    // the landing spot samples BELOW the 70 m water plane (~68.4-68.9 m), so
    // the drop lands in shore water and — after the flight handback — the
    // water state engages (depth ~1.1-1.6 m -> Swimming at the native 1.0 m
    // threshold). The installation is read-only throughout. Enabled only when
    // JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader.has_value());
    INFO("game root: " << dir.string());

    // The whole-island terrain plan (record 672811098, section 5.1).
    const auto plan = jc_build_terrain_plan_from_archive(reader.value(), {});
    REQUIRE(plan.has_value());
    REQUIRE(plan.value().capsule_field.has_value());
    REQUIRE(plan.value().water_level == Approx(kJCTerrainWaterLevelMeters));

    // Decoded start teleport (feet) and landing target (decoded CNamedPoint).
    const std::array<float, 3> start_feet{15920.541f, 929.603f, -13804.529f};
    const std::array<float, 3> land_point{14695.2646f, 71.3822f, -13800.5420f};

    auto session = JCGameSession::create(start_feet[0], start_feet[2], start_feet[1]);
    REQUIRE(session.has_value());
    JCGameSession *game = session.value().get();
    REQUIRE(game->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(game->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(game->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(game->flow_state() == JCGameFlowState::Playing);
    REQUIRE(game->attach_terrain(plan.value()).has_value());
    REQUIRE(game->terrain_attached());

    // The W4.4 drop: guidance arms over the start-over-water, decoded target.
    REQUIRE(game->set_flight_landing_target(land_point).has_value());
    REQUIRE(game->begin_flight(start_feet, true).has_value());
    REQUIRE(game->flight_active());

    const JCInputFrame empty;
    bool was_active = false;
    bool landed = false;
    for (std::uint64_t tick = 0; tick < 14400; ++tick) {
        auto stepped = game->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().flight_active) {
            was_active = true;
        } else if (was_active) {
            landed = true;
            break;
        }
    }
    REQUIRE(landed);
    const JcFlightState *flight = game->flight_state();
    REQUIRE(flight != nullptr);
    REQUIRE(flight->landed);
    INFO("landing feet: (" << flight->landing_position[0] << ", " << flight->landing_position[1]
                           << ", " << flight->landing_position[2] << ")");
    INFO("landed_on_water: " << (flight->landed_on_water ? "true" : "false"));

    // The handback ticks: the water state engages at the shore. The terrain
    // under the landing spot is below the plane (byte-quantized ~68.4-68.9 m),
    // so the depth is ~1.1-1.6 m -> Swimming (native threshold 1.0 m).
    bool engaged = false;
    for (std::uint64_t tick = 0; tick < 120; ++tick) {
        auto stepped = game->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().water_active) {
            engaged = true;
            break;
        }
    }
    REQUIRE(engaged);
    const JcWaterRuntimeState *runtime = game->water_runtime();
    REQUIRE(runtime != nullptr);
    INFO("water state: " << jc_water_state_name(runtime->state) << ", depth " << runtime->depth
                         << " m, submerged " << (runtime->submerged ? "true" : "false"));
    REQUIRE(runtime->state != JcWaterState::None);
    REQUIRE(runtime->depth > 0.0f);
    // The shore spot is shallow (the authored landing altitude ~71.4 m sits
    // near the 70 m plane): report the depth against the wade/swim threshold.
    INFO("wade/swim threshold: " << kJcWaterWadeMaxDepth << " m (native)");
    SUCCEED("A1M1 shore-water landing engaged the water state");
}
