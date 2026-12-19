// Freefall + parachute flight controller tests (docs/playability-plan.md W4.4):
// headless deterministic gates over the native freefall/parachute controller
// (src/runtime/parachute.hpp — port of the jcause remaster's N11.0 controller,
// gated upstream by jc2026_parachute_tests).
//
// Synthetic scenes only: synthetic heightfields built in memory (the
// kReworkU16 scale model maps sample 256 to exactly 7.0 m and sample 0 to
// exactly 0.0 m) plus water planes. No corpus, no Godot, no Jolt, no file I/O.
// The corpus landing gate (A1M1 start teleport -> m1_land_point) lives in the
// session test (test_player_movement.cpp) and the mission decode gate in
// test_mission_reader.cpp.
//
// Gates:
// - the native constants (the remaster's current parachute.hpp defaults, cited
//   per field in parachute.hpp; the pre-fit values are labelled, never used);
// - start_freefall/deploy one-shot rules;
// - freefall gravity + linear drag -> terminal 29 m/s;
// - auto-deploy at 380 m AGL, deploy ramp (smoothstep over 0.70 s) -> Gliding;
// - canopy descent 11 (brake 5.5), forward 19 (brake 6), steering accel 10;
// - look axes: a/127 * 0.02 rad/tick, pitch clamped to +/- 1.45;
// - landing on terrain (feet clamped to the sampled height) and on water;
// - terrain-over-water support precedence;
// - decoded-target guidance speeds (30 freefall / 19.5 canopy);
// - rejection before mutation: non-finite player state, dt, config, water,
//   target (invalid_argument, source "parachute"); negative dt clamps to 0;
//   dt capped at 0.25 s; Grounded steps are no-ops;
// - determinism: identical inputs -> identical states and canonical hash.

#include "runtime/parachute.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

using namespace just_godot;
using Catch::Approx;

namespace {

constexpr float kDt = 1.0f / 120.0f; // the session's fixed tick

// Flat synthetic heightfield: every u16 sample set to `sample`, Physics slot
// kReworkU16 (sample/256*7.0). Sample 256 -> exactly 7.0 m, 0 -> 0.0 m.
TerrainHeightfield flat_field(std::uint16_t sample) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    field.sources.set_model(TerrainSourceSlot::Physics, TerrainHeightModel::kReworkU16);
    return field;
}

// An empty flight world (no terrain, no water, no target).
JcFlightWorld empty_world() {
    JcFlightWorld world;
    return world;
}

// A flight world over the given terrain field (borrowed; caller owns it).
JcFlightWorld world_over(const JCCapsuleCollisionWorld *collision) {
    JcFlightWorld world;
    world.collision = collision;
    return world;
}

// The default player state used by the flight tests: centre at (0, 500, 0),
// still air, airborne. 500 m puts the feet 499.1 m AGL over no support, above
// the 380 m auto-deploy trigger.
JCPlayerState drop_state(float center_y = 500.0f) {
    JCPlayerState player;
    player.position = {0.0f, center_y, 0.0f};
    return player;
}

// One deterministic tick with an empty input frame.
JCResult<JcFlightStepResult> step_tick(JCPlayerState &player, JcFlightState &state,
                                       const JcFlightWorld &world, const JcFlightConfig &config,
                                       float dt = kDt) {
    const JCInputFrame input;
    return jc_flight_step(player, state, input, world, config, dt);
}

} // namespace

// --- Native constants (remaster parachute.hpp defaults; cited in the header) ---

TEST_CASE("parachute: config defaults are the remaster's current native values") {
    const JcFlightConfig config;
    REQUIRE(config.gravity == Approx(9.81f));
    REQUIRE(config.terminal_speed == Approx(29.0f));
    REQUIRE(config.freefall_steer_speed == Approx(28.0f));
    REQUIRE(config.freefall_accel == Approx(24.0f));
    REQUIRE(config.auto_deploy_altitude == Approx(380.0f));
    REQUIRE(config.deploy_seconds == Approx(0.70f));
    REQUIRE(config.canopy_descent == Approx(11.0f));
    REQUIRE(config.canopy_brake_descent == Approx(5.5f));
    REQUIRE(config.canopy_forward == Approx(19.0f));
    REQUIRE(config.canopy_side == Approx(8.0f));
    REQUIRE(config.canopy_brake_forward == Approx(6.0f));
    REQUIRE(config.canopy_accel == Approx(10.0f));
    REQUIRE(config.landing_seconds == Approx(0.833f));
    REQUIRE(config.guidance_freefall_speed == Approx(30.0f));
    REQUIRE(config.guidance_canopy_forward == Approx(19.5f));
    REQUIRE(config.capsule_radius == Approx(kJCCapsuleDefaultRadius));
    REQUIRE(config.capsule_height == Approx(kJCCapsuleDefaultHeight));
}

TEST_CASE("parachute: the flight knobs match the remaster constants") {
    REQUIRE(kJcFlightMaxPitch == Approx(1.45f));
    REQUIRE(kJcFlightMaxDt == Approx(0.25f));
    REQUIRE(kJcFlightLookPerUnit == Approx(0.02f));
    REQUIRE(kJcFlightLandingTouch == Approx(0.15f));
}

TEST_CASE("parachute: phase names are stable and never crash on out-of-range") {
    REQUIRE(std::string(jc_flight_phase_name(JcFlightPhase::Grounded)) == "ground");
    REQUIRE(std::string(jc_flight_phase_name(JcFlightPhase::Freefall)) == "freefall");
    REQUIRE(std::string(jc_flight_phase_name(JcFlightPhase::Deploying)) == "deploying");
    REQUIRE(std::string(jc_flight_phase_name(JcFlightPhase::Gliding)) == "gliding");
    REQUIRE(std::string(jc_flight_phase_name(JcFlightPhase::Landing)) == "landing");
    const auto bogus = static_cast<JcFlightPhase>(99);
    REQUIRE(std::string(jc_flight_phase_name(bogus)) == "ground");
}

// --- start_freefall and the deploy one-shot -----------------------------------

TEST_CASE("parachute: start_freefall places the capsule centre and resets the state") {
    JCPlayerState player = drop_state();
    player.velocity = {3.0f, -4.0f, 5.0f};
    player.grounded = true;
    JcFlightState state;
    state.phase = JcFlightPhase::Gliding; // stale state from a previous flight
    state.yaw = 1.0f;
    state.steps = 42;
    const std::array<float, 3> centre{10.0f, 900.0f, -20.0f};
    jc_flight_start_freefall(player, state, centre, true);
    REQUIRE(player.position == centre);
    REQUIRE(player.velocity[0] == Approx(0.0f));
    REQUIRE(player.velocity[1] == Approx(0.0f));
    REQUIRE(player.velocity[2] == Approx(0.0f));
    REQUIRE_FALSE(player.grounded);
    REQUIRE(state.phase == JcFlightPhase::Freefall);
    REQUIRE(state.auto_deploy);
    REQUIRE_FALSE(state.canopy_deployed);
    REQUIRE_FALSE(state.landed);
    REQUIRE(state.yaw == Approx(0.0f)); // a new flight starts level
    REQUIRE(state.steps == 0);
    REQUIRE(state.air_time == Approx(0.0f));
    REQUIRE(state.canopy_open == Approx(0.0f));
}

TEST_CASE("parachute: deploy is a freefall-only one-shot") {
    JcFlightState state;
    REQUIRE_FALSE(jc_flight_deploy(state)); // Grounded: refused
    JCPlayerState player = drop_state();
    jc_flight_start_freefall(player, state, player.position, false);
    state.altitude_agl = 421.5f;
    REQUIRE(jc_flight_deploy(state));
    REQUIRE(state.phase == JcFlightPhase::Deploying);
    REQUIRE(state.canopy_deployed);
    REQUIRE(state.phase_time == Approx(0.0f));
    REQUIRE(state.deploy_altitude == Approx(421.5f));
    REQUIRE_FALSE(jc_flight_deploy(state)); // second request: refused
    REQUIRE(state.phase == JcFlightPhase::Deploying);
}

// --- Freefall physics ----------------------------------------------------------

TEST_CASE("parachute: freefall integrates gravity with linear drag toward terminal 29") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    JCPlayerState player = drop_state();
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, true);
    // Above the 380 m trigger would auto-deploy; use a start under it so the
    // freefall branch runs (auto_deploy false keeps the branch explicit).
    state.auto_deploy = false;
    REQUIRE(state.phase == JcFlightPhase::Freefall);

    auto first = step_tick(player, state, world, config);
    REQUIRE(first.has_value());
    // v += (-g - (g/terminal) * v) * dt with v = 0: -9.81 * (1/120).
    REQUIRE(player.velocity[1] == Approx(-9.81f * kDt).epsilon(1e-5f));
    REQUIRE(player.velocity[0] == Approx(0.0f));
    REQUIRE(player.velocity[2] == Approx(0.0f));
    // No support under the player: altitude is the feet reference itself.
    REQUIRE(first.value().altitude_agl == Approx(499.1f).epsilon(1e-3f));
    REQUIRE(state.air_time == Approx(kDt).epsilon(1e-6f));
    REQUIRE(state.steps == 1);

    // Long fall: velocity converges toward the terminal speed. Time constant
    // terminal/g = 29/9.81 ~ 2.96 s; after 6 s expect >= 85% of terminal.
    for (int tick = 0; tick < 720; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        REQUIRE(player.velocity[1] >= -config.terminal_speed - 1e-4f);
    }
    REQUIRE(player.velocity[1] < -0.85f * config.terminal_speed);
    REQUIRE(state.freefall_seconds > 0.0f);

    // Terminal clamp: an over-terminal velocity is pulled back to exactly
    // -terminal_speed on the tick it is sampled.
    player.velocity[1] = -50.0f;
    const auto clamped = step_tick(player, state, world, config);
    REQUIRE(clamped.has_value());
    REQUIRE(player.velocity[1] == Approx(-config.terminal_speed).epsilon(1e-4f));
    // At terminal the drag exactly cancels gravity: v stays put.
    player.velocity[1] = -config.terminal_speed;
    const auto held = step_tick(player, state, world, config);
    REQUIRE(held.has_value());
    REQUIRE(player.velocity[1] == Approx(-config.terminal_speed).epsilon(1e-4f));
}

TEST_CASE("parachute: look axes scale by 0.02 rad per decoded unit and pitch clamps") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    JCPlayerState player = drop_state();
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    state.auto_deploy = false;

    JCInputFrame look;
    look.look_yaw = 127; // +1.0 decoded
    look.look_pitch = 127;
    const auto result = jc_flight_step(player, state, look, world, config, kDt);
    REQUIRE(result.has_value());
    REQUIRE(state.yaw == Approx(kJcFlightLookPerUnit).epsilon(1e-6f));
    REQUIRE(state.pitch == Approx(kJcFlightLookPerUnit).epsilon(1e-6f));

    // Pitch clamps to +/- kJcFlightMaxPitch no matter how hard you look.
    for (int tick = 0; tick < 200; ++tick) {
        const auto clamped = jc_flight_step(player, state, look, world, config, kDt);
        REQUIRE(clamped.has_value());
    }
    REQUIRE(state.pitch == Approx(kJcFlightMaxPitch).epsilon(1e-5f));

    // Negative look_yaw moves yaw down; it stays inside [-pi, pi).
    JCInputFrame left;
    left.look_yaw = -127;
    JcFlightState wrapped;
    jc_flight_start_freefall(player, wrapped, player.position, false);
    wrapped.yaw = 3.0f; // near +pi
    for (int tick = 0; tick < 40; ++tick) {
        const auto spun = jc_flight_step(player, wrapped, left, world, config, kDt);
        REQUIRE(spun.has_value());
        REQUIRE(wrapped.yaw >= -3.1416f);
        REQUIRE(wrapped.yaw < 3.1416f);
    }
    REQUIRE(wrapped.yaw < 3.0f); // 40 ticks * -0.02 rad moved it down
}

// --- Auto-deploy and the canopy ramp ------------------------------------------

TEST_CASE("parachute: auto-deploy triggers at 380 m AGL and the ramp reaches Gliding") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    // Start 500 m up: 499.1 m AGL, above the trigger; falls until AGL <= 380.
    JCPlayerState player = drop_state();
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, true);

    int deploy_tick = -1;
    for (int tick = 0; tick < 2000 && deploy_tick < 0; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        if (state.phase != JcFlightPhase::Freefall) {
            deploy_tick = tick;
        }
    }
    REQUIRE(deploy_tick >= 0);
    REQUIRE(state.phase == JcFlightPhase::Deploying);
    REQUIRE(state.canopy_deployed);
    // The trigger fires on the tick the AGL drops to <= 380 (oracle fit:
    // deploy altitude ~380 m; the remaster's own gate is within one tick).
    REQUIRE(state.deploy_altitude <= 380.0f + 1e-3f);
    REQUIRE(state.deploy_altitude > 380.0f - 1.0f);
    // The deploy tick resets the ramp; it starts rising on the next tick.
    REQUIRE(state.canopy_open == Approx(0.0f));
    auto ramped = step_tick(player, state, world, config);
    REQUIRE(ramped.has_value());
    REQUIRE(state.phase == JcFlightPhase::Deploying);
    REQUIRE(state.canopy_open > 0.0f);
    REQUIRE(state.canopy_open < 1.0f);

    // The Deploying ramp reaches Gliding at deploy_seconds (0.70 s = 84 ticks).
    int glide_tick = -1;
    for (int tick = 0; tick < 200; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        if (state.phase == JcFlightPhase::Gliding) {
            glide_tick = tick;
            break;
        }
        REQUIRE(state.canopy_open <= 1.0f);
    }
    REQUIRE(glide_tick >= 0);
    REQUIRE(state.canopy_open == Approx(1.0f));
    REQUIRE(state.phase == JcFlightPhase::Gliding);
    // glide_seconds accrues on ticks after the transition tick.
    auto glided = step_tick(player, state, world, config);
    REQUIRE(glided.has_value());
    REQUIRE(state.phase == JcFlightPhase::Gliding);
    REQUIRE(state.glide_seconds > 0.0f);
}

// --- Canopy glide: speeds, steering, brake ------------------------------------

TEST_CASE("parachute: gliding pulls descent to 11 m/s and forward speed to 19 m/s") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    JCPlayerState player = drop_state(120.0f); // 119.1 m AGL, under the trigger
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    state.auto_deploy = false;
    state.phase = JcFlightPhase::Gliding; // jump straight to the canopy phase
    state.phase_time = 0.0f;
    state.canopy_deployed = true;
    state.canopy_open = 1.0f;

    // Full forward input (+z world axis, yaw 0 -> forward is +z).
    JCInputFrame forward;
    forward.move_z = 127;
    for (int tick = 0; tick < 600; ++tick) {
        const auto result = jc_flight_step(player, state, forward, world, config, kDt);
        REQUIRE(result.has_value());
        REQUIRE(state.phase == JcFlightPhase::Gliding); // no ground under empty world
    }
    REQUIRE(player.velocity[1] == Approx(-config.canopy_descent).epsilon(1e-3f));
    REQUIRE(player.velocity[2] == Approx(config.canopy_forward).epsilon(1e-3f));
    REQUIRE_FALSE(state.braking);

    // Brake: full reverse input flips the descent to 5.5 and forward to 6.
    JCInputFrame brake;
    brake.move_z = -127;
    for (int tick = 0; tick < 600; ++tick) {
        const auto result = jc_flight_step(player, state, brake, world, config, kDt);
        REQUIRE(result.has_value());
    }
    REQUIRE(state.braking);
    REQUIRE(player.velocity[1] == Approx(-config.canopy_brake_descent).epsilon(1e-3f));
    REQUIRE(player.velocity[2] == Approx(-config.canopy_brake_forward).epsilon(1e-3f));
}

TEST_CASE("parachute: strafe input classifies the turn for clip selection") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    JCPlayerState player = drop_state(120.0f);
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    state.auto_deploy = false;
    state.phase = JcFlightPhase::Gliding;
    state.canopy_deployed = true;
    state.canopy_open = 1.0f;

    JCInputFrame right;
    right.move_x = 127; // yaw 0 -> right axis is +x
    auto result = jc_flight_step(player, state, right, world, config, kDt);
    REQUIRE(result.has_value());
    REQUIRE(state.turn == 1);

    JCInputFrame left;
    left.move_x = -127;
    result = jc_flight_step(player, state, left, world, config, kDt);
    REQUIRE(result.has_value());
    REQUIRE(state.turn == -1);

    const JCInputFrame neutral;
    result = jc_flight_step(player, state, neutral, world, config, kDt);
    REQUIRE(result.has_value());
    REQUIRE(state.turn == 0);
}

// --- Landing on terrain and water ----------------------------------------------

TEST_CASE("parachute: landing on terrain clamps the feet to the sampled height") {
    const TerrainHeightfield field = flat_field(256); // exactly 7.0 m
    JCCapsuleCollisionWorld collision;
    collision.set_terrain(&field);
    const JcFlightConfig config;
    JcFlightWorld world = world_over(&collision);
    world.has_water = true;
    world.water_level = 2.0f; // water below the terrain: terrain wins

    // Start 60 m up over the flat field; no auto-deploy, deploy manually.
    JCPlayerState player = drop_state(60.0f);
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    REQUIRE(jc_flight_deploy(state)); // straight to the canopy

    bool landed = false;
    for (int tick = 0; tick < 3000 && !landed; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        landed = result.value().landed;
    }
    REQUIRE(landed);
    REQUIRE(state.phase == JcFlightPhase::Landing);
    REQUIRE(state.landed);
    REQUIRE_FALSE(state.landed_on_water);
    REQUIRE(player.grounded);
    REQUIRE(player.velocity[1] == Approx(0.0f));
    // Feet clamped exactly onto the terrain height (7.0 m); centre = feet + 0.9.
    REQUIRE(state.landing_position[1] == Approx(7.0f).epsilon(1e-4f));
    REQUIRE(player.position[1] == Approx(7.9f).epsilon(1e-4f));
    REQUIRE(state.altitude_agl == Approx(0.0f));
    REQUIRE(state.ground_contacts == 1);

    // The landing pose lasts landing_seconds (0.833 s = 100 ticks), then
    // Grounded; the session resumes the on-foot controller after that.
    int grounded_tick = -1;
    for (int tick = 0; tick < 300; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        REQUIRE(player.grounded);
        REQUIRE(player.velocity[1] == Approx(0.0f));
        if (state.phase == JcFlightPhase::Grounded) {
            grounded_tick = tick;
            break;
        }
    }
    REQUIRE(grounded_tick >= 0);
    REQUIRE(state.landed); // the landing flag stays set for the handoff
}

TEST_CASE("parachute: landing on water reports landed_on_water") {
    const JcFlightConfig config;
    JcFlightWorld world; // no terrain: water is the only support
    world.has_water = true;
    world.water_level = 70.0f;

    JCPlayerState player = drop_state(200.0f);
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    REQUIRE(jc_flight_deploy(state));

    bool landed = false;
    for (int tick = 0; tick < 4000 && !landed; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        landed = result.value().landed;
    }
    REQUIRE(landed);
    REQUIRE(state.landed_on_water);
    REQUIRE(state.landing_position[1] == Approx(70.0f).epsilon(1e-4f));
    REQUIRE(player.position[1] == Approx(70.9f).epsilon(1e-4f));
}

TEST_CASE("parachute: water above the terrain lands on water (highest support wins)") {
    const TerrainHeightfield field = flat_field(512); // 14.0 m
    JCCapsuleCollisionWorld collision;
    collision.set_terrain(&field);
    const JcFlightConfig config;
    JcFlightWorld world = world_over(&collision);
    world.has_water = true;
    world.water_level = 70.0f; // water ABOVE the terrain here

    JCPlayerState player = drop_state(200.0f);
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    REQUIRE(jc_flight_deploy(state));

    // The first support sample is water (70 > 14); the player lands on water
    // even though terrain exists below it. Terrain-over-water precedence only
    // applies when the terrain is the higher support.
    bool landed = false;
    for (int tick = 0; tick < 4000 && !landed; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        landed = result.value().landed;
    }
    REQUIRE(landed);
    REQUIRE(state.landed_on_water);
    REQUIRE(state.landing_position[1] == Approx(70.0f).epsilon(1e-4f));
}

// --- Decoded-target guidance ----------------------------------------------------

TEST_CASE("parachute: a supplied landing target engages the guidance law") {
    const JcFlightConfig config;
    JcFlightWorld world = empty_world();
    world.has_landing_target = true;
    world.landing_target = {1000.0f, 0.0f, 0.0f}; // target +x, far enough that the
                                                  // guided glide never overshoots it

    // auto_deploy false keeps the freefall branch alive so the guided freefall
    // speed (30 m/s) is observable; the empty world never lands the player.
    JCPlayerState player = drop_state(120.0f);
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);

    auto first = step_tick(player, state, world, config);
    REQUIRE(first.has_value());
    REQUIRE(first.value().guided);
    REQUIRE(state.guided);
    for (int tick = 0; tick < 300; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        REQUIRE(state.phase == JcFlightPhase::Freefall);
    }
    // Guided freefall speed 30 along +x (accel 24 converges in 1.25 s).
    REQUIRE(player.velocity[0] == Approx(config.guidance_freefall_speed).epsilon(1e-2f));
    REQUIRE(player.velocity[2] == Approx(0.0f).epsilon(1e-3f));

    // Guided canopy: deploy and glide — the guidance canopy speed (19.5)
    // replaces the manual 19 while the target is supplied.
    REQUIRE(jc_flight_deploy(state));
    for (int tick = 0; tick < 600; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
        if (state.phase == JcFlightPhase::Gliding) {
            break;
        }
    }
    REQUIRE(state.phase == JcFlightPhase::Gliding);
    for (int tick = 0; tick < 600; ++tick) {
        const auto result = step_tick(player, state, world, config);
        REQUIRE(result.has_value());
    }
    REQUIRE(player.velocity[0] == Approx(config.guidance_canopy_forward).epsilon(1e-2f));
    REQUIRE(player.velocity[2] == Approx(0.0f).epsilon(1e-3f));
    REQUIRE(player.velocity[1] == Approx(-config.canopy_descent).epsilon(1e-3f));

    // No target supplied: the manual speeds apply, no guidance flag.
    const JcFlightWorld plain = empty_world();
    JCPlayerState manual_player = drop_state(120.0f);
    JcFlightState manual_state;
    jc_flight_start_freefall(manual_player, manual_state, manual_player.position, false);
    JCInputFrame forward;
    forward.move_z = 127;
    auto plain_result = jc_flight_step(manual_player, manual_state, forward, plain, config, kDt);
    REQUIRE(plain_result.has_value());
    REQUIRE_FALSE(plain_result.value().guided);
    REQUIRE_FALSE(manual_state.guided);
    // Unguided freefall steer target is 28 along +z.
    for (int tick = 0; tick < 300; ++tick) {
        const auto result =
            jc_flight_step(manual_player, manual_state, forward, plain, config, kDt);
        REQUIRE(result.has_value());
    }
    REQUIRE(manual_player.velocity[2] == Approx(config.freefall_steer_speed).epsilon(1e-2f));
}

// --- Rejection before mutation, dt rules ----------------------------------------

TEST_CASE("parachute: non-finite inputs are rejected and mutate nothing") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    const JCInputFrame input;
    const auto nan = std::numeric_limits<float>::quiet_NaN();

    // Non-finite player position.
    {
        JCPlayerState player = drop_state();
        player.position[0] = nan;
        JcFlightState state;
        jc_flight_start_freefall(player, state, {0.0f, 500.0f, 0.0f}, false);
        player.position[0] = nan;
        const auto result = jc_flight_step(player, state, input, world, config, kDt);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::invalid_argument);
        REQUIRE(result.error().source == "parachute");
        REQUIRE(state.steps == 0); // nothing mutated
        REQUIRE(state.air_time == Approx(0.0f));
    }
    // Non-finite velocity.
    {
        JCPlayerState player = drop_state();
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, false);
        player.velocity[1] = nan;
        const auto result = jc_flight_step(player, state, input, world, config, kDt);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(state.steps == 0);
    }
    // Non-finite dt.
    {
        JCPlayerState player = drop_state();
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, false);
        for (const float bad : {nan, std::numeric_limits<float>::infinity()}) {
            const auto result = jc_flight_step(player, state, input, world, config, bad);
            REQUIRE_FALSE(result.has_value());
            REQUIRE(result.error().code == JCErrorCode::invalid_argument);
            REQUIRE(state.steps == 0);
        }
    }
    // Non-finite config.
    {
        JCPlayerState player = drop_state();
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, false);
        JcFlightConfig broken = config;
        broken.gravity = nan;
        const auto result = jc_flight_step(player, state, input, world, broken, kDt);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(state.steps == 0);
    }
    // Non-finite water level.
    {
        JCPlayerState player = drop_state();
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, false);
        JcFlightWorld wet = world;
        wet.has_water = true;
        wet.water_level = nan;
        const auto result = jc_flight_step(player, state, input, wet, config, kDt);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(state.steps == 0);
    }
    // Non-finite landing target.
    {
        JCPlayerState player = drop_state();
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, false);
        JcFlightWorld targeted = world;
        targeted.has_landing_target = true;
        targeted.landing_target[2] = nan;
        const auto result = jc_flight_step(player, state, input, targeted, config, kDt);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(state.steps == 0);
    }
}

TEST_CASE("parachute: dt rules — negative clamps to 0, cap at 0.25, Grounded no-op") {
    const JcFlightConfig config;
    const JcFlightWorld world = empty_world();
    const JCInputFrame input;

    // Negative dt: clamped to 0, the step is a no-op (no counters move).
    {
        JCPlayerState player = drop_state();
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, false);
        const auto result = jc_flight_step(player, state, input, world, config, -5.0f);
        REQUIRE(result.has_value());
        REQUIRE_FALSE(result.value().landed);
        REQUIRE(state.steps == 0);
        REQUIRE(state.air_time == Approx(0.0f));
    }
    // dt capped at kJcFlightMaxDt: a 1 s step behaves like 0.25 s.
    {
        JCPlayerState a = drop_state();
        JcFlightState sa;
        jc_flight_start_freefall(a, sa, a.position, false);
        const auto capped = jc_flight_step(a, sa, input, world, config, 1.0f);
        REQUIRE(capped.has_value());
        REQUIRE(sa.air_time == Approx(kJcFlightMaxDt).epsilon(1e-6f));

        JCPlayerState b = drop_state();
        JcFlightState sb;
        jc_flight_start_freefall(b, sb, b.position, false);
        const auto exact = jc_flight_step(b, sb, input, world, config, kJcFlightMaxDt);
        REQUIRE(exact.has_value());
        REQUIRE(a.position == b.position);
        REQUIRE(a.velocity == b.velocity);
        REQUIRE(jc_flight_state_hash(sa) == jc_flight_state_hash(sb));
    }
    // Grounded: the step is a pure no-op.
    {
        JCPlayerState player = drop_state();
        JcFlightState state; // Grounded by default
        const auto result = jc_flight_step(player, state, input, world, config, kDt);
        REQUIRE(result.has_value());
        REQUIRE(state.steps == 0);
        REQUIRE(state.air_time == Approx(0.0f));
        REQUIRE(player.position[1] == Approx(500.0f));
    }
}

// --- Determinism: state equality and the canonical hash -------------------------

TEST_CASE("parachute: identical inputs produce identical states and hashes") {
    const TerrainHeightfield field = flat_field(256);
    JCCapsuleCollisionWorld collision;
    collision.set_terrain(&field);
    const JcFlightConfig config;
    JcFlightWorld world = world_over(&collision);
    world.has_water = true;
    world.water_level = 2.0f;
    world.has_landing_target = true;
    world.landing_target = {20.0f, 7.0f, 10.0f};

    const auto run = [&]() {
        JCPlayerState player = drop_state(60.0f); // 59.1 m AGL: lands well inside 1500 ticks
        JcFlightState state;
        jc_flight_start_freefall(player, state, player.position, true);
        for (int tick = 0; tick < 1500; ++tick) {
            JCInputFrame input;
            input.move_z = 60; // mild forward drift
            const auto result = jc_flight_step(player, state, input, world, config, kDt);
            REQUIRE(result.has_value());
            if (state.phase == JcFlightPhase::Grounded) {
                break;
            }
        }
        return std::pair<JCPlayerState, JcFlightState>{player, state};
    };

    const auto a = run();
    const auto b = run();
    REQUIRE(a.first.position == b.first.position);
    REQUIRE(a.first.velocity == b.first.velocity);
    REQUIRE(jc_flight_state_equal(a.second, b.second));
    REQUIRE(jc_flight_state_hash(a.second) == jc_flight_state_hash(b.second));
    REQUIRE(a.second.phase == JcFlightPhase::Grounded);
    REQUIRE(a.second.landed);
    REQUIRE_FALSE(a.second.landed_on_water); // terrain 7.0 m beats water 2.0 m
}

TEST_CASE("parachute: the hash separates states that differ in any field") {
    JcFlightState base;
    JCPlayerState player = drop_state();
    jc_flight_start_freefall(player, base, player.position, true);
    const std::uint64_t base_hash = jc_flight_state_hash(base);

    auto mutated = base;
    mutated.yaw += 0.001f;
    REQUIRE(jc_flight_state_hash(mutated) != base_hash);

    mutated = base;
    mutated.steps += 1;
    REQUIRE(jc_flight_state_hash(mutated) != base_hash);

    mutated = base;
    mutated.landing_position[0] += 0.001f;
    REQUIRE(jc_flight_state_hash(mutated) != base_hash);

    mutated = base;
    mutated.guided = true;
    REQUIRE(jc_flight_state_hash(mutated) != base_hash);

    // Equality mirrors the hash: same content -> equal, any drift -> not.
    JcFlightState copy = base;
    REQUIRE(jc_flight_state_equal(base, copy));
    copy.pitch = 0.5f;
    REQUIRE_FALSE(jc_flight_state_equal(base, copy));
}

// --- Edge: positions outside the terrain span -----------------------------------

TEST_CASE("parachute: outside the terrain span the flight falls on altitude only") {
    const TerrainHeightfield field = flat_field(256); // valid x/z span [-16384, 16320]
    JCCapsuleCollisionWorld collision;
    collision.set_terrain(&field);
    const JcFlightConfig config;
    const JcFlightWorld world = world_over(&collision);

    // 20000 m is outside the span: the bilinear sample has no value, so no
    // support exists and the altitude is the feet reference itself. No crash,
    // no landing — the caller (session) keeps the player in bounds.
    JCPlayerState player;
    player.position = {20000.0f, 500.0f, 0.0f};
    JcFlightState state;
    jc_flight_start_freefall(player, state, player.position, false);
    const auto result = step_tick(player, state, world, config);
    REQUIRE(result.has_value());
    REQUIRE_FALSE(result.value().landed);
    REQUIRE(state.phase == JcFlightPhase::Freefall);
    REQUIRE(state.altitude_agl == Approx(499.1f).epsilon(1e-3f));
}
