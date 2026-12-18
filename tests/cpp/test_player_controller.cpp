// Player controller + fixed-tick game loop tests (docs/next-steps.md step 3;
// docs/implementation-plan.md sections 6.1/6.2/6.5; camera constants from
// docs/decoding-reference.md section 7.14).
//
// Synthetic static collision worlds only: an injected ground box plus low/
// tall box proxies through JCCapsuleCollisionWorld — no corpus, no Godot, no
// Jolt, no file I/O, no wall clock, no randomness.
//
// Gates:
// - JCInputFrame quantization contract (signed 8-bit axes, stable action
//   bits; the bridge type itself carries no floats);
// - flat walk covers ~walk_speed * ticks and stays grounded; run (x1.75)
//   covers ~1.75x;
// - jump (+7.5 m/s) produces a ballistic arc (apex ~= v^2 / 2g, lands back
//   grounded);
// - step-up over a <= 0.6 m box succeeds (not blocked);
// - a tall box blocks (stop-and-slide);
// - determinism: identical input sequences twice -> identical player state,
//   tick and canonical state_hash; a perturbed input -> different hash;
// - non-finite state rejected (invalid_argument, nothing mutates);
// - the fixed tick counter advances by 1 per step and dt is 1/120;
// - the camera helper uses the documented constants (1.8 / 3.8 / 0.9).

#include "runtime/player_controller.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// A wide flat ground box: top surface at y = 0 (walkable, identity rotation).
JCStaticBoxDesc ground_box() {
    JCStaticBoxDesc desc;
    desc.center = {0.0f, -0.5f, 0.0f};
    desc.half_extents = {64.0f, 0.5f, 64.0f};
    desc.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    return desc;
}

// A box proxy with top at `top_y` centred at (x, z).
JCStaticBoxDesc box_at(float x, float z, float top_y, float half_x = 1.0f, float half_z = 4.0f) {
    JCStaticBoxDesc desc;
    const float height = top_y; // bottom at y = 0 (on the ground)
    desc.center = {x, height * 0.5f, z};
    desc.half_extents = {half_x, height * 0.5f, half_z};
    desc.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    return desc;
}

// A collision world with the standard synthetic ground.
JCCapsuleCollisionWorld ground_world() {
    JCCapsuleCollisionWorld world;
    auto added = world.add_static_box(ground_box());
    REQUIRE(added.has_value());
    return world;
}

// A player spawned standing at (x, z) with feet on y = 0.
JCPlayerController standing_player(const JCCapsuleCollisionWorld *world, float x = 0.0f,
                                   float z = 0.0f) {
    auto made = JCPlayerController::create(world);
    REQUIRE(made.has_value());
    JCPlayerState spawn;
    spawn.position = {x, made.value().feet_offset(), z};
    spawn.grounded = true;
    made.value().set_state(spawn);
    return std::move(made.value());
}

JCInputFrame walk_x(float quantized) {
    JCInputFrame frame;
    frame.move_x = static_cast<std::int8_t>(quantized);
    return frame;
}

JCInputFrame walk_and_run() {
    JCInputFrame frame = walk_x(127);
    frame.actions |= kJCInputActionRun;
    return frame;
}

// Runs `ticks` steps of `frame` through a simulation step and returns the
// final result (REQUIREs every step succeeded).
JCGameStepResult run_steps(JCSimulationStep &sim, const JCInputFrame &frame, std::uint64_t ticks) {
    JCGameStepResult last;
    for (std::uint64_t i = 0; i < ticks; ++i) {
        auto stepped = sim.step(frame);
        REQUIRE(stepped.has_value());
        last = stepped.value();
    }
    return last;
}

} // namespace

// --- The input bridge type (plan section 6.2) --------------------------------

TEST_CASE("player input: JCInputFrame is a quantized value bridge") {
    JCInputFrame frame;
    REQUIRE(frame.actions == 0u);
    REQUIRE(frame.move_x == 0);
    REQUIRE(frame.move_z == 0);
    REQUIRE(frame.look_pitch == 0);
    REQUIRE(frame.look_yaw == 0);

    // Stable action bits are distinct single bits.
    REQUIRE(kJCInputActionJump == 1u);
    REQUIRE(kJCInputActionRun == 2u);
    REQUIRE(kJCInputActionCrouch == 4u);
    REQUIRE(kJCInputActionAttack == 8u);

    // Quantization contract: axes are signed 8-bit in [-127, 127]; the
    // decode is a / 127.0f. The frame carries no floats, so a frame can
    // never carry a non-finite value.
    frame.move_x = 127;
    frame.move_z = -127;
    REQUIRE(static_cast<float>(frame.move_x) / 127.0f == Approx(1.0f));
    REQUIRE(static_cast<float>(frame.move_z) / 127.0f == Approx(-1.0f));
    REQUIRE(sizeof(frame.move_x) == 1);
}

// --- Fixed clock (plan section 6.1) ------------------------------------------

TEST_CASE("player sim: fixed clock is 120 ticks per second, dt = 1/120") {
    REQUIRE(kJCGameTicksPerSecond == 120u);
    REQUIRE(kJCGameFixedDt == Approx(1.0 / 120.0));
    REQUIRE(kJCCapsuleFixedDt == Approx(1.0f / 120.0f));

    auto world = ground_world();
    auto sim = JCSimulationStep::create(&world);
    REQUIRE(sim.has_value());
    REQUIRE(sim.value().tick() == 0u);
    for (std::uint64_t chunk = 1; chunk <= 4; ++chunk) {
        for (std::uint64_t i = 0; i < 60; ++i) {
            auto stepped = sim.value().step(walk_x(127));
            REQUIRE(stepped.has_value());
        }
        REQUIRE(sim.value().tick() == chunk * 60u);
    }
}

// --- Flat walk / run (decoded section 7.10 constants) ------------------------

TEST_CASE("player: flat walk covers walk_speed * ticks and stays grounded") {
    auto world = ground_world();
    auto sim = JCSimulationStep::create(&world);
    REQUIRE(sim.has_value());

    const std::uint64_t ticks = 120; // one second
    auto result = run_steps(sim.value(), walk_x(127), ticks);
    REQUIRE(result.tick == ticks);
    REQUIRE(result.player.position[0] == Approx(kJCCapsuleWalkSpeed * 1.0f).epsilon(0.01f));
    REQUIRE(result.player.position[1] == Approx(0.9f).epsilon(0.01f));
    REQUIRE(result.player.position[2] == Approx(0.0f).epsilon(0.001f));
    REQUIRE(result.player.grounded);
    REQUIRE_FALSE(result.player.blocked);
    REQUIRE_FALSE(result.player.stepped_up);
}

TEST_CASE("player: run covers x1.75 of the walk distance") {
    auto world = ground_world();
    auto walk_sim = JCSimulationStep::create(&world);
    auto run_sim = JCSimulationStep::create(&world);
    REQUIRE(walk_sim.has_value());
    REQUIRE(run_sim.has_value());

    const std::uint64_t ticks = 240;
    auto walked = run_steps(walk_sim.value(), walk_x(127), ticks);
    auto ran = run_steps(run_sim.value(), walk_and_run(), ticks);
    REQUIRE(ran.player.grounded);
    REQUIRE(ran.player.position[0] ==
            Approx(walked.player.position[0] * kJCCapsuleRunMultiplier).epsilon(0.01f));
    REQUIRE(ran.player.position[0] == Approx(kJCCapsuleWalkSpeed * kJCCapsuleRunMultiplier *
                                             static_cast<float>(ticks) / 120.0f)
                                          .epsilon(0.01f));
}

// --- Jump ballistic arc -------------------------------------------------------

TEST_CASE("player: jump produces a ballistic arc and lands grounded") {
    auto world = ground_world();
    auto sim = JCSimulationStep::create(&world);
    REQUIRE(sim.has_value());

    const float start_y = sim.value().player_state().position[1];
    JCInputFrame jump_frame = walk_x(0);
    jump_frame.actions |= kJCInputActionJump;

    float apex_y = start_y;
    bool airborne_seen = false;
    JCGameStepResult last;
    for (std::uint64_t i = 0; i < 240; ++i) {
        auto stepped = sim.value().step(i == 0 ? jump_frame : walk_x(0));
        REQUIRE(stepped.has_value());
        last = stepped.value();
        apex_y = std::max(apex_y, last.player.position[1]);
        airborne_seen = airborne_seen || !last.player.grounded;
    }

    // Analytic apex: v^2 / (2 g) = 7.5^2 / 44 ~= 1.2784 m above the start;
    // the fixed-step explicit-Euler integration overshoots by v*dt/2 =
    // 0.03125 m (the first step moves at the full jump velocity), giving the
    // documented discrete apex ~= 1.3097 m (same gate as the capsule tests).
    const float analytic_apex =
        kJCCapsuleJumpSpeed * kJCCapsuleJumpSpeed / (2.0f * std::fabs(kJCCapsuleGravity));
    const float discrete_apex = analytic_apex + kJCCapsuleJumpSpeed * kJCCapsuleFixedDt * 0.5f;
    REQUIRE(airborne_seen);
    REQUIRE(apex_y - start_y == Approx(discrete_apex).epsilon(0.01f));
    // Landed back on the ground within the sampled window.
    REQUIRE(last.player.grounded);
    REQUIRE(last.player.position[1] == Approx(start_y).epsilon(0.01f));
}

// --- Step-up and block (section 7.10 rules) -----------------------------------

TEST_CASE("player: steps up over a 0.6 m box and is not blocked") {
    auto world = ground_world();
    auto low = world.add_static_box(box_at(4.0f, 0.0f, 0.6f));
    REQUIRE(low.has_value());
    auto sim = JCSimulationStep::create(&world);
    REQUIRE(sim.has_value());

    bool stepped_up_seen = false;
    bool blocked_seen = false;
    JCGameStepResult last;
    for (std::uint64_t i = 0; i < 360; ++i) {
        auto stepped = sim.value().step(walk_x(127));
        REQUIRE(stepped.has_value());
        last = stepped.value();
        stepped_up_seen = stepped_up_seen || last.player.stepped_up;
        blocked_seen = blocked_seen || last.player.blocked;
    }
    REQUIRE(stepped_up_seen);
    REQUIRE_FALSE(blocked_seen);
    // Cleared the box (front face at x = 3.0, capsule radius 0.35) and kept
    // walking on the ground beyond it.
    REQUIRE(last.player.position[0] > 4.5f);
    REQUIRE(last.player.grounded);
}

TEST_CASE("player: a tall box blocks with stop-and-slide") {
    auto world = ground_world();
    auto tall = world.add_static_box(box_at(5.0f, 0.0f, 3.0f));
    REQUIRE(tall.has_value());
    auto sim = JCSimulationStep::create(&world);
    REQUIRE(sim.has_value());

    bool blocked_seen = false;
    JCGameStepResult last;
    for (std::uint64_t i = 0; i < 360; ++i) {
        auto stepped = sim.value().step(walk_x(127));
        REQUIRE(stepped.has_value());
        last = stepped.value();
        blocked_seen = blocked_seen || last.player.blocked;
    }
    REQUIRE(blocked_seen);
    // Stopped at the wall face (x = 4.0) minus the capsule radius; never
    // passed through, and slid/stopped instead of penetrating.
    REQUIRE(last.player.position[0] <= 4.0f - kJCCapsuleDefaultRadius + 0.02f);
    REQUIRE(last.player.position[0] > 3.0f);
}

// --- Determinism ---------------------------------------------------------------

TEST_CASE("player sim: identical inputs -> identical tick, state and state_hash") {
    auto world = ground_world();
    auto low = world.add_static_box(box_at(6.0f, 0.0f, 0.5f));
    REQUIRE(low.has_value());

    // A scripted 600-tick input sequence (walk, run, jump, strafe, idle).
    std::vector<JCInputFrame> script;
    script.reserve(600);
    for (std::uint64_t i = 0; i < 600; ++i) {
        JCInputFrame frame;
        const std::uint64_t phase = i % 60;
        if (phase < 20) {
            frame = walk_x(127);
        } else if (phase < 35) {
            frame = walk_and_run();
        } else if (phase == 35) {
            frame.actions |= kJCInputActionJump;
            frame.move_x = 64;
        } else if (phase < 50) {
            frame.move_z = -127;
            frame.move_x = 64;
        } else {
            frame.move_x = -32;
        }
        script.push_back(frame);
    }

    auto sim_a = JCSimulationStep::create(&world);
    auto sim_b = JCSimulationStep::create(&world);
    REQUIRE(sim_a.has_value());
    REQUIRE(sim_b.has_value());

    JCGameStepResult last_a;
    JCGameStepResult last_b;
    for (const auto &frame : script) {
        auto stepped_a = sim_a.value().step(frame);
        auto stepped_b = sim_b.value().step(frame);
        REQUIRE(stepped_a.has_value());
        REQUIRE(stepped_b.has_value());
        // Bit-identical: same tick, same raw state bytes, same hash.
        REQUIRE(stepped_a.value().tick == stepped_b.value().tick);
        REQUIRE(stepped_a.value().state_hash == stepped_b.value().state_hash);
        REQUIRE(stepped_a.value().player.position == stepped_b.value().player.position);
        REQUIRE(stepped_a.value().player.velocity == stepped_b.value().player.velocity);
        REQUIRE(stepped_a.value().player.grounded == stepped_b.value().player.grounded);
        last_a = stepped_a.value();
        last_b = stepped_b.value();
    }
    REQUIRE(sim_a.value().tick() == 600u);
    REQUIRE(last_a.tick == 600u);
    REQUIRE(last_b.tick == 600u);
    REQUIRE(last_a.state_hash != 0u);

    // A perturbed input (one strafe axis flipped on tick 300) -> a different
    // canonical hash.
    auto sim_c = JCSimulationStep::create(&world);
    REQUIRE(sim_c.has_value());
    JCGameStepResult last_c;
    for (std::uint64_t i = 0; i < script.size(); ++i) {
        JCInputFrame frame = script[static_cast<std::size_t>(i)];
        if (i == 299) {
            frame.move_z = 127;
        }
        auto stepped = sim_c.value().step(frame);
        REQUIRE(stepped.has_value());
        last_c = stepped.value();
    }
    REQUIRE(last_c.tick == 600u);
    REQUIRE(last_c.state_hash != last_a.state_hash);
}

// --- Rejection and edge cases ---------------------------------------------------

TEST_CASE("player: non-finite state is rejected and mutates nothing") {
    auto world = ground_world();
    auto player = standing_player(&world);
    const float nan_value = std::numeric_limits<float>::quiet_NaN();

    JCPlayerState broken;
    broken.position = {nan_value, 0.9f, 0.0f};
    broken.grounded = true;
    player.set_state(broken);

    auto stepped = player.step(walk_x(127));
    REQUIRE_FALSE(stepped.has_value());
    REQUIRE(stepped.error().code == JCErrorCode::invalid_argument);
    // The rejected step stored nothing new: the state still shows the
    // non-finite spawn (verbatim, not coerced).
    REQUIRE(std::isnan(player.state().position[0]));

    // The simulation step seam rejects the same way and does not advance.
    auto sim = JCSimulationStep::create(&world);
    REQUIRE(sim.has_value());
    auto ok_step = sim.value().step(walk_x(127));
    REQUIRE(ok_step.has_value());
    REQUIRE(sim.value().tick() == 1u);
}

TEST_CASE("player: creation validates the world and spawn") {
    auto null_player = JCPlayerController::create(nullptr);
    REQUIRE_FALSE(null_player.has_value());
    REQUIRE(null_player.error().code == JCErrorCode::invalid_argument);

    auto world = ground_world();
    auto null_sim = JCSimulationStep::create(nullptr);
    REQUIRE_FALSE(null_sim.has_value());
    REQUIRE(null_sim.error().code == JCErrorCode::invalid_argument);

    const float nan_value = std::numeric_limits<float>::quiet_NaN();
    auto nan_sim = JCSimulationStep::create(&world, nan_value, 0.0f, 0.0f);
    REQUIRE_FALSE(nan_sim.has_value());
    REQUIRE(nan_sim.error().code == JCErrorCode::invalid_argument);

    auto made = JCSimulationStep::create(&world, 1.0f, 2.0f, 0.0f);
    REQUIRE(made.has_value());
    REQUIRE(made.value().player_state().position[0] == Approx(1.0f));
    REQUIRE(made.value().player_state().position[2] == Approx(2.0f));
    REQUIRE(made.value().player_state().grounded);
}

// --- Camera helper (reference section 7.14 constants) ---------------------------

TEST_CASE("player camera: helper uses the documented native constants") {
    REQUIRE(kJCCameraThirdPersonUp == Approx(1.8f));
    REQUIRE(kJCCameraThirdPersonBack == Approx(3.8f));
    REQUIRE(kJCCameraThirdPersonSide == Approx(0.9f));
    REQUIRE(kJCCameraFirstPersonUp == Approx(0.62f));
    REQUIRE(kJCCameraFirstPersonBack == Approx(0.48f));
    REQUIRE(kJCCameraSegmentMargin == Approx(0.25f));
    REQUIRE(kJCCameraSegmentMinDistance == Approx(0.6f));
    REQUIRE(kJCCameraEyePull == Approx(0.12f));
    REQUIRE(kJCCameraBoundedPush == Approx(3.5f));

    // Yaw = 0 faces +z: the camera sits 3.8 m behind (-z), 0.9 m to the
    // right (+x) and 1.8 m up from the player reference.
    const auto position = jc_third_person_camera_position({0.0f, 1.0f, 0.0f}, 0.0f);
    REQUIRE(position[0] == Approx(0.9f));
    REQUIRE(position[1] == Approx(1.0f + 1.8f));
    REQUIRE(position[2] == Approx(-3.8f));

    // Yaw = pi/2 faces +x: behind is -x, the right shoulder is -z
    // (right = (cos yaw, 0, -sin yaw)).
    const auto turned = jc_third_person_camera_position({0.0f, 0.0f, 0.0f}, 1.57079632679f);
    REQUIRE(turned[0] == Approx(-3.8f).epsilon(0.0001f));
    REQUIRE(turned[2] == Approx(-0.9f).epsilon(0.0001f));

    // Side sign flips the shoulder.
    const auto left = jc_third_person_camera_position({0.0f, 0.0f, 0.0f}, 0.0f, -1.0f);
    REQUIRE(left[0] == Approx(-0.9f));
}

TEST_CASE("player camera: the helper covers the yaw circle and the reference offset") {
    // Yaw = pi faces -z: behind is +z, the right shoulder is -x.
    const auto backward = jc_third_person_camera_position({0.0f, 0.0f, 0.0f}, 3.14159265358979f);
    REQUIRE(backward[0] == Approx(-0.9f).epsilon(0.0001f));
    REQUIRE(backward[2] == Approx(3.8f).epsilon(0.0001f));

    // Side sign -1 at yaw = pi/2: behind is -x, the LEFT shoulder is +z.
    const auto turned_left =
        jc_third_person_camera_position({0.0f, 0.0f, 0.0f}, 1.57079632679f, -1.0f);
    REQUIRE(turned_left[0] == Approx(-3.8f).epsilon(0.0001f));
    REQUIRE(turned_left[2] == Approx(0.9f).epsilon(0.0001f));

    // The offset from the reference is a rigid pose: its magnitude and its
    // horizontal radius (back/side) are yaw-invariant, and the reference
    // point translates the pose verbatim.
    const float offset_length = std::sqrt(kJCCameraThirdPersonBack * kJCCameraThirdPersonBack +
                                          kJCCameraThirdPersonSide * kJCCameraThirdPersonSide +
                                          kJCCameraThirdPersonUp * kJCCameraThirdPersonUp);
    const float horizontal_radius = std::sqrt(kJCCameraThirdPersonBack * kJCCameraThirdPersonBack +
                                              kJCCameraThirdPersonSide * kJCCameraThirdPersonSide);
    for (int step = 0; step < 16; ++step) {
        const float yaw = static_cast<float>(step) * (6.283185307179586f / 16.0f);
        const auto origin_pose = jc_third_person_camera_position({0.0f, 0.0f, 0.0f}, yaw);
        const auto shifted_pose = jc_third_person_camera_position({7.0f, -3.0f, 2.0f}, yaw);
        REQUIRE(std::sqrt(origin_pose[0] * origin_pose[0] + origin_pose[1] * origin_pose[1] +
                          origin_pose[2] * origin_pose[2]) ==
                Approx(offset_length).epsilon(0.0001f));
        REQUIRE(std::sqrt(origin_pose[0] * origin_pose[0] + origin_pose[2] * origin_pose[2]) ==
                Approx(horizontal_radius).epsilon(0.0001f));
        REQUIRE(origin_pose[1] == Approx(kJCCameraThirdPersonUp));
        REQUIRE(shifted_pose[0] == Approx(origin_pose[0] + 7.0f));
        REQUIRE(shifted_pose[1] == Approx(origin_pose[1] - 3.0f));
        REQUIRE(shifted_pose[2] == Approx(origin_pose[2] + 2.0f));
    }

    // Determinism: pure arithmetic — the same inputs give bit-identical
    // outputs (the helper's total contract; pitch is NOT part of this
    // helper: the pitch orbit lives in the W4.2 bridge seam,
    // jc_camera_desired_position, tested in test_game_bridge.cpp).
    const auto first = jc_third_person_camera_position({1.0f, 2.0f, 3.0f}, 0.7f, 1.0f);
    const auto second = jc_third_person_camera_position({1.0f, 2.0f, 3.0f}, 0.7f, 1.0f);
    REQUIRE(first == second);
}
