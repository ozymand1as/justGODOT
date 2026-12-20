// W6 combat + damageable tests (docs/playability-plan.md W6.2/W6.3).
//
// Synthetic fixtures only in the base run: text Raw Property weapon documents
// parsed by the W6.1 reader, synthetic terrain grids, hand-built combat
// scenes and in-memory sessions. No Godot, no Jolt, no wall clock, no
// randomness, no original assets. The A1M1 weapon-table corpus case at the
// bottom is opt-in via JC_GAME_ROOT and skips itself when unset.
//
// Gates:
// - segment primitives: capsule (two actors on one ray, nearest wins), OBB
//   (rotated), terrain (flat ground + out-of-span),
// - scene trace determinism: insertion order of equal-distance primitives does
//   not change the result (tie-break by kind/id), disabled/dead targets skip,
// - combat state machine: cooldown in fixed ticks from the decoded firerate,
//   magazine consumption, reload pause, weapon switch (per-slot ammo), aim/
//   zoom from the decoded scope fields, click-fire edge rule,
// - damageable core: armour-first split, invulnerability, death + token count,
//   destroyed state absorbs further damage, non-finite rejection, restore,
// - fall/vehicle/explosion curves,
// - session wiring: a fired shot damages the nearest actor only, killed
//   actors record the destroyed `.lod` and feed their death tokens into the
//   mission VM (objective completes), player damage/death, fall damage,
// - canonical hash determinism for the combat state and the session.

#include "archive/archive_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "assets/weapon_reader.hpp"
#include "runtime/combat.hpp"
#include "runtime/damageable.hpp"
#include "runtime/game_session.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

std::span<const std::uint8_t> byte_span(std::string_view text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

// --- synthetic weapon documents (the test_weapon_reader pattern) -------------

std::string value(std::string_view name, std::string_view type, std::string_view text) {
    return "<value name=\"" + std::string(name) + "\" type=\"" + std::string(type) + "\">" +
           std::string(text) + "</value>\r\n";
}

std::string object(std::string_view name, std::string_view body) {
    return "<object name=\"" + std::string(name) + "\">\r\n" + std::string(body) + "</object>\r\n";
}

std::string weapon_record(int id, std::string_view name, std::string_view extra) {
    return object("weapon_" + std::to_string(id - 1), value("id", "int", std::to_string(id)) +
                                                          value("name", "string", name) +
                                                          std::string(extra));
}

// Four rows with the columns the combat consumes:
//  1 pistol: magazine 15, 0.5 s, reload 1 s, range 50, 20 damage, accuracy .9,
//    bullet 1, click fire;
//  2 rifle: magazine 30, 0.15 s, reload 1.2 s, range 100, 40 damage,
//    accuracy 1 (exact), bullet 8, automatic;
//  3 shotgun: 10 pellets, magazine 6, 0.5 s, range 60, 15 damage;
//  6 rocket launcher: bullet 7 (projectile), area radius 5, velocity 50.
JcWeaponTable make_weapon_table() {
    const std::string body =
        weapon_record(
            1, "Pistol",
            value("weapontype", "int", "0") + value("animtype", "int", "0") +
                value("bullettype", "int", "1") + value("bulletspershot", "int", "1") +
                value("magazinesize", "int", "15") + value("firerate", "float", "0.5") +
                value("reloadtime", "float", "1") + value("ammo_max_range", "float", "50") +
                value("ammo_max_damage_player", "float", "20") +
                value("ammo_max_damage_ai", "float", "20") +
                value("accuracy_player", "float", "0.9") + value("accuracy_ai", "float", "1") +
                value("ammo_velocity", "float", "500") + value("click_fire", "int", "1") +
                value("fireeffectid1", "string", "WP_P_MZ") + value("soundfireid", "int", "0")) +
        weapon_record(
            2, "Assault Rifle",
            value("weapontype", "int", "2") + value("animtype", "int", "1") +
                value("bullettype", "int", "8") + value("bulletspershot", "int", "1") +
                value("magazinesize", "int", "30") + value("firerate", "float", "0.15") +
                value("reloadtime", "float", "1.2") + value("ammo_max_range", "float", "100") +
                value("ammo_max_damage_player", "float", "40") +
                value("ammo_max_damage_ai", "float", "40") +
                value("accuracy_player", "float", "1") + value("accuracy_ai", "float", "1") +
                value("ammo_velocity", "float", "500") +
                value("fireeffectid1", "string", "WP_R_MZ") + value("soundfireid", "int", "2")) +
        weapon_record(3, "Shotgun",
                      value("weapontype", "int", "2") + value("animtype", "int", "1") +
                          value("bullettype", "int", "4") + value("bulletspershot", "int", "10") +
                          value("magazinesize", "int", "6") + value("firerate", "float", "0.5") +
                          value("reloadtime", "float", "1.2") +
                          value("ammo_max_range", "float", "60") +
                          value("ammo_max_damage_player", "float", "15") +
                          value("accuracy_player", "float", "0.25") +
                          value("ammo_velocity", "float", "150")) +
        weapon_record(6, "Rocket Launcher",
                      value("weapontype", "int", "2") + value("animtype", "int", "3") +
                          value("bullettype", "int", "7") + value("bulletspershot", "int", "1") +
                          value("magazinesize", "int", "3") + value("firerate", "float", "1") +
                          value("reloadtime", "float", "1.25") +
                          value("ammo_max_range", "float", "300") +
                          value("ammo_max_damage_player", "float", "2700") +
                          value("ammo_area_damage_radius", "float", "5") +
                          value("ammo_velocity", "float", "50")) +
        weapon_record(19, "Sniper rifle",
                      value("weapontype", "int", "2") + value("animtype", "int", "1") +
                          value("bullettype", "int", "8") + value("bulletspershot", "int", "1") +
                          value("magazinesize", "int", "5") + value("firerate", "float", "1") +
                          value("reloadtime", "float", "2") +
                          value("ammo_max_range", "float", "500") +
                          value("ammo_max_damage_player", "float", "100") +
                          value("accuracy_player", "float", "1") + value("scope", "int", "1") +
                          value("scope_min_fov", "float", "6") +
                          value("scope_max_fov", "float", "24") + value("soundfireid", "int", "2"));
    const std::string document = object("weapons", body + value("weaponcount", "int", "5"));
    auto parsed = jc_parse_weapon_table(byte_span(document), "synthetic_weapons.bin");
    REQUIRE(parsed.has_value());
    return std::move(parsed.value());
}

// --- terrain ------------------------------------------------------------------

TerrainHeightfield make_grid_field(std::uint16_t sample) {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, sample);
    return field;
}

// --- scenes -------------------------------------------------------------------

JcCombatTarget agent_target(std::uint64_t id, float x, float y, float z) {
    JcCombatTarget target;
    target.kind = JcCombatTargetKind::agent;
    target.id = id;
    target.position = {x, y, z};
    target.radius = kJCCapsuleDefaultRadius;
    target.height = kJCCapsuleDefaultHeight;
    return target;
}

JCInputFrame input_frame(std::uint32_t actions, std::int8_t look_yaw = 0,
                         std::int8_t look_pitch = 0) {
    JCInputFrame frame;
    frame.actions = actions;
    frame.look_yaw = look_yaw;
    frame.look_pitch = look_pitch;
    return frame;
}

JCPlayerState player_at(float x, float y, float z) {
    JCPlayerState state;
    state.position = {x, y, z};
    state.grounded = true;
    return state;
}

// A session moved to Playing without a mission (the flow transitions alone).
std::unique_ptr<JCGameSession> create_playing_session() {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    JCGameSession *session = made.value().get();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Playing);
    return std::move(made.value());
}

// A session with one started mission, moved to Playing (start_mission
// requires the FrontEnd state, so the boot event comes first).
std::unique_ptr<JCGameSession> create_mission_session(MissionDefinition definition) {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    JCGameSession *session = made.value().get();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->start_mission(std::move(definition)).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Playing);
    return std::move(made.value());
}

ActorHandle register_actor_at(JCGameSession &session, SpawnIndex index, ActorKind kind, float x,
                              float y, float z) {
    ActorDefinition definition;
    definition.spawn_index = index;
    definition.kind = kind;
    definition.prototype_reference = "synthetic.ee";
    definition.transform.authored = true;
    // Identity basis, translation in values 9..11 (the Matrix4x3 layout).
    definition.transform.values = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, x, y, z};
    auto handle = session.entity_registry().register_actor(definition);
    REQUIRE(handle.has_value());
    return handle.value();
}

// A minimal mission with one objective completed by `complete_token`.
MissionDefinition make_objective_definition(std::string complete_token) {
    MissionDefinition definition;
    MissionObject object;
    object.root_index = 0;
    object.class_name = "CObjective";
    MissionObjectiveFields fields;
    fields.objective_key = "obj_a";
    fields.add_tokens = {"obj_add"};
    fields.complete_tokens = {std::move(complete_token)};
    object.objective = std::move(fields);
    definition.objects.push_back(std::move(object));
    definition.source = "synthetic.bl";
    return definition;
}

} // namespace

// --- segment primitives -------------------------------------------------------

TEST_CASE("segment/capsule hits the near actor of two on one ray", "[combat][trace]") {
    const JcCombatVec3 from{0.0f, 1.52f, 0.0f};
    const JcCombatVec3 to{0.0f, 1.52f, 40.0f};
    const JcSegmentHit near_hit =
        jc_segment_capsule(from, to, JcCombatVec3{0.0f, 0.0f, 5.0f}, 0.35f, 1.8f);
    const JcSegmentHit far_hit =
        jc_segment_capsule(from, to, JcCombatVec3{0.0f, 0.0f, 10.0f}, 0.35f, 1.8f);
    REQUIRE(near_hit.hit);
    REQUIRE(far_hit.hit);
    CHECK(near_hit.t < far_hit.t);
    CHECK(near_hit.t == Approx((5.0f - 0.35f) / 40.0f).margin(0.01f));
    // A ray beside both misses.
    const JcSegmentHit miss =
        jc_segment_capsule(from, to, JcCombatVec3{5.0f, 0.0f, 5.0f}, 0.35f, 1.8f);
    CHECK_FALSE(miss.hit);
    // A degenerate segment and a non-positive dimension never hit.
    CHECK_FALSE(jc_segment_capsule(from, from, JcCombatVec3{0.0f, 0.0f, 5.0f}, 0.35f, 1.8f).hit);
    CHECK_FALSE(jc_segment_capsule(from, to, JcCombatVec3{0.0f, 0.0f, 5.0f}, 0.0f, 1.8f).hit);
}

TEST_CASE("segment/box respects the OBB rotation", "[combat][trace]") {
    const JcCombatVec3 from{0.0f, 1.0f, -5.0f};
    const JcCombatVec3 to{0.0f, 1.0f, 5.0f};
    const JcCombatVec3 center{0.0f, 1.0f, 0.0f};
    const JcCombatVec3 half{0.5f, 1.0f, 2.0f};
    const std::array<float, 9> identity{1, 0, 0, 0, 1, 0, 0, 0, 1};
    const JcSegmentHit straight = jc_segment_box(from, to, center, half, identity);
    REQUIRE(straight.hit);
    CHECK(straight.t == Approx((5.0f - 2.0f) / 10.0f).margin(0.001f));
    CHECK(straight.normal[2] == Approx(-1.0f));
    // Rotate the box 90 degrees about Y: its long axis now lies along X, so the
    // same ray passes through the thin 0.5 m side.
    const std::array<float, 9> rotated{0, 0, 1, 0, 1, 0, -1, 0, 0};
    const JcSegmentHit rotated_hit = jc_segment_box(from, to, center, half, rotated);
    REQUIRE(rotated_hit.hit);
    CHECK(rotated_hit.t == Approx((5.0f - 0.5f) / 10.0f).margin(0.001f));
    // A ray beside the box misses.
    CHECK_FALSE(jc_segment_box(JcCombatVec3{3.0f, 1.0f, -5.0f}, JcCombatVec3{3.0f, 1.0f, 5.0f},
                               center, half, identity)
                    .hit);
}

TEST_CASE("segment/terrain marches the heightfield", "[combat][trace]") {
    const TerrainHeightfield field = make_grid_field(0); // flat ground at 0 m
    const JcSegmentHit hit = jc_segment_terrain({0.0f, 5.0f, 0.0f}, {0.0f, -5.0f, 0.0f}, field,
                                                TerrainSourceSlot::Physics);
    REQUIRE(hit.hit);
    CHECK(hit.t == Approx(0.5f).margin(0.01f));
    CHECK(hit.point[1] == Approx(0.0f).margin(0.05f));
    CHECK(hit.normal[1] > 0.9f);
    // Above ground the whole way: no hit.
    CHECK_FALSE(jc_segment_terrain({0.0f, 5.0f, 0.0f}, {0.0f, 1.0f, 10.0f}, field,
                                   TerrainSourceSlot::Physics)
                    .hit);
}

// --- scene trace --------------------------------------------------------------

TEST_CASE("scene trace is nearest-hit and insertion-order independent", "[combat][trace]") {
    JCCombatScene scene;
    scene.targets.push_back(agent_target(10, 0.0f, 0.0f, 5.0f));
    scene.targets.push_back(agent_target(20, 0.0f, 0.0f, 10.0f));
    const JcCombatHit first = jc_combat_trace(scene, {0.0f, 1.52f, 0.0f}, {0.0f, 1.52f, 40.0f});
    REQUIRE(first.hit);
    CHECK(first.kind == JcCombatHitKind::agent);
    CHECK(first.id == 10);
    // Reverse insertion order: the same nearest actor wins.
    std::swap(scene.targets[0], scene.targets[1]);
    const JcCombatHit second = jc_combat_trace(scene, {0.0f, 1.52f, 0.0f}, {0.0f, 1.52f, 40.0f});
    REQUIRE(second.hit);
    CHECK(second.id == 10);
    CHECK(second.t == first.t);
    // Disabled and dead targets are skipped.
    scene.targets[1].enabled = false; // the near one after the swap
    const JcCombatHit third = jc_combat_trace(scene, {0.0f, 1.52f, 0.0f}, {0.0f, 1.52f, 40.0f});
    REQUIRE(third.hit);
    CHECK(third.id == 20);
    scene.targets[1].enabled = true;
    scene.targets[1].alive = false;
    CHECK(jc_combat_trace(scene, {0.0f, 1.52f, 0.0f}, {0.0f, 1.52f, 40.0f}).id == 20);
}

TEST_CASE("scene trace prefers terrain over an equal-distance actor", "[combat][trace]") {
    TerrainHeightfield field = make_grid_field(0);
    JCCombatScene scene;
    scene.terrain = &field;
    // The ray starts at the ground plane: terrain hits at t = 0 and an actor
    // capsule containing the start also hits at t = 0; terrain (rank 0) wins.
    scene.targets.push_back(agent_target(7, 0.0f, 0.0f, 0.0f));
    const JcCombatHit hit = jc_combat_trace(scene, {0.0f, 0.0f, 0.0f}, {0.0f, 1.52f, 10.0f});
    REQUIRE(hit.hit);
    CHECK(hit.kind == JcCombatHitKind::terrain);
    CHECK(hit.id == 0);
}

// --- combat state machine -----------------------------------------------------

TEST_CASE("weapon configure selects the first row and fills its magazine", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2, 1}));
    const JcWeaponRecord *weapon = jc_combat_weapon(combat);
    REQUIRE(weapon != nullptr);
    CHECK(weapon->id == 2);
    CHECK(jc_combat_ammo(combat) == 30);
    // A rejected configure leaves the state untouched.
    const std::uint64_t before = jc_combat_state_hash(combat);
    CHECK_FALSE(jc_combat_configure(combat, &table, {2, 99}));
    CHECK(jc_combat_state_hash(combat) == before);
    CHECK_FALSE(jc_combat_configure(combat, nullptr, {2}));
}

TEST_CASE("fire consumes a round and starts the decoded firerate cooldown", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    // 0.15 s at 120 Hz = exactly 18 ticks.
    const JcCombatTick first = jc_combat_step(combat, input_frame(kJCInputActionAttack));
    CHECK(first.fired);
    CHECK(first.ammo == 29);
    CHECK(combat.cooldown_ticks == 18);
    CHECK(combat.last_muzzle_effect == "WP_R_MZ");
    CHECK(combat.last_fire_sound_id == 2);
    // Held: no shot while the cooldown runs.
    for (int i = 0; i < 17; ++i) {
        CHECK_FALSE(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    }
    // The 18th tick after the shot fires again.
    CHECK(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    CHECK(jc_combat_ammo(combat) == 28);
}

TEST_CASE("click-fire rows require a fresh press", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {1}));
    CHECK(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    // Held past the (0.5 s) cooldown: still no shot without a new edge.
    for (int i = 0; i < 61; ++i) {
        CHECK_FALSE(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    }
    CHECK_FALSE(jc_combat_step(combat, input_frame(0)).fired);
    CHECK(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
}

TEST_CASE("reload is a fixed-tick pause that refills the magazine", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    REQUIRE(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    // 1.2 s reload = 144 ticks (the starting tick consumes one).
    const JcCombatTick started = jc_combat_step(combat, input_frame(kJCInputActionReload));
    CHECK(started.reload_started);
    CHECK(combat.reloading);
    int ticks = 0;
    JcCombatTick tick;
    do {
        tick = jc_combat_step(combat, input_frame(kJCInputActionAttack));
        ++ticks;
        CHECK_FALSE(tick.fired); // no firing while reloading, trigger held
    } while (combat.reloading && ticks < 200);
    CHECK(tick.reload_finished);
    CHECK(ticks == 143);
    CHECK_FALSE(combat.reloading);
    CHECK(jc_combat_ammo(combat) == 30);
}

TEST_CASE("weapon switch cycles the loadout and keeps per-slot ammo", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2, 1}));
    REQUIRE(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    CHECK(jc_combat_ammo(combat) == 29);
    const JcCombatTick switched = jc_combat_step(combat, input_frame(kJCInputActionSwitchWeapon));
    CHECK(switched.switched);
    REQUIRE(jc_combat_weapon(combat) != nullptr);
    CHECK(jc_combat_weapon(combat)->id == 1);
    CHECK(jc_combat_ammo(combat) == 15);
    // Switching back sees the rifle's consumed round.
    REQUIRE(jc_combat_step(combat, input_frame(0)).switched == false);
    REQUIRE(jc_combat_step(combat, input_frame(kJCInputActionSwitchWeapon)).switched);
    CHECK(jc_combat_weapon(combat)->id == 2);
    CHECK(jc_combat_ammo(combat) == 29);
    // A single-slot loadout never switches.
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    CHECK_FALSE(jc_combat_step(combat, input_frame(kJCInputActionSwitchWeapon)).switched);
}

TEST_CASE("aim holds and zoom uses the decoded scope FOV", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    CHECK(jc_combat_zoom_fov(combat) == 0.0f);
    const JcCombatTick started = jc_combat_step(combat, input_frame(kJCInputActionAim));
    CHECK(started.aim_started);
    CHECK(combat.aiming);
    // The rifle is not scoped: aiming does not zoom.
    CHECK(jc_combat_zoom_fov(combat) == 0.0f);
    const JcCombatTick stopped = jc_combat_step(combat, input_frame(0));
    CHECK(stopped.aim_stopped);
    CHECK_FALSE(combat.aiming);
    // The scoped sniper row zooms to the decoded wide scope FOV while aiming.
    REQUIRE(jc_combat_configure(combat, &table, {19}));
    jc_combat_step(combat, input_frame(kJCInputActionAim));
    CHECK(jc_combat_zoom_fov(combat) == Approx(24.0f));
    jc_combat_step(combat, input_frame(0));
    CHECK(jc_combat_zoom_fov(combat) == 0.0f);
}

TEST_CASE("look axes steer the aim direction", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    const JcCombatVec3 forward = jc_combat_forward(combat);
    CHECK(forward[0] == Approx(0.0f));
    CHECK(forward[2] == Approx(1.0f));
    jc_combat_step(combat, input_frame(0, 127, 0));
    const JcCombatVec3 turned = jc_combat_forward(combat);
    CHECK(turned[0] > 0.0f); // yaw right turns toward +x
    CHECK(turned[2] > 0.0f);
    // Pitch clamps short of vertical.
    for (int i = 0; i < 200; ++i) {
        jc_combat_step(combat, input_frame(0, 0, 127));
    }
    CHECK(combat.pitch <= kJcCombatMaxPitch);
    CHECK(jc_combat_forward(combat)[1] > 0.9f);
}

TEST_CASE("melee swings on the edge with the native interval", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    CHECK(jc_combat_step(combat, input_frame(kJCInputActionMelee)).melee);
    CHECK(combat.melee_swings == 1);
    // Held: no second swing inside the 60-tick interval.
    for (int i = 0; i < 59; ++i) {
        CHECK_FALSE(jc_combat_step(combat, input_frame(kJCInputActionMelee)).melee);
    }
    CHECK(jc_combat_step(combat, input_frame(0)).melee == false);
    CHECK(jc_combat_step(combat, input_frame(kJCInputActionMelee)).melee);
}

TEST_CASE("combat state hash is deterministic and input-sensitive", "[combat][state]") {
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat a;
    JcPlayerCombat b;
    REQUIRE(jc_combat_configure(a, &table, {2, 1}));
    REQUIRE(jc_combat_configure(b, &table, {2, 1}));
    const std::array<JCInputFrame, 4> frames{input_frame(kJCInputActionAttack),
                                             input_frame(kJCInputActionAim, 10, 0), input_frame(0),
                                             input_frame(kJCInputActionReload)};
    for (const JCInputFrame &frame : frames) {
        jc_combat_step(a, frame);
        jc_combat_step(b, frame);
    }
    CHECK(jc_combat_state_hash(a) == jc_combat_state_hash(b));
    jc_combat_step(b, input_frame(kJCInputActionAttack));
    CHECK(jc_combat_state_hash(a) != jc_combat_state_hash(b));
}

// --- damageable core ----------------------------------------------------------

TEST_CASE("damage splits armour first then health", "[damage]") {
    JcDamageable target;
    target.health = {100.0f, 100.0f, 30.0f, 30.0f, true};
    const JcDamageResult result = jc_apply_damage(target, 50.0f, JcDamageSource::weapon, 7);
    CHECK(result.armour_damage == Approx(30.0f));
    CHECK(result.health_damage == Approx(20.0f));
    CHECK_FALSE(result.died);
    CHECK(target.health.armour == Approx(0.0f));
    CHECK(target.health.current == Approx(80.0f));
    CHECK(target.health.alive);
}

TEST_CASE("invulnerability and the destroyed state block damage", "[damage]") {
    JcDamageable target;
    target.invulnerable = true;
    const JcDamageResult blocked = jc_apply_damage(target, 10.0f, JcDamageSource::weapon, 1);
    CHECK(blocked.blocked);
    CHECK_FALSE(blocked.died);
    CHECK(target.health.current == Approx(100.0f));
    target.invulnerable = false;
    target.health.current = 5.0f;
    target.death_tokens = {"a_killed", "obj_done"};
    const JcDamageResult died = jc_apply_damage(target, 50.0f, JcDamageSource::weapon, 9);
    CHECK(died.died);
    CHECK(died.tokens_emitted == 2);
    CHECK(target.destroyed_tick == 9);
    CHECK(jc_damageable_destroyed(target));
    // A dead target takes no further damage.
    const JcDamageResult again = jc_apply_damage(target, 50.0f, JcDamageSource::weapon, 10);
    CHECK(again.blocked);
    CHECK_FALSE(again.died);
}

TEST_CASE("non-finite and negative damage is rejected without mutation", "[damage]") {
    JcDamageable target;
    const std::uint64_t before = jc_damageable_hash(target);
    const float bad[] = {std::numeric_limits<float>::quiet_NaN(),
                         std::numeric_limits<float>::infinity(), -5.0f, 0.0f};
    for (const float amount : bad) {
        const JcDamageResult result = jc_apply_damage(target, amount, JcDamageSource::weapon, 1);
        CHECK(result.requested == 0.0f);
        CHECK_FALSE(result.blocked); // invalid input, not an invulnerable target
        CHECK_FALSE(result.died);
    }
    CHECK(jc_damageable_hash(target) == before);
}

TEST_CASE("damageable restore clears death and refills", "[damage]") {
    JcDamageable target;
    target.health = {1.0f, 50.0f, 0.0f, 10.0f, true};
    target.destroyed_lod = "wreck.lod";
    target.death_tokens = {"boom"};
    REQUIRE(jc_apply_damage(target, 5.0f, JcDamageSource::explosion, 3).died);
    jc_damageable_restore(target);
    CHECK(target.health.alive);
    CHECK(target.health.current == Approx(50.0f));
    CHECK(target.health.armour == Approx(10.0f));
    CHECK(target.destroyed_tick == 0);
    CHECK(target.destroyed_lod == "wreck.lod"); // authored data is kept
}

TEST_CASE("damage curves: fall, vehicle, explosion", "[damage]") {
    CHECK(jc_fall_damage(0.0f) == 0.0f);
    CHECK(jc_fall_damage(kJcFallSafeSpeed) == 0.0f);
    CHECK(jc_fall_damage(kJcFallSafeSpeed + 10.0f) == Approx(10.0f * kJcFallDamagePerSpeed));
    CHECK(jc_fall_damage(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(jc_vehicle_impact_damage(kJcVehicleSafeSpeed) == 0.0f);
    CHECK(jc_vehicle_impact_damage(kJcVehicleSafeSpeed + 2.0f) ==
          Approx(2.0f * kJcVehicleDamagePerSpeed));
    CHECK(jc_explosion_damage(100.0f, 10.0f, 0.0f) == Approx(100.0f));
    CHECK(jc_explosion_damage(100.0f, 10.0f, 5.0f) == Approx(50.0f));
    CHECK(jc_explosion_damage(100.0f, 10.0f, 10.0f) == 0.0f);
    CHECK(jc_explosion_damage(100.0f, 10.0f, 99.0f) == 0.0f);
}

// --- shot resolution ------------------------------------------------------------

TEST_CASE("hitscan resolves the nearest actor and skips walls behind it", "[combat][shot]") {
    const TerrainHeightfield field = make_grid_field(0);
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {2}));
    REQUIRE(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    JCCombatScene scene;
    scene.terrain = &field;
    scene.targets.push_back(agent_target(10, 0.0f, 0.0f, 10.0f));
    scene.targets.push_back(agent_target(20, 0.0f, 0.0f, 20.0f));
    const JCPlayerState player = player_at(0.0f, 0.9f, 0.0f);
    const JcShotResult shot = jc_combat_fire(combat, scene, player);
    REQUIRE(shot.fired);
    CHECK(shot.weapon_id == 2);
    CHECK(shot.pellets == 1);
    REQUIRE(shot.hits == 1);
    CHECK(shot.nearest.id == 10);
    CHECK(shot.damage == Approx(40.0f));
    // A second call without a new trigger pull is a no-op.
    CHECK_FALSE(jc_combat_fire(combat, scene, player).fired);
}

TEST_CASE("pellet rows trace every pellet deterministically", "[combat][shot]") {
    const TerrainHeightfield field = make_grid_field(0);
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat a;
    JcPlayerCombat b;
    REQUIRE(jc_combat_configure(a, &table, {3}));
    REQUIRE(jc_combat_configure(b, &table, {3}));
    JCCombatScene scene;
    scene.terrain = &field;
    // A wide box behind a short distance so spread still hits it.
    scene.targets.push_back(agent_target(10, 0.0f, 0.0f, 8.0f));
    scene.targets.back().radius = 3.0f;
    const JCPlayerState player = player_at(0.0f, 0.9f, 0.0f);
    REQUIRE(jc_combat_step(a, input_frame(kJCInputActionAttack)).fired);
    REQUIRE(jc_combat_step(b, input_frame(kJCInputActionAttack)).fired);
    const JcShotResult first = jc_combat_fire(a, scene, player);
    const JcShotResult second = jc_combat_fire(b, scene, player);
    CHECK(first.pellets == 10);
    CHECK(first.hits == second.hits);
    CHECK(first.damage == Approx(second.damage));
    CHECK(first.nearest.id == second.nearest.id);
    for (std::size_t pellet = 0; pellet < kJcCombatMaxPellets; ++pellet) {
        CHECK(first.pellet_hits[pellet].hit.id == second.pellet_hits[pellet].hit.id);
    }
}

TEST_CASE("projectile rows step a ballistic path", "[combat][shot]") {
    const TerrainHeightfield field = make_grid_field(0);
    const JcWeaponTable table = make_weapon_table();
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {6}));
    REQUIRE(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    JCCombatScene scene;
    scene.terrain = &field;
    scene.targets.push_back(agent_target(10, 0.0f, 0.0f, 30.0f));
    scene.targets.back().radius = 1.5f;
    // Aim level from ~1.5 m: the rocket drops, so aiming slightly up hits.
    combat.pitch = 0.05f;
    const JcShotResult shot = jc_combat_fire(combat, scene, player_at(0.0f, 0.9f, 0.0f));
    REQUIRE(shot.fired);
    CHECK(shot.pellets == 1);
    CHECK(shot.area_radius == Approx(5.0f));
    // Deterministic: same state -> same impact.
    JcPlayerCombat replay;
    REQUIRE(jc_combat_configure(replay, &table, {6}));
    replay.pitch = 0.05f;
    REQUIRE(jc_combat_step(replay, input_frame(kJCInputActionAttack)).fired);
    const JcShotResult again = jc_combat_fire(replay, scene, player_at(0.0f, 0.9f, 0.0f));
    CHECK(again.impact == shot.impact);
    CHECK(again.hits == shot.hits);
}

// --- session wiring -------------------------------------------------------------

TEST_CASE("session shot damages the nearest actor through the registry", "[combat][session]") {
    const JcWeaponTable table = make_weapon_table();
    std::unique_ptr<JCGameSession> session = create_playing_session();
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({2}).has_value());
    register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
    register_actor_at(*session, 20, ActorKind::agent, 0.0f, 0.0f, 20.0f);
    auto stepped = session->step(input_frame(kJCInputActionAttack));
    REQUIRE(stepped.has_value());
    const JCGameSnapshot &snapshot = stepped.value();
    CHECK(snapshot.combat.weapon_id == 2);
    CHECK(snapshot.combat.shots == 1);
    CHECK(snapshot.combat.ammo == 29);
    CHECK(snapshot.combat.last_hit_kind == static_cast<int>(JcCombatHitKind::agent));
    CHECK(snapshot.combat.last_hit_id == 10);
    const auto near_record = session->entity_registry().lookup(10);
    const auto far_record = session->entity_registry().lookup(20);
    REQUIRE(near_record.has_value());
    REQUIRE(far_record.has_value());
    CHECK(near_record->damage.health.current == Approx(60.0f));
    CHECK(far_record->damage.health.current == Approx(100.0f));
}

TEST_CASE("killed actor records the destroyed lod and feeds death tokens to the VM",
          "[combat][session]") {
    const JcWeaponTable table = make_weapon_table();
    std::unique_ptr<JCGameSession> session =
        create_mission_session(make_objective_definition("actor_killed"));
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({2}).has_value());
    register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
    auto configured =
        session->configure_actor_damage(10, 30.0f, "wreck.lod", "wreck.pfx", {"actor_killed"});
    REQUIRE(configured.has_value());
    CHECK(configured.value().damage.health.current == Approx(30.0f));
    REQUIRE(session->mission() != nullptr);
    MissionToken add_token;
    add_token.text = "obj_add";
    REQUIRE(session->process_token(add_token).has_value());
    CHECK(session->mission()->objectives().size() == 1);
    CHECK(session->mission()->objectives()[0].status == MissionObjectiveStatus::active);
    // One rifle round (40 damage) destroys a 30-health actor.
    auto stepped = session->step(input_frame(kJCInputActionAttack));
    REQUIRE(stepped.has_value());
    CHECK(stepped.value().combat.destroyed_actors == 1);
    CHECK(stepped.value().combat.last_destroyed_spawn_index == 10);
    CHECK(stepped.value().combat.last_destroyed_lod == "wreck.lod");
    CHECK(session->mission()->objectives()[0].status == MissionObjectiveStatus::completed);
    const auto record = session->entity_registry().lookup(10);
    REQUIRE(record.has_value());
    CHECK(jc_damageable_destroyed(record->damage));
}

TEST_CASE("invulnerable actor ignores hits", "[combat][session]") {
    const JcWeaponTable table = make_weapon_table();
    std::unique_ptr<JCGameSession> session = create_playing_session();
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({2}).has_value());
    register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
    JcDamageable damage;
    damage.invulnerable = true;
    REQUIRE(session->entity_registry().set_actor_damageable(10, damage).has_value());
    REQUIRE(session->step(input_frame(kJCInputActionAttack)).has_value());
    const auto record = session->entity_registry().lookup(10);
    REQUIRE(record.has_value());
    CHECK(record->damage.health.current == Approx(100.0f));
}

TEST_CASE("player damage, death and non-finite rejection", "[combat][session]") {
    std::unique_ptr<JCGameSession> session = create_playing_session();
    const auto half = session->damage_player(40.0f, JcDamageSource::weapon);
    REQUIRE(half.has_value());
    CHECK(half.value().health_damage == Approx(40.0f));
    CHECK(session->player_damageable().health.current == Approx(60.0f));
    const auto rejected =
        session->damage_player(std::numeric_limits<float>::quiet_NaN(), JcDamageSource::weapon);
    CHECK_FALSE(rejected.has_value());
    CHECK(session->player_damageable().health.current == Approx(60.0f));
    const auto killed = session->damage_player(100.0f, JcDamageSource::explosion);
    REQUIRE(killed.has_value());
    CHECK(killed.value().died);
    CHECK(session->player_damageable().health.alive == false);
    CHECK(session->current_snapshot().combat.dead);
    CHECK(session->current_snapshot().combat.deaths == 1);
    // A dead player takes no further damage and does not double-count.
    const auto again = session->damage_player(10.0f, JcDamageSource::weapon);
    REQUIRE(again.has_value());
    CHECK(again.value().blocked);
    CHECK(session->current_snapshot().combat.deaths == 1);
}

TEST_CASE("a long fall applies fall damage through the session", "[combat][session]") {
    std::unique_ptr<JCGameSession> session = create_playing_session();
    // A floor to land on (no terrain is attached in this test).
    JCStaticBoxDesc floor;
    floor.center = {0.0f, -0.5f, 0.0f};
    floor.half_extents = {50.0f, 0.5f, 50.0f};
    REQUIRE(session->add_static_box(floor).has_value());
    JCPlayerState airborne;
    airborne.position = {0.0f, 50.0f, 0.0f};
    airborne.velocity = {0.0f, -10.0f, 0.0f};
    airborne.grounded = false;
    session->set_player_state(airborne);
    // Step until the capsule lands (the terrain is empty: ground is the
    // capsule's own floor at the spawn height 0).
    bool landed = false;
    for (int i = 0; i < 600 && !landed; ++i) {
        auto stepped = session->step(input_frame(0));
        REQUIRE(stepped.has_value());
        landed = stepped.value().player.grounded;
    }
    REQUIRE(landed);
    CHECK(session->player_damageable().health.current < 100.0f);
    CHECK(session->current_snapshot().combat.health < 100.0f);
}

TEST_CASE("session shot damages a vehicle proxy", "[combat][session]") {
    const JcWeaponTable table = make_weapon_table();
    std::unique_ptr<JCGameSession> session = create_playing_session();
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({2}).has_value());
    register_actor_at(*session, 30, ActorKind::vehicle, 0.0f, 0.0f, 10.0f);
    auto stepped = session->step(input_frame(kJCInputActionAttack));
    REQUIRE(stepped.has_value());
    CHECK(stepped.value().combat.last_hit_kind == static_cast<int>(JcCombatHitKind::vehicle));
    CHECK(stepped.value().combat.last_hit_id == 30);
    const auto record = session->entity_registry().lookup(30);
    REQUIRE(record.has_value());
    CHECK(record->damage.health.current == Approx(60.0f));
}

TEST_CASE("every damage source routes through the actor damageable", "[combat][session]") {
    std::unique_ptr<JCGameSession> session = create_playing_session();
    register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
    const JcDamageSource sources[] = {JcDamageSource::weapon, JcDamageSource::explosion,
                                      JcDamageSource::vehicle, JcDamageSource::fall};
    float expected = 100.0f;
    for (const JcDamageSource source : sources) {
        auto applied = session->damage_actor(10, 5.0f, source);
        REQUIRE(applied.has_value());
        CHECK(applied.value().health_damage == Approx(5.0f));
        expected -= 5.0f;
        const auto record = session->entity_registry().lookup(10);
        REQUIRE(record.has_value());
        CHECK(record->damage.health.current == Approx(expected));
    }
    // Unknown spawn index is a structured out_of_range, not a crash.
    const auto missing = session->damage_actor(99, 5.0f, JcDamageSource::weapon);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("session combat hash is deterministic and input-sensitive", "[combat][session]") {
    const JcWeaponTable table = make_weapon_table();
    auto run = [&table](bool fire) {
        std::unique_ptr<JCGameSession> session = create_playing_session();
        session->attach_weapon_table(&table);
        REQUIRE(session->set_combat_loadout({2, 1}).has_value());
        register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
        std::uint64_t hash = 0;
        for (int i = 0; i < 5; ++i) {
            const JCInputFrame frame =
                fire && i == 0 ? input_frame(kJCInputActionAttack) : input_frame(0);
            auto stepped = session->step(frame);
            REQUIRE(stepped.has_value());
            hash = stepped.value().state_hash;
        }
        return hash;
    };
    const std::uint64_t a = run(true);
    const std::uint64_t b = run(true);
    const std::uint64_t c = run(false);
    CHECK(a == b);
    CHECK(a != c);
}

// --- optional corpus gate (opt-in via JC_GAME_ROOT; self-skips in CI) ---------

TEST_CASE("corpus: real weapon numbers drive a deterministic hit test", "[combat][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    auto loaded = jc_load_weapon_table(reader.value());
    REQUIRE(loaded);
    const JcWeaponTable &table = loaded.value();

    // The shipped Assault Rifle row (weapon_1) numbers.
    const JcWeaponRecord *rifle = table.by_id(2);
    REQUIRE(rifle != nullptr);
    CHECK(rifle->name == "Assault Rifle");
    CHECK(rifle->magazine == 30);
    CHECK(rifle->fire_interval == Approx(0.15f));
    CHECK(rifle->range == Approx(100.0f));
    CHECK(rifle->damage_player == Approx(40.0f));

    // Agent weapon resolution through the W6.1 seam, then the combat state.
    AgentPrototype agent;
    agent.weapon_id = 2;
    const JcWeaponRecord *resolved = jc_weapon_for_agent(table, agent);
    REQUIRE(resolved != nullptr);
    CHECK(resolved->id == 2);
    JcPlayerCombat combat;
    REQUIRE(jc_combat_configure(combat, &table, {resolved->id}));
    CHECK(jc_combat_step(combat, input_frame(kJCInputActionAttack)).fired);
    CHECK(combat.cooldown_ticks == 18); // 0.15 s at 120 Hz

    // A deterministic hit against a fixed synthetic scene: the near actor at
    // 10 m is hit by the exact rifle ray, the 20 m one behind is not.
    TerrainHeightfield field = make_grid_field(0);
    JCCombatScene scene;
    scene.terrain = &field;
    scene.targets.push_back(agent_target(10, 0.0f, 0.0f, 10.0f));
    scene.targets.push_back(agent_target(20, 0.0f, 0.0f, 20.0f));
    const JcShotResult shot = jc_combat_fire(combat, scene, player_at(0.0f, 0.9f, 0.0f));
    REQUIRE(shot.hits == 1);
    CHECK(shot.nearest.id == 10);
    CHECK(shot.damage == Approx(40.0f));
}
