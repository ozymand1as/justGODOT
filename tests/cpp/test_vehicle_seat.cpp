// Vehicle seat/mount tests (docs/playability-plan.md W7.1/W7.2): the pure
// seat-table decode from a VehiclePrototype, the documented seat/occupant
// matrix composition (section 2.6/7.14: seat_world = vehicle * authored seat,
// occupant = seat_world * translate(-posed_pelvis_local)), the mounted-gun
// limit/rate integration and the seat camera. Synthetic prototypes only in the
// base run; the A1M1 corpus census is an opt-in TEST_CASE that skips itself
// when JC_GAME_ROOT is unset (it reads the installation read-only).
#include "archive/archive_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "runtime/vehicle_seat.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// The documented A1M1 MV driver seat (section 7.14): basis diag(-1,1,-1),
// translation (-0.4, 0.63, -0.44), column-major 12 floats.
constexpr std::array<float, 12> kDriverSeat{-1.0f, 0.0f, 0.0f,  0.0f,  1.0f,  0.0f,
                                            0.0f,  0.0f, -1.0f, -0.4f, 0.63f, -0.44f};

// A translated gun mount (section 7.14 MGF: (0.300, 2.300, 1.050)).
constexpr std::array<float, 12> kGunMount{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                          0.0f, 0.0f, 1.0f, 0.3f, 2.3f, 1.05f};

VehiclePrototype armed_jeep() {
    VehiclePrototype prototype;
    prototype.class_name = "CCar1";
    prototype.object_name = "LAVE_006";
    prototype.body_lod = "LAVE_006_BODY.LOD";
    prototype.tire_lod = "LAVE_006_TIRE.LOD";
    prototype.mount_lod = "weap_011_lave_037_mount.lod";
    prototype.mounted_weapon = "Mounted M60";
    prototype.has_mount_matrix = true;
    prototype.mount_matrix = kGunMount;
    prototype.mount_translation = {0.3f, 2.3f, 1.05f};
    prototype.mount_yaw = 0.0f;
    prototype.mount_authored = true;
    prototype.has_mg_gate = true;
    prototype.has_mg = true;
    prototype.has_driver_seat = true;
    prototype.driver_seat_matrix = kDriverSeat;
    prototype.driver_seat_translation = {-0.4f, 0.63f, -0.44f};
    prototype.driver_seat_yaw = std::atan2(0.0f, -1.0f);
    prototype.has_gun_limits = true;
    prototype.gun_min_pitch = -0.37f;
    prototype.gun_max_pitch = 0.65f;
    prototype.gun_min_yaw = -1.0f;
    prototype.gun_max_yaw = 1.0f;
    prototype.has_named_gun_rates = true;
    prototype.gun_pitch_speed = 1.2f;
    prototype.gun_yaw_speed = 1.9f;
    prototype.has_drivers_seat_symetric = true;
    prototype.drivers_seat_symetric = 0;
    prototype.has_sp = true;
    prototype.has_sp_offset = true;
    prototype.sp_offset = {-0.5f, 2.09f, -0.5f, 0.0f, 1.0f, 0.0f,
                           0.0f,  0.0f,  1.0f,  0.0f, 0.0f, 0.0f};
    prototype.has_back_seat = true;
    prototype.back_seat = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, -1.5f};
    return prototype;
}

} // namespace

TEST_CASE("seat table decodes driver, gunner and back seats in fixed order", "[vehicle_seat]") {
    const JcVehicleSeatTable table = jc_vehicle_seat_table(armed_jeep());
    REQUIRE(table.size() == 3);
    REQUIRE(table.seat(0)->kind == JcVehicleSeatKind::Driver);
    REQUIRE(table.seat(1)->kind == JcVehicleSeatKind::Gunner);
    REQUIRE(table.seat(2)->kind == JcVehicleSeatKind::Back);
    REQUIRE(table.seat(3) == nullptr);

    const JcVehicleSeat &driver = *table.seat(0);
    REQUIRE(driver.decoded);
    for (std::size_t i = 0; i < kDriverSeat.size(); ++i) {
        REQUIRE(driver.matrix[i] == Approx(kDriverSeat[i]));
    }
    REQUIRE(driver.translation[0] == Approx(-0.4f));
    REQUIRE(driver.translation[1] == Approx(0.63f));
    REQUIRE(driver.translation[2] == Approx(-0.44f));
    // atan2(values[2], values[8]) = atan2(0, -1) = pi (the 180-degree seat).
    REQUIRE(driver.yaw == Approx(std::atan2(0.0f, -1.0f)).margin(1e-6f));
    REQUIRE_FALSE(driver.gun_available);
    REQUIRE(driver.gunner_clip.empty());
    REQUIRE(driver.pelvis_local[1] == Approx(0.0f));

    const JcVehicleSeat &gunner = *table.seat(1);
    REQUIRE(gunner.decoded);
    REQUIRE(gunner.gun_available);
    REQUIRE(gunner.has_gun_limits);
    REQUIRE(gunner.gun_min_pitch == Approx(-0.37f));
    REQUIRE(gunner.gun_max_pitch == Approx(0.65f));
    REQUIRE(gunner.gun_min_yaw == Approx(-1.0f));
    REQUIRE(gunner.gun_max_yaw == Approx(1.0f));
    REQUIRE(gunner.authored_gun_rates);
    REQUIRE(gunner.gun_pitch_rate == Approx(1.2f));
    REQUIRE(gunner.gun_yaw_rate == Approx(1.9f));
    // The documented shipped gunner clip binding and authored pelvis height.
    REQUIRE(gunner.gunner_clip == "using_mtd_gun.anim");
    REQUIRE(gunner.pelvis_local[1] == Approx(0.490f));

    const JcVehicleSeat &back = *table.seat(2);
    REQUIRE(back.decoded);
    REQUIRE(back.translation[1] == Approx(1.0f));
    REQUIRE(back.translation[2] == Approx(-1.5f));

    // Authored references and named-only fields are preserved verbatim.
    REQUIRE(table.mount_lod == "weap_011_lave_037_mount.lod");
    REQUIRE(table.mounted_weapon == "Mounted M60");
    REQUIRE(table.has_mount);
    REQUIRE(table.has_sp_offset);
    REQUIRE(table.sp_offset[0] == Approx(-0.5f));
    REQUIRE(table.has_back_seat);
    REQUIRE(table.symmetric);
    REQUIRE(table.symmetric_value == 0);
}

TEST_CASE("a prototype with no seat fields yields an empty table, never a seat", "[vehicle_seat]") {
    VehiclePrototype plain;
    plain.class_name = "CCar";
    plain.body_lod = "BODY.LOD";
    const JcVehicleSeatTable table = jc_vehicle_seat_table(plain);
    REQUIRE(table.empty());
    REQUIRE(table.size() == 0);
    REQUIRE(table.seat(0) == nullptr);
}

TEST_CASE("the mounted weapon name without the has_mg gate still creates no gun seat",
          "[vehicle_seat]") {
    // Section 2.6: an unarmed prototype can name a weapon while has_mg=0 and
    // author an identity mount; the gun seat follows the authored mount/gate,
    // and gun_available stays the has_mg gate.
    VehiclePrototype prototype;
    prototype.mounted_weapon = "Mounted M60";
    prototype.has_mount_matrix = true;
    prototype.has_mg_gate = true;
    prototype.has_mg = false;
    const JcVehicleSeatTable table = jc_vehicle_seat_table(prototype);
    REQUIRE(table.size() == 1);
    REQUIRE(table.seat(0)->kind == JcVehicleSeatKind::Gunner);
    REQUIRE_FALSE(table.seat(0)->gun_available);
}

TEST_CASE("seat world is vehicle pose times the authored seat matrix", "[vehicle_seat]") {
    const JcVehicleSeat driver = *jc_vehicle_seat_table(armed_jeep()).seat(0);
    // The reference driver_seat tests: vehicle at (10, 20, 30).
    const JcTransform4x4 pose = jc_vehicle_pose({10.0f, 20.0f, 30.0f}, 0.0f);
    const JcTransform4x4 world = jc_vehicle_seat_world(driver, pose);
    const std::array<float, 3> seat = jc_transform_translation_of(world);
    REQUIRE(seat[0] == Approx(9.6f).margin(1e-5f));
    REQUIRE(seat[1] == Approx(20.63f).margin(1e-5f));
    REQUIRE(seat[2] == Approx(29.56f).margin(1e-5f));

    // Yaw pi/2 rotates the local offset into world space.
    const JcTransform4x4 turned =
        jc_vehicle_seat_world(driver, jc_vehicle_pose({10.0f, 20.0f, 30.0f}, 1.5707963f));
    const std::array<float, 3> rotated = jc_transform_translation_of(turned);
    REQUIRE(rotated[0] == Approx(9.56f).margin(1e-4f));
    REQUIRE(rotated[1] == Approx(20.63f).margin(1e-5f));
    REQUIRE(rotated[2] == Approx(30.4f).margin(1e-4f));

    // The authored basis is 180 degrees: facing yaw = atan2(m[8], m[10]).
    REQUIRE(jc_transform_facing_yaw(world) == Approx(3.14159265f).margin(1e-5f));
}

TEST_CASE("occupant transform maps the posed pelvis exactly onto the seat", "[vehicle_seat]") {
    const JcVehicleSeat driver = *jc_vehicle_seat_table(armed_jeep()).seat(0);
    const JcTransform4x4 seat_world =
        jc_vehicle_seat_world(driver, jc_vehicle_pose({10.0f, 20.0f, 30.0f}, 0.0f));
    const std::array<float, 3> pelvis{0.0f, 0.5f, 0.0f};
    const JcTransform4x4 actor = jc_vehicle_occupant_transform(seat_world, pelvis);

    // The actor's pelvis maps exactly onto the authored seat (the reference
    // driver_seat_actor_matrix check).
    const std::array<float, 3> mapped{
        actor.values[12] + pelvis[0] * actor.values[0] + pelvis[1] * actor.values[4] +
            pelvis[2] * actor.values[8],
        actor.values[13] + pelvis[0] * actor.values[1] + pelvis[1] * actor.values[5] +
            pelvis[2] * actor.values[9],
        actor.values[14] + pelvis[0] * actor.values[2] + pelvis[1] * actor.values[6] +
            pelvis[2] * actor.values[10],
    };
    const std::array<float, 3> seat = jc_transform_translation_of(seat_world);
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(mapped[static_cast<std::size_t>(axis)] ==
                Approx(seat[static_cast<std::size_t>(axis)]).margin(1e-5f));
    }
    // The authored basis is kept (180-degree seat).
    REQUIRE(actor.values[0] == Approx(-1.0f));
    REQUIRE(actor.values[10] == Approx(-1.0f));
}

TEST_CASE("mounted gun enters clamped and moves at the seat rate", "[vehicle_seat][gun]") {
    const JcVehicleSeat gunner = *jc_vehicle_seat_table(armed_jeep()).seat(1);
    JcMountedGunState state;
    // Neutral yaw 0; request far outside the authored interval.
    REQUIRE(jc_mounted_gun_enter(state, gunner, 0.0f, 3.0f, 2.0f));
    REQUIRE(state.entered);
    REQUIRE(state.enters == 1);
    REQUIRE(state.yaw_offset == Approx(1.0f)); // max yaw
    REQUIRE(state.pitch == Approx(0.65f));     // max pitch

    // A new request tracks at the authored rates: 1.9 rad/s * 1/120 s.
    state.yaw_offset = 0.0f;
    state.pitch = 0.0f;
    const float dt = 1.0f / 120.0f;
    const bool clamped = jc_mounted_gun_aim(state, gunner, 0.0f, 0.9f, 5.0f, dt);
    REQUIRE(clamped); // the pitch request is out of range
    REQUIRE(state.yaw_offset == Approx(1.9f * dt).margin(1e-6f));
    REQUIRE(state.pitch == Approx(1.2f * dt).margin(1e-6f));
    REQUIRE(state.yaw_clamps == 0);
    REQUIRE(state.pitch_clamps == 1);

    // The yaw request wraps to the shortest path and clamps at the max yaw.
    const bool yaw_clamped = jc_mounted_gun_aim(state, gunner, 0.0f, 5.0f, 0.0f, dt);
    REQUIRE(yaw_clamped);
    REQUIRE(state.yaw_clamps == 1);
    REQUIRE(state.yaw_offset <= gunner.gun_max_yaw + 1e-6f);

    jc_mounted_gun_exit(state);
    REQUIRE_FALSE(state.entered);
    REQUIRE(state.exits == 1);

    // A non-gunner seat refuses the gun state.
    const JcVehicleSeat driver = *jc_vehicle_seat_table(armed_jeep()).seat(0);
    JcMountedGunState refused;
    REQUIRE_FALSE(jc_mounted_gun_enter(refused, driver, 0.0f, 0.0f, 0.0f));
    REQUIRE_FALSE(refused.entered);
}

TEST_CASE("un-authored gun limits fall back to the labelled native interval",
          "[vehicle_seat][gun]") {
    VehiclePrototype prototype;
    prototype.has_mount_matrix = true;
    prototype.mount_matrix = kGunMount;
    prototype.has_mg = true;
    const JcVehicleSeat gunner = *jc_vehicle_seat_table(prototype).seat(0);
    REQUIRE(gunner.kind == JcVehicleSeatKind::Gunner);
    REQUIRE_FALSE(gunner.has_gun_limits);
    REQUIRE(gunner.gun_yaw_rate == Approx(kJCVehicleNativeGunYawRate));
    REQUIRE(gunner.gun_pitch_rate == Approx(kJCVehicleNativeGunPitchRate));
    JcMountedGunState state;
    REQUIRE(jc_mounted_gun_enter(state, gunner, 0.0f, 2.0f, 10.0f));
    REQUIRE(state.yaw_offset == Approx(kJCVehicleNativeTraverseMax));
    REQUIRE(state.pitch == Approx(kJCVehicleNativeElevationMax));
}

TEST_CASE("gun aim is deterministic and hashes by state", "[vehicle_seat][gun]") {
    const JcVehicleSeat gunner = *jc_vehicle_seat_table(armed_jeep()).seat(1);
    const auto run = [&]() {
        JcMountedGunState state;
        jc_mounted_gun_enter(state, gunner, 0.0f, 0.2f, 0.1f);
        for (int tick = 0; tick < 60; ++tick) {
            jc_mounted_gun_aim(state, gunner, 0.0f,
                               std::sin(static_cast<float>(tick) * 0.1f) * 2.0f, 0.4f,
                               1.0f / 120.0f);
            jc_mounted_gun_update_recoil(state, 1.0f / 120.0f);
        }
        return state;
    };
    const JcMountedGunState first = run();
    const JcMountedGunState second = run();
    REQUIRE(jc_mounted_gun_state_hash(first) == jc_mounted_gun_state_hash(second));
    JcMountedGunState perturbed = first;
    perturbed.pitch += 0.01f;
    REQUIRE(jc_mounted_gun_state_hash(perturbed) != jc_mounted_gun_state_hash(first));
}

TEST_CASE("seat table hash is canonical over content and order", "[vehicle_seat]") {
    const JcVehicleSeatTable first = jc_vehicle_seat_table(armed_jeep());
    const JcVehicleSeatTable second = jc_vehicle_seat_table(armed_jeep());
    REQUIRE(first.state_hash() == second.state_hash());

    JcVehicleSeatTable changed = first;
    changed.seats[1].gun_max_yaw += 0.1f;
    REQUIRE(changed.state_hash() != first.state_hash());

    // Removing the driver changes the content (and the count).
    JcVehicleSeatTable fewer = first;
    fewer.seats.erase(fewer.seats.begin());
    REQUIRE(fewer.state_hash() != first.state_hash());
}

TEST_CASE("seat camera composes the documented third- and first-person offsets", "[vehicle_seat]") {
    const JcVehicleSeat driver = *jc_vehicle_seat_table(armed_jeep()).seat(0);
    // Seat at the origin with an identity basis for the offset check.
    JcVehicleSeat identity_seat = driver;
    identity_seat.matrix = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    const JcTransform4x4 world = jc_transform_from_matrix4x3(identity_seat.matrix);

    const JcSeatCamera third = jc_vehicle_seat_camera(world, 0.0f, 0.0f, true, 1.8f, 3.8f, 0.9f);
    REQUIRE(third.valid);
    REQUIRE(third.position[0] == Approx(0.9f));
    REQUIRE(third.position[1] == Approx(1.8f));
    REQUIRE(third.position[2] == Approx(-3.8f));

    const JcSeatCamera first = jc_vehicle_seat_camera(world, 0.0f, 0.0f, false, 0.62f, 0.48f, 0.0f);
    REQUIRE(first.position[0] == Approx(0.0f));
    REQUIRE(first.position[1] == Approx(0.62f));
    REQUIRE(first.position[2] == Approx(-0.48f));

    REQUIRE(jc_seat_camera_hash(third) != jc_seat_camera_hash(first));
}

// --- optional corpus gate (opt-in via JC_GAME_ROOT; self-skips in CI) --------

TEST_CASE("corpus: A1M1 vehicle seat census when JC_GAME_ROOT is set", "[vehicle_seat][corpus]") {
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

    std::uint64_t vehicle_prototypes = 0;
    std::uint64_t driver_seats = 0;
    std::uint64_t gun_seats = 0;
    std::uint64_t gun_seats_with_limits = 0;
    std::uint64_t gun_seats_with_authored_rates = 0;
    std::uint64_t gun_seats_available = 0;
    bool sheldons_jeep_found = false;
    JcVehicleSeatTable sheldons_jeep;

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
            if (name.size() < 5 || name.compare(name.size() - 4, 4, ".epe") != 0) {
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
            ++vehicle_prototypes;
            const JcVehicleSeatTable table = jc_vehicle_seat_table(parsed.value().vehicle);
            for (const JcVehicleSeat &seat : table.seats) {
                if (seat.kind == JcVehicleSeatKind::Driver) {
                    ++driver_seats;
                }
                if (seat.kind == JcVehicleSeatKind::Gunner) {
                    ++gun_seats;
                    if (seat.has_gun_limits) {
                        ++gun_seats_with_limits;
                    }
                    if (seat.authored_gun_rates) {
                        ++gun_seats_with_authored_rates;
                    }
                    if (seat.gun_available) {
                        ++gun_seats_available;
                    }
                }
            }
            if (name == "sheldons_jeep.epe") {
                sheldons_jeep_found = true;
                sheldons_jeep = table;
            }
        }
    }

    INFO("vehicle prototypes: " << vehicle_prototypes);
    INFO("driver seats: " << driver_seats);
    INFO("gun seats: " << gun_seats);
    INFO("gun seats with authored limits: " << gun_seats_with_limits);
    INFO("gun seats with authored named rates: " << gun_seats_with_authored_rates);
    INFO("gun seats with the has_mg gate: " << gun_seats_available);

    REQUIRE(vehicle_prototypes > 0);
    REQUIRE(driver_seats > 0);
    REQUIRE(gun_seats > 0);
    REQUIRE(gun_seats_with_limits > 0);

    // The A1M1 MV pin (section 7.14): sheldons_jeep's driver seat is basis
    // diag(-1,1,-1) with translation (-0.4, 0.63, -0.44).
    if (sheldons_jeep_found) {
        const JcVehicleSeat *driver = nullptr;
        for (const JcVehicleSeat &seat : sheldons_jeep.seats) {
            if (seat.kind == JcVehicleSeatKind::Driver) {
                driver = &seat;
                break;
            }
        }
        REQUIRE(driver != nullptr);
        REQUIRE(driver->translation[0] == Approx(-0.4f).margin(1e-4f));
        REQUIRE(driver->translation[1] == Approx(0.63f).margin(1e-4f));
        REQUIRE(driver->translation[2] == Approx(-0.44f).margin(1e-4f));
        REQUIRE(driver->matrix[0] == Approx(-1.0f));
        REQUIRE(driver->matrix[4] == Approx(1.0f));
        REQUIRE(driver->matrix[8] == Approx(-1.0f));
    }
}
