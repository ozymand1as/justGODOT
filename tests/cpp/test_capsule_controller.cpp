// Capsule controller tests (M8 stage 3): headless deterministic gates over
// the kinematic capsule controller (docs/implementation-plan.md sections
// 6.5/7.2/10, milestone M8; docs/decoding-reference.md section 7.10).
//
// Synthetic scenes only: a synthetic GlobalHeights heightfield built in
// memory (the kReworkU16 scale model maps sample 256 to exactly 7.0 m and
// sample 0 to exactly 0.0 m) plus injected static box/OBB proxies. No
// corpus, no Godot, no Jolt, no file I/O.
//
// Gates (plan sections 6.5/7.2/10, reference section 7.10):
// - the decoded constants (radius 0.35, height 1.8, half-height 0.55,
//   dt 1/120, speed 6.5, run x1.75, gravity -22, jump +7.5, step 0.6,
//   snap 2.0);
// - flat-ground walk distance and groundedness; run speed scaling;
// - step-up onto a flat top within 0.6 m (not blocked);
// - tilted boxes block but are not walkable; walkable OBBs support;
// - snap-down after leaving a ledge (within 2.0 m, re-grounded);
// - jump ballistic arc (discrete apex/landing, gravity -22);
// - wall stop-and-slide (into-normal velocity removed);
// - determinism: identical inputs -> bit-identical trajectories (canonical
//   FNV-1a hash over the raw state bytes, run twice);
// - rejection/edge: NaN direction, non-finite state, zero-length move,
//   capsule inside geometry (documented escape), out-of-terrain-span,
//   invalid box descriptions, pool cap.

#include "physics/capsule_controller.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// Builds a flat synthetic heightfield: every u16 sample set to `sample`,
// the Physics slot switched to kReworkU16 (sample/256*7.0). Sample 256 ->
// exactly 7.0 m, sample 0 -> exactly 0.0 m. Built directly (the struct is
// public); no archive involved.
TerrainHeightfield flat_field(std::uint16_t sample) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    field.sources.set_model(TerrainSourceSlot::Physics, TerrainHeightModel::kReworkU16);
    return field;
}

// A quaternion rotating `degrees` about the x axis (x, y, z, w).
std::array<float, 4> quat_x(float degrees) {
    const float radians = degrees * 3.14159265358979323846f / 180.0f;
    return {std::sin(radians * 0.5f), 0.0f, 0.0f, std::cos(radians * 0.5f)};
}

// A quaternion rotating `degrees` about the z axis (x, y, z, w).
std::array<float, 4> quat_z(float degrees) {
    const float radians = degrees * 3.14159265358979323846f / 180.0f;
    return {0.0f, 0.0f, std::sin(radians * 0.5f), std::cos(radians * 0.5f)};
}

JCStaticBoxDesc make_box(std::array<float, 3> center, std::array<float, 3> half,
                         std::array<float, 4> rotation = {0.0f, 0.0f, 0.0f, 1.0f}) {
    JCStaticBoxDesc desc;
    desc.center = center;
    desc.half_extents = half;
    desc.rotation = rotation;
    return desc;
}

// Spawns a controller with its feet at `feet_y` at (x, z); `grounded` sets
// the initial support flag (true for standing spawns, false for drops).
JCCapsuleController make_controller(const JCCapsuleCollisionWorld *world, float x, float z,
                                    float feet_y, bool grounded = true) {
    auto made = JCCapsuleController::create(world);
    REQUIRE(made.has_value());
    JCCapsuleState state;
    state.position = {x, feet_y + made.value().feet_offset(), z};
    state.grounded = grounded;
    made.value().set_state(state);
    return std::move(made.value());
}

// Canonical FNV-1a 64 hash over the raw state bytes (position + velocity +
// grounded), the diagnosable canonical state hash of plan section 9.3's
// spirit, scoped to this stage.
std::uint64_t hash_state(const JCCapsuleState &state) {
    std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a 64 offset basis
    const auto feed = [&hash](const void *data, std::size_t size) {
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        for (std::size_t i = 0; i < size; ++i) {
            hash ^= bytes[i];
            hash *= 0x100000001b3ull; // FNV-1a 64 prime
        }
    };
    feed(state.position.data(), state.position.size() * sizeof(float));
    feed(state.velocity.data(), state.velocity.size() * sizeof(float));
    const unsigned char grounded = state.grounded ? 1u : 0u;
    feed(&grounded, sizeof(grounded));
    return hash;
}

JCCapsuleInput walk_x(float sign) {
    JCCapsuleInput input;
    input.desired_direction = {sign, 0.0f, 0.0f};
    return input;
}

} // namespace

// --- Decoded constants (reference section 7.10) --------------------------------

TEST_CASE("capsule: constants match the decoded controller parameters") {
    REQUIRE(kJCCapsuleDefaultRadius == 0.35f);
    REQUIRE(kJCCapsuleDefaultHeight == 1.8f);
    REQUIRE(kJCCapsuleFixedDt == 1.0f / 120.0f);
    REQUIRE(kJCCapsuleWalkSpeed == 6.5f);
    REQUIRE(kJCCapsuleRunMultiplier == 1.75f);
    REQUIRE(kJCCapsuleGravity == -22.0f);
    REQUIRE(kJCCapsuleJumpSpeed == 7.5f);
    REQUIRE(kJCCapsuleStepUpHeight == 0.6f);
    REQUIRE(kJCCapsuleSnapDownDistance == 2.0f);
    REQUIRE(kJCCapsuleMaxHorizontalIterations == 4);
    REQUIRE(kJCCapsuleTernarySearchIterations == 48);

    // The section 7.10 default: max(0.01, height/2 - radius) = 0.55 m.
    REQUIRE(jc_capsule_cylinder_half_height(1.8f, 0.35f) == Approx(0.55f));
    // The documented clamp for degenerate heights.
    REQUIRE(jc_capsule_cylinder_half_height(0.8f, 0.35f) == Approx(0.05f));
    REQUIRE(jc_capsule_cylinder_half_height(0.7f, 0.35f) == Approx(0.01f));

    JCCapsuleCollisionWorld world;
    auto made = JCCapsuleController::create(&world);
    REQUIRE(made.has_value());
    REQUIRE(made.value().radius() == Approx(0.35f));
    REQUIRE(made.value().height() == Approx(1.8f));
    REQUIRE(made.value().cylinder_half_height() == Approx(0.55f));
    REQUIRE(made.value().feet_offset() == Approx(0.9f));
}

// --- Flat-ground walk and run (terrain through jc_terrain_sample_bilinear) ----

TEST_CASE("capsule: flat-ground walk covers 6.5 m per second and stays grounded") {
    const TerrainHeightfield field = flat_field(256); // exactly 7.0 m
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);
    REQUIRE(world.terrain_slot() == TerrainSourceSlot::Physics);

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 7.0f);
    for (int tick = 0; tick < 120; ++tick) {
        auto result = controller.step(walk_x(1.0f));
        REQUIRE(result.has_value());
        REQUIRE(result.value().state.grounded);
        REQUIRE_FALSE(result.value().stepped_up);
        REQUIRE_FALSE(result.value().blocked);
        REQUIRE(result.value().state.velocity[0] == Approx(6.5f).epsilon(1e-5f));
    }
    const JCCapsuleState &state = controller.state();
    // 120 ticks = 1 s at 6.5 m/s; the ground clamp keeps the feet exactly on
    // the sampled terrain height (7.0 m) every tick.
    REQUIRE(state.position[0] == Approx(6.5f).epsilon(1e-4f));
    REQUIRE(state.position[1] == Approx(7.9f).epsilon(1e-4f));
    REQUIRE(state.position[2] == Approx(0.0f).epsilon(1e-5f));
    REQUIRE(state.grounded);
}

TEST_CASE("capsule: run multiplies the walk speed by 1.75") {
    const TerrainHeightfield field = flat_field(256); // exactly 7.0 m
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 7.0f);
    JCCapsuleInput input = walk_x(1.0f);
    input.running = true;
    for (int tick = 0; tick < 120; ++tick) {
        auto result = controller.step(input);
        REQUIRE(result.has_value());
        REQUIRE(result.value().state.grounded);
    }
    // 6.5 * 1.75 = 11.375 m in one second.
    REQUIRE(controller.state().position[0] == Approx(11.375f).epsilon(1e-4f));
}

// --- Step-up (section 7.10: flat top within 0.6 m is a step/support) -----------

TEST_CASE("capsule: steps up onto a flat top within 0.6 m instead of blocking") {
    const TerrainHeightfield field = flat_field(0); // exactly 0.0 m floor
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);
    // A platform whose top is 0.5 m above the floor (within the 0.6 m step).
    auto added = world.add_static_box(make_box({3.0f, 0.0f, 0.0f}, {1.0f, 0.5f, 2.0f}));
    REQUIRE(added.has_value());
    REQUIRE(added.value() == 0u);

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 0.0f);
    bool saw_step = false;
    for (int tick = 0; tick < 60; ++tick) {
        auto result = controller.step(walk_x(1.0f));
        REQUIRE(result.has_value());
        saw_step = saw_step || result.value().stepped_up;
        REQUIRE_FALSE(result.value().blocked);
    }
    REQUIRE(saw_step);
    // After 60 ticks (3.25 m) the capsule stands on the platform top (0.5 m),
    // which also proves ground = max(terrain, flat static top): the terrain
    // is 0.0 m here.
    REQUIRE(controller.state().position[1] == Approx(1.4f).epsilon(1e-3f));
    REQUIRE(controller.state().grounded);
    REQUIRE(controller.state().position[0] == Approx(60.0f / 120.0f * 6.5f).epsilon(1e-3f));
}

// --- Tilted boxes block but are not walkable (section 7.10) --------------------

TEST_CASE("capsule: a tilted box blocks and is not walkable") {
    const TerrainHeightfield field = flat_field(0); // exactly 0.0 m floor
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);
    // A 45-degree box about x: its top normal is (0, 0.707, 0.707), below
    // the 0.99 walkable bound, so it blocks but never supports or steps.
    auto added =
        world.add_static_box(make_box({3.0f, 1.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, quat_x(45.0f)));
    REQUIRE(added.has_value());

    SECTION("head-on walk is blocked at the vertical face") {
        JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 0.0f);
        bool saw_block = false;
        for (int tick = 0; tick < 240; ++tick) {
            auto result = controller.step(walk_x(1.0f));
            REQUIRE(result.has_value());
            saw_block = saw_block || result.value().blocked;
            REQUIRE_FALSE(result.value().stepped_up);
        }
        REQUIRE(saw_block);
        // The vertical -x face sits at x = 2; the capsule stops one radius
        // short of it, still grounded on the terrain.
        REQUIRE(controller.state().position[0] == Approx(1.65f).epsilon(0.03f));
        REQUIRE(controller.state().grounded);
        REQUIRE(controller.state().position[1] == Approx(0.9f).epsilon(1e-3f));
    }

    SECTION("a capsule dropped on the tilted top never rests on it") {
        // Drop mid-face (z = 0.7; the top face spans z 0..1.414, so z = 0 is
        // the degenerate high edge). The slide is a position-level push-out
        // drift (~0.0015 m/tick, no accumulated slide velocity: the
        // horizontal velocity is intent-driven), so the budget is generous.
        JCCapsuleController controller = make_controller(&world, 3.0f, 0.7f, 2.5f, false);
        bool first_ground_feet_above_floor = false;
        bool saw_step = false;
        bool grounded_seen = false;
        for (int tick = 0; tick < 800; ++tick) {
            JCCapsuleInput input; // no horizontal intent: pure ballistic slide-off
            auto result = controller.step(input);
            REQUIRE(result.has_value());
            saw_step = saw_step || result.value().stepped_up;
            if (result.value().state.grounded) {
                const float feet = result.value().state.position[1] - controller.feet_offset();
                if (feet > 0.05f) {
                    first_ground_feet_above_floor = true;
                }
                grounded_seen = true;
                break;
            }
        }
        REQUIRE(saw_step == false);
        // It slides down the tilted face, off the edge, and lands on the
        // terrain (0.0 m) — never on the non-walkable top.
        REQUIRE(grounded_seen);
        REQUIRE_FALSE(first_ground_feet_above_floor);
        REQUIRE(controller.state().position[1] == Approx(0.9f).epsilon(1e-3f));
    }
}

TEST_CASE("capsule: a slightly tilted (walkable) OBB top supports the capsule") {
    const TerrainHeightfield field = flat_field(0);
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);
    // 5 degrees about z: top normal y = cos(5 deg) = 0.996 >= 0.99, so the
    // top is walkable; the footprint-max ground rule rests the capsule on
    // the highest footprint sample (plane height ≈ 1.0325 m at x + 0.35).
    auto added =
        world.add_static_box(make_box({0.0f, 0.5f, 0.0f}, {2.0f, 0.5f, 2.0f}, quat_z(5.0f)));
    REQUIRE(added.has_value());

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 1.3f, false);
    for (int tick = 0; tick < 240; ++tick) {
        JCCapsuleInput input;
        auto result = controller.step(input);
        REQUIRE(result.has_value());
    }
    REQUIRE(controller.state().grounded);
    const float feet = controller.state().position[1] - controller.feet_offset();
    REQUIRE(feet == Approx(1.0325f).epsilon(1e-2f));
}

// --- Snap-down (section 7.10: snap-down 2.0 m) ----------------------------------

TEST_CASE("capsule: leaves a ledge and snaps down within 2.0 m, re-grounded") {
    const TerrainHeightfield field = flat_field(0); // exactly 0.0 m floor
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);
    // A platform whose top is 1.5 m above the floor (within the 2.0 m snap).
    auto added = world.add_static_box(make_box({0.0f, 0.5f, 0.0f}, {2.0f, 1.0f, 2.0f}));
    REQUIRE(added.has_value());

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 1.5f);
    int snap_count = 0;
    float min_y = controller.state().position[1];
    for (int tick = 0; tick < 120; ++tick) {
        auto result = controller.step(walk_x(1.0f));
        REQUIRE(result.has_value());
        if (result.value().snapped_down) {
            ++snap_count;
        }
        min_y = std::min(min_y, result.value().state.position[1]);
    }
    // Exactly one snap (the tick support is lost), then resting on the floor.
    REQUIRE(snap_count == 1);
    REQUIRE(controller.state().grounded);
    REQUIRE(controller.state().position[1] == Approx(0.9f).epsilon(1e-3f));
    REQUIRE(controller.state().position[0] == Approx(6.5f).epsilon(1e-3f));
    // It never fell through or floated: the feet stayed at or above the floor.
    REQUIRE(min_y >= 0.9f - 1e-3f);
}

// --- Jump: deterministic ballistic arc (gravity -22, jump +7.5) ----------------

TEST_CASE("capsule: jump is a deterministic ballistic arc with a discrete apex") {
    const TerrainHeightfield field = flat_field(0);
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 0.0f);
    JCCapsuleInput jump_input = walk_x(0.0f);
    jump_input.jump = true;
    auto first = controller.step(jump_input);
    REQUIRE(first.has_value());
    REQUIRE(first.value().state.velocity[1] == Approx(7.5f));
    REQUIRE_FALSE(first.value().state.grounded);

    float apex_feet = 0.0f;
    int landing_tick = -1;
    bool snapped_while_airborne = false;
    JCCapsuleInput coast; // no intent: pure vertical arc
    for (int tick = 0; tick < 200; ++tick) {
        auto result = controller.step(coast);
        REQUIRE(result.has_value());
        const float feet = result.value().state.position[1] - controller.feet_offset();
        apex_feet = std::max(apex_feet, feet);
        if (result.value().state.grounded && landing_tick < 0) {
            landing_tick = tick + 2; // +2: the jump consumed tick 1
            REQUIRE(result.value().state.velocity[1] == Approx(0.0f));
            REQUIRE(feet == Approx(0.0f).epsilon(1e-4f));
        }
        // The snap-down rule must not fire mid-air: the arc apex is within
        // the 2.0 m snap distance, but the capsule is not grounded.
        if (!result.value().state.grounded && result.value().snapped_down) {
            snapped_while_airborne = true;
        }
    }
    REQUIRE_FALSE(snapped_while_airborne);
    REQUIRE(landing_tick > 0);
    REQUIRE(landing_tick <= 86);
    // Discrete explicit-Euler apex: the continuous apex is v^2/2g =
    // 1.2784 m; the fixed-step integration overshoots by v*dt/2 = 0.03125 m
    // (the first step moves at the full jump velocity), giving ≈ 1.3097 m.
    REQUIRE(apex_feet == Approx(1.30972f).epsilon(2e-3f));
    REQUIRE(controller.state().grounded);
    REQUIRE(controller.state().position[1] == Approx(0.9f).epsilon(1e-4f));
}

// --- Wall stop-and-slide (section 7.10: into-normal velocity removed) ----------

TEST_CASE("capsule: a tall wall stops motion and slides along the surface") {
    const TerrainHeightfield field = flat_field(0);
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);
    // A 3.0 m tall wall (far above the 0.6 m step) with a long z face.
    auto added = world.add_static_box(make_box({3.0f, 1.5f, 0.0f}, {1.0f, 1.5f, 10.0f}));
    REQUIRE(added.has_value());

    JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 0.0f);
    for (int tick = 0; tick < 120; ++tick) {
        auto result = controller.step(walk_x(1.0f));
        REQUIRE(result.has_value());
        REQUIRE_FALSE(result.value().stepped_up);
    }
    // Head-on: stopped one radius short of the face at x = 2, never stepped
    // onto the 3.0 m top (far above the 0.6 m step).
    REQUIRE(controller.state().position[0] == Approx(1.65f).epsilon(0.02f));
    REQUIRE(controller.state().velocity[0] == Approx(0.0f).epsilon(1e-5f));
    REQUIRE(controller.state().grounded);

    // Diagonal: the into-normal (x) velocity stays removed while the
    // tangential (z) component slides along the wall.
    JCCapsuleInput diagonal;
    diagonal.desired_direction = {1.0f, 0.0f, 1.0f};
    for (int tick = 0; tick < 60; ++tick) {
        auto result = controller.step(diagonal);
        REQUIRE(result.has_value());
        REQUIRE(result.value().blocked);
    }
    REQUIRE(controller.state().position[0] == Approx(1.65f).epsilon(0.02f));
    REQUIRE(controller.state().position[2] > 1.5f); // slid along, 60 * 4.596/120 ≈ 2.3 m
    REQUIRE(controller.state().velocity[0] == Approx(0.0f).epsilon(1e-5f));
}

// --- Determinism: bit-identical trajectories (plan sections 7.3/9.3) -----------

TEST_CASE("capsule: identical input sequences produce bit-identical trajectories") {
    // Scene: terrain (0.0 m), a 0.5 m step platform (x 2.5..5.5) and a 2.0 m
    // blocking wall (x 8..10). The script walks onto the platform (step-up),
    // walks off its east edge (snap-down), jumps, runs into the wall
    // (blocked), backs off and slides diagonally along it (stop-and-slide),
    // so one hashed run covers every resolution path.
    const auto script = [] {
        std::vector<JCCapsuleInput> inputs;
        inputs.reserve(250);
        for (int tick = 0; tick < 250; ++tick) {
            JCCapsuleInput input;
            if (tick < 120) {
                input.desired_direction = {1.0f, 0.0f, 0.0f}; // walk + step + snap
            } else if (tick == 120) {
                input.desired_direction = {1.0f, 0.0f, 0.0f}; // jump
                input.jump = true;
            } else if (tick < 202) {
                input.desired_direction = {1.0f, 0.0f, 0.0f}; // run into the wall
                input.running = true;
            } else if (tick < 212) {
                input.desired_direction = {-1.0f, 0.0f, 0.0f}; // back off
            } else {
                input.desired_direction = {1.0f, 0.0f, 1.0f}; // slide along it
            }
            inputs.push_back(input);
        }
        return inputs;
    };

    const auto run_once = [](const std::vector<JCCapsuleInput> &inputs) {
        const TerrainHeightfield field = flat_field(0);
        JCCapsuleCollisionWorld world;
        world.set_terrain(&field);
        (void)world.add_static_box(make_box({4.0f, 0.25f, 0.0f}, {1.5f, 0.25f, 3.0f}));
        (void)world.add_static_box(make_box({9.0f, 1.0f, 0.0f}, {1.0f, 1.0f, 3.0f}));

        JCCapsuleController controller = make_controller(&world, 0.0f, 0.0f, 0.0f);
        std::uint64_t hash = 0;
        for (const JCCapsuleInput &input : inputs) {
            auto result = controller.step(input);
            REQUIRE(result.has_value());
            hash = hash * 0x100000001b3ull + hash_state(result.value().state);
        }
        return hash;
    };

    const std::vector<JCCapsuleInput> inputs = script();
    const std::uint64_t first = run_once(inputs);
    const std::uint64_t second = run_once(inputs);
    // Bit-identical over the whole scripted run (two independent worlds).
    REQUIRE(first == second);

    // Sensitivity: one changed input bit changes the trajectory hash.
    std::vector<JCCapsuleInput> perturbed = inputs;
    perturbed[202].running = !perturbed[202].running;
    REQUIRE(run_once(perturbed) != first);
}

// --- Rejection and edge behaviour -----------------------------------------------

TEST_CASE("capsule: non-finite inputs and states are rejected without mutation") {
    const TerrainHeightfield field = flat_field(0);
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);

    auto made = JCCapsuleController::create(&world);
    REQUIRE(made.has_value());
    JCCapsuleController &controller = made.value();
    const JCCapsuleState before = controller.state();

    JCCapsuleInput nan_input;
    nan_input.desired_direction = {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
    auto rejected = controller.step(nan_input);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(controller.state().position[0] == before.position[0]);
    REQUIRE(controller.state().position[1] == before.position[1]);
    REQUIRE(controller.state().velocity[1] == before.velocity[1]);

    // A non-finite state (stored verbatim by set_state) is rejected at step.
    JCCapsuleState broken = before;
    broken.velocity[2] = std::numeric_limits<float>::infinity();
    controller.set_state(broken);
    auto also_rejected = controller.step(walk_x(1.0f));
    REQUIRE_FALSE(also_rejected.has_value());
    REQUIRE(also_rejected.error().code == JCErrorCode::invalid_argument);

    // Zero-length direction: valid, no horizontal move, grounded preserved.
    controller.set_state(before);
    JCCapsuleInput zero;
    auto ok = controller.step(zero);
    REQUIRE(ok.has_value());
    REQUIRE(ok.value().state.position[0] == Approx(before.position[0]));
    REQUIRE(ok.value().state.position[2] == Approx(before.position[2]));
    REQUIRE(ok.value().state.velocity[0] == Approx(0.0f));
    REQUIRE(ok.value().state.velocity[2] == Approx(0.0f));
    REQUIRE(ok.value().state.grounded);
}

TEST_CASE("capsule: creation rejects null worlds and degenerate dimensions") {
    JCCapsuleCollisionWorld world;
    REQUIRE_FALSE(JCCapsuleController::create(nullptr).has_value());
    auto null_err = JCCapsuleController::create(nullptr);
    REQUIRE(null_err.error().code == JCErrorCode::invalid_argument);

    auto bad_radius = JCCapsuleController::create(&world, 0.0f, 1.8f);
    REQUIRE_FALSE(bad_radius.has_value());
    REQUIRE(bad_radius.error().code == JCErrorCode::invalid_argument);

    auto bad_height = JCCapsuleController::create(&world, 0.35f, -1.0f);
    REQUIRE_FALSE(bad_height.has_value());
    REQUIRE(bad_height.error().code == JCErrorCode::invalid_argument);

    // A degenerate-but-valid capsule clamps the cylinder half-height to 0.01.
    auto squat = JCCapsuleController::create(&world, 0.35f, 0.7f);
    REQUIRE(squat.has_value());
    REQUIRE(squat.value().cylinder_half_height() == Approx(0.01f));
    REQUIRE(squat.value().feet_offset() == Approx(0.36f));
}

TEST_CASE("capsule: box proxies reject invalid descriptions and honor the pool cap") {
    JCCapsuleCollisionWorld world;

    JCStaticBoxDesc nan_center = make_box({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
    nan_center.center[1] = std::numeric_limits<float>::quiet_NaN();
    auto bad = world.add_static_box(nan_center);
    REQUIRE_FALSE(bad.has_value());
    REQUIRE(bad.error().code == JCErrorCode::invalid_argument);

    auto flat = world.add_static_box(make_box({0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 1.0f}));
    REQUIRE_FALSE(flat.has_value()); // zero-thickness box

    JCStaticBoxDesc zero_quat = make_box({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
    zero_quat.rotation = {0.0f, 0.0f, 0.0f, 0.0f};
    auto bad_quat = world.add_static_box(zero_quat);
    REQUIRE_FALSE(bad_quat.has_value());
    REQUIRE(bad_quat.error().code == JCErrorCode::invalid_argument);

    REQUIRE(world.static_box_count() == 0u);

    // Pool cap: kJCCapsuleMaxStaticBoxes boxes fill the pool, the next
    // addition is rejected (bounds checked before any allocation).
    for (std::size_t i = 0; i < kJCCapsuleMaxStaticBoxes; ++i) {
        auto added =
            world.add_static_box(make_box({static_cast<float>(i), 0.0f, 0.0f}, {0.4f, 0.4f, 0.4f}));
        REQUIRE(added.has_value());
        REQUIRE(added.value() == i);
    }
    REQUIRE(world.static_box_count() == kJCCapsuleMaxStaticBoxes);
    auto full = world.add_static_box(make_box({999.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}));
    REQUIRE_FALSE(full.has_value());
    REQUIRE(full.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("capsule: a capsule inside geometry escapes upward and re-grounds") {
    // Documented escape behaviour (labelled native policy): a segment point
    // inside the box escapes along the smallest of the six axis escape
    // distances. Here the capsule is sunk 0.4 m into the box bottom region,
    // so the +y escape (≈ 1.40 m, clearing the top face) is smallest: the
    // capsule pops out on top and rests on the box top (1.0 m).
    JCCapsuleCollisionWorld world;
    auto added = world.add_static_box(make_box({0.0f, 0.0f, 0.0f}, {2.0f, 1.0f, 2.0f}));
    REQUIRE(added.has_value());

    auto made = JCCapsuleController::create(&world);
    REQUIRE(made.has_value());
    JCCapsuleController &controller = made.value();
    JCCapsuleState state;
    state.position = {0.0f, 0.5f, 0.0f}; // centre inside the box (feet -0.4)
    state.grounded = false;
    controller.set_state(state);

    auto result = controller.step(JCCapsuleInput{});
    REQUIRE(result.has_value());
    REQUIRE(result.value().state.grounded);
    REQUIRE(result.value().state.position[0] == Approx(0.0f).epsilon(1e-4f));
    REQUIRE(result.value().state.position[1] == Approx(1.9f).epsilon(1e-3f));
    REQUIRE(result.value().state.velocity[1] == Approx(0.0f));
    // Feet rest exactly on the box top.
    REQUIRE(result.value().state.position[1] - controller.feet_offset() ==
            Approx(1.0f).epsilon(1e-3f));
}

TEST_CASE("capsule: out-of-terrain-span positions lose terrain support only") {
    const TerrainHeightfield field = flat_field(0);
    JCCapsuleCollisionWorld world;
    world.set_terrain(&field);

    SECTION("no boxes: the capsule free-falls (grounded never re-established)") {
        JCCapsuleController controller = make_controller(&world, 17000.0f, 0.0f, 1.0f, false);
        // The node span ends at 16320 m; every footprint sample is
        // out_of_range, so there is no terrain ground and no snap.
        for (int tick = 0; tick < 24; ++tick) {
            auto result = controller.step(JCCapsuleInput{});
            REQUIRE(result.has_value());
            REQUIRE_FALSE(result.value().state.grounded);
            REQUIRE_FALSE(result.value().snapped_down);
        }
        // 24 ticks of gravity (-22): ≈ 0.46 m of drop, no floor anywhere.
        const float feet = controller.state().position[1] - controller.feet_offset();
        REQUIRE(feet < 1.0f - 0.01f);
    }

    SECTION("a box still supports outside the terrain span") {
        auto added = world.add_static_box(make_box({17000.0f, -0.5f, 0.0f}, {5.0f, 0.5f, 5.0f}));
        REQUIRE(added.has_value());
        JCCapsuleController controller = make_controller(&world, 17000.0f, 0.0f, 0.0f);
        for (int tick = 0; tick < 24; ++tick) {
            auto result = controller.step(JCCapsuleInput{});
            REQUIRE(result.has_value());
            REQUIRE(result.value().state.grounded);
        }
        REQUIRE(controller.state().position[1] == Approx(0.9f).epsilon(1e-4f));
    }
}

// --- Multi-level interiors (gate navigation.interior_ceiling, W14.22) --------
// Two stacked floor slabs: the upper slab supports a capsule standing on it and
// its underside is a ceiling for the floor below. The per-level ground rule
// (ground = max terrain and walkable top under the footprint, tops above the
// step height excluded) and the vertical push-out are what make this work.

TEST_CASE("capsule: a stacked upper floor supports and ceilings the floor below") {
    JCCapsuleCollisionWorld world;
    // Lower slab: bottom 0.0, top 1.0.
    REQUIRE(world.add_static_box(make_box({0.0f, 0.5f, 0.0f}, {8.0f, 0.5f, 8.0f})).has_value());
    // Upper slab: bottom 4.0, top 5.0 (3 m of headroom above the lower floor).
    REQUIRE(world.add_static_box(make_box({0.0f, 4.5f, 0.0f}, {8.0f, 0.5f, 8.0f})).has_value());

    JCCapsuleController lower = make_controller(&world, 0.0f, 0.0f, 1.0f);
    const auto standing = lower.step(walk_x(1));
    REQUIRE(standing.has_value());
    REQUIRE(standing.value().state.grounded);
    REQUIRE(standing.value().state.position[1] == Approx(1.0f + lower.feet_offset()).margin(1e-3f));

    // Jump under the ceiling: the head is pushed out at the slab underside,
    // never tunnels through, and the capsule lands back on the lower floor.
    JCCapsuleInput jump;
    jump.jump = true;
    const auto jumped = lower.step(jump);
    REQUIRE(jumped.has_value());
    float max_top = -1.0e9f;
    for (int tick = 0; tick < 180; ++tick) {
        const auto stepped = lower.step(walk_x(0.0f));
        REQUIRE(stepped.has_value());
        max_top = std::max(max_top, stepped.value().state.position[1] + lower.height() * 0.5f);
    }
    REQUIRE(max_top <= 4.0f + 1e-3f);
    REQUIRE(lower.state().grounded);
    REQUIRE(lower.state().position[1] == Approx(1.0f + lower.feet_offset()).margin(1e-3f));

    // The upper floor is its own support level: no fall through to the slab
    // below, and the walk continues on top of it.
    JCCapsuleController upper = make_controller(&world, 0.0f, 0.0f, 5.0f);
    const auto walked = upper.step(walk_x(1));
    REQUIRE(walked.has_value());
    REQUIRE(walked.value().state.grounded);
    REQUIRE(walked.value().state.position[1] == Approx(5.0f + upper.feet_offset()).margin(1e-3f));
}
