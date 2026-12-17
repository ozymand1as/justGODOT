// Entity prototype reader tests: `.ee`/`.epe` agent and vehicle prototypes.
// Synthetic Raw Property byte fixtures only, so the suite is CI-safe without
// the original installation. Fixture layouts follow docs/decoding-reference.md
// sections 1.3 and 2.6 (the `.epe` container is a Raw Property root list;
// prototype fields are hashed variants on the object root's hashed child,
// with named-export fallbacks as evidenced by the shipped corpus). The
// optional corpus check is an opt-in TEST_CASE at the bottom that skips
// itself when JC_GAME_ROOT is unset; it reads the installation read-only and
// commits nothing.
#include "archive/archive_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "core/jc_error.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) -------------------------

void append_u8(Bytes &out, std::uint8_t value) {
    out.push_back(value);
}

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

// --- variant writers (docs section 1.3 payload grammar) ----------------------

Bytes var_i32(std::int32_t value) {
    Bytes out{1};
    append_i32(out, value);
    return out;
}

Bytes var_f32(float value) {
    Bytes out{2};
    append_f32(out, value);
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
    for (float value : values) {
        append_f32(out, value);
    }
    return out;
}

// Wrong-typed probe: a Vector3 variant where a Matrix4x3 is expected.
Bytes var_vec3(const std::array<float, 3> &values) {
    Bytes out{5};
    for (float value : values) {
        append_f32(out, value);
    }
    return out;
}

// --- section writers ----------------------------------------------------------

struct HashedVariant {
    std::uint32_t id = 0;
    Bytes variant;
};

struct NamedVariant {
    std::string name;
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

Bytes section_named_variants(std::vector<NamedVariant> entries) {
    Bytes out;
    append_u16(out, 2);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (const NamedVariant &entry : entries) {
        append_u32(out, static_cast<std::uint32_t>(entry.name.size()));
        append_text(out, entry.name);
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

Bytes section_named_children(std::vector<std::pair<std::string, Bytes>> entries) {
    Bytes out;
    append_u16(out, 1);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (const auto &[name, child] : entries) {
        append_u32(out, static_cast<std::uint32_t>(name.size()));
        append_text(out, name);
        out.insert(out.end(), child.begin(), child.end());
    }
    return out;
}

// A section whose type value is outside the documented set: the Raw Property
// reader has no decodable payload length for it, so it must be rejected.
Bytes section_bad_type(std::uint16_t type) {
    Bytes out;
    append_u16(out, type);
    append_u16(out, 0);
    return out;
}

// --- node and file writers ----------------------------------------------------

Bytes node(std::vector<Bytes> sections) {
    Bytes out;
    append_u8(out, static_cast<std::uint8_t>(sections.size()));
    for (const Bytes &section : sections) {
        out.insert(out.end(), section.begin(), section.end());
    }
    return out;
}

// The shipped object roots are followed by a type-3 tag root spelling "inst";
// every fixture carries one so kind detection never confuses the marker.
Bytes inst_root() {
    Bytes tag;
    append_u16(tag, 3); // section type 3: ASCII tag
    append_u16(tag, 4); // element_count: 4 tag bytes
    append_text(tag, "inst");
    return node({tag});
}

// Hashed-export prototype file, the shipped LAVE_028_Jeep_3MGF shape: an
// object root (type-4 section → hashed child → type-5 section of fields),
// then the "inst" tag root.
Bytes hashed_prototype_file(std::vector<HashedVariant> fields,
                            std::uint32_t child_id = 0xcec968b8u) {
    Bytes child = node({section_hashed_variants(std::move(fields))});
    Bytes out = node({section_hashed_children({{child_id, std::move(child)}})});
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}

// Named-export prototype file, the shipped LAVE_006_Jeep_1_MG shape: a
// one-byte empty root, a GUID named child carrying the named variants, then
// the "inst" tag root.
Bytes named_prototype_file(std::vector<NamedVariant> fields) {
    Bytes out = node({});
    Bytes inner = node({section_named_variants(std::move(fields))});
    Bytes root = node(
        {section_named_children({{"{7A41AEE3-978D-4CE5-A5D8-E1658CAD8D52}", std::move(inner)}})});
    out.insert(out.end(), root.begin(), root.end());
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}

// --- raw-remainder probes ------------------------------------------------------

const PrototypeRawVariant *find_raw(const EntityPrototype &proto, std::uint32_t id) {
    for (const PrototypeRawVariant &raw : proto.raw_variants) {
        if (raw.hashed && raw.id == id) {
            return &raw;
        }
    }
    return nullptr;
}

const PrototypeRawVariant *find_raw_named(const EntityPrototype &proto, std::string_view name) {
    for (const PrototypeRawVariant &raw : proto.raw_variants) {
        if (!raw.hashed && raw.name == name) {
            return &raw;
        }
    }
    return nullptr;
}

bool has_raw(const EntityPrototype &proto, std::uint32_t id) {
    return find_raw(proto, id) != nullptr;
}

// Shared vehicle field set with a translated (authored) mount and full gun
// limits, so several cases start from the same authored baseline.
std::array<float, 12> translated_mount() {
    return {1, 0, 0, 0, 1, 0, 0, 0, 1, 0.3f, 2.3f, 1.05f};
}

std::array<float, 12> identity_matrix() {
    return {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
}

std::vector<HashedVariant> gun_limit_fields(float min_pitch, float max_pitch, float min_yaw,
                                            float max_yaw) {
    return {
        {0x9b92cd11u, var_f32(min_pitch)},
        {0x29ae9b9du, var_f32(max_pitch)},
        {0x71b9da94u, var_f32(min_yaw)},
        {0x9fcd3bc1u, var_f32(max_yaw)},
    };
}

} // namespace

TEST_CASE("entity prototype kind names are stable", "[prototype]") {
    REQUIRE(std::string(jc_entity_prototype_kind_name(EntityPrototypeKind::Vehicle)) == "vehicle");
    REQUIRE(std::string(jc_entity_prototype_kind_name(EntityPrototypeKind::Agent)) == "agent");
    REQUIRE(std::string(jc_entity_prototype_kind_name(EntityPrototypeKind::Unknown)) == "unknown");
}

TEST_CASE("vehicle prototype decodes the section 2.6 fields from hashed .epe bytes",
          "[prototype]") {
    const std::array<float, 12> mount = translated_mount();
    const std::array<float, 12> seat{-1, 0, 0, 0, 1, 0, 0, 0, -1, -0.48332f, 0.737437f, 0.37f};
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CCar")},
        {0xb8fbd88eu, var_str("CCar1")},
        {0xc16ed911u, var_str("Wallys GP")},
        {0x3e730608u, var_str("MODIFIER_VEHICLE_CAR")},
        {0xdfe26313u, var_str("Vehicles\\Land_vehicles\\LAVE_028\\LAVE_028_body.lod")},
        {0xe2cfbec7u, var_str("Vehicles\\Land_vehicles\\LAVE_028\\LAVE_028_tire.lod")},
        {0x4a1c81fcu, var_str("Vehicles\\Land_vehicles\\LAVE_028\\LAVE_028_tire_d.lod")},
        {0x62b03494u, var_str("models\\vehicles\\lave_028.pfx")},
        {0xe82d4eb5u, var_str("models\\vehicles\\lave_028_fx.pfx")},
        {0xfbb640e5u, var_str("Models\\Vehicles\\LAVE_028.dmf")},
        {0xb0ecdc44u, var_str("Carpaint_Military.bmp")},
        {0x274e57fbu, var_str("Mounted M60")},
        {0xa4ab5487u, var_str("weapons\\weap_011_lave_037_mount.lod")},
        {0x316ec15eu, var_mat4x3(mount)},
        {0x2f61d80eu, var_i32(1)},
        {0x5796b6e7u, var_mat4x3(seat)},
    };
    const std::vector<HashedVariant> limits = gun_limit_fields(-0.37f, 0.65f, -1.0f, 1.0f);
    fields.insert(fields.end(), limits.begin(), limits.end());
    // An unlisted id: preserved raw, never interpreted.
    fields.push_back({0x12345678u, var_str("unlisted field stays raw")});

    auto parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "synthetic_car.epe");
    REQUIRE(parsed);
    const EntityPrototype &proto = parsed.value();
    REQUIRE(proto.kind == EntityPrototypeKind::Vehicle);
    REQUIRE(std::string(jc_entity_prototype_kind_name(proto.kind)) == "vehicle");
    REQUIRE(proto.source == "synthetic_car.epe");
    REQUIRE(proto.matched_root == 0u);
    REQUIRE(proto.roots.size() == 2u); // object root + "inst" tag root

    const VehiclePrototype &vehicle = proto.vehicle;
    REQUIRE(vehicle.object_name == "CCar1");
    REQUIRE(vehicle.class_name == "CCar");
    REQUIRE(vehicle.display_name == "Wallys GP");
    REQUIRE(vehicle.modifier == "MODIFIER_VEHICLE_CAR");
    REQUIRE(vehicle.body_lod == "Vehicles\\Land_vehicles\\LAVE_028\\LAVE_028_body.lod");
    REQUIRE(vehicle.tire_lod == "Vehicles\\Land_vehicles\\LAVE_028\\LAVE_028_tire.lod");
    REQUIRE(vehicle.tire_damaged_lod == "Vehicles\\Land_vehicles\\LAVE_028\\LAVE_028_tire_d.lod");
    REQUIRE(vehicle.physics_pfx == "models\\vehicles\\lave_028.pfx");
    REQUIRE(vehicle.effect_pfx == "models\\vehicles\\lave_028_fx.pfx");
    REQUIRE(vehicle.damage_model_dmf == "Models\\Vehicles\\LAVE_028.dmf");
    REQUIRE(vehicle.paint_bmp == "Carpaint_Military.bmp");
    REQUIRE(vehicle.mounted_weapon == "Mounted M60");
    REQUIRE(vehicle.mount_lod == "weapons\\weap_011_lave_037_mount.lod");

    // Mount Matrix4x3: shipped order preserved, translation from values
    // 9..11, yaw = atan2(values[2], values[8]) = atan2(0, 1) = 0.
    REQUIRE(vehicle.has_mount_matrix);
    for (std::size_t i = 0; i < mount.size(); ++i) {
        REQUIRE(vehicle.mount_matrix[i] == Catch::Approx(mount[i]));
    }
    REQUIRE(vehicle.mount_translation[0] == Catch::Approx(0.3f));
    REQUIRE(vehicle.mount_translation[1] == Catch::Approx(2.3f));
    REQUIRE(vehicle.mount_translation[2] == Catch::Approx(1.05f));
    REQUIRE(vehicle.mount_yaw == Catch::Approx(std::atan2(0.0f, 1.0f)).margin(1e-6f));
    REQUIRE(vehicle.mount_authored);

    REQUIRE(vehicle.has_mg_gate);
    REQUIRE(vehicle.has_mg);

    // Driver seat: diag(-1,1,-1) basis gives yaw = atan2(0, -1) = pi.
    REQUIRE(vehicle.has_driver_seat);
    for (std::size_t i = 0; i < seat.size(); ++i) {
        REQUIRE(vehicle.driver_seat_matrix[i] == Catch::Approx(seat[i]));
    }
    REQUIRE(vehicle.driver_seat_translation[0] == Catch::Approx(-0.48332f));
    REQUIRE(vehicle.driver_seat_translation[1] == Catch::Approx(0.737437f));
    REQUIRE(vehicle.driver_seat_translation[2] == Catch::Approx(0.37f));
    REQUIRE(vehicle.driver_seat_yaw == Catch::Approx(std::atan2(0.0f, -1.0f)).margin(1e-6f));

    // Gun limits in field order: 0x9b92cd11 min pitch, 0x29ae9b9d max pitch,
    // 0x71b9da94 min yaw, 0x9fcd3bc1 max yaw.
    REQUIRE(vehicle.has_gun_limits);
    REQUIRE(vehicle.gun_min_pitch == Catch::Approx(-0.37f));
    REQUIRE(vehicle.gun_max_pitch == Catch::Approx(0.65f));
    REQUIRE(vehicle.gun_min_yaw == Catch::Approx(-1.0f));
    REQUIRE(vehicle.gun_max_yaw == Catch::Approx(1.0f));

    // Raw remainder: the unlisted id is preserved; every decoded id (and the
    // trailing "inst" tag root carries no variants) is consumed.
    REQUIRE(has_raw(proto, 0x12345678u));
    REQUIRE_FALSE(has_raw(proto, 0xef911d14u));
    REQUIRE_FALSE(has_raw(proto, 0x316ec15eu));
    REQUIRE_FALSE(has_raw(proto, 0x5796b6e7u));
    REQUIRE_FALSE(has_raw(proto, 0x2f61d80eu));
    REQUIRE_FALSE(has_raw(proto, 0x9b92cd11u));
    REQUIRE_FALSE(has_raw(proto, 0x9fcd3bc1u));
    REQUIRE_FALSE(has_raw(proto, 0xdfe26313u));
}

TEST_CASE("mount and seat transforms use values 9..11 and atan2(values[2], values[8])",
          "[prototype]") {
    // values[2]=1, values[8]=0 → yaw = +pi/2; values[9..11] distinct.
    const std::array<float, 12> mount{0, 0, 1, 0, 1, 0, -1, 0, 0, 1.5f, 2.5f, 3.5f};
    // values[2]=-1, values[8]=0 → yaw = -pi/2.
    const std::array<float, 12> seat{0, 0, -1, 0, 1, 0, 1, 0, 0, -1.0f, -2.0f, -3.0f};
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CBoat")},
        {0x316ec15eu, var_mat4x3(mount)},
        {0x5796b6e7u, var_mat4x3(seat)},
    };
    const std::vector<HashedVariant> limits = gun_limit_fields(-0.5f, 0.5f, -1.5f, 1.5f);
    fields.insert(fields.end(), limits.begin(), limits.end());

    auto parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "synthetic_boat.epe");
    REQUIRE(parsed);
    const VehiclePrototype &vehicle = parsed.value().vehicle;
    REQUIRE(parsed.value().kind == EntityPrototypeKind::Vehicle);
    REQUIRE(vehicle.class_name == "CBoat");
    REQUIRE(vehicle.mount_yaw == Catch::Approx(std::atan2(1.0f, 0.0f)).margin(1e-6f));
    REQUIRE(vehicle.mount_translation[0] == Catch::Approx(1.5f));
    REQUIRE(vehicle.mount_translation[1] == Catch::Approx(2.5f));
    REQUIRE(vehicle.mount_translation[2] == Catch::Approx(3.5f));
    REQUIRE(vehicle.mount_authored);
    REQUIRE(vehicle.driver_seat_yaw == Catch::Approx(std::atan2(-1.0f, 0.0f)).margin(1e-6f));
    REQUIRE(vehicle.driver_seat_translation[0] == Catch::Approx(-1.0f));
    REQUIRE(vehicle.driver_seat_translation[1] == Catch::Approx(-2.0f));
    REQUIRE(vehicle.driver_seat_translation[2] == Catch::Approx(-3.0f));
    // A rotated mount is an authored mount, so the limits apply.
    REQUIRE(vehicle.has_gun_limits);
    REQUIRE(vehicle.gun_min_pitch == Catch::Approx(-0.5f));
    REQUIRE(vehicle.gun_max_yaw == Catch::Approx(1.5f));
}

TEST_CASE("gun limits apply only when a translated or rotated mount exists", "[prototype]") {
    // (a) Identity mount: the limits are the unarmed placeholder, present but
    // not applied, and they stay in the raw remainder.
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CCar")},
        {0x316ec15eu, var_mat4x3(identity_matrix())},
    };
    const std::vector<HashedVariant> limits = gun_limit_fields(-0.75f, 0.75f, -0.75f, 0.75f);
    fields.insert(fields.end(), limits.begin(), limits.end());
    auto parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "unarmed.epe");
    REQUIRE(parsed);
    const EntityPrototype &unarmed = parsed.value();
    REQUIRE(unarmed.kind == EntityPrototypeKind::Vehicle);
    REQUIRE(unarmed.vehicle.has_mount_matrix);
    REQUIRE_FALSE(unarmed.vehicle.mount_authored);
    REQUIRE_FALSE(unarmed.vehicle.has_gun_limits);
    REQUIRE(unarmed.vehicle.gun_min_pitch == Catch::Approx(0.0f));
    REQUIRE(has_raw(unarmed, 0x9b92cd11u));
    REQUIRE(has_raw(unarmed, 0x29ae9b9du));
    REQUIRE(has_raw(unarmed, 0x71b9da94u));
    REQUIRE(has_raw(unarmed, 0x9fcd3bc1u));

    // (b) The same limits with a translated mount decode.
    std::vector<HashedVariant> mounted = {
        {0xef911d14u, var_str("CCar")},
        {0x316ec15eu, var_mat4x3(translated_mount())},
    };
    mounted.insert(mounted.end(), limits.begin(), limits.end());
    auto mounted_parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(mounted)), "mounted.epe");
    REQUIRE(mounted_parsed);
    REQUIRE(mounted_parsed.value().vehicle.mount_authored);
    REQUIRE(mounted_parsed.value().vehicle.has_gun_limits);
    REQUIRE(mounted_parsed.value().vehicle.gun_min_pitch == Catch::Approx(-0.75f));
    REQUIRE_FALSE(has_raw(mounted_parsed.value(), 0x9b92cd11u));

    // (c) An authored mount but only three of the four limits: nothing decodes.
    std::vector<HashedVariant> partial = {
        {0xef911d14u, var_str("CCar")}, {0x316ec15eu, var_mat4x3(translated_mount())},
        {0x9b92cd11u, var_f32(-0.75f)}, {0x29ae9b9du, var_f32(0.75f)},
        {0x71b9da94u, var_f32(-0.75f)},
    };
    auto partial_parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(partial)), "partial.epe");
    REQUIRE(partial_parsed);
    REQUIRE(partial_parsed.value().vehicle.mount_authored);
    REQUIRE_FALSE(partial_parsed.value().vehicle.has_gun_limits);
    REQUIRE(has_raw(partial_parsed.value(), 0x9b92cd11u));
    REQUIRE(has_raw(partial_parsed.value(), 0x71b9da94u));
}

TEST_CASE("the has_mg gate is independent of the mounted weapon name", "[prototype]") {
    // The unarmed jeep case: the weapon is named but has_mg authors 0 and the
    // mount stays identity.
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CCar")},
        {0x274e57fbu, var_str("Mounted M60")},
        {0x2f61d80eu, var_i32(0)},
        {0x316ec15eu, var_mat4x3(identity_matrix())},
    };
    auto parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "unarmed_named.epe");
    REQUIRE(parsed);
    const VehiclePrototype &vehicle = parsed.value().vehicle;
    REQUIRE(vehicle.mounted_weapon == "Mounted M60");
    REQUIRE(vehicle.has_mg_gate);
    REQUIRE_FALSE(vehicle.has_mg);
    REQUIRE_FALSE(vehicle.mount_authored);

    // A missing gate field leaves both flags false; no fallback to the weapon
    // name is invented here (that policy belongs to the caller).
    std::vector<HashedVariant> no_gate = {
        {0xef911d14u, var_str("CCar")},
        {0x274e57fbu, var_str("Mounted M60")},
    };
    auto no_gate_parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(no_gate)), "no_gate.epe");
    REQUIRE(no_gate_parsed);
    REQUIRE_FALSE(no_gate_parsed.value().vehicle.has_mg_gate);
    REQUIRE_FALSE(no_gate_parsed.value().vehicle.has_mg);
    REQUIRE(no_gate_parsed.value().vehicle.mounted_weapon == "Mounted M60");
}

TEST_CASE("named export files decode through the evidenced named fallbacks", "[prototype]") {
    // The shipped LAVE_006_Jeep_1_MG shape: no hashed ids at all, only the
    // named variants under the GUID child.
    const std::array<float, 12> mg_offset{1, 0, 0, 0, 1, 0, 0, 0, 1, -0.1f, 1.37f, -1.0f};
    const std::array<float, 12> drivers_seat{-1, 0, 0, 0, 1, 0, 0, 0, -1, -0.4f, 0.63f, -0.44f};
    const std::array<float, 12> sp_offset_matrix{1, 0, 0, 0, 1, 0, 0, 0, 1, 0.1f, 0.2f, 0.3f};
    const std::array<float, 12> back_seat_matrix{1, 0, 0, 0, 1, 0, 0, 0, 1, -0.2f, 0, 0};
    std::vector<NamedVariant> fields = {
        {"_class", var_str("CCar")},
        {"name", var_str("LAVE_006_Jeep_1")},
        {"displayed_name", var_str("Jeep 1 MG")},
        {"model", var_str("Vehicles\\Land_vehicles\\LAVE_006\\body.lod")},
        {"wheel_model", var_str("Vehicles\\Land_vehicles\\LAVE_006\\tire.lod")},
        {"broken_wheel_model", var_str("Vehicles\\Land_vehicles\\LAVE_006\\tire_d.lod")},
        {"physic", var_str("models\\vehicles\\lave_006.pfx")},
        {"dmg_file", var_str("Models\\Vehicles\\LAVE_006.dmf")},
        {"weapon_name", var_str("Mounted M60")},
        {"mg_offset", var_mat4x3(mg_offset)},
        {"has_mg", var_i32(1)},
        {"drivers_seat", var_mat4x3(drivers_seat)},
        {"min_pitch", var_f32(-0.75f)},
        {"max_pitch", var_f32(0.75f)},
        {"min_yaw", var_f32(-1.0f)},
        {"max_yaw", var_f32(1.0f)},
        {"drivers_seat_symetric", var_i32(1)},
        {"has_sp", var_i32(1)},
        {"has_back_seats", var_i32(0)},
        {"sp_offset", var_mat4x3(sp_offset_matrix)},
        {"back_seat", var_mat4x3(back_seat_matrix)},
        {"pitch_speed", var_f32(1.2f)},
        {"yaw_speed", var_f32(1.9f)},
    };
    auto parsed =
        jc_parse_entity_prototype(named_prototype_file(std::move(fields)), "named_jeep.epe");
    REQUIRE(parsed);
    const EntityPrototype &proto = parsed.value();
    REQUIRE(proto.kind == EntityPrototypeKind::Vehicle);
    // Root 0 is the shipped one-byte empty root; the prototype is root 1.
    REQUIRE(proto.matched_root == 1u);

    const VehiclePrototype &vehicle = proto.vehicle;
    REQUIRE(vehicle.class_name == "CCar");
    REQUIRE(vehicle.object_name == "LAVE_006_Jeep_1");
    REQUIRE(vehicle.display_name == "Jeep 1 MG");
    REQUIRE(vehicle.body_lod == "Vehicles\\Land_vehicles\\LAVE_006\\body.lod");
    REQUIRE(vehicle.tire_lod == "Vehicles\\Land_vehicles\\LAVE_006\\tire.lod");
    REQUIRE(vehicle.tire_damaged_lod == "Vehicles\\Land_vehicles\\LAVE_006\\tire_d.lod");
    REQUIRE(vehicle.physics_pfx == "models\\vehicles\\lave_006.pfx");
    REQUIRE(vehicle.damage_model_dmf == "Models\\Vehicles\\LAVE_006.dmf");
    REQUIRE(vehicle.mounted_weapon == "Mounted M60");
    // The effect `.pfx` has no named fallback: it stays empty.
    REQUIRE(vehicle.effect_pfx.empty());
    // Paint has no evidenced named fallback either (the named export's
    // `palette` is not paint) — it stays raw instead.
    REQUIRE(vehicle.paint_bmp.empty());

    REQUIRE(vehicle.has_mount_matrix);
    REQUIRE(vehicle.mount_translation[0] == Catch::Approx(-0.1f));
    REQUIRE(vehicle.mount_translation[1] == Catch::Approx(1.37f));
    REQUIRE(vehicle.mount_translation[2] == Catch::Approx(-1.0f));
    REQUIRE(vehicle.mount_authored);
    REQUIRE(vehicle.has_mg_gate);
    REQUIRE(vehicle.has_mg);
    REQUIRE(vehicle.has_driver_seat);
    REQUIRE(vehicle.driver_seat_translation[0] == Catch::Approx(-0.4f));
    REQUIRE(vehicle.driver_seat_yaw == Catch::Approx(std::atan2(0.0f, -1.0f)).margin(1e-6f));

    REQUIRE(vehicle.has_gun_limits);
    REQUIRE(vehicle.gun_min_pitch == Catch::Approx(-0.75f));
    REQUIRE(vehicle.gun_max_pitch == Catch::Approx(0.75f));
    REQUIRE(vehicle.gun_min_yaw == Catch::Approx(-1.0f));
    REQUIRE(vehicle.gun_max_yaw == Catch::Approx(1.0f));

    REQUIRE(vehicle.has_drivers_seat_symetric);
    REQUIRE(vehicle.drivers_seat_symetric == 1);
    REQUIRE(vehicle.has_sp);
    // Authored 0: the field decoded, the seat simply is not there.
    REQUIRE_FALSE(vehicle.has_back_seats);
    REQUIRE(vehicle.has_sp_offset);
    for (std::size_t i = 0; i < sp_offset_matrix.size(); ++i) {
        REQUIRE(vehicle.sp_offset[i] == Catch::Approx(sp_offset_matrix[i]));
    }
    REQUIRE(vehicle.has_back_seat);
    for (std::size_t i = 0; i < back_seat_matrix.size(); ++i) {
        REQUIRE(vehicle.back_seat[i] == Catch::Approx(back_seat_matrix[i]));
    }
    // Named gun rates: decoded floats; radians/second is a labelled
    // assumption, never a shipped unit or a guessed hashed id.
    REQUIRE(vehicle.has_named_gun_rates);
    REQUIRE(vehicle.gun_pitch_speed == Catch::Approx(1.2f));
    REQUIRE(vehicle.gun_yaw_speed == Catch::Approx(1.9f));

    // The empty root 0 and the "inst" root survive as raw remainder.
    REQUIRE(proto.roots.size() == 3u);
}

TEST_CASE("hashed fields win over named variants when both are present", "[prototype]") {
    // One file carrying both spellings of the same fields: the hashed values
    // decode, the named copies stay raw (never merged or coerced).
    Bytes hashed_child = node({section_hashed_variants({
        {0xef911d14u, var_str("CCar")},
        {0xdfe26313u, var_str("hashed_body.lod")},
    })});
    Bytes named_child = node({section_named_variants({
        {"_class", var_str("CBoat")},
        {"model", var_str("named_body.lod")},
    })});
    Bytes out = node({section_hashed_children({{0xaaaaaaaa, std::move(hashed_child)}}),
                      section_named_children({{"guid", std::move(named_child)}})});
    const Bytes inst = inst_root();
    out.insert(out.end(), inst.begin(), inst.end());

    auto parsed = jc_parse_entity_prototype(out, "both_spellings.epe");
    REQUIRE(parsed);
    const EntityPrototype &proto = parsed.value();
    REQUIRE(proto.kind == EntityPrototypeKind::Vehicle);
    REQUIRE(proto.vehicle.class_name == "CCar");
    REQUIRE(proto.vehicle.body_lod == "hashed_body.lod");
    // The named copies were not consumed: they stay in the raw remainder.
    REQUIRE(find_raw_named(proto, "model") != nullptr);
    REQUIRE(find_raw_named(proto, "_class") != nullptr);
    REQUIRE_FALSE(has_raw(proto, 0xef911d14u));
    REQUIRE_FALSE(has_raw(proto, 0xdfe26313u));
}

TEST_CASE("agent prototype decodes the section 2.6 fields", "[prototype]") {
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CPDAgentType")},
        {0xb8fbd88eu, var_str("M1_jeepdriver_MIL_HeavySoldier")},
        {0xdfe26313u, var_str("Characters\\PaperDolls\\paperdoll_male2.lod")},
        {0xdbb70e08u, var_str("Models\\Characters\\rico_pc.skl")},
        {0x4ee10b6du, var_str("Settings\\AnimationSets\\UpperBodyAI.as")},
        {0x97fbdb91u, var_str("Settings\\AnimationSets\\CharacterAI.as")},
        {0x00289e92u, var_str("A1M1\\A1M1_FollowSheldon.xml")},
        {0x721305f0u, var_i32(2200)},
        {0xe901211eu, var_i32(2)},
        {0xca3d2419u, var_i32(13)},
        {0xe2704360u, var_i32(3)},
        {0xa0cc3516u, var_str("alpha_death token_second")},
    };
    auto parsed = jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "agent.epe");
    REQUIRE(parsed);
    const EntityPrototype &proto = parsed.value();
    REQUIRE(proto.kind == EntityPrototypeKind::Agent);
    REQUIRE(std::string(jc_entity_prototype_kind_name(proto.kind)) == "agent");
    REQUIRE(proto.matched_root == 0u);

    const AgentPrototype &agent = proto.agent;
    REQUIRE(agent.class_name == "CPDAgentType");
    REQUIRE(agent.display_name == "M1_jeepdriver_MIL_HeavySoldier");
    REQUIRE(agent.body_lod == "Characters\\PaperDolls\\paperdoll_male2.lod");
    REQUIRE(agent.skeleton_skl == "Models\\Characters\\rico_pc.skl");
    REQUIRE(agent.animation_upper == "Settings\\AnimationSets\\UpperBodyAI.as");
    REQUIRE(agent.animation_full == "Settings\\AnimationSets\\CharacterAI.as");
    REQUIRE(agent.base_behaviour == "A1M1\\A1M1_FollowSheldon.xml");
    REQUIRE(agent.max_health == 2200);
    REQUIRE(agent.shooting_skill == 2);
    REQUIRE(agent.weapon_id == 13);
    REQUIRE(agent.faction == 3);
    REQUIRE(agent.death_tokens == "alpha_death token_second");
    // No key-character `.lod`: the character `.lod` falls back to the body.
    REQUIRE(agent.key_character_lod.empty());
    REQUIRE(agent.character_lod == agent.body_lod);
    // The vehicle half stays default for an agent prototype.
    REQUIRE(proto.vehicle.object_name.empty());
    REQUIRE_FALSE(proto.vehicle.has_mg_gate);
}

TEST_CASE("agent key-character .lod wins and missing numerics default to -1", "[prototype]") {
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CAgentType")},
        {0x206d0589u, var_str("Characters\\KC_003\\KC_003.lod")},
        {0xdfe26313u, var_str("Characters\\PaperDolls\\paperdoll_male1.lod")},
    };
    auto parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "key_character.epe");
    REQUIRE(parsed);
    REQUIRE(parsed.value().kind == EntityPrototypeKind::Agent);
    const AgentPrototype &agent = parsed.value().agent;
    REQUIRE(agent.key_character_lod == "Characters\\KC_003\\KC_003.lod");
    REQUIRE(agent.character_lod == "Characters\\KC_003\\KC_003.lod");
    REQUIRE(agent.body_lod == "Characters\\PaperDolls\\paperdoll_male1.lod");
    // Missing numeric defaults return -1 (docs section 2.6).
    REQUIRE(agent.max_health == -1);
    REQUIRE(agent.shooting_skill == -1);
    REQUIRE(agent.weapon_id == -1);
    REQUIRE(agent.faction == -1);
    REQUIRE(agent.display_name.empty());
    REQUIRE(agent.death_tokens.empty());
}

TEST_CASE(".ee references resolve by basename with extension swap to .epe", "[prototype]") {
    // Docs section 2.6: ".ee references resolve by basename with extension
    // swap to .epe; .ee is a reference spelling, not a separate observed
    // magic container." The swap is case-insensitive; paths are preserved.
    REQUIRE(jc_resolve_epe_reference("Missions\\M1_jeepdriver_MIL_HeavySoldier.ee") ==
            "Missions\\M1_jeepdriver_MIL_HeavySoldier.epe");
    REQUIRE(jc_resolve_epe_reference("vehicles/lave_028_jeep_3mgf.EE") ==
            "vehicles/lave_028_jeep_3mgf.epe");
    REQUIRE(jc_resolve_epe_reference("Land_Vehicles\\LAVE_028_Jeep_3MGF.epe") ==
            "Land_Vehicles\\LAVE_028_Jeep_3MGF.epe");
    REQUIRE(jc_resolve_epe_reference("bare_name") == "bare_name.epe");
    REQUIRE(jc_resolve_epe_reference("dir.EE\\nested.ee") == "dir.EE\\nested.epe");
    REQUIRE(jc_resolve_epe_reference("") == "");
}

TEST_CASE("unknown classes and unlisted fields stay raw", "[prototype]") {
    // (a) CHelicopter is outside the decoder (docs section 2.6): no typed
    // kind, every field preserved raw with its numeric id.
    std::vector<HashedVariant> fields = {
        {0xef911d14u, var_str("CHelicopter")},
        {0xdfe26313u, var_str("Vehicles\\Air_vehicles\\HELO_body.lod")},
        {0x12345678u, var_str("unlisted")},
    };
    auto parsed = jc_parse_entity_prototype(hashed_prototype_file(std::move(fields)), "heli.epe");
    REQUIRE(parsed);
    const EntityPrototype &heli = parsed.value();
    REQUIRE(heli.kind == EntityPrototypeKind::Unknown);
    REQUIRE(heli.matched_root == kEntityPrototypeNoRoot);
    REQUIRE(heli.vehicle.object_name.empty());
    REQUIRE(heli.vehicle.class_name.empty());
    REQUIRE(heli.agent.max_health == -1);
    REQUIRE(heli.roots.size() == 2u);
    const PrototypeRawVariant *raw_class = find_raw(heli, 0xef911d14u);
    REQUIRE(raw_class != nullptr);
    REQUIRE(raw_class->variant.type == RawPropertyVariantType::Bytes);
    REQUIRE(raw_class->variant.byte_data.size() == 11u);
    REQUIRE(find_raw(heli, 0xdfe26313u) != nullptr);
    REQUIRE(find_raw(heli, 0x12345678u) != nullptr);

    // (b) A CVehicleType composite stub is not an accepted root: the
    // composite ids are read (never followed — they stay `.ee` references).
    std::vector<HashedVariant> stub = {
        {0xef911d14u, var_str("CVehicleType")},
        {0xb8fbd88eu, var_str("M18_LAVE_028_Jeep3_and_driver")},
        {0x0a7f8a7du, var_str("")},
        {0x260d2d2bu, var_str("Factions\\MIL_MountedGunner.ee")},
        {0xb8ea267eu, var_str("Missions\\M1_jeepdriver_MIL_HeavySoldier.ee")},
        {0x8a27fd04u, var_str("Land_Vehicles\\LAVE_028_Jeep_3MGF.ee")},
    };
    auto stub_parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(stub)), "stub.epe");
    REQUIRE(stub_parsed);
    const EntityPrototype &composite = stub_parsed.value();
    REQUIRE(composite.kind == EntityPrototypeKind::Unknown);
    REQUIRE(composite.composite_gunner == "Factions\\MIL_MountedGunner.ee");
    REQUIRE(composite.composite_driver == "Missions\\M1_jeepdriver_MIL_HeavySoldier.ee");
    REQUIRE(composite.composite_vehicle == "Land_Vehicles\\LAVE_028_Jeep_3MGF.ee");
    REQUIRE(composite.composite_passenger.empty());
    // The references are not followed: no further roots are parsed or
    // resolved. The composite ids decode into the typed refs (consumed);
    // the stub's name is unlisted for a stub kind, so it stays raw.
    REQUIRE(composite.roots.size() == 2u);
    REQUIRE_FALSE(has_raw(composite, 0x260d2d2bu));
    REQUIRE(find_raw(composite, 0xb8fbd88eu) != nullptr);

    // (c) A mission-class payload (the WSM shape) is Unknown, never an error.
    std::vector<HashedVariant> mission = {
        {0xef911d14u, var_str("CVehicleSpawnPoint")},
        {0x8eb5aff2u, var_str("Exported\\Vehicles\\Land_Vehicles\\LAVE_031_Pickup_4.ee")},
    };
    auto mission_parsed =
        jc_parse_entity_prototype(hashed_prototype_file(std::move(mission)), "wsm.epe");
    REQUIRE(mission_parsed);
    REQUIRE(mission_parsed.value().kind == EntityPrototypeKind::Unknown);
    REQUIRE(has_raw(mission_parsed.value(), 0x8eb5aff2u));

    // (d) An empty payload yields an empty root list and Unknown, not an error.
    const Bytes empty;
    auto empty_parsed = jc_parse_entity_prototype(empty, "empty.epe");
    REQUIRE(empty_parsed);
    REQUIRE(empty_parsed.value().kind == EntityPrototypeKind::Unknown);
    REQUIRE(empty_parsed.value().roots.empty());
    REQUIRE(empty_parsed.value().raw_variants.empty());
}

TEST_CASE("composite references are read across sibling roots without following", "[prototype]") {
    // The A1M1 composite shape: a CVehicleType stub root carries the
    // occupant bindings, the CCar root carries the vehicle body. Each root
    // is its own top-level node, then the shipped "inst" tag root.
    Bytes stub_root = node({section_hashed_variants({
        {0xef911d14u, var_str("CVehicleType")},
        {0x0a7f8a7du, var_str("")},
        {0x260d2d2bu, var_str("Factions\\MIL_MountedGunner.ee")},
        {0xb8ea267eu, var_str("Missions\\M1_jeepdriver.ee")},
        {0x8a27fd04u, var_str("Land_Vehicles\\LAVE_028.ee")},
    })});
    Bytes car_root = node({section_hashed_variants({
        {0xef911d14u, var_str("CCar")},
        {0xb8fbd88eu, var_str("CCar1")},
        {0xdfe26313u, var_str("LAVE_028_body.lod")},
    })});
    Bytes file = std::move(stub_root);
    file.insert(file.end(), car_root.begin(), car_root.end());
    const Bytes inst = inst_root();
    file.insert(file.end(), inst.begin(), inst.end());

    auto parsed = jc_parse_entity_prototype(file, "composite_sibling.epe");
    REQUIRE(parsed);
    const EntityPrototype &proto = parsed.value();
    REQUIRE(proto.kind == EntityPrototypeKind::Vehicle);
    REQUIRE(proto.matched_root == 1u);
    REQUIRE(proto.vehicle.class_name == "CCar");
    REQUIRE(proto.vehicle.object_name == "CCar1");
    REQUIRE(proto.vehicle.body_lod == "LAVE_028_body.lod");
    // Composite bindings come from the sibling stub root; the empty
    // passenger stays empty and nothing is followed.
    REQUIRE(proto.composite_passenger.empty());
    REQUIRE(proto.composite_gunner == "Factions\\MIL_MountedGunner.ee");
    REQUIRE(proto.composite_driver == "Missions\\M1_jeepdriver.ee");
    REQUIRE(proto.composite_vehicle == "Land_Vehicles\\LAVE_028.ee");
    REQUIRE(proto.roots.size() == 3u);
}

TEST_CASE("wrong-typed variants are never coerced", "[prototype]") {
    // (a) Agent max_health authored as Float32: the Int32 field stays -1 and
    // the wrong-typed variant is preserved raw.
    std::vector<HashedVariant> agent_fields = {
        {0xef911d14u, var_str("CAgentType")},
        {0x721305f0u, var_f32(2200.0f)},
        {0xca3d2419u, var_str("13")},
    };
    auto agent_parsed = jc_parse_entity_prototype(hashed_prototype_file(std::move(agent_fields)),
                                                  "wrong_agent.epe");
    REQUIRE(agent_parsed);
    REQUIRE(agent_parsed.value().kind == EntityPrototypeKind::Agent);
    REQUIRE(agent_parsed.value().agent.max_health == -1);
    REQUIRE(agent_parsed.value().agent.weapon_id == -1);
    const PrototypeRawVariant *raw_health = find_raw(agent_parsed.value(), 0x721305f0u);
    REQUIRE(raw_health != nullptr);
    REQUIRE(raw_health->variant.type == RawPropertyVariantType::Float32);
    REQUIRE(raw_health->variant.float32_value == Catch::Approx(2200.0f));
    const PrototypeRawVariant *raw_weapon = find_raw(agent_parsed.value(), 0xca3d2419u);
    REQUIRE(raw_weapon != nullptr);
    REQUIRE(raw_weapon->variant.type == RawPropertyVariantType::Bytes);

    // (b) Vehicle body `.lod` authored as Int32: the string stays empty and
    // the variant stays raw.
    std::vector<HashedVariant> vehicle_fields = {
        {0xef911d14u, var_str("CCar")},
        {0xdfe26313u, var_i32(7)},
    };
    auto vehicle_parsed = jc_parse_entity_prototype(
        hashed_prototype_file(std::move(vehicle_fields)), "wrong_vehicle.epe");
    REQUIRE(vehicle_parsed);
    REQUIRE(vehicle_parsed.value().vehicle.body_lod.empty());
    REQUIRE(vehicle_parsed.value().vehicle.class_name == "CCar");
    const PrototypeRawVariant *raw_body = find_raw(vehicle_parsed.value(), 0xdfe26313u);
    REQUIRE(raw_body != nullptr);
    REQUIRE(raw_body->variant.type == RawPropertyVariantType::Int32);
    REQUIRE(raw_body->variant.int32_value == 7);

    // (c) A Vector3 where the mount Matrix4x3 belongs: no mount decodes, the
    // gun limits lose their authored-mount gate, and the variant stays raw.
    std::vector<HashedVariant> matrix_fields = {
        {0xef911d14u, var_str("CCar")},
        {0x316ec15eu, var_vec3({1.0f, 2.0f, 3.0f})},
        {0x2f61d80eu, var_f32(1.0f)},
    };
    const std::vector<HashedVariant> limits = gun_limit_fields(-0.75f, 0.75f, -0.75f, 0.75f);
    matrix_fields.insert(matrix_fields.end(), limits.begin(), limits.end());
    auto matrix_parsed = jc_parse_entity_prototype(hashed_prototype_file(std::move(matrix_fields)),
                                                   "wrong_matrix.epe");
    REQUIRE(matrix_parsed);
    const VehiclePrototype &vehicle = matrix_parsed.value().vehicle;
    REQUIRE_FALSE(vehicle.has_mount_matrix);
    REQUIRE_FALSE(vehicle.mount_authored);
    REQUIRE_FALSE(vehicle.has_mg_gate); // Float32 is not the Int32 gate
    REQUIRE_FALSE(vehicle.has_mg);
    REQUIRE_FALSE(vehicle.has_gun_limits);
    REQUIRE(has_raw(matrix_parsed.value(), 0x316ec15eu));
    REQUIRE(has_raw(matrix_parsed.value(), 0x2f61d80eu));
    REQUIRE(has_raw(matrix_parsed.value(), 0x9b92cd11u));
}

TEST_CASE("malformed and truncated payloads produce structured errors", "[prototype]") {
    // (a) A truncated string payload: the u16 length promises more bytes
    // than the file carries.
    {
        Bytes truncated{3};
        append_u16(truncated, 8);
        append_text(truncated, "abc");
        Bytes child = node({section_hashed_variants({{0xb8fbd88eu, std::move(truncated)}})});
        Bytes file = node({section_hashed_children({{0xcec968b8u, std::move(child)}})});
        auto parsed = jc_parse_entity_prototype(file, "truncated.epe");
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::malformed);
        REQUIRE(parsed.error().source == "truncated.epe");
        REQUIRE(parsed.error().offset <= file.size());
    }

    // (b) A section type outside the documented set: rejected with the raw
    // value (the Raw Property layer reports unsupported types), never guessed.
    {
        Bytes file = node({section_bad_type(99)});
        auto parsed = jc_parse_entity_prototype(file, "bad_section.epe");
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::unsupported);
        REQUIRE(parsed.error().source == "bad_section.epe");
    }

    // (c) A variant type outside the documented set.
    {
        Bytes bad_variant{11, 0, 0, 0, 0};
        Bytes child = node({section_hashed_variants({{0xb8fbd88eu, std::move(bad_variant)}})});
        Bytes file = node({section_hashed_children({{0xcec968b8u, std::move(child)}})});
        auto parsed = jc_parse_entity_prototype(file, "bad_variant.epe");
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::unsupported);
        REQUIRE(parsed.error().source == "bad_variant.epe");
    }

    // (d) An oversized string: the length exceeds the 0x7fff cap.
    {
        Bytes oversized{3};
        append_u16(oversized, 0x8000);
        append_text(oversized, "abc");
        Bytes child = node({section_hashed_variants({{0xb8fbd88eu, std::move(oversized)}})});
        Bytes file = node({section_hashed_children({{0xcec968b8u, std::move(child)}})});
        auto parsed = jc_parse_entity_prototype(file, "oversized.epe");
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::malformed);
        REQUIRE(parsed.error().source == "oversized.epe");
    }

    // (e) Nesting deeper than kRawPropertyMaxDepth is rejected.
    {
        Bytes deep = node({section_hashed_variants({})});
        for (int level = 0; level < 70; ++level) {
            deep = node({section_hashed_children({{0x11223344u, std::move(deep)}})});
        }
        auto parsed = jc_parse_entity_prototype(deep, "deep.epe");
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().code == JCErrorCode::malformed);
        REQUIRE(parsed.error().source == "deep.epe");
    }
}

// --- optional corpus gate (opt-in via JC_GAME_ROOT; self-skips in CI) --------

TEST_CASE("corpus: .epe prototype gate decodes every shipped entry when JC_GAME_ROOT is set",
          "[prototype][corpus]") {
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

    // Decoded tallies. Only counters are retained; no payload byte leaves
    // this scope and nothing is committed.
    std::uint64_t total = 0;
    std::uint64_t vehicles = 0;
    std::uint64_t agents = 0;
    std::uint64_t unknown = 0;
    std::uint64_t failures = 0;
    std::vector<std::string> first_failures;

    for (const PcTabRecord &record : reader.value().table().records()) {
        if (!reader.value().is_sarc_record(record)) {
            continue;
        }
        auto entries = reader.value().list_sarc(record);
        if (!entries) {
            continue;
        }
        for (const SarcEntry &entry : entries.value()) {
            std::string name(entry.name);
            for (char &c : name) {
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            if (name.size() < 5 || name.compare(name.size() - 4, 4, ".epe") != 0) {
                continue;
            }
            auto payload = reader.value().read_entry(record, entry.name);
            if (!payload) {
                ++failures;
                if (first_failures.size() < 8) {
                    first_failures.push_back(entry.name + ": read failed");
                }
                continue;
            }
            ++total;
            auto parsed = jc_parse_entity_prototype(payload.value(), entry.name);
            if (!parsed) {
                ++failures;
                if (first_failures.size() < 8) {
                    first_failures.push_back(parsed.error().format());
                }
                continue;
            }
            switch (parsed.value().kind) {
            case EntityPrototypeKind::Vehicle:
                ++vehicles;
                break;
            case EntityPrototypeKind::Agent:
                ++agents;
                break;
            case EntityPrototypeKind::Unknown:
                ++unknown;
                break;
            }
        }
    }

    for (const std::string &failure : first_failures) {
        INFO("failure: " << failure);
    }
    INFO("total .epe entries: " << total);
    INFO("vehicle prototypes: " << vehicles);
    INFO("agent prototypes: " << agents);
    INFO("unknown (mission objects, composite stubs, out-of-scope families): " << unknown);

    // Docs section 1.2 census counts 641 `.epe` entries; the installed
    // corpus counts 642 (the remaster reference census agrees). Assert the
    // census floor, the zero-structural-failure gate and non-empty kinds.
    REQUIRE(total >= 641u);
    REQUIRE(failures == 0u);
    REQUIRE(vehicles > 0u);
    REQUIRE(agents > 0u);
}
