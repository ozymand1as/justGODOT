// W4.3 player movement + collision wiring tests (docs/playability-plan.md
// W4.3): the player capsule over the session-owned collision world on
// synthetic terrain (the D1 byte path), the static-box API seam, insertion-
// order collision resolution and the teleport application seam. Synthetic
// fixtures only — no corpus, no Godot, no Jolt body, no wall clock, no
// randomness, no original assets.
//
// Terrain fixtures: the decoded 512x512 u16 grid at 64 m cells (the only
// grid jc_terrain_sample_bilinear samples — the capsule terrain path). The
// plan builder forces the capsule field's Physics slot to kGuestByte (D1
// byte path, world_terrain.hpp), so the capsule ground height of sample s is
// (s >> 8) * 7.0000005 (the guest byte rule, decoding-reference section
// 5.1); sample 256 gives exactly 7.0000005 m.
//
// Gates:
// - attach_terrain feeds the session capsule world the byte field (Physics
//   slot, kGuestByte model) and the player rests on the byte surface;
// - walk/run cover the decoded speeds (6.5 / x1.75 m/s) and stay grounded;
// - jump is the discrete ballistic arc (apex ≈ 1.30972 m over the feet);
// - the session static-box API steps up over a 0.5 m top, snaps down off a
//   ledge and blocks on a tall wall (event flags);
// - collision resolution order is insertion order (the same scene in the
//   two box orders resolves differently) and deterministic (same order twice
//   -> identical state hash);
// - apply_teleport uses spawn semantics (feet at the point, velocity zeroed,
//   grounded), rejects non-finite coordinates;
// - phase 8 applies injected teleport commands end to end (the W5 producer
//   seam: mission_tokens.hpp — the VM emits no teleport yet);
// - movement + teleport hashes are deterministic across two identical runs.

#include "archive/archive_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "runtime/game_session.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// --- terrain fixtures ----------------------------------------------------------

// A flat synthetic field on the decoded 512x512 grid at 64 m cells (the
// reader's grid geometry; every sample set to `sample`). record_id stays 0
// (the payload came from elsewhere — synthetic, never fabricated).
TerrainHeightfield make_grid_field(std::uint16_t sample) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    return field;
}

// The capsule ground height under the D1 capsule field (kGuestByte:
// (sample >> 8) * 7.0000005 — the plan builder forces the Physics slot).
float byte_ground_height(std::uint16_t sample) {
    return static_cast<float>(sample >> 8) * kJCTerrainCollisionByteScaleMeters;
}

// --- session fixtures -----------------------------------------------------------

std::unique_ptr<JCGameSession> create_session() {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    return std::move(made.value());
}

// A session moved to Playing without a mission (the flow transitions alone).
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

// A session over the byte terrain: the plan is built from the flat grid
// field, attached (no physics world: the capsule field is fed, no Jolt body)
// and the player spawns standing on the byte surface.
std::unique_ptr<JCGameSession> create_terrain_session(std::uint16_t sample) {
    const TerrainHeightfield field = make_grid_field(sample);
    const float ground = byte_ground_height(sample);
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    auto session = create_playing_session(ground);
    auto body = session->attach_terrain(plan.value());
    REQUIRE(body.has_value());
    REQUIRE(body.value() == kJCTerrainNoBody); // no physics world attached
    REQUIRE(session->terrain_attached());
    return session;
}

// A minimal valid mission definition (one objective, no tokens): start_mission
// accepts it and the VM stays inert (the teleport tests drive commands
// through the injection seam, not the VM).
MissionDefinition make_minimal_definition() {
    MissionDefinition definition;
    MissionObject object;
    object.root_index = 0;
    object.class_name = "CObjective";
    MissionObjectiveFields fields;
    fields.objective_key = "obj_a";
    object.objective = std::move(fields);
    definition.objects.push_back(std::move(object));
    definition.source = "synthetic.bl";
    return definition;
}

// A mission with one CTeleport at (0, 100, 0) fired by `tp_air`: the W5.3
// teleport producer for the airborne-flight policy test.
MissionDefinition make_air_teleport_definition() {
    MissionDefinition definition;
    MissionObject object;
    object.root_index = 0;
    object.class_name = "CTeleport";
    object.display = "Start (Teleport)";
    MissionTransform transform;
    transform.values[0] = 1.0f;
    transform.values[4] = 1.0f;
    transform.values[8] = 1.0f;
    transform.values[10] = 100.0f;
    transform.position = MissionVec3{0.0f, 100.0f, 0.0f};
    object.transform = transform;
    MissionTeleportFields fields;
    fields.event_tokens = {"tp_air"};
    fields.has_transform = true;
    fields.position = MissionVec3{0.0f, 100.0f, 0.0f};
    object.teleport = std::move(fields);
    definition.objects.push_back(std::move(object));
    definition.source = "synthetic.bl";
    return definition;
}

// The synthetic sound provider (the test_game_session.cpp pattern): every
// resolution misses — no voice ever plays in these tests.
class NullProvider final : public JCSoundProvider {
public:
    [[nodiscard]] JCResult<JCSoundDescriptor> resolve(std::uint32_t, std::uint32_t) override {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "synthetic";
        error.reason = "no synthetic sound (null provider)";
        return JCResult<JCSoundDescriptor>::err(std::move(error));
    }
    [[nodiscard]] JCResult<JCSoundDescriptor> resolve(std::string_view) override {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "synthetic";
        error.reason = "no synthetic sound by name (null provider)";
        return JCResult<JCSoundDescriptor>::err(std::move(error));
    }
};

// A one-shot input frame with the given actions/axes.
JCInputFrame make_frame(std::uint32_t actions, std::int8_t move_x = 0, std::int8_t move_z = 0) {
    JCInputFrame frame;
    frame.actions = actions;
    frame.move_x = move_x;
    frame.move_z = move_z;
    return frame;
}

// The deterministic movement pattern (no wall clock, no randomness): a fixed
// formula over the tick index (the test_game_session.cpp pattern shape).
JCInputFrame pattern_frame(std::uint64_t i) {
    JCInputFrame frame;
    frame.move_x = static_cast<std::int8_t>((i % 3 == 0) ? 100 : ((i % 3 == 1) ? -60 : 0));
    frame.move_z = static_cast<std::int8_t>((i % 2 == 0) ? 40 : -25);
    if ((i % 10) < 5) {
        frame.actions |= kJCInputActionRun;
    }
    if (i % 50 == 0) {
        frame.actions |= kJCInputActionJump;
    }
    return frame;
}

// One static box description (axis-aligned).
JCStaticBoxDesc make_box(std::array<float, 3> center, std::array<float, 3> half) {
    JCStaticBoxDesc desc;
    desc.center = center;
    desc.half_extents = half;
    return desc;
}

// The canonical FNV-1a 64 hash over a player state's raw bytes (the same
// encoding the capsule tests gate with).
std::uint64_t hash_player_state(const JCPlayerState &state) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto feed = [&hash](const void *data, std::size_t size) {
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        for (std::size_t i = 0; i < size; ++i) {
            hash ^= bytes[i];
            hash *= 0x100000001b3ull;
        }
    };
    feed(state.position.data(), state.position.size() * sizeof(float));
    feed(state.velocity.data(), state.velocity.size() * sizeof(float));
    const unsigned char flags =
        static_cast<unsigned char>((state.grounded ? 1u : 0u) | (state.stepped_up ? 2u : 0u) |
                                   (state.snapped_down ? 4u : 0u) | (state.blocked ? 8u : 0u));
    feed(&flags, sizeof(flags));
    return hash;
}

} // namespace

// --- W4.3 item 1: terrain into the player capsule -------------------------------

TEST_CASE("player movement: attach_terrain feeds the capsule world the D1 byte field") {
    const TerrainHeightfield field = make_grid_field(256);
    const float ground = byte_ground_height(256); // exactly 7.0000005 m
    REQUIRE(ground == Approx(7.0000005f));
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());

    // The plan carries the capsule field: the full decoded grid, the Physics
    // slot forced to the guest byte model (D1), the caller's other slots
    // untouched (M72: the drawn path stays its own slot).
    REQUIRE(plan.value().capsule_field.has_value());
    REQUIRE(plan.value().capsule_field->samples.size() == kTerrainGridSampleCount);
    REQUIRE(plan.value().capsule_field->sources.model(TerrainSourceSlot::Physics) ==
            TerrainHeightModel::kGuestByte);
    REQUIRE(plan.value().capsule_field->sources.model(TerrainSourceSlot::Drawn) ==
            TerrainHeightModel::kDrawnU16);

    auto session = create_playing_session(ground);
    auto body = session->attach_terrain(plan.value());
    REQUIRE(body.has_value());
    // The fixture terrain (7 m) sits below the 70 m water plane, so the W4.5
    // water tick would engage Swimming on this surface; this test pins the
    // pure capsule behaviour, so water locomotion is disabled here.
    REQUIRE(session->set_water_locomotion(false, 0.0f).has_value());

    // The session-owned capsule world got the field on the Physics slot.
    const JCCapsuleCollisionWorld &world = session->collision_world();
    REQUIRE(world.terrain() != nullptr);
    REQUIRE(world.terrain_slot() == TerrainSourceSlot::Physics);
    REQUIRE(world.terrain()->sources.model(TerrainSourceSlot::Physics) ==
            TerrainHeightModel::kGuestByte);
    // The borrowed pointer targets the session's own plan copy.
    REQUIRE(world.terrain() == &session->terrain_plan()->capsule_field.value());

    // The player rests on the byte surface: one idle tick keeps the feet
    // clamped to the ground, grounded, velocity zeroed.
    auto stepped = session->step(make_frame(0));
    REQUIRE(stepped.has_value());
    REQUIRE(stepped.value().player.grounded);
    const JCPlayerState &state = stepped.value().player;
    REQUIRE(state.position[1] == Approx(ground + 0.9f).epsilon(1e-4f)); // feet offset 0.9
    REQUIRE(state.velocity[1] == Approx(0.0f));
}

// --- W4.3 item 3: movement acceptance on synthetic terrain ----------------------

TEST_CASE("player movement: walk and run cover the decoded speeds on byte terrain") {
    const float ground = byte_ground_height(256);
    // The fixture terrain (7 m) sits below the 70 m water plane: the W4.5
    // water tick would clamp the speed, so water locomotion is disabled to
    // pin the pure decoded capsule speeds.

    // Walk: 120 ticks at full +x -> 6.5 m (kJCCapsuleWalkSpeed), grounded.
    {
        auto session = create_terrain_session(256);
        REQUIRE(session->set_water_locomotion(false, 0.0f).has_value());
        for (std::uint64_t i = 0; i < 120; ++i) {
            auto stepped = session->step(make_frame(0, 127));
            REQUIRE(stepped.has_value());
            REQUIRE(stepped.value().player.grounded);
        }
        const JCPlayerState &state = session->player_state();
        REQUIRE(state.position[0] == Approx(6.5f).epsilon(1e-3f));
        REQUIRE(state.position[2] == Approx(0.0f).epsilon(1e-4f));
        REQUIRE(state.velocity[0] == Approx(kJCCapsuleWalkSpeed).epsilon(1e-4f));
        REQUIRE(state.position[1] == Approx(ground + 0.9f).epsilon(1e-4f));
    }

    // Run: the x1.75 multiplier (kJCCapsuleRunMultiplier) -> 11.375 m.
    {
        auto session = create_terrain_session(256);
        REQUIRE(session->set_water_locomotion(false, 0.0f).has_value());
        const std::uint32_t run = kJCInputActionRun;
        for (std::uint64_t i = 0; i < 120; ++i) {
            REQUIRE(session->step(make_frame(run, 127)).has_value());
        }
        const JCPlayerState &state = session->player_state();
        REQUIRE(state.position[0] ==
                Approx(kJCCapsuleWalkSpeed * kJCCapsuleRunMultiplier * 1.0f).epsilon(1e-3f));
        REQUIRE(state.velocity[0] ==
                Approx(kJCCapsuleWalkSpeed * kJCCapsuleRunMultiplier).epsilon(1e-4f));
    }
}

TEST_CASE("player movement: jump is the discrete ballistic arc on byte terrain") {
    const float ground = byte_ground_height(256);
    auto session = create_terrain_session(256);
    // Below the 70 m water plane: water locomotion off (W4.5) to pin the
    // pure ballistic arc.
    REQUIRE(session->set_water_locomotion(false, 0.0f).has_value());

    // The jump tick: +7.5 m/s, airborne (the decoded rule: jump takes
    // effect while grounded only).
    auto first = session->step(make_frame(kJCInputActionJump));
    REQUIRE(first.has_value());
    REQUIRE(first.value().player.velocity[1] == Approx(kJCCapsuleJumpSpeed).epsilon(1e-4f));
    REQUIRE_FALSE(first.value().player.grounded);

    // Coast: the discrete-Euler apex overshoots the continuous v^2/2g by
    // v*dt/2 (the capsule test's pinned value); landing within 86 ticks.
    float apex_feet = 0.0f;
    int landing_tick = -1;
    for (int tick = 0; tick < 200; ++tick) {
        auto result = session->step(make_frame(0));
        REQUIRE(result.has_value());
        const float feet = result.value().player.position[1] - 0.9f;
        apex_feet = std::max(apex_feet, feet - ground);
        if (result.value().player.grounded && landing_tick < 0) {
            landing_tick = tick + 2; // +2: the jump consumed tick 1
            REQUIRE(result.value().player.velocity[1] == Approx(0.0f));
            REQUIRE(feet == Approx(ground).epsilon(1e-4f));
        }
    }
    REQUIRE(landing_tick > 0);
    REQUIRE(landing_tick <= 86);
    REQUIRE(apex_feet == Approx(1.30972f).epsilon(2e-3f));
    REQUIRE(session->player_state().grounded);
}

TEST_CASE("player movement: session static boxes step up, snap down and block") {
    // No terrain needed: the ground is a static box (the session API seam).
    auto session = create_playing_session(0.0f);
    const float ground_top = 0.0f; // the ground box top

    // Ground box: top at y = 0, 20 x 20 m (the add_ground_box pattern).
    REQUIRE(
        session->add_static_box(make_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f})).has_value());
    // Step platform: top 0.5 m above the ground (within the 0.6 m step).
    REQUIRE(session->add_static_box(make_box({2.5f, ground_top + 0.25f, 0.0f}, {0.5f, 0.25f, 2.0f}))
                .has_value());

    // Walk +x: the player steps onto the 0.5 m platform (stepped_up), rests
    // on its top, then walks off the far edge and snaps down (0.5 m drop,
    // within the 2.0 m snap).
    bool saw_step_up = false;
    bool saw_snap_down = false;
    bool rested_on_platform = false;
    // 150 ticks at 6.5 m/s ≈ 8.1 m: past the platform (x = 3) and the snap,
    // still on the 20 x 20 m ground box (edge x = 10).
    for (std::uint64_t i = 0; i < 150; ++i) {
        auto stepped = session->step(make_frame(0, 127));
        REQUIRE(stepped.has_value());
        const JCPlayerState &state = stepped.value().player;
        if (state.stepped_up && state.position[1] > 0.5f + 0.8f) {
            saw_step_up = true;
        }
        if (state.position[1] > 0.5f + 0.8f && state.grounded) {
            rested_on_platform = true; // feet on the 0.5 m top (centre 1.4)
        }
        if (state.snapped_down) {
            saw_snap_down = true;
        }
    }
    REQUIRE(saw_step_up);
    REQUIRE(rested_on_platform);
    REQUIRE(saw_snap_down);
    // After walking off the platform onto the ground box: grounded at 0.9.
    REQUIRE(session->player_state().grounded);
    REQUIRE(session->player_state().position[1] == Approx(0.9f).epsilon(1e-3f));
    // The platform is behind: the player walked past it (+x) and off it.
    REQUIRE(session->player_state().position[0] > 3.0f);

    // Tall wall: a 3.0 m top (far above the step) blocks with stop-and-slide.
    auto blocked_session = create_playing_session(0.0f);
    REQUIRE(blocked_session->add_static_box(make_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
                .has_value());
    REQUIRE(blocked_session->add_static_box(make_box({3.0f, 1.5f, 0.0f}, {0.5f, 1.5f, 3.0f}))
                .has_value());
    bool saw_block = false;
    for (std::uint64_t i = 0; i < 120; ++i) {
        auto stepped = blocked_session->step(make_frame(0, 127));
        REQUIRE(stepped.has_value());
        if (stepped.value().player.blocked) {
            saw_block = true;
        }
        REQUIRE_FALSE(stepped.value().player.stepped_up); // never steps a 3.0 m top
    }
    REQUIRE(saw_block);
    // Stopped one radius short of the wall face at x = 2.5.
    REQUIRE(blocked_session->player_state().position[0] == Approx(2.15f).epsilon(0.02f));
    REQUIRE(blocked_session->player_state().velocity[0] == Approx(0.0f).epsilon(1e-5f));
}

// --- W4.3 item 2: insertion-order collision resolution ---------------------------

TEST_CASE("player movement: collision resolution order is insertion order and deterministic") {
    // Two overlapping 2x2x2 m boxes (A centred at the origin, B shifted +0.5
    // in x) with the capsule spawned deep inside both (vertical segment at
    // x = 0 inside A, x = -0.5 inside B). The documented escape policy
    // (smallest of the six axis escape distances, ties in x+, x-, y+, y-,
    // z+, z- order) resolves box-by-box in INSERTION order, and the two
    // orders give different outcomes: A first -> the x+ escape (1.35 m, the
    // x-/z+ ties lose) lifts the capsule to x = 1.35, where B's x+ escape
    // (0.5 m) carries it to x = 1.85; B first -> the x- escape (0.85 m)
    // walks it to x = -0.85, where A's x- escape (0.5 m) carries it to
    // x = -1.35. Controller level — no session needed.
    const JCStaticBoxDesc box_a = make_box({0.0f, 1.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
    const JCStaticBoxDesc box_b = make_box({0.5f, 1.0f, 0.0f}, {1.0f, 1.0f, 1.0f});

    auto run_order = [&](bool a_first) {
        JCCapsuleCollisionWorld world;
        if (a_first) {
            REQUIRE(world.add_static_box(box_a).has_value());
            REQUIRE(world.add_static_box(box_b).has_value());
        } else {
            REQUIRE(world.add_static_box(box_b).has_value());
            REQUIRE(world.add_static_box(box_a).has_value());
        }
        auto made = JCCapsuleController::create(&world);
        REQUIRE(made.has_value());
        JCCapsuleState state;
        state.position = {0.0f, 0.9f, 0.0f}; // deep inside both boxes
        state.grounded = true;
        made.value().set_state(state);
        // One idle tick: the vertical push-out loop resolves the escape
        // (no horizontal intent moves the sweep).
        auto stepped = made.value().step(JCCapsuleInput{});
        REQUIRE(stepped.has_value());
        return stepped.value().state;
    };

    const JCCapsuleState ab_first = run_order(true);
    const JCCapsuleState ba_first = run_order(false);

    // A first: the x+ escape (1.35 m — the x-/z+ ties lose to the x+
    // first-check) carries the capsule to x = 1.35, where B's x+ escape
    // (0.5 m) carries it to x = 1.85 (y stays 0.9: no vertical escape).
    REQUIRE(ab_first.position[0] == Approx(1.85f).epsilon(1e-3f));
    REQUIRE(ab_first.position[1] == Approx(0.9f).epsilon(1e-3f));
    REQUIRE(ab_first.position[2] == Approx(0.0f).epsilon(1e-3f));
    // B first: the x- escapes (0.85 then 0.5) walk the capsule out along -x.
    REQUIRE(ba_first.position[0] == Approx(-1.35f).epsilon(1e-2f));
    REQUIRE(ba_first.position[1] == Approx(0.9f).epsilon(1e-3f));
    REQUIRE(ba_first.position[2] == Approx(0.0f).epsilon(1e-3f));
    // Both escapes leave the capsule above no support (the box tops are
    // 2.0 m, far above the 0.6 m step-up): airborne in both orders.
    REQUIRE_FALSE(ab_first.grounded);
    REQUIRE_FALSE(ba_first.grounded);
    // The orders are observably different (insertion order is the
    // resolution order — the capsule header's determinism contract).
    REQUIRE_FALSE(ab_first.position == ba_first.position);

    // Determinism: the same insertion order twice gives a bit-identical
    // state (canonical FNV-1a over the raw bytes).
    REQUIRE(hash_player_state(JCPlayerState{ab_first.position, ab_first.velocity, ab_first.grounded,
                                            false, false, false}) ==
            hash_player_state(JCPlayerState{run_order(true).position, run_order(true).velocity,
                                            run_order(true).grounded, false, false, false}));
    REQUIRE(hash_player_state(JCPlayerState{ba_first.position, ba_first.velocity, ba_first.grounded,
                                            false, false, false}) ==
            hash_player_state(JCPlayerState{run_order(false).position, run_order(false).velocity,
                                            run_order(false).grounded, false, false, false}));
}

// --- W4.3 item 4: teleport application --------------------------------------------

TEST_CASE("player movement: apply_teleport uses spawn semantics and rejects non-finite") {
    auto session = create_terrain_session(256);
    const float ground = byte_ground_height(256);

    // The point is the FEET position (create()'s spawn convention): the
    // capsule centre lands at point.y + the 0.9 m feet offset, velocity
    // zeroed, grounded, event flags false.
    JCWorldCommandTeleportPoint point;
    point.subject = "beach";
    point.x = 3.0f;
    point.y = ground;
    point.z = -4.0f;
    auto applied = session->apply_teleport(point);
    REQUIRE(applied.has_value());
    REQUIRE(applied.value().position[0] == Approx(3.0f));
    REQUIRE(applied.value().position[1] == Approx(ground + 0.9f).epsilon(1e-4f));
    REQUIRE(applied.value().position[2] == Approx(-4.0f));
    REQUIRE(applied.value().velocity[0] == Approx(0.0f));
    REQUIRE(applied.value().velocity[1] == Approx(0.0f));
    REQUIRE(applied.value().velocity[2] == Approx(0.0f));
    REQUIRE(applied.value().grounded);
    REQUIRE_FALSE(applied.value().stepped_up);
    REQUIRE_FALSE(applied.value().snapped_down);
    REQUIRE_FALSE(applied.value().blocked);

    // The next tick steps from the teleported state (grounded rest).
    auto stepped = session->step(make_frame(0));
    REQUIRE(stepped.has_value());
    REQUIRE(stepped.value().player.grounded);
    REQUIRE(stepped.value().player.position[0] == Approx(3.0f).epsilon(1e-4f));

    // Non-finite coordinates are rejected (nothing changes).
    const JCPlayerState before = session->player_state();
    point.x = std::numeric_limits<float>::quiet_NaN();
    auto rejected = session->apply_teleport(point);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(jc_player_state_equal(session->player_state(), before));
}

TEST_CASE("player movement: phase 8 applies injected teleport commands end to end") {
    // The teleport POSITION producer is deferred (mission_tokens.hpp: the VM
    // emits no teleport; owner W5 mission tokens). The injection seam feeds
    // a producer-shaped command through the consumer; the command realizer
    // resolves the subject through the registered point table; phase 8 of
    // step() applies it. No physics world, no terrain: a ground box carries
    // the player.
    NullProvider provider;
    JCAudioDirector director(provider);
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());

    // Injection before the mission: no consumer, rejected.
    WorldCommand early;
    early.kind = WorldCommandKind::teleport;
    early.subject = "north";
    REQUIRE_FALSE(session->inject_world_command(early).has_value());

    // The audio director must be attached BEFORE start_mission (the command
    // realizer is built there).
    session->attach_audio_director(&director);
    REQUIRE(session->start_mission(make_minimal_definition()).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(
        session->add_static_box(make_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f})).has_value());

    // Registration: the point table resolves subjects; non-finite coordinates
    // are rejected at registration (phase 8 can never fail on them).
    JCWorldCommandTeleportPoint north;
    north.subject = "north";
    north.x = 5.0f;
    north.y = 0.0f; // feet on the ground box top
    north.z = 6.0f;
    REQUIRE(session->register_teleport_point(north).has_value());
    JCWorldCommandTeleportPoint bad = north;
    bad.subject = "bad";
    bad.x = std::numeric_limits<float>::infinity();
    REQUIRE_FALSE(session->register_teleport_point(bad).has_value());
    REQUIRE_FALSE(session->register_teleport_point(north).has_value()); // duplicate

    // Inject the teleport command (producer fields verbatim) and step: phase
    // 8 moves the player to the recorded position with spawn semantics.
    WorldCommand teleport;
    teleport.kind = WorldCommandKind::teleport;
    teleport.tick = 0;
    teleport.sequence = 1;
    teleport.subject = "north";
    REQUIRE(session->inject_world_command(teleport).has_value());
    REQUIRE(session->world_commands()->counts().teleport == 1);

    auto stepped = session->step(make_frame(0));
    REQUIRE(stepped.has_value());
    const JCPlayerState &state = stepped.value().player;
    REQUIRE(state.position[0] == Approx(5.0f).epsilon(1e-4f));
    REQUIRE(state.position[1] == Approx(0.9f).epsilon(1e-4f)); // feet at 0 + offset
    REQUIRE(state.position[2] == Approx(6.0f).epsilon(1e-4f));
    REQUIRE(state.velocity[0] == Approx(0.0f));
    REQUIRE(state.velocity[1] == Approx(0.0f));
    REQUIRE(state.velocity[2] == Approx(0.0f));
    REQUIRE(state.grounded);
    // The consumer recorded the effect verbatim (the resolved-point record
    // lives in the command realizer report — the player's moved position
    // above is the resolution gate).
    REQUIRE(session->world_commands() != nullptr);
    REQUIRE(session->world_commands()->teleport().size() == 1);
    REQUIRE(session->world_commands()->teleport()[0].subject == "north");

    // An unresolved subject stays recorded, never dropped and never applied:
    // the player does not move.
    WorldCommand unknown;
    unknown.kind = WorldCommandKind::teleport;
    unknown.tick = 1;
    unknown.sequence = 2;
    unknown.subject = "unknown";
    REQUIRE(session->inject_world_command(unknown).has_value());
    const JCPlayerState before = session->player_state();
    auto second = session->step(make_frame(0));
    REQUIRE(second.has_value());
    REQUIRE(second.value().player.position[0] == Approx(before.position[0]).epsilon(1e-4f));
    REQUIRE(second.value().player.position[2] == Approx(before.position[2]).epsilon(1e-4f));
    REQUIRE(session->world_commands()->counts().teleport == 2);
    REQUIRE(session->world_commands()->teleport()[1].subject == "unknown");
}

TEST_CASE("player movement: an airborne VM teleport starts a flight") {
    // W5.3: the CTeleport producer emits command.teleport with the decoded
    // position; phase 8 applies it and, when the destination is clearly above
    // the attached terrain, starts a freefall/parachute flight (labelled
    // native policy, kJcTeleportFlightClearanceMeters).
    NullProvider provider;
    JCAudioDirector director(provider);
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());

    const TerrainHeightfield field = make_grid_field(0x0100); // ground 7 m
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    REQUIRE(session->attach_terrain(plan.value()).has_value());

    session->attach_audio_director(&director);
    REQUIRE(session->start_mission(make_air_teleport_definition()).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE_FALSE(session->flight_active());

    MissionToken token;
    token.text = "tp_air";
    REQUIRE(session->process_token(token).has_value());
    // The teleport is recorded but not applied until the next step's phase 8.
    REQUIRE_FALSE(session->flight_active());

    auto stepped = session->step(make_frame(0));
    REQUIRE(stepped.has_value());
    REQUIRE(session->flight_active());
    REQUIRE(session->flight_state() != nullptr);

    // The next step runs the flight controller, not the on-foot capsule path;
    // the altitude is computed by the flight tick.
    auto second = session->step(make_frame(0));
    REQUIRE(second.has_value());
    REQUIRE(session->flight_active());
    REQUIRE(session->flight_state()->phase != JcFlightPhase::Grounded);
    REQUIRE(session->flight_state()->altitude_agl > 10.0f);
}

TEST_CASE("player movement: movement and teleport hashes are deterministic across runs") {
    // Two sessions, identical input patterns and an identical teleport
    // injection at tick 60: identical tick, player state and canonical
    // session hash at every checkpoint (the W4.3 extension of the session
    // determinism gate — movement + teleport flow through the canonical
    // hash).
    auto run = []() {
        auto session = create_terrain_session(256);
        // (no mission: the teleport goes through the direct application
        // seam — the phase-8 path is gated by the injection test above.)
        JCWorldCommandTeleportPoint point;
        point.subject = "run";
        point.x = 2.0f;
        point.y = byte_ground_height(256);
        point.z = 1.0f;
        std::uint64_t hash_at_60 = 0;
        std::uint64_t hash_at_120 = 0;
        for (std::uint64_t i = 0; i < 240; ++i) {
            if (i == 60) {
                REQUIRE(session->apply_teleport(point).has_value());
            }
            auto stepped = session->step(pattern_frame(i));
            REQUIRE(stepped.has_value());
            if (i == 59) {
                hash_at_60 = stepped.value().state_hash;
            }
            if (i == 119) {
                hash_at_120 = stepped.value().state_hash;
            }
        }
        return std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, JCPlayerState>{
            session->tick(), session->state_hash(), hash_at_120, session->player_state()};
    };

    const auto first = run();
    const auto second = run();
    REQUIRE(std::get<0>(first) == std::get<0>(second));
    REQUIRE(std::get<0>(first) == 240);
    REQUIRE(std::get<1>(first) == std::get<1>(second));
    REQUIRE(std::get<2>(first) == std::get<2>(second));
    REQUIRE(jc_player_state_equal(std::get<3>(first), std::get<3>(second)));
    REQUIRE(hash_player_state(std::get<3>(first)) == hash_player_state(std::get<3>(second)));
}

// --- W4.4 session flight integration -------------------------------------------

TEST_CASE("player flight: session freefall deploys, glides and lands on terrain near the target",
          "[flight]") {
    // Stepped synthetic terrain (the W1.3 grid geometry, samples[z*width+x]):
    // columns 0..255 (world x < 0) at sample 256 -> 7.0 m, columns 256..511
    // (x >= 0) at sample 2816 -> 77.0 m. The flight starts over the LOW region
    // (terrain 7.0 m, below the 70 m water plane -> start-over-water -> the
    // session guidance arm), and the landing target sits on the HIGH region
    // (77.0 m above the water), so the guided drop lands on terrain, not water.
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, 0);
    for (std::uint32_t z = 0; z < kTerrainGridHeight; ++z) {
        for (std::uint32_t x = 0; x < kTerrainGridWidth; ++x) {
            field.samples[static_cast<std::size_t>(z) * kTerrainGridWidth + x] =
                (x < 256) ? static_cast<std::uint16_t>(256) : static_cast<std::uint16_t>(2816);
        }
    }
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    REQUIRE(plan.value().capsule_field.has_value());

    // The whole drop in one deterministic lambda (run twice for the hash gate).
    const auto run_flight = [&]() {
        auto session = create_playing_session(byte_ground_height(256));
        auto body = session->attach_terrain(plan.value());
        REQUIRE(body.has_value());
        REQUIRE(session->terrain_attached());

        // Synthetic stand-in for the A1M1 `m1_land_point` shape (the corpus
        // gate below uses the real decoded point).
        const std::array<float, 3> target{300.0f, 77.0f, 0.0f};
        REQUIRE(session->set_flight_landing_target(target).has_value());

        // Start 500 m up over the low region (feet x = -100 < 0).
        const std::array<float, 3> start_feet{-100.0f, 500.0f, 0.0f};
        REQUIRE(session->begin_flight(start_feet, true).has_value());
        REQUIRE(session->flight_active());
        REQUIRE(session->flight_state()->phase == JcFlightPhase::Freefall);

        const JCInputFrame empty;
        bool saw_deploying = false;
        bool saw_gliding = false;
        bool saw_parachute_anim = false;
        bool was_active = false;
        bool landed = false;
        std::uint64_t landed_tick = 0;
        for (std::uint64_t tick = 0; tick < 14400; ++tick) {
            auto stepped = session->step(empty);
            REQUIRE(stepped.has_value());
            const JcFlightState *flight = session->flight_state();
            if (flight != nullptr && flight->canopy_deployed &&
                session->anim_cursor().state == JcAnimState::Parachute) {
                saw_parachute_anim = true;
            }
            if (flight != nullptr && flight->phase == JcFlightPhase::Deploying) {
                saw_deploying = true;
            }
            if (flight != nullptr && flight->phase == JcFlightPhase::Gliding) {
                saw_gliding = true;
            }
            if (stepped.value().flight_active) {
                was_active = true;
            } else if (was_active) {
                landed = true;
                landed_tick = stepped.value().tick;
                break;
            }
        }
        REQUIRE(landed);
        // The flight state is still present on the Grounded tick (cleared the
        // next tick); read the landing outcome from it.
        const JcFlightState &state = *session->flight_state();
        REQUIRE(state.landed);
        REQUIRE(state.phase == JcFlightPhase::Grounded);
        return std::tuple<std::uint64_t, JcFlightState, bool, bool, bool, bool>{
            landed_tick,          state, saw_deploying, saw_gliding, saw_parachute_anim,
            state.landed_on_water};
    };

    const auto first = run_flight();
    const auto second = run_flight();

    // Terrain landing (the target region is above the water), near the target.
    const JcFlightState &landed_state = std::get<1>(first);
    REQUIRE_FALSE(std::get<5>(first)); // landed_on_water == false
    INFO("landing feet: (" << landed_state.landing_position[0] << ", "
                           << landed_state.landing_position[1] << ", "
                           << landed_state.landing_position[2] << ") at tick "
                           << std::get<0>(first));
    REQUIRE(landed_state.landing_position[1] == Approx(77.0f).margin(0.5f));
    const float dx = landed_state.landing_position[0] - 300.0f;
    const float dz = landed_state.landing_position[2] - 0.0f;
    const float distance = std::hypot(dx, dz);
    INFO("landing distance from target: " << distance << " m");
    REQUIRE(distance < 60.0f);

    // The phase machine ran: freefall -> deploying -> gliding -> grounded, and
    // the canopy anim state was Parachute during the glide.
    REQUIRE(std::get<2>(first)); // saw Deploying
    REQUIRE(std::get<3>(first)); // saw Gliding
    REQUIRE(std::get<4>(first)); // saw Parachute anim cursor

    // Determinism: identical inputs -> identical tick + canonical hash.
    REQUIRE(std::get<0>(first) == std::get<0>(second));
    REQUIRE(jc_flight_state_equal(std::get<1>(first), std::get<1>(second)));
}

TEST_CASE("player flight: the session hands the grounded flight back to the on-foot controller",
          "[flight]") {
    // After the flight reaches Grounded the next tick clears it and the on-foot
    // capsule controller resumes (the player stays grounded on the surface).
    const TerrainHeightfield field = make_grid_field(2816); // flat 77.0 m
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    auto session = create_playing_session(byte_ground_height(2816));
    REQUIRE(session->attach_terrain(plan.value()).has_value());

    // Drop onto the high flat terrain (above the 70 m water -> terrain wins).
    const std::array<float, 3> start_feet{0.0f, 200.0f, 0.0f};
    REQUIRE(session->begin_flight(start_feet, true).has_value());

    const JCInputFrame empty;
    bool was_active = false;
    bool grounded_seen = false;
    for (std::uint64_t tick = 0; tick < 14400; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().flight_active) {
            was_active = true;
        } else if (was_active) {
            grounded_seen = true;
            break;
        }
    }
    REQUIRE(grounded_seen);
    REQUIRE(session->flight_state() != nullptr); // still present on the Grounded tick
    REQUIRE_FALSE(session->flight_active());

    // The next tick clears the flight and resumes the on-foot controller.
    auto stepped = session->step(empty);
    REQUIRE(stepped.has_value());
    REQUIRE(session->flight_state() == nullptr);
    REQUIRE_FALSE(session->flight_active());
    REQUIRE(session->player_state().grounded);
    // On-foot movement works again after the handoff.
    auto moved = session->step(make_frame(0, 127, 0));
    REQUIRE(moved.has_value());
    REQUIRE(session->flight_state() == nullptr);
}

TEST_CASE("player flight: a water-only surface lands the flight on water", "[flight]") {
    // Flat terrain at 7.0 m with the default 70 m water plane: water is the
    // higher support, so the drop lands on water (landed_on_water). No target
    // is supplied, so the guidance law stays inert.
    const TerrainHeightfield field = make_grid_field(256); // 7.0 m
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    auto session = create_playing_session(byte_ground_height(256));
    REQUIRE(session->attach_terrain(plan.value()).has_value());
    REQUIRE(plan.value().water_level == Approx(70.0f));

    const std::array<float, 3> start_feet{0.0f, 200.0f, 0.0f};
    REQUIRE(session->begin_flight(start_feet, true).has_value());

    const JCInputFrame empty;
    bool was_active = false;
    bool landed = false;
    for (std::uint64_t tick = 0; tick < 14400; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().flight_active) {
            was_active = true;
        } else if (was_active) {
            landed = true;
            break;
        }
    }
    REQUIRE(landed);
    const JcFlightState *state = session->flight_state();
    REQUIRE(state != nullptr);
    REQUIRE(state->landed_on_water);
    REQUIRE(state->landing_position[1] == Approx(70.0f).margin(0.5f));
}

// --- Optional corpus drop (opt-in via JC_GAME_ROOT) ----------------------------

TEST_CASE("corpus: the A1M1 freefall drop lands near m1_land_point "
          "when JC_GAME_ROOT is set",
          "[flight][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    //
    // Decoded facts (labelled decoded; cited per the W4.4 brief):
    //  - A1M1 start teleport feet (15920.541, 929.603, -13804.529);
    //  - `m1_land_point` (14695.2646, 71.3822, -13800.5420), the authored
    //    parachute landing position (CNamedPoint; decoded by the mission
    //    reader and gated in test_mission_reader.cpp).
    // The flight constants are the native N11.0 fits (parachute.hpp); the
    // reference landing (31-agent run) is t = 54.692 s, ~10.9 m past the
    // authored point. This gate reports the actual t/distance against it.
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

    // Guidance arms: the terrain under the start is below the water plane
    // (start-over-water), and the decoded landing target is supplied.
    REQUIRE(game->set_flight_landing_target(land_point).has_value());
    REQUIRE(game->begin_flight(start_feet, true).has_value());
    REQUIRE(game->flight_active());

    // Simulate up to 120 s (14400 fixed ticks); the reference lands at 54.692 s.
    const JCInputFrame empty;
    bool was_active = false;
    bool landed = false;
    std::uint64_t landed_tick = 0;
    for (std::uint64_t tick = 0; tick < 14400; ++tick) {
        auto stepped = game->step(empty);
        REQUIRE(stepped.has_value());
        if (stepped.value().flight_active) {
            was_active = true;
        } else if (was_active) {
            landed = true;
            landed_tick = stepped.value().tick;
            break;
        }
    }
    REQUIRE(landed);
    const JcFlightState *state = game->flight_state();
    REQUIRE(state != nullptr);
    REQUIRE(state->landed);

    // Report the landing outcome. The D1 byte-quantized collision surface
    // under the authored point samples ~68.4 m, below the 70 m water plane, so
    // the drop lands on the water at the shore rather than dry terrain — the
    // same outcome the reference run reproduces (t and distance both match
    // within byte-quantization noise). Gate on the landing being a support
    // contact near the authored point; report the water/terrain result.
    INFO("landing feet: (" << state->landing_position[0] << ", " << state->landing_position[1]
                           << ", " << state->landing_position[2] << ")");
    INFO("landing tick: " << landed_tick << " (t = " << (landed_tick / 120.0) << " s)");
    // Terrain diagnostics: the byte-quantized capsule-field height under the
    // landing point and the authored point (the flight samples this field).
    const auto ground_at_landing =
        jc_terrain_sample_bilinear(*plan.value().capsule_field, state->landing_position[0],
                                   state->landing_position[2], TerrainSourceSlot::Physics);
    const auto ground_at_target = jc_terrain_sample_bilinear(
        *plan.value().capsule_field, land_point[0], land_point[2], TerrainSourceSlot::Physics);
    INFO("terrain under landing: " << (ground_at_landing.has_value()
                                           ? std::to_string(ground_at_landing.value())
                                           : std::string("unsampleable")));
    INFO("terrain under target:  " << (ground_at_target.has_value()
                                           ? std::to_string(ground_at_target.value())
                                           : std::string("unsampleable")));
    INFO("landed_on_water: " << (state->landed_on_water ? "true" : "false"));

    // Landing gate: within 40 m of the authored point (reference ~10.9 m) and
    // at a height near the authored altitude (~71.4 m; the water plane at 70 m
    // or the shore terrain both sit inside the margin).
    const float dx = state->landing_position[0] - land_point[0];
    const float dz = state->landing_position[2] - land_point[2];
    const float xz_distance = std::hypot(dx, dz);
    INFO("landing distance from m1_land_point (xz): " << xz_distance << " m");
    REQUIRE(xz_distance < 40.0f);
    INFO("landing altitude: " << state->landing_position[1] << " m");
    REQUIRE(state->landing_position[1] == Approx(land_point[1]).margin(5.0f));
    SUCCEED("A1M1 freefall drop landed near m1_land_point");
}
