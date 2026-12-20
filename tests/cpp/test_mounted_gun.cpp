// Mounted-gun tests (docs/playability-plan.md W7.4): the M60 mounted-gun
// runtime over the W7.2 seat state -- look-aim clamping at the authored limits
// with the named rates, fire cadence + recoil, the muzzle/impact/sound
// read-out, determinism, and the W7.3 rule that a gunner-only mount never
// creates a vehicle drive. Synthetic in-memory MissionDefinitions,
// `.epe`/`.lod`/`.rbm` byte fixtures and a hand-built weapon table only; the
// `sheldons_car` section pin is an opt-in corpus TEST_CASE that skips itself
// when JC_GAME_ROOT is unset (it reads the installation read-only).
//
// Facts pinned by the corpus case (docs/decoding-reference.md sections 2.6 and
// 7.14): sheldons_jeep.epe is the `sheldons_car` vehicle; its gunner mount is
// (0, 2.45, 2.443164) with a 180-degree basis, has_mg=1, limits pitch
// [-0.37, 0.90] / yaw [-0.95, 0.95] and no named rates (native 1.6/2.2). Its
// authored mounted weapon "Sheldons M60" resolves to weapon id 34.
#include "runtime/game_session.hpp"

#include "archive/archive_reader.hpp"
#include "assets/weapon_reader.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) ---------------------------
void append_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}
void append_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}
void append_i32(Bytes &out, std::int32_t value) {
    append_u32(out, static_cast<std::uint32_t>(value));
}
void append_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    append_u32(out, bits);
}
void append_text(Bytes &out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
}

// --- Raw Property writers for the `.epe` fixture (docs sections 1.3/2.6) -------
Bytes var_i32(std::int32_t value) {
    Bytes out{1};
    append_i32(out, value);
    return out;
}
Bytes var_str(std::string_view text) {
    Bytes out{3};
    append_u16(out, static_cast<std::uint16_t>(text.size()));
    append_text(out, text);
    return out;
}
Bytes var_mat4x3(const std::array<float, 12> &values) {
    Bytes out{8};
    for (const float value : values) {
        append_f32(out, value);
    }
    return out;
}
Bytes var_f32(float value) {
    Bytes out{2};
    append_f32(out, value);
    return out;
}
struct HashedVariant {
    std::uint32_t id = 0;
    Bytes variant;
};
Bytes section_hashed_variants(std::vector<HashedVariant> entries) {
    Bytes out;
    append_u16(out, 5);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (const HashedVariant &entry : entries) {
        append_u32(out, entry.id);
        out.insert(out.end(), entry.variant.begin(), entry.variant.end());
    }
    return out;
}
Bytes section_hashed_children(std::vector<std::pair<std::uint32_t, Bytes>> entries) {
    Bytes out;
    append_u16(out, 4);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (const auto &[id, child] : entries) {
        append_u32(out, id);
        out.insert(out.end(), child.begin(), child.end());
    }
    return out;
}
Bytes node(std::vector<Bytes> sections) {
    Bytes out;
    out.push_back(static_cast<std::uint8_t>(sections.size()));
    for (const Bytes &section : sections) {
        out.insert(out.end(), section.begin(), section.end());
    }
    return out;
}
Bytes inst_root() {
    Bytes tag;
    append_u16(tag, 3);
    append_u16(tag, 4);
    append_text(tag, "inst");
    return node({tag});
}
Bytes hashed_prototype_file(std::vector<HashedVariant> fields,
                            std::uint32_t child_id = 0xcec968b8u) {
    Bytes child = node({section_hashed_variants(std::move(fields))});
    Bytes out = node({section_hashed_children({{child_id, std::move(child)}})});
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}

// --- vehicle `.epe` / `.lod` / `.rbm` fixtures ---------------------------------
// Gunner mount identity + translation, driver seat diag(-1,1,-1) at
// (-0.4, 0.63, -0.44), the mg gate and authored limits (no named rates, so the
// native 1.6/2.2 apply) -- docs section 2.6 ids.
Bytes make_vehicle_epe() {
    const std::array<float, 12> driver_seat{-1.0f, 0.0f, 0.0f,  0.0f,  1.0f,  0.0f,
                                            0.0f,  0.0f, -1.0f, -0.4f, 0.63f, -0.44f};
    const std::array<float, 12> mount{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                      0.0f, 0.0f, 1.0f, 0.3f, 2.3f, 1.05f};
    return hashed_prototype_file({
        {0xef911d14u, var_str("CCarJeep")},
        {0xdfe26313u, var_str("JEEP_BODY.LOD")},
        {0xe2cfbec7u, var_str("JEEP_TIRE.LOD")},
        {0x274e57fbu, var_str("Mounted M60")},
        {0x316ec15eu, var_mat4x3(mount)},
        {0x2f61d80eu, var_i32(1)}, // has_mg gate
        {0x5796b6e7u, var_mat4x3(driver_seat)},
        {0x9b92cd11u, var_f32(-0.37f)}, // min pitch
        {0x29ae9b9du, var_f32(0.65f)},  // max pitch
        {0x71b9da94u, var_f32(-1.0f)},  // min yaw
        {0x9fcd3bc1u, var_f32(1.0f)},   // max yaw
    });
}
Bytes lod_text(std::string_view content) {
    Bytes out;
    append_text(out, content);
    return out;
}
// Minimal valid RBMDL: 49-byte header + one "Diffuse" material (quad,
// interleaved 24-byte records, encoded-up normal, texture "a.dds").
Bytes make_rbm_diffuse() {
    static constexpr std::array<std::array<float, 3>, 4> kQuad = {{
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
    }};
    static constexpr std::array<std::uint8_t, 4> kEncodedNormalUp = {255, 128, 0, 0};
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes out;
    append_u32(out, 5); // format version
    append_text(out, "RBMDL");
    append_u32(out, 1); // lod
    append_u32(out, 3); // flags
    append_u32(out, 1); // unknown_11
    for (float value : {-1.0f, -1.0f, -1.0f}) {
        append_f32(out, value);
    }
    for (float value : {1.0f, 1.0f, 1.0f}) {
        append_f32(out, value);
    }
    append_u32(out, 1);                             // material count
    append_u32(out, static_cast<std::uint32_t>(7)); // "Diffuse" name length
    append_text(out, "Diffuse");
    append_u32(out, static_cast<std::uint32_t>(5)); // texture slot 0: "a.dds"
    append_text(out, "a.dds");
    for (int slot = 1; slot < 4; ++slot) {
        append_u32(out, 0); // empty texture slots
    }
    for (int i = 0; i < 12; ++i) {
        append_f32(out, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        append_f32(out, 0.0f);
    }
    append_f32(out, 1.0f); // opacity
    append_u32(out, 3);    // primitive: triangle list
    append_u32(out, 4);    // vertex count
    for (std::size_t i = 0; i < kQuad.size(); ++i) {
        append_f32(out, kQuad[i][0]);
        append_f32(out, kQuad[i][1]);
        append_f32(out, kQuad[i][2]);
        out.insert(out.end(), kEncodedNormalUp.begin(), kEncodedNormalUp.end());
        append_f32(out, 0.25f + static_cast<float>(i) * 0.25f);
        append_f32(out, 0.5f);
    }
    append_u32(out, 0xdeadbeefu); // family tail word
    append_u32(out, static_cast<std::uint32_t>(kIndices.size()));
    for (std::uint16_t index : kIndices) {
        append_u16(out, index);
    }
    append_u32(out, 0x89abcdefu); // sentinel
    return out;
}

MissionObject make_object(std::size_t root_index, std::string_view class_name) {
    MissionObject object;
    object.root_index = root_index;
    object.class_name = std::string(class_name);
    return object;
}
MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic.bl";
    return definition;
}
MissionObject make_vehicle_spawn_object(std::size_t index, std::string_view template_reference,
                                        MissionVec3 position) {
    MissionObject object = make_object(index, "CVehicleSpawnPoint");
    MissionSpawnFields fields;
    fields.template_reference = std::string(template_reference);
    object.spawn = std::move(fields);
    MissionTransform transform;
    transform.values[0] = 1.0f;
    transform.values[5] = 1.0f;
    transform.values[8] = 1.0f;
    transform.values[9] = position.x;
    transform.values[10] = position.y;
    transform.values[11] = position.z;
    transform.position = position;
    object.transform = transform;
    return object;
}

std::unique_ptr<JCGameSession> create_session() {
    auto made = JCGameSession::create();
    REQUIRE(made.has_value());
    return std::move(made.value());
}

std::unique_ptr<JCGameSession> create_playing_session(MissionDefinition definition,
                                                      const JCAssetResolver *resolver = nullptr) {
    auto session = create_session();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    if (resolver != nullptr) {
        session->attach_asset_resolver(*resolver);
    }
    REQUIRE(session->start_mission(std::move(definition)).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    return session;
}

// A resolver with everything the gunner jeep spawn needs.
struct VehicleAssets {
    JCInMemoryAssetResolver resolver;
    VehicleAssets() {
        resolver.add("jeep.epe", make_vehicle_epe());
        resolver.add("jeep_body.lod", lod_text("JEEP_BODY.RBM\n"));
        resolver.add("jeep_body.rbm", make_rbm_diffuse());
        resolver.add("jeep_tire.lod", lod_text("JEEP_TIRE.RBM\n"));
        resolver.add("jeep_tire.rbm", make_rbm_diffuse());
    }
};

JCInputFrame frame(std::uint32_t actions = 0, int look_yaw = 0, int look_pitch = 0) {
    JCInputFrame out;
    out.actions = actions;
    out.look_yaw = static_cast<std::int8_t>(look_yaw);
    out.look_pitch = static_cast<std::int8_t>(look_pitch);
    return out;
}

// The documented M60 row (section 7.14) as a synthetic weapon-table entry.
// accuracy_player is pinned to 1 so the shot ray is exact (the shipped row
// authors 0.7 and the spread cone is a native interpretation).
JcWeaponRecord mounted_m60_row() {
    JcWeaponRecord row;
    row.id = 5;
    row.object_name = "weapon_4";
    row.name = "Mounted M60";
    row.display_name = "MOUNTED M60";
    row.model = "Weapons\\weap_011_lod4.rbm";
    row.weapon_type = 4;
    row.anim_type = 2;
    row.damage_ai = 40.0f;
    row.damage_player = 100.0f;
    row.range = 75.0f;
    row.fire_interval = 0.075f;
    row.magazine = -1;
    row.unlimited_ammo = true;
    row.pellets = 1;
    row.bullet_type = 4;
    row.accuracy_ai = 1.0f;
    row.accuracy_player = 1.0f;
    row.sound_fire_id = 11;
    row.fire_effect_1 = "weap_007";
    return row;
}

JcWeaponTable make_weapon_table() {
    JcWeaponTable table;
    table.weapons.push_back(mounted_m60_row());
    table.source = "synthetic";
    return table;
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

TEST_CASE("mounted gun look input clamps to the authored limits at the seat rate",
          "[mounted_gun]") {
    VehicleAssets assets;
    auto session = create_playing_session(
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}),
        &assets.resolver);
    REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
    const JCVehicleMountState *mount = session->vehicle_mount();
    REQUIRE(mount != nullptr);
    REQUIRE(mount->seat_data.kind == JcVehicleSeatKind::Gunner);
    // No authored named rates on the fixture: the labelled native 2.2/1.6.
    REQUIRE_FALSE(mount->seat_data.authored_gun_rates);
    const float dt = static_cast<float>(kJCGameFixedDt);

    // One tick of full look moves each axis by rate * dt, not the request.
    REQUIRE(session->step(frame(0, 127, 0)).has_value());
    CHECK(session->vehicle_mount()->gun.yaw_offset == Approx(2.2f * dt).margin(1e-5f));
    REQUIRE(session->step(frame(0, 0, -127)).has_value());
    CHECK(session->vehicle_mount()->gun.pitch == Approx(-1.6f * dt).margin(1e-5f));

    // Held look saturates at the authored interval (yaw +-1, pitch -0.37/+0.65).
    for (int tick = 0; tick < 200; ++tick) {
        REQUIRE(session->step(frame(0, 127, 0)).has_value());
    }
    CHECK(session->vehicle_mount()->gun.yaw_offset == Approx(1.0f));
    CHECK(session->vehicle_mount()->gun.yaw_clamps > 0);
    for (int tick = 0; tick < 200; ++tick) {
        REQUIRE(session->step(frame(0, 0, -127)).has_value());
    }
    CHECK(session->vehicle_mount()->gun.pitch == Approx(-0.37f));
    CHECK(session->vehicle_mount()->gun.pitch_clamps > 0);
    for (int tick = 0; tick < 400; ++tick) {
        REQUIRE(session->step(frame(0, 0, 127)).has_value());
    }
    CHECK(session->vehicle_mount()->gun.pitch == Approx(0.65f));

    // The fire direction follows the clamped aim (vehicle yaw pi/2 -> +X).
    const std::array<float, 3> forward = jc_mounted_gun_forward(
        session->vehicle_mount()->gun, session->vehicle_mount()->seat_data, 1.5707963f);
    CHECK(forward[1] == Approx(std::sin(0.65f)).margin(1e-4f));
}

TEST_CASE("mounted gun fires at the M60 cadence and kicks the recoil", "[mounted_gun]") {
    VehicleAssets assets;
    const JcWeaponTable table = make_weapon_table();
    auto session = create_playing_session(
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}),
        &assets.resolver);
    session->attach_weapon_table(&table);
    REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
    REQUIRE(session->vehicle_mount()->mounted_weapon != nullptr);
    CHECK(session->vehicle_mount()->mounted_weapon->id == 5);

    // 0.075 s at 120 Hz = 9 ticks: shots on ticks 0, 9, 18, 27, 36.
    std::vector<int> shot_ticks;
    std::uint64_t shots = 0;
    for (int tick = 0; tick < 40; ++tick) {
        REQUIRE(session->step(frame(kJCInputActionAttack)).has_value());
        const JCVehicleMountSnapshot &gun = session->current_snapshot().vehicle;
        if (gun.gun_shots != shots) {
            shots = gun.gun_shots;
            shot_ticks.push_back(tick);
        }
        // The kick shows on the firing tick only: the next tick decays it.
        if (tick == 0) {
            CHECK(gun.gun_recoil == Approx(kJCVehicleGunRecoilPerShot));
        } else if (tick == 1) {
            CHECK(gun.gun_recoil == Approx(0.0f));
        }
    }
    REQUIRE(shot_ticks.size() == 5);
    for (std::size_t i = 1; i < shot_ticks.size(); ++i) {
        CHECK(shot_ticks[i] - shot_ticks[i - 1] == 9);
    }
    // The M60 row ships no magazine: the read-out is the unlimited marker.
    CHECK(session->current_snapshot().vehicle.gun_ammo == -1);
    CHECK(session->current_snapshot().vehicle.gun_cooldown_ticks > 0);
}

TEST_CASE("mounted gun shot records the muzzle, impact and sound read-out", "[mounted_gun]") {
    VehicleAssets assets;
    const JcWeaponTable table = make_weapon_table();
    auto session = create_playing_session(
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}),
        &assets.resolver);
    session->attach_weapon_table(&table);
    // The gunner mount world is the vehicle (1.5,0,0) plus the mount
    // translation (0.3,2.3,1.05); with the identity mission basis the mount
    // yaw is pi/2, so the gun fires along +X. An agent capsule whose span
    // covers the mount height sits in the ray.
    REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
    const std::array<float, 3> muzzle = session->vehicle_mount()->seat_world;
    register_actor_at(*session, 10, ActorKind::agent, muzzle[0] + 10.0f, muzzle[1] - 0.8f,
                      muzzle[2]);

    REQUIRE(session->step(frame(kJCInputActionAttack)).has_value());
    const JCVehicleMountSnapshot &gun = session->current_snapshot().vehicle;
    CHECK(gun.gun_entered);
    CHECK(gun.gun_shots == 1);
    CHECK(gun.gun_weapon_id == 5);
    CHECK(gun.gun_weapon_name == "Mounted M60");
    CHECK(gun.gun_muzzle == muzzle);
    CHECK(gun.gun_forward[0] == Approx(1.0f).margin(1e-4f));
    // The read-out forward includes the recoil kick the camera adds.
    CHECK(gun.gun_forward[1] == Approx(std::sin(kJCVehicleGunRecoilPerShot)).margin(1e-4f));
    CHECK(gun.gun_forward[2] == Approx(0.0f).margin(1e-4f));
    // Decoded weapon presentation ids: fireeffectid1 + soundfireid.
    CHECK(gun.gun_muzzle_effect == "weap_007");
    CHECK(gun.gun_fire_sound_id == 11);
    // W6.5 material mapping of the agent hit: flesh -> bullet_hit, no sound.
    CHECK(gun.gun_impact_material == static_cast<std::uint8_t>(JcSurfaceMaterial::flesh));
    CHECK(gun.gun_impact_effect == "bullet_hit");
    CHECK(gun.gun_impact_sound_id == -1);
    // The gunner pelvis is the documented authored height.
    CHECK(gun.gunner_pelvis_height == Approx(0.490f));
    // The shot landed on the agent (100 damage vs the default 100 health).
    const std::optional<ActorRecord> target = session->entity_registry().lookup(10);
    REQUIRE(target.has_value());
    CHECK(target->damage.health.current <= 0.0f);
}

TEST_CASE("mounted gun state is deterministic and hashed", "[mounted_gun]") {
    const auto run = []() {
        VehicleAssets assets;
        const JcWeaponTable table = make_weapon_table();
        auto session = create_playing_session(
            make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}),
            &assets.resolver);
        session->attach_weapon_table(&table);
        REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
        register_actor_at(*session, 10, ActorKind::agent, 12.0f, 1.5f, 1.0f);
        std::vector<std::uint64_t> hashes;
        for (int tick = 0; tick < 90; ++tick) {
            const int look_yaw = (tick % 5) * 20 - 40;
            const int look_pitch = (tick % 3) * 10 - 10;
            const std::uint32_t actions = (tick % 2 == 0) ? kJCInputActionAttack : 0u;
            REQUIRE(session->step(frame(actions, look_yaw, look_pitch)).has_value());
            hashes.push_back(session->current_snapshot().vehicle.state_hash);
        }
        return hashes;
    };
    const std::vector<std::uint64_t> first = run();
    const std::vector<std::uint64_t> second = run();
    REQUIRE(first == second);
    REQUIRE(first.front() != first.back());
}

TEST_CASE("a gunner-only mount never creates a vehicle drive", "[mounted_gun][drive]") {
    VehicleAssets assets;
    const JcWeaponTable table = make_weapon_table();

    JCPhysicsWorld world;
    JCPhysicsBodyDesc ground;
    ground.shape = JCPhysicsShapeKind::box;
    ground.motion = JCPhysicsMotionKind::static_;
    ground.box_half_extents = {64.0f, 0.5f, 64.0f};
    ground.position = {0.0f, -0.5f, 0.0f};
    ground.friction = 0.8f;
    REQUIRE(world.add_body(ground).has_value());

    auto session = create_session();
    session->attach_physics_world(&world);
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    session->attach_asset_resolver(assets.resolver);
    REQUIRE(session
                ->start_mission(
                    make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}))
                .has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    session->attach_weapon_table(&table);

    REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
    REQUIRE(session->vehicle_mount()->seat_data.kind == JcVehicleSeatKind::Gunner);
    for (int tick = 0; tick < 30; ++tick) {
        REQUIRE(session->step(frame(kJCInputActionAttack)).has_value());
    }
    // The M60 fired, but the W7.3 drive loop is driver-seat only: no Jolt
    // chassis was created and the registry physics stays inert.
    CHECK(session->vehicle_mount()->gun.shots > 0);
    CHECK(world.vehicle_count() == 0u);
    REQUIRE(session->vehicle_physics_state(0) != nullptr);
    CHECK_FALSE(session->vehicle_physics_state(0)->active);
    CHECK_FALSE(session->current_snapshot().vehicle.physics.active);
}

TEST_CASE("mounted gun projectile rows spawn through the projectile manager", "[mounted_gun]") {
    VehicleAssets assets;
    JcWeaponTable table = make_weapon_table();
    // The same row with a projectile bullet type: the mounted path hands the
    // shot to the persistent projectile manager instead of the trace.
    table.weapons[0].bullet_type = 6;
    table.weapons[0].ammo_velocity = 100.0f;
    auto session = create_playing_session(
        make_definition({make_vehicle_spawn_object(0, "JEEP.EE", {1.5f, 0.0f, 0.0f})}),
        &assets.resolver);
    session->attach_weapon_table(&table);
    REQUIRE(session->enter_vehicle_seat(0, 1).has_value());
    REQUIRE(session->step(frame(kJCInputActionAttack)).has_value());
    const JCGameSnapshot &snapshot = session->current_snapshot();
    CHECK(snapshot.vehicle.gun_shots == 1);
    REQUIRE(snapshot.projectiles.rows.size() == 1);
    CHECK(snapshot.projectiles.rows[0].weapon_id == 5);
    // The projectile starts at the mount pivot and flies along the aim; the
    // same tick already stepped it one fixed tick forward (+X here).
    const std::array<float, 3> muzzle = snapshot.vehicle.gun_muzzle;
    CHECK(snapshot.projectiles.rows[0].position[0] > muzzle[0] + 0.5f);
    CHECK(snapshot.projectiles.rows[0].position[2] == Approx(muzzle[2]).margin(1e-3f));
}

// --- optional corpus gate (opt-in via JC_GAME_ROOT; self-skips in CI) --------

TEST_CASE("corpus: sheldons_car section pins gun availability, limits, rates and data",
          "[mounted_gun][corpus]") {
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
    INFO("game root: " << dir.string());

    // One entry per shipped `sheldons_car` prototype. The install ships two:
    // the named source export (authored `pitch_speed`/`yaw_speed`) and the
    // hashed mission MV the A1M1 mission spawns (no mapped rate ids).
    struct CarVariant {
        std::string source;
        JcVehicleSeatTable table;
        bool has_gunner = false;
        JcVehicleSeat gunner;
    };
    std::vector<CarVariant> variants;
    for (const PcTabRecord &record : reader.value().table().records()) {
        if (!reader.value().is_sarc_record(record)) {
            continue;
        }
        auto entries = reader.value().list_sarc(record);
        if (!entries) {
            continue;
        }
        for (const SarcEntry &entry : entries.value()) {
            std::string name = entry.name;
            for (char &character : name) {
                if (character >= 'A' && character <= 'Z') {
                    character = static_cast<char>(character - 'A' + 'a');
                }
            }
            if (name.size() < 4 || name.compare(name.size() - 4, 4, ".epe") != 0) {
                continue;
            }
            auto payload = reader.value().read_entry(record, entry.name);
            if (!payload) {
                continue;
            }
            auto parsed = jc_parse_entity_prototype(payload.value(), entry.name);
            if (!parsed || parsed.value().kind != EntityPrototypeKind::Vehicle) {
                continue;
            }
            if (parsed.value().vehicle.object_name != "sheldons_car") {
                continue;
            }
            CarVariant variant;
            variant.source = entry.name;
            variant.table = jc_vehicle_seat_table(parsed.value().vehicle);
            for (const JcVehicleSeat &seat : variant.table.seats) {
                if (seat.kind == JcVehicleSeatKind::Gunner) {
                    variant.has_gunner = true;
                    variant.gunner = seat;
                    break;
                }
            }
            INFO("sheldons_car variant ["
                 << variant.source << "] weapon=" << variant.table.mounted_weapon
                 << " authored_rates="
                 << (variant.has_gunner && variant.gunner.authored_gun_rates));
            variants.push_back(std::move(variant));
        }
    }
    REQUIRE(variants.size() == 2); // named source export + hashed mission MV
    const CarVariant *named = nullptr;
    const CarVariant *mission_mv = nullptr;
    for (const CarVariant &variant : variants) {
        if (!variant.has_gunner) {
            continue;
        }
        if (variant.gunner.authored_gun_rates) {
            named = &variant;
        } else {
            mission_mv = &variant;
        }
    }
    REQUIRE(named != nullptr);
    REQUIRE(mission_mv != nullptr);
    INFO("named export: " << named->source);
    INFO("mission MV: " << mission_mv->source);

    // The hashed A1M1 mission MV (section 7.14): the Sheldon mount at
    // (0, 2.45, 2.443164) with a 180-degree basis, has_mg=1 and the four
    // authored limits; the hashed MV keeps the native rates.
    CHECK(mission_mv->source == "sheldons_jeep.epe");
    CHECK(mission_mv->table.mounted_weapon == "Sheldons M60");
    CHECK(mission_mv->gunner.gun_available); // has_mg
    CHECK(mission_mv->gunner.has_gun_limits);
    CHECK(mission_mv->gunner.gun_min_pitch == Approx(-0.37f).margin(1e-4f));
    CHECK(mission_mv->gunner.gun_max_pitch == Approx(0.90f).margin(1e-4f));
    CHECK(mission_mv->gunner.gun_min_yaw == Approx(-0.95f).margin(1e-4f));
    CHECK(mission_mv->gunner.gun_max_yaw == Approx(0.95f).margin(1e-4f));
    CHECK_FALSE(mission_mv->gunner.authored_gun_rates); // native 1.6/2.2
    CHECK(mission_mv->gunner.gun_pitch_rate == Approx(kJCVehicleNativeGunPitchRate).margin(1e-6f));
    CHECK(mission_mv->gunner.gun_yaw_rate == Approx(kJCVehicleNativeGunYawRate).margin(1e-6f));
    CHECK(mission_mv->gunner.translation[1] == Approx(2.45f).margin(1e-4f));
    CHECK(mission_mv->gunner.translation[2] == Approx(2.443164f).margin(1e-4f));
    CHECK(std::abs(mission_mv->gunner.yaw) == Approx(3.14159265f).margin(1e-3f));
    CHECK(mission_mv->gunner.gunner_clip == "using_mtd_gun.anim");

    // The named source export: LAVE_006's authored limits/rates (section
    // 7.14: -0.30/+1.00, -1.10/+1.10, pitch 1.2 / yaw 1.9) and the
    // documented M60 row name.
    CHECK(named->table.mounted_weapon == "Mounted M60");
    CHECK(named->gunner.gun_available);
    CHECK(named->gunner.has_gun_limits);
    CHECK(named->gunner.gun_min_pitch == Approx(-0.30f).margin(1e-4f));
    CHECK(named->gunner.gun_max_pitch == Approx(1.00f).margin(1e-4f));
    CHECK(named->gunner.gun_min_yaw == Approx(-1.10f).margin(1e-4f));
    CHECK(named->gunner.gun_max_yaw == Approx(1.10f).margin(1e-4f));
    CHECK(named->gunner.authored_gun_rates);
    CHECK(named->gunner.gun_pitch_rate == Approx(1.2f).margin(1e-6f));
    CHECK(named->gunner.gun_yaw_rate == Approx(1.9f).margin(1e-6f));

    // Gun data: both authored names resolve in the shipped 44-row table.
    auto loaded = jc_load_weapon_table(reader.value());
    REQUIRE(loaded);
    const JcWeaponTable &weapons = loaded.value();
    const JcWeaponRecord *sheldons_m60 = weapons.by_name("Sheldons M60");
    REQUIRE(sheldons_m60 != nullptr);
    CHECK(sheldons_m60->id == 34);
    CHECK(sheldons_m60->model == "Weapons\\weap_011_lod4.rbm");
    CHECK(sheldons_m60->damage_player == Approx(80.0f));
    CHECK(sheldons_m60->range == Approx(60.0f));
    CHECK(sheldons_m60->fire_interval == Approx(0.075f).margin(1e-6f));
    CHECK(sheldons_m60->magazine == -1);
    CHECK(sheldons_m60->unlimited_ammo);
    CHECK(sheldons_m60->bullet_type == 4); // hitscan per the delivery rule
    CHECK(sheldons_m60->sound_fire_id == 11);
    CHECK(sheldons_m60->fire_effect_1 == "weap_007");
    CHECK(sheldons_m60->accuracy_player == Approx(0.7f));

    // The documented M60 row (section 7.14) stays pinned too.
    const JcWeaponRecord *m60 = weapons.by_id(5);
    REQUIRE(m60 != nullptr);
    CHECK(m60->name == "Mounted M60");
    CHECK(m60->model == "Weapons\\weap_011_lod4.rbm");
    CHECK(m60->damage_player == Approx(100.0f));
    CHECK(m60->range == Approx(75.0f));
    CHECK(m60->fire_interval == Approx(0.075f).margin(1e-6f));
    CHECK(m60->unlimited_ammo);
}
