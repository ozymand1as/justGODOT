// W8.3 water contact presentation tests (docs/playability-plan.md W8.3):
// the pure event extraction (src/runtime/water_fx.hpp) over the W4.5 water
// read-out, the W6.5 projectile impacts and the W8.1 floating-body rows, plus
// the session integration (the snapshot water_fx block + the hash tail).
//
// Gates:
// - empty tick -> no events, stable non-zero block hash, two runs equal;
// - player enter/exit edges (first tick in water enters, sustained ticks do
//   not re-enter, a None tick exits once);
// - the enter edge is gated by the W4.5 water_ticks counter (a restored run
//   mid-water never re-enters);
// - swim events only while Swimming, intensity from speed/submerged;
// - projectile water impacts emit (non-water impacts do not), intensity by
//   explosion, source = projectile id;
// - body splash speed threshold + the sum_volume contact gate + the gated
//   skip; hull spray speed threshold + the surface band;
// - determinism: identical input -> identical events/hash; the event cap
//   drops the excess in emission order; changing one field changes the hash;
// - session: deep synthetic water engages the water state and the snapshot
//   carries the water_fx block; two identical runs hash identically.
//
// Synthetic bodies and heightfields only — no corpus, no Godot, no Jolt, no
// wall clock, no randomness.

#include "assets/terrain_reader.hpp"
#include "runtime/game_session.hpp"
#include "runtime/water_fx.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

JcWaterFxInput make_input(std::uint64_t tick = 1) {
    JcWaterFxInput input;
    input.tick = tick;
    input.player_position = {1.0f, 2.0f, 3.0f};
    return input;
}

JcWaterFxBodySample make_body(std::uint64_t vehicle, float speed, float volume, float y = 70.0f) {
    JcWaterFxBodySample body;
    body.vehicle = vehicle;
    body.active = true;
    body.position = {0.0f, y, 0.0f};
    body.linear_velocity = {speed, 0.0f, 0.0f};
    body.sum_volume = volume;
    return body;
}

JcWaterFxProjectileSample make_hit(std::uint64_t id, JcSurfaceMaterial material,
                                   bool exploded = false) {
    JcWaterFxProjectileSample hit;
    hit.projectile = id;
    hit.position = {4.0f, 70.0f, 5.0f};
    hit.material = material;
    hit.exploded = exploded;
    return hit;
}

} // namespace

TEST_CASE("water fx: an empty tick has no events and a stable hash", "[water_fx]") {
    const JcWaterFxInput input = make_input();
    JcWaterFxState state;
    JcWaterFxSnapshot first;
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, first);
    REQUIRE(first.count == 0);
    REQUIRE(first.events.empty());
    REQUIRE(first.state_hash != 0);

    JcWaterFxState second_state;
    JcWaterFxSnapshot second;
    jc_water_fx_collect(input, JcWaterFxConfig{}, second_state, second);
    REQUIRE(second == first);
}

TEST_CASE("water fx: player enter and exit are edges, not levels", "[water_fx]") {
    JcWaterFxState state;
    JcWaterFxSnapshot out;

    JcWaterFxInput in_water = make_input(10);
    in_water.player_state = JcWaterState::Swimming;
    in_water.player_depth = 3.0f;
    in_water.player_submerged = true;
    in_water.player_water_ticks = 1;
    jc_water_fx_collect(in_water, JcWaterFxConfig{}, state, out);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_enter)] == 1);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_swim)] == 1);
    REQUIRE(out.events[0].kind == JcWaterFxKind::player_enter);

    // Sustained water: no second enter.
    in_water.tick = 11;
    in_water.player_water_ticks = 2;
    jc_water_fx_collect(in_water, JcWaterFxConfig{}, state, out);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_enter)] == 0);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_swim)] == 1);

    // One None tick: one exit, then silence.
    JcWaterFxInput dry = make_input(12);
    jc_water_fx_collect(dry, JcWaterFxConfig{}, state, out);
    REQUIRE(out.count == 1);
    REQUIRE(out.events[0].kind == JcWaterFxKind::player_exit);
    dry.tick = 13;
    jc_water_fx_collect(dry, JcWaterFxConfig{}, state, out);
    REQUIRE(out.count == 0);
}

TEST_CASE("water fx: the enter edge is gated by the water ticks counter", "[water_fx]") {
    // A restored run resumes mid-water: water_ticks > 1 with no tracked edge.
    JcWaterFxState state;
    JcWaterFxSnapshot out;
    JcWaterFxInput restored = make_input(50);
    restored.player_state = JcWaterState::Swimming;
    restored.player_water_ticks = 40;
    jc_water_fx_collect(restored, JcWaterFxConfig{}, state, out);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_enter)] == 0);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_swim)] == 1);
}

TEST_CASE("water fx: swim events follow the state and scale with speed", "[water_fx]") {
    JcWaterFxState state;
    JcWaterFxSnapshot out;
    JcWaterFxInput wading = make_input();
    wading.player_state = JcWaterState::Wading;
    wading.player_water_ticks = 1;
    jc_water_fx_collect(wading, JcWaterFxConfig{}, state, out);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_swim)] == 0);

    JcWaterFxInput slow = make_input(2);
    slow.player_state = JcWaterState::Swimming;
    slow.player_speed = 0.0f;
    slow.player_submerged = true;
    jc_water_fx_collect(slow, JcWaterFxConfig{}, state, out);
    const float slow_intensity = out.events.back().intensity;

    JcWaterFxInput fast = slow;
    fast.tick = 3;
    fast.player_speed = 6.0f;
    jc_water_fx_collect(fast, JcWaterFxConfig{}, state, out);
    REQUIRE(out.events.back().kind == JcWaterFxKind::player_swim);
    REQUIRE(out.events.back().intensity > slow_intensity);
    REQUIRE(out.events.back().intensity <= 1.0f);
}

TEST_CASE("water fx: only water projectile impacts emit a splash", "[water_fx]") {
    JcWaterFxState state;
    JcWaterFxSnapshot out;
    JcWaterFxInput input = make_input(7);
    input.projectile_hits = {make_hit(11, JcSurfaceMaterial::rock),
                             make_hit(12, JcSurfaceMaterial::water),
                             make_hit(13, JcSurfaceMaterial::water, true)};
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, out);
    REQUIRE(out.count == 2);
    REQUIRE(out.events[0].kind == JcWaterFxKind::projectile_splash);
    REQUIRE(out.events[0].source == 12);
    REQUIRE(out.events[0].intensity == Approx(0.7f));
    REQUIRE(out.events[1].source == 13);
    REQUIRE(out.events[1].intensity == Approx(1.0f));
    REQUIRE(out.events[0].seed != out.events[1].seed);
}

TEST_CASE("water fx: body splash needs volume contact and speed", "[water_fx]") {
    JcWaterFxState state;
    JcWaterFxSnapshot out;
    JcWaterFxInput input = make_input(3);
    input.bodies = {make_body(1, 0.5f, 2.0f),  // below the speed threshold
                    make_body(2, 3.0f, 0.0f),  // no displaced volume
                    make_body(3, 3.0f, 2.0f)}; // splash
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, out);
    std::size_t splashes = 0;
    for (const JcWaterFxEvent &event : out.events) {
        if (event.kind == JcWaterFxKind::body_splash) {
            ++splashes;
            REQUIRE(event.source == 3);
            REQUIRE(event.intensity == Approx(0.4f).margin(1e-6f));
        }
    }
    REQUIRE(splashes == 1);

    // The gated flag suppresses contact.
    JcWaterFxBodySample gated = make_body(4, 3.0f, 2.0f);
    gated.gated = true;
    input.bodies = {gated};
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, out);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::body_splash)] == 0);
}

TEST_CASE("water fx: hull spray needs speed and the surface band", "[water_fx]") {
    JcWaterFxState state;
    JcWaterFxSnapshot out;
    JcWaterFxInput input = make_input(9);
    input.has_water_level = true;
    input.water_level = 70.0f;
    input.bodies = {make_body(1, 2.0f, 1.0f),         // too slow
                    make_body(2, 8.0f, 1.0f, 70.0f),  // spray
                    make_body(3, 8.0f, 1.0f, 90.0f)}; // far above the surface
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, out);
    std::size_t sprays = 0;
    for (const JcWaterFxEvent &event : out.events) {
        if (event.kind == JcWaterFxKind::hull_spray) {
            ++sprays;
            REQUIRE(event.source == 2);
            REQUIRE(event.intensity == Approx(0.5f).margin(1e-6f));
        }
    }
    REQUIRE(sprays == 1);

    // Without a water level the band cannot reject: all fast bodies spray.
    input.has_water_level = false;
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, out);
    REQUIRE(out.kind_counts[static_cast<std::size_t>(JcWaterFxKind::hull_spray)] == 2);
}

TEST_CASE("water fx: identical input gives identical events and hash", "[water_fx][hash]") {
    const auto run_once = [](std::uint64_t &hash) {
        JcWaterFxState state;
        JcWaterFxSnapshot out;
        JcWaterFxInput input = make_input(21);
        input.player_state = JcWaterState::Swimming;
        input.player_water_ticks = 1;
        input.player_speed = 0.9f;
        input.projectile_hits = {make_hit(5, JcSurfaceMaterial::water)};
        input.bodies = {make_body(7, 9.0f, 3.0f)};
        jc_water_fx_collect(input, JcWaterFxConfig{}, state, out);
        hash = out.state_hash;
        return out;
    };
    std::uint64_t first_hash = 0;
    std::uint64_t second_hash = 0;
    const JcWaterFxSnapshot first = run_once(first_hash);
    const JcWaterFxSnapshot second = run_once(second_hash);
    REQUIRE(first == second);
    REQUIRE(first_hash == second_hash);
    REQUIRE(first_hash != 0);

    // One changed intensity changes the block hash.
    JcWaterFxState state;
    JcWaterFxSnapshot changed;
    JcWaterFxInput input = make_input(21);
    input.player_state = JcWaterState::Swimming;
    input.player_water_ticks = 1;
    input.player_speed = 1.2f;
    input.projectile_hits = {make_hit(5, JcSurfaceMaterial::water)};
    input.bodies = {make_body(7, 9.0f, 3.0f)};
    jc_water_fx_collect(input, JcWaterFxConfig{}, state, changed);
    REQUIRE(changed.state_hash != first_hash);
}

TEST_CASE("water fx: the event cap drops the excess in emission order", "[water_fx]") {
    JcWaterFxConfig config;
    config.max_events = 3;
    JcWaterFxInput input = make_input(4);
    input.projectile_hits = {make_hit(1, JcSurfaceMaterial::water),
                             make_hit(2, JcSurfaceMaterial::water),
                             make_hit(3, JcSurfaceMaterial::water)};
    JcWaterFxState state;
    JcWaterFxSnapshot out;
    jc_water_fx_collect(input, config, state, out);
    REQUIRE(out.count == 3);
    REQUIRE(out.events[0].source == 1);
    REQUIRE(out.events[2].source == 3);
}

TEST_CASE("water fx: kind names are stable and out-of-range reads unknown", "[water_fx]") {
    REQUIRE(std::string(jc_water_fx_kind_name(JcWaterFxKind::player_enter)) == "player_enter");
    REQUIRE(std::string(jc_water_fx_kind_name(JcWaterFxKind::hull_spray)) == "hull_spray");
    REQUIRE(std::string(jc_water_fx_kind_name(static_cast<JcWaterFxKind>(99))) == "unknown");
}

// --- session integration ------------------------------------------------------

namespace {

TerrainHeightfield make_grid_field(std::uint16_t sample) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    return field;
}

float byte_ground_height(std::uint16_t sample) {
    return static_cast<float>(sample >> 8) * kJCTerrainCollisionByteScaleMeters;
}

std::unique_ptr<JCGameSession> create_terrain_session(std::uint16_t sample) {
    const TerrainHeightfield field = make_grid_field(sample);
    const float ground = byte_ground_height(sample);
    auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    auto made = JCGameSession::create(0.0f, 0.0f, ground);
    REQUIRE(made.has_value());
    JCGameSession *session = made.value().get();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->attach_terrain(plan.value()).has_value());
    return std::move(made.value());
}

} // namespace

TEST_CASE("water fx session: deep water engages and the snapshot carries the block",
          "[water_fx][session]") {
    auto session = create_terrain_session(256); // ~7 m ground under the 70 m plane
    const JCInputFrame empty;
    bool saw_water = false;
    bool saw_enter = false;
    std::uint64_t block_hash = 0;
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        auto stepped = session->step(empty);
        REQUIRE(stepped.has_value());
        const JcWaterFxSnapshot &block = stepped.value().water_fx;
        if (stepped.value().water_active) {
            saw_water = true;
            block_hash = block.state_hash;
            REQUIRE(block.state_hash != 0);
            if (block.kind_counts[static_cast<std::size_t>(JcWaterFxKind::player_enter)] > 0) {
                saw_enter = true;
            }
        }
    }
    REQUIRE(saw_water);
    REQUIRE(saw_enter);
    REQUIRE(block_hash == session->current_snapshot().water_fx.state_hash);

    // Two identical sessions produce the identical block hash and session hash.
    auto twin = create_terrain_session(256);
    for (std::uint64_t tick = 0; tick < 60; ++tick) {
        REQUIRE(twin->step(empty).has_value());
    }
    REQUIRE(twin->current_snapshot().water_fx.state_hash == block_hash);
    REQUIRE(twin->state_hash() == session->state_hash());
}
