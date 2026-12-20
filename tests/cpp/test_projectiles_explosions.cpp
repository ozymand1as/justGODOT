// W6.5 projectile / explosive / material mapping tests
// (docs/playability-plan.md W6.5).
//
// Synthetic fixtures only in the base run: hand-built combat scenes, weapon
// rows and in-memory sessions. No Godot, no Jolt, no wall clock, no
// randomness, no original assets.
//
// Gates:
// - the material impact mapping (the four documented section 5.7 outcomes),
// - ballistic flight, impact and range expiry determinism,
// - explosion area damage with the documented LOS/cover rule,
// - explosive placement classification (timed/triggered/remote) and the
//   grenade-manager token hook,
// - session wiring: placement, remote detonation, snapshot/hash determinism,
// - dithered death: two sessions produce the same ragdoll pose hash.

#include "assets/weapon_reader.hpp"
#include "runtime/combat.hpp"
#include "runtime/damageable.hpp"
#include "runtime/game_session.hpp"
#include "runtime/projectiles.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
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

// Two rows: id 1 a timed grenade (bullet type 11), id 2 a remote charge.
JcWeaponTable make_explosive_weapon_table() {
    const std::string body =
        weapon_record(
            1, "Grenade",
            value("bullettype", "int", "11") + value("magazinesize", "int", "5") +
                value("firerate", "float", "0.5") + value("ammo_max_damage_player", "float", "80") +
                value("ammo_area_damage_radius", "float", "6") +
                value("ammo_max_range", "float", "50") + value("ammo_velocity", "float", "20") +
                value("fireeffectid1", "string", "WP_G_MZ") + value("soundfireid", "int", "7")) +
        weapon_record(
            2, "Remote Charge",
            value("bullettype", "int", "12") + value("magazinesize", "int", "2") +
                value("firerate", "float", "1") + value("ammo_max_damage_player", "float", "200") +
                value("ammo_area_damage_radius", "float", "4") + value("click_fire", "int", "1")) +
        weapon_record(
            3, "Rocket Launcher",
            value("bullettype", "int", "11") + value("magazinesize", "int", "2") +
                value("firerate", "float", "1") + value("ammo_max_damage_player", "float", "150") +
                value("ammo_area_damage_radius", "float", "5") +
                value("ammo_max_range", "float", "100") + value("ammo_velocity", "float", "50"));
    const std::string document = object("weapons", body + value("weaponcount", "int", "3"));
    auto parsed = jc_parse_weapon_table(byte_span(document), "synthetic_weapons.bin");
    REQUIRE(parsed.has_value());
    return std::move(parsed.value());
}

JcWeaponRecord explosive_row(std::string name, int bullet_type) {
    JcWeaponRecord row;
    row.id = 1;
    row.name = std::move(name);
    row.bullet_type = bullet_type;
    row.ammo_velocity = 30.0f;
    row.range = 80.0f;
    row.damage_player = 120.0f;
    row.area_radius = 6.0f;
    row.fire_interval = 0.5f;
    row.magazine = 4;
    row.pellets = 1;
    return row;
}

JCInputFrame input_frame(std::uint32_t actions) {
    JCInputFrame frame;
    frame.actions = actions;
    return frame;
}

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

ActorHandle register_actor_at(JCGameSession &session, SpawnIndex index, ActorKind kind, float x,
                              float y, float z) {
    ActorDefinition definition;
    definition.spawn_index = index;
    definition.kind = kind;
    definition.prototype_reference = "synthetic.ee";
    definition.transform.authored = true;
    definition.transform.values = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, x, y, z};
    auto handle = session.entity_registry().register_actor(definition);
    REQUIRE(handle.has_value());
    return handle.value();
}

} // namespace

// --- material mapping ---------------------------------------------------------

TEST_CASE("material hit mapping keeps the four documented outcomes", "[projectile][material]") {
    CHECK(jc_surface_material_from_token("rock") == JcSurfaceMaterial::rock);
    CHECK(jc_surface_material_from_token("SAND") == JcSurfaceMaterial::sand);
    CHECK(jc_surface_material_from_token("Water") == JcSurfaceMaterial::water);
    CHECK(jc_surface_material_from_token("metal") == JcSurfaceMaterial::metal);
    CHECK(jc_surface_material_from_token("wood") == JcSurfaceMaterial::wood);
    CHECK(jc_surface_material_from_token("flesh") == JcSurfaceMaterial::flesh);
    CHECK(jc_surface_material_from_token("concrete") == JcSurfaceMaterial::concrete);
    CHECK(jc_surface_material_from_token("") == JcSurfaceMaterial::unknown);
    CHECK(jc_surface_material_from_token("marble") == JcSurfaceMaterial::unknown);
    CHECK(std::string_view(jc_surface_material_name(JcSurfaceMaterial::sand)) == "sand");

    const JcMaterialHit rock =
        jc_material_hit_mapping(JcCombatHitKind::terrain, JcSurfaceMaterial::rock);
    CHECK(std::string_view(rock.effect_id) == "bullit_rock");
    CHECK(rock.sound_id == -1); // no shipped material -> sound table
    CHECK(jc_material_hit_mapping(JcCombatHitKind::terrain, JcSurfaceMaterial::sand).effect_id ==
          "bullit_sand");
    CHECK(jc_material_hit_mapping(JcCombatHitKind::terrain, JcSurfaceMaterial::water).effect_id ==
          "water_bullet");
    CHECK(jc_material_hit_mapping(JcCombatHitKind::static_body, JcSurfaceMaterial::unknown)
              .effect_id == "bullet_hit");
    // Kind supplies the native default material when the primitive has none;
    // only the documented material outcomes change the effect id.
    const JcMaterialHit agent =
        jc_material_hit_mapping(JcCombatHitKind::agent, JcSurfaceMaterial::unknown);
    CHECK(agent.material == JcSurfaceMaterial::flesh);
    CHECK(agent.effect_id == "bullet_hit");
    const JcMaterialHit vehicle =
        jc_material_hit_mapping(JcCombatHitKind::vehicle, JcSurfaceMaterial::unknown);
    CHECK(vehicle.material == JcSurfaceMaterial::metal);
    CHECK(vehicle.effect_id == "bullet_hit");

    // The scene primitive's material reaches the resolved hit.
    JCCombatScene scene;
    JcCombatStatic body;
    body.id = 3;
    body.center = {0.0f, 0.0f, 5.0f};
    body.half_extents = {2.0f, 2.0f, 0.5f};
    body.material = JcSurfaceMaterial::rock;
    scene.statics.push_back(body);
    const JcCombatHit hit = jc_combat_trace(scene, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 10.0f});
    REQUIRE(hit.hit);
    CHECK(hit.kind == JcCombatHitKind::static_body);
    CHECK(hit.material == JcSurfaceMaterial::rock);
    CHECK(jc_material_hit_mapping(hit.kind, hit.material).effect_id == "bullit_rock");
}

// --- projectile flight --------------------------------------------------------

TEST_CASE("projectile flight, impact and expiry are deterministic", "[projectile][flight]") {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, 0.0f);
    JCCombatScene scene;
    scene.terrain = &field;

    JcProjectileSpec spec;
    spec.speed = 50.0f;
    spec.max_range = 100.0f;
    spec.damage = 25.0f;
    JcProjectileManager first;
    JcProjectileManager second;
    const std::uint32_t first_id =
        jc_projectile_spawn(first, spec, {0.0f, 10.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
    const std::uint32_t second_id =
        jc_projectile_spawn(second, spec, {0.0f, 10.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
    REQUIRE(first_id == 1);
    REQUIRE(second_id == 1);
    std::vector<JcProjectileEvent> first_events;
    std::vector<JcProjectileEvent> second_events;
    for (int tick = 0; tick < 20; ++tick) {
        jc_projectile_step(first, scene, first_events);
        jc_projectile_step(second, scene, second_events);
    }
    REQUIRE(first.projectiles.size() == 1);
    CHECK(first.projectiles[0].position == second.projectiles[0].position);
    CHECK(first.projectiles[0].velocity == second.projectiles[0].velocity);
    CHECK(jc_projectile_manager_hash(first) == jc_projectile_manager_hash(second));
    // Gravity pulled the projectile down from the flat aim.
    CHECK(first.projectiles[0].position[1] < 10.0f);
    CHECK(first.projectiles[0].position[2] > 0.0f);

    // Impact against an agent capsule.
    JCCombatScene impact_scene;
    impact_scene.terrain = &field;
    JcCombatTarget target;
    target.kind = JcCombatTargetKind::agent;
    target.id = 42;
    target.position = {0.0f, 0.0f, 5.0f};
    target.radius = kJCCapsuleDefaultRadius;
    target.height = kJCCapsuleDefaultHeight;
    impact_scene.targets.push_back(target);
    JcProjectileManager impact_manager;
    REQUIRE(jc_projectile_spawn(impact_manager, spec, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}) == 1);
    std::vector<JcProjectileEvent> impact_events;
    for (int tick = 0; tick < 40 && impact_events.empty(); ++tick) {
        jc_projectile_step(impact_manager, impact_scene, impact_events);
    }
    REQUIRE(impact_events.size() == 1);
    CHECK(impact_events[0].kind == JcProjectileEventKind::impact);
    CHECK(impact_events[0].hit.hit);
    CHECK(impact_events[0].hit.kind == JcCombatHitKind::agent);
    CHECK(impact_events[0].hit.id == 42);
    CHECK(impact_events[0].material.material == JcSurfaceMaterial::flesh);
    CHECK(impact_events[0].base_damage == Approx(25.0f));
    CHECK(impact_manager.projectiles.empty());

    // Range expiry produces one `expired` event.
    JcProjectileSpec short_spec = spec;
    short_spec.max_range = 1.0f;
    JcProjectileManager expiry_manager;
    REQUIRE(jc_projectile_spawn(expiry_manager, short_spec, {0.0f, 10.0f, 0.0f},
                                {0.0f, 0.0f, 1.0f}) == 1);
    std::vector<JcProjectileEvent> expiry_events;
    for (int tick = 0; tick < 40 && expiry_events.empty(); ++tick) {
        jc_projectile_step(expiry_manager, scene, expiry_events);
    }
    REQUIRE(expiry_events.size() == 1);
    CHECK(expiry_events[0].kind == JcProjectileEventKind::expired);
    CHECK(expiry_manager.expired == 1);
    CHECK(expiry_manager.projectiles.empty());
}

// --- explosion area rule ------------------------------------------------------

TEST_CASE("explosion damage uses the documented LOS and cover rule", "[projectile][explosion]") {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, 0.0f);
    JCCombatScene los_scene;
    los_scene.terrain = &field;
    JcCombatStatic wall;
    wall.id = 7;
    wall.center = {-3.0f, 1.0f, 0.0f};
    wall.half_extents = {0.2f, 2.0f, 2.0f};
    los_scene.statics.push_back(wall);

    std::vector<JcExplosionTarget> targets;
    JcExplosionTarget clear;
    clear.kind = JcCombatTargetKind::agent;
    clear.id = 10;
    clear.point = {2.0f, 1.0f, 0.0f};
    targets.push_back(clear);
    JcExplosionTarget covered;
    covered.kind = JcCombatTargetKind::agent;
    covered.id = 20;
    covered.point = {-5.0f, 1.0f, 0.0f};
    targets.push_back(covered);

    const std::vector<JcExplosionHit> hits = jc_explosion_targets(
        los_scene, {0.0f, 1.0f, 0.0f}, 10.0f, 100.0f, targets, JcCombatTargetKind::agent, 0);
    REQUIRE(hits.size() == 2);
    CHECK(hits[0].id == 10);
    CHECK(hits[0].line_of_sight);
    CHECK(hits[0].damage == Approx(80.0f)); // 100 * (1 - 2/10)
    CHECK(hits[1].id == 20);
    CHECK_FALSE(hits[1].line_of_sight);
    CHECK(hits[1].damage == Approx(0.0f)); // cover blocks splash

    // The direct victim takes full damage through cover.
    const std::vector<JcExplosionHit> direct = jc_explosion_targets(
        los_scene, {0.0f, 1.0f, 0.0f}, 10.0f, 100.0f, targets, JcCombatTargetKind::agent, 20);
    REQUIRE(direct.size() == 2);
    CHECK(direct[1].id == 20);
    CHECK(direct[1].direct);
    CHECK(direct[1].damage == Approx(100.0f));

    // Out of radius candidates are never reported.
    JcExplosionTarget far;
    far.id = 30;
    far.point = {50.0f, 1.0f, 0.0f};
    targets.push_back(far);
    CHECK(jc_explosion_targets(los_scene, {0.0f, 1.0f, 0.0f}, 10.0f, 100.0f, targets,
                               JcCombatTargetKind::agent, 0)
              .size() == 2);
}

// --- placement -----------------------------------------------------------------

TEST_CASE("explosive rows classify into timed, triggered and remote placement",
          "[projectile][placement]") {
    const JcProjectileSpec grenade = jc_projectile_spec_from_weapon(explosive_row("Grenade", 11));
    CHECK(grenade.placement == JcExplosivePlacement::timed);
    CHECK(grenade.kind == JcProjectileKind::grenade);
    CHECK(grenade.fuse_ticks == kJcProjectileTimedFuseTicks);
    CHECK(grenade.speed == Approx(kJcProjectileThrowSpeed));
    CHECK_FALSE(grenade.explode_on_impact);

    const JcProjectileSpec rocket =
        jc_projectile_spec_from_weapon(explosive_row("Rocket Launcher", 11));
    CHECK(rocket.placement == JcExplosivePlacement::triggered);
    CHECK(rocket.kind == JcProjectileKind::rocket);
    CHECK(rocket.explode_on_impact);

    const JcProjectileSpec remote =
        jc_projectile_spec_from_weapon(explosive_row("Remote Charge", 12));
    CHECK(remote.placement == JcExplosivePlacement::remote);
    CHECK(remote.kind == JcProjectileKind::remote_explosive);
    CHECK(remote.speed == 0.0f);

    const JcProjectileSpec mine =
        jc_projectile_spec_from_weapon(explosive_row("Proximity Mine", 13));
    CHECK(mine.placement == JcExplosivePlacement::timed);
    CHECK(mine.kind == JcProjectileKind::grenade);

    // A projectile-delivery row keeps the bullet kind.
    JcWeaponRecord bullet_row;
    bullet_row.name = "Rocket";
    bullet_row.bullet_type = 7;
    bullet_row.ammo_velocity = 50.0f;
    bullet_row.range = 300.0f;
    const JcProjectileSpec bullet = jc_projectile_spec_from_weapon(bullet_row);
    CHECK(bullet.kind == JcProjectileKind::bullet);
    CHECK(bullet.placement == JcExplosivePlacement::none);
    CHECK(bullet.speed == Approx(50.0f));
}

TEST_CASE("timed fuse and remote trigger settle deterministically", "[projectile][placement]") {
    // No terrain: the fuse test must not resolve a ground impact before the
    // fuse expires (a thrown grenade would otherwise come to rest).
    JCCombatScene scene;

    JcProjectileSpec timed = jc_projectile_spec_from_weapon(explosive_row("Grenade", 11));
    timed.area_radius = 5.0f;
    JcProjectileManager manager;
    REQUIRE(jc_projectile_place_explosive(manager, timed, {0.0f, 5.0f, 0.0f}, {}) == 1);
    std::vector<JcProjectileEvent> events;
    for (std::uint32_t tick = 0; tick + 1 < timed.fuse_ticks; ++tick) {
        jc_projectile_step(manager, scene, events);
    }
    CHECK(events.empty());
    CHECK(manager.projectiles.size() == 1);
    jc_projectile_step(manager, scene, events);
    REQUIRE(events.size() == 1);
    CHECK(events[0].kind == JcProjectileEventKind::detonated);
    CHECK(events[0].exploded);
    CHECK(events[0].area_radius == Approx(5.0f));
    CHECK(manager.explosions == 1);
    CHECK(manager.projectiles.empty());

    JcProjectileSpec remote = jc_projectile_spec_from_weapon(explosive_row("Remote Charge", 12));
    JcProjectileManager remote_manager;
    REQUIRE(jc_projectile_place_explosive(remote_manager, remote, {1.0f, 2.0f, 3.0f}, {}) == 1);
    std::vector<JcProjectileEvent> remote_events;
    for (int tick = 0; tick < 10; ++tick) {
        jc_projectile_step(remote_manager, scene, remote_events);
    }
    CHECK(remote_events.empty());
    CHECK(remote_manager.projectiles.size() == 1);
    CHECK(remote_manager.projectiles[0].position[0] == Approx(1.0f));
    CHECK(jc_projectile_remote_trigger(remote_manager, remote_events) == 1);
    REQUIRE(remote_events.size() == 1);
    CHECK(remote_events[0].kind == JcProjectileEventKind::detonated);
    CHECK(jc_projectile_remote_trigger(remote_manager, remote_events) == 0);

    // A timed charge that hits the ground comes to rest: one impact, then no
    // repeated impact events while the fuse keeps running.
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, 0.0f);
    JCCombatScene ground;
    ground.terrain = &field;
    JcProjectileManager resting;
    REQUIRE(jc_projectile_place_explosive(resting, timed, {0.0f, 2.0f, 0.0f}, {}) == 1);
    std::vector<JcProjectileEvent> rest_events;
    int impact_ticks = 0;
    for (int tick = 0; tick < 200 && impact_ticks == 0; ++tick) {
        jc_projectile_step(resting, ground, rest_events);
        impact_ticks = static_cast<int>(rest_events.size());
    }
    REQUIRE(impact_ticks == 1);
    CHECK(resting.projectiles.size() == 1);
    CHECK(resting.projectiles[0].resting);
    rest_events.clear();
    for (int tick = 0; tick < 5; ++tick) {
        jc_projectile_step(resting, ground, rest_events);
    }
    CHECK(rest_events.empty());
}

TEST_CASE("grenade manager tokens gate grenade placement", "[projectile][grenade]") {
    JcProjectileManager manager;
    CHECK(manager.grenades_enabled);
    CHECK(jc_projectile_grenade_token(manager, "grenade_disable"));
    CHECK_FALSE(manager.grenades_enabled);
    CHECK(manager.grenade_tokens == 1);
    const JcProjectileSpec grenade = jc_projectile_spec_from_weapon(explosive_row("Grenade", 11));
    const std::uint32_t refused =
        jc_projectile_spawn(manager, grenade, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
    CHECK(refused == 0);
    CHECK(manager.refused == 1);
    CHECK(jc_projectile_grenade_token(manager, "grenade_enable"));
    CHECK(manager.grenades_enabled);
    const std::uint32_t spawned =
        jc_projectile_spawn(manager, grenade, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f});
    CHECK(spawned == 1);
    CHECK_FALSE(jc_projectile_grenade_token(manager, "grenade_unknown"));
}

// --- session wiring -----------------------------------------------------------

TEST_CASE("session places a grenade and it detonates on its fuse", "[projectile][session]") {
    const JcWeaponTable table = make_explosive_weapon_table();
    std::unique_ptr<JCGameSession> session = create_playing_session();
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({1}).has_value());
    auto first = session->step(input_frame(kJCInputActionAttack));
    REQUIRE(first.has_value());
    CHECK(first.value().projectiles.live == 1);
    REQUIRE(first.value().projectiles.rows.size() == 1);
    CHECK(first.value().projectiles.rows[0].kind ==
          static_cast<std::uint8_t>(JcProjectileKind::grenade));
    CHECK(first.value().projectiles.rows[0].placement ==
          static_cast<std::uint8_t>(JcExplosivePlacement::timed));
    for (std::uint32_t tick = 0; tick < kJcProjectileTimedFuseTicks; ++tick) {
        auto stepped = session->step(input_frame(0));
        REQUIRE(stepped.has_value());
    }
    auto after = session->step(input_frame(0));
    REQUIRE(after.has_value());
    CHECK(after.value().projectiles.live == 0);
    CHECK(after.value().projectiles.explosions == 1);
}

TEST_CASE("session remote charge detonates through the detonator API", "[projectile][session]") {
    const JcWeaponTable table = make_explosive_weapon_table();
    std::unique_ptr<JCGameSession> session = create_playing_session();
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({2}).has_value());
    register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 1.0f);
    auto placed = session->step(input_frame(kJCInputActionAttack));
    REQUIRE(placed.has_value());
    CHECK(placed.value().projectiles.live == 1);
    CHECK(placed.value().projectiles.rows[0].placement ==
          static_cast<std::uint8_t>(JcExplosivePlacement::remote));
    CHECK(session->detonate_remote_explosives() == 1);
    CHECK(session->projectile_manager().explosions == 1);
    const auto record = session->entity_registry().lookup(10);
    REQUIRE(record.has_value());
    CHECK(record->damage.health.current < 100.0f); // splash reached the actor
    CHECK(session->player_damageable().health.current < kJcDefaultMaxHealth);

    // The on-foot Use action is the detonator edge: a placed remote charge
    // fires on the rising edge without the explicit API.
    std::unique_ptr<JCGameSession> edge_session = create_playing_session();
    edge_session->attach_weapon_table(&table);
    REQUIRE(edge_session->set_combat_loadout({2}).has_value());
    auto edge_placed = edge_session->step(input_frame(kJCInputActionAttack));
    REQUIRE(edge_placed.has_value());
    CHECK(edge_placed.value().projectiles.live == 1);
    auto detonated = edge_session->step(input_frame(kJCInputActionUse));
    REQUIRE(detonated.has_value());
    CHECK(detonated.value().projectiles.live == 0);
    CHECK(detonated.value().projectiles.explosions == 1);
}

TEST_CASE("session triggered rocket explodes on impact", "[projectile][session]") {
    const JcWeaponTable table = make_explosive_weapon_table();
    std::unique_ptr<JCGameSession> session = create_playing_session();
    session->attach_weapon_table(&table);
    REQUIRE(session->set_combat_loadout({3}).has_value());
    register_actor_at(*session, 10, ActorKind::agent, 0.0f, 0.0f, 6.0f);
    auto fired = session->step(input_frame(kJCInputActionAttack));
    REQUIRE(fired.has_value());
    REQUIRE(fired.value().projectiles.rows.size() == 1);
    CHECK(fired.value().projectiles.rows[0].placement ==
          static_cast<std::uint8_t>(JcExplosivePlacement::triggered));
    bool exploded = false;
    for (int tick = 0; tick < 60 && !exploded; ++tick) {
        auto stepped = session->step(input_frame(0));
        REQUIRE(stepped.has_value());
        exploded = stepped.value().projectiles.explosions > 0;
    }
    CHECK(exploded);
    CHECK(session->current_snapshot().projectiles.last_impact_effect == "bullet_hit");
    const auto record = session->entity_registry().lookup(10);
    REQUIRE(record.has_value());
    CHECK(record->damage.health.current <= 0.0f); // the direct explosion killed it
}

TEST_CASE("session projectile snapshot and hash are deterministic", "[projectile][session]") {
    const JcWeaponTable table = make_explosive_weapon_table();
    std::unique_ptr<JCGameSession> first = create_playing_session();
    std::unique_ptr<JCGameSession> second = create_playing_session();
    first->attach_weapon_table(&table);
    second->attach_weapon_table(&table);
    REQUIRE(first->set_combat_loadout({1}).has_value());
    REQUIRE(second->set_combat_loadout({1}).has_value());
    auto a = first->step(input_frame(kJCInputActionAttack));
    auto b = second->step(input_frame(kJCInputActionAttack));
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    CHECK(a.value().projectiles == b.value().projectiles);
    CHECK(a.value().state_hash == b.value().state_hash);
    for (int tick = 0; tick < 30; ++tick) {
        a = first->step(input_frame(0));
        b = second->step(input_frame(0));
        REQUIRE(a.has_value());
        REQUIRE(b.has_value());
        CHECK(a.value().projectiles.state_hash == b.value().projectiles.state_hash);
        CHECK(a.value().state_hash == b.value().state_hash);
    }
}

TEST_CASE("dithered death: two sessions produce the same ragdoll pose hash",
          "[projectile][ragdoll][session]") {
    std::unique_ptr<JCGameSession> first = create_playing_session();
    std::unique_ptr<JCGameSession> second = create_playing_session();
    register_actor_at(*first, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
    register_actor_at(*second, 10, ActorKind::agent, 0.0f, 0.0f, 10.0f);
    for (JCGameSession *session : {first.get(), second.get()}) {
        auto killed = session->damage_actor(10, 1000.0f, JcDamageSource::weapon);
        REQUIRE(killed.has_value());
        CHECK(killed.value().died);
        REQUIRE(session->ragdoll_count() == 1);
    }
    for (int tick = 0; tick < 60; ++tick) {
        REQUIRE(first->step(input_frame(0)).has_value());
        REQUIRE(second->step(input_frame(0)).has_value());
    }
    const JcRagdollInstance *a = first->ragdoll_for(10);
    const JcRagdollInstance *b = second->ragdoll_for(10);
    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    CHECK(jc_ragdoll_pose_hash(*a) == jc_ragdoll_pose_hash(*b));
    const JCGameSnapshot snapshot_a = first->current_snapshot();
    const JCGameSnapshot snapshot_b = second->current_snapshot();
    CHECK(snapshot_a.ragdolls == snapshot_b.ragdolls);
    CHECK(snapshot_a.ragdolls.count == 1);
    CHECK(snapshot_a.ragdolls.rows[0].pose_hash == jc_ragdoll_pose_hash(*a));
}

TEST_CASE("session ragdoll warm state round-trips a save and continues matching",
          "[projectile][ragdoll][session]") {
    std::unique_ptr<JCGameSession> original = create_playing_session();
    register_actor_at(*original, 10, ActorKind::agent, 2.0f, 0.0f, 3.0f);
    REQUIRE(original->damage_actor(10, 1000.0f, JcDamageSource::weapon).has_value());
    for (int tick = 0; tick < 40; ++tick) {
        REQUIRE(original->step(input_frame(0)).has_value());
    }
    const std::uint64_t captured_hash = jc_ragdoll_pose_hash(*original->ragdoll_for(10));

    const JCStateRecordSet records = original->capture_save_state();
    auto bytes = jc_serialize_state_records(records);
    REQUIRE(bytes.has_value());
    auto decoded = jc_deserialize_state_records(bytes.value());
    REQUIRE(decoded.has_value());

    std::unique_ptr<JCGameSession> restored = create_playing_session();
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    auto applied = restored->restore_save_records(decoded.value(), gate);
    REQUIRE(applied.has_value());
    REQUIRE(restored->ragdoll_for(10) != nullptr);
    CHECK(jc_ragdoll_pose_hash(*restored->ragdoll_for(10)) == captured_hash);

    for (int tick = 0; tick < 40; ++tick) {
        REQUIRE(original->step(input_frame(0)).has_value());
        REQUIRE(restored->step(input_frame(0)).has_value());
    }
    CHECK(jc_ragdoll_pose_hash(*original->ragdoll_for(10)) ==
          jc_ragdoll_pose_hash(*restored->ragdoll_for(10)));
    CHECK(original->current_snapshot().ragdolls == restored->current_snapshot().ragdolls);
}
