// Weapon table reader tests (docs/playability-plan.md W6.1).
//
// Synthetic text Raw Property documents only, so the suite is CI-safe without
// the original installation. The document grammar is the shipped
// `<object name="...">` / `<value name="..." type="...">text</value>` form with
// `<!-- ... -->` comments (docs/decoding-reference.md sections 1.3/2.6 and the
// jcause N10.0/N10.4 weapon table). The optional corpus check is an opt-in
// TEST_CASE at the bottom that skips itself when JC_GAME_ROOT is unset; it
// reads the installation read-only and commits nothing.
#include "archive/archive_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "assets/weapon_reader.hpp"
#include "core/jc_error.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

std::span<const std::uint8_t> byte_span(std::string_view text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

// --- synthetic text Raw Property documents -----------------------------------

std::string value(std::string_view name, std::string_view type, std::string_view text) {
    return "<value name=\"" + std::string(name) + "\" type=\"" + std::string(type) + "\">" +
           std::string(text) + "</value>\r\n";
}

std::string object(std::string_view name, std::string_view body) {
    return "<object name=\"" + std::string(name) + "\">\r\n" + std::string(body) + "</object>\r\n";
}

std::string document(std::string_view body) {
    return object("weapons", body);
}

std::string minimal_record(std::string_view object_name, int id, std::string_view name) {
    return object(object_name,
                  value("id", "int", std::to_string(id)) + value("name", "string", name));
}

// --- prototype fixture writers (hashed `.epe` shape) -------------------------

using Bytes = std::vector<std::uint8_t>;

void append_u16(Bytes &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

void append_u32(Bytes &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
    }
}

Bytes var_i32(std::int32_t value) {
    Bytes out{1};
    append_u32(out, static_cast<std::uint32_t>(value));
    return out;
}

Bytes var_str(std::string_view text) {
    Bytes out{3};
    append_u16(out, static_cast<std::uint16_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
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

Bytes section_hashed_variants(std::vector<std::pair<std::uint32_t, Bytes>> entries) {
    Bytes out;
    append_u16(out, 5);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (auto &[id, variant] : entries) {
        append_u32(out, id);
        out.insert(out.end(), variant.begin(), variant.end());
    }
    return out;
}

Bytes section_hashed_children(std::vector<std::pair<std::uint32_t, Bytes>> entries) {
    Bytes out;
    append_u16(out, 4);
    append_u16(out, static_cast<std::uint16_t>(entries.size()));
    for (auto &[id, child] : entries) {
        append_u32(out, id);
        out.insert(out.end(), child.begin(), child.end());
    }
    return out;
}

// Hashed-export agent prototype: object root -> hashed child -> hashed
// variants, then the shipped "inst" tag root.
Bytes agent_prototype_file(std::vector<std::pair<std::uint32_t, Bytes>> fields) {
    Bytes child = node({section_hashed_variants(std::move(fields))});
    Bytes out = node({section_hashed_children({{0xcec968b8u, std::move(child)}})});
    Bytes tag;
    append_u16(tag, 3);
    append_u16(tag, 4);
    tag.insert(tag.end(), {'i', 'n', 's', 't'});
    const Bytes inst = node({tag});
    out.insert(out.end(), inst.begin(), inst.end());
    return out;
}

void expect_malformed(std::string_view text) {
    auto parsed = jc_parse_weapon_table(byte_span(text), "synthetic.bin");
    REQUIRE_FALSE(parsed);
    CHECK(parsed.error().code == JCErrorCode::malformed);
    CHECK(parsed.error().source == "synthetic.bin");
}

} // namespace

TEST_CASE("weapon table decodes typed fields and retains every property", "[weapon]") {
    std::string body;
    body += object("weapon_0",
                   value("id", "int", "7") + value("name", "string", "Test Gun") +
                       value("display_name", "string", "TEST DISPLAY") +
                       value("model", "string", "Weapons\\WEAP_006_lod4.rbm") +
                       value("accuracy_ai", "float", "0.5") +
                       value("ammo_max_damage_ai", "float", "12.5") +
                       value("firerate", "float", "0.2") + value("magazinesize", "int", "30") +
                       value("reloadtime", "float", "1.5") + value("bulletspershot", "int", "4") +
                       value("ammo_area_damage_radius", "float", "2.5") +
                       value("ammo_max_range", "float", "90") + value("future_field", "int", "42") +
                       value("firerate", "string", "fast") + value("scope", "string", "yes") +
                       value("id", "int", "99"));
    body += minimal_record("weapon_1", 3, "Other Gun");
    const std::string text = document(body);

    auto parsed = jc_parse_weapon_table(byte_span(text), "synthetic.bin");
    REQUIRE(parsed);
    const JcWeaponTable &table = parsed.value();
    REQUIRE(table.weapons.size() == 2u);
    CHECK(table.source == "synthetic.bin");
    // 16 values in weapon_0 + 2 in weapon_1.
    CHECK(table.property_count == 18u);
    CHECK(table.unknown_property_count == 1u);
    CHECK(table.invalid_property_count == 1u);

    const JcWeaponRecord &first = table.weapons[0];
    CHECK(first.object_name == "weapon_0");
    CHECK(first.id == 7);
    CHECK(first.name == "Test Gun");
    CHECK(first.display_name == "TEST DISPLAY");
    CHECK(first.model == "Weapons\\WEAP_006_lod4.rbm");
    CHECK(first.model_stem == "WEAP_006_lod4");
    CHECK(first.damage_ai == Catch::Approx(12.5f));
    CHECK(first.range == Catch::Approx(90.0f));
    CHECK(first.fire_interval == Catch::Approx(0.2f));
    CHECK(first.magazine == 30);
    CHECK(first.reload_time == Catch::Approx(1.5f));
    CHECK(first.pellets == 4);
    CHECK(first.area_radius == Catch::Approx(2.5f));
    CHECK(first.accuracy_ai == Catch::Approx(0.5f));

    // Unknown names are retained verbatim, never dropped.
    const JcWeaponProperty *future = first.find("future_field");
    REQUIRE(future != nullptr);
    CHECK(future->state == JcWeaponPropertyState::unknown);
    CHECK(future->text == "42");
    CHECK(future->provenance == JCProvenance::decoded);

    // The duplicate keeps both copies; the first wins for the typed member.
    std::size_t id_copies = 0;
    for (const JcWeaponProperty &property : first.properties) {
        if (property.name == "id") {
            ++id_copies;
            CHECK((id_copies == 1 ? property.state == JcWeaponPropertyState::decoded
                                  : property.state == JcWeaponPropertyState::duplicate));
        }
        CHECK(property.provenance == JCProvenance::decoded);
    }
    CHECK(id_copies == 2u);
    CHECK(first.id == 7);
    // A known name with a wrong type is invalid, not silently defaulted.
    bool saw_invalid_scope = false;
    for (const JcWeaponProperty &property : first.properties) {
        if (property.name == "scope") {
            saw_invalid_scope = true;
            CHECK(property.state == JcWeaponPropertyState::invalid);
        }
    }
    CHECK(saw_invalid_scope);
    CHECK_FALSE(first.scoped);
    CHECK(first.fire_interval == Catch::Approx(0.2f));

    // Native-owned fields exist on every record and carry no invented value.
    const JcWeaponNativeField *native_fields[] = {
        &first.native.projectile_flight, &first.native.explosion, &first.native.vehicle_mount,
        &first.native.scope_fov,         &first.native.aim_cone,
    };
    for (const JcWeaponNativeField *field : native_fields) {
        CHECK(field->provenance == JCProvenance::native);
        CHECK_FALSE(field->resolved);
        CHECK_FALSE(field->value.has_value());
        CHECK_FALSE(field->name.empty());
    }
    CHECK(first.native.projectile_flight.decoded_inputs == "ammo_velocity");
    CHECK(first.native.explosion.decoded_inputs == "ammo_area_damage_radius");

    // Lookups.
    REQUIRE(table.by_id(3) != nullptr);
    CHECK(table.by_id(3)->name == "Other Gun");
    CHECK(table.by_id(1234) == nullptr);
    REQUIRE(table.by_name("test gun") != nullptr);
    CHECK(table.by_name("test gun")->id == 7);
    REQUIRE(table.by_name("TEST DISPLAY") != nullptr);
    CHECK(table.by_name("TEST DISPLAY")->id == 7);
    REQUIRE(table.by_model("weap_006.lod") != nullptr);
    CHECK(table.by_model("weap_006.lod")->id == 7);
    REQUIRE(table.by_model("Weapons\\WEAP_006_lod4.rbm") != nullptr);
    CHECK(table.by_model("nothing.lod") == nullptr);
}

TEST_CASE("weapon table hash is canonical and deterministic", "[weapon]") {
    const std::string record_a =
        object("weapon_0", value("id", "int", "2") + value("name", "string", "A") +
                               value("ammo_max_damage_ai", "float", "10"));
    const std::string record_b =
        object("weapon_1", value("id", "int", "1") + value("name", "string", "B") +
                               value("ammo_max_damage_ai", "float", "20"));
    const std::string forward = document(record_a + record_b);
    const std::string reversed = document(record_b + record_a);
    const std::string commented =
        document("<!-- a comment -->\r\n" + record_a + "<!-- another -->\r\n" + record_b);

    auto first = jc_parse_weapon_table(byte_span(forward), "forward.bin");
    auto again = jc_parse_weapon_table(byte_span(forward), "forward.bin");
    auto reverse = jc_parse_weapon_table(byte_span(reversed), "reversed.bin");
    auto with_comments = jc_parse_weapon_table(byte_span(commented), "commented.bin");
    REQUIRE(first);
    REQUIRE(again);
    REQUIRE(reverse);
    REQUIRE(with_comments);
    CHECK(first.value().canonical_hash() == again.value().canonical_hash());
    // Canonical order is by id, not document order.
    CHECK(first.value().canonical_hash() == reverse.value().canonical_hash());
    // Comments carry no authored property, so they do not change the table.
    CHECK(first.value().canonical_hash() == with_comments.value().canonical_hash());

    const std::string changed = document(
        record_a + object("weapon_1", value("id", "int", "1") + value("name", "string", "B") +
                                          value("ammo_max_damage_ai", "float", "21")));
    auto modified = jc_parse_weapon_table(byte_span(changed), "changed.bin");
    REQUIRE(modified);
    CHECK(modified.value().canonical_hash() != first.value().canonical_hash());
}

TEST_CASE("weapon table rejects malformed documents with structured errors", "[weapon]") {
    // Empty and root-shape failures.
    expect_malformed("");
    expect_malformed("<object name=\"other\"></object>");
    expect_malformed("<object name=\"weapons\">");
    expect_malformed("<object name=\"weapons\"></value>");
    expect_malformed("<value name=\"x\" type=\"int\">1</value>");
    expect_malformed("<object name=\"weapons\"><foo/></object>");
    expect_malformed("<object name=\"weapons\"><!-- unterminated");
    expect_malformed(document(minimal_record("weapon_0", 1, "ok")) + "junk");

    // Value-level failures.
    expect_malformed(document("<object name=\"weapon_0\">"
                              "<value type=\"int\">1</value></object>"));
    expect_malformed(document("<object name=\"weapon_0\">"
                              "<value name=\"id\" type=\"int\">1</value></object>"));
    expect_malformed(document("<object name=\"weapon_0\">"
                              "<value name=\"id\" type=\"int\">1</value>"
                              "<value name=\"name\" type=\"string\">Gun</value>"
                              "<object name=\"nested\"></object></object>"));

    // Schema-level failures.
    expect_malformed(document("<object name=\"not_a_weapon\"></object>"));
    expect_malformed(document("<object name=\"weapon_0\">"
                              "<value name=\"name\" type=\"string\">Gun</value></object>"));
    expect_malformed(document("<object name=\"weapon_0\">"
                              "<value name=\"id\" type=\"int\">1</value></object>"));

    // Depth cap: 40 nested objects below the root.
    std::string deep;
    for (int level = 0; level < 40; ++level) {
        deep += "<object name=\"weapon_" + std::to_string(level) + "\">";
    }
    for (int level = 0; level < 40; ++level) {
        deep += "</object>";
    }
    expect_malformed(document(deep));
}

TEST_CASE("agent prototype combat defaults resolve the weapon row", "[weapon][prototype]") {
    // The three agent fields W6.1 names, in the shipped hashed shape.
    const Bytes file = agent_prototype_file({
        {0xef911d14u, var_str("CPDAgentType")},
        {kAgentPrototypeWeaponId, var_i32(13)},
        {kAgentPrototypeMaxHealthId, var_i32(2200)},
        {kAgentPrototypeBaseBehaviourId, var_str("A1M1\\A1M1_FollowSheldon.xml")},
    });
    auto prototype = jc_parse_entity_prototype(file, "agent.epe");
    REQUIRE(prototype);
    REQUIRE(prototype.value().kind == EntityPrototypeKind::Agent);
    const AgentPrototype &agent = prototype.value().agent;
    CHECK(agent.weapon_id == 13);
    CHECK(agent.max_health == 2200);
    CHECK(agent.base_behaviour == "A1M1\\A1M1_FollowSheldon.xml");
    CHECK(kAgentPrototypeWeaponId == 0xca3d2419u);
    CHECK(kAgentPrototypeMaxHealthId == 0x721305f0u);
    CHECK(kAgentPrototypeBaseBehaviourId == 0x00289e92u);

    const std::string text = document(minimal_record("weapon_0", 13, "1H SMG") +
                                      minimal_record("weapon_1", 12, "Revolver"));
    auto table = jc_parse_weapon_table(byte_span(text), "synthetic.bin");
    REQUIRE(table);
    const JcWeaponRecord *resolved = jc_weapon_for_agent(table.value(), agent);
    REQUIRE(resolved != nullptr);
    CHECK(resolved->id == 13);
    CHECK(resolved->name == "1H SMG");

    AgentPrototype unset = agent;
    unset.weapon_id = -1;
    CHECK(jc_weapon_for_agent(table.value(), unset) == nullptr);
    AgentPrototype absent = agent;
    absent.weapon_id = 99;
    CHECK(jc_weapon_for_agent(table.value(), absent) == nullptr);
}

// --- optional corpus gate (opt-in via JC_GAME_ROOT; self-skips in CI) --------

TEST_CASE("corpus: the shipped weapon table decodes 44 records when JC_GAME_ROOT is set",
          "[weapon][corpus]") {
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

    auto loaded = jc_load_weapon_table(reader.value());
    REQUIRE(loaded);
    const JcWeaponTable &table = loaded.value();

    // 44 authored records, ids 1..44 in document order, five shipped copies
    // (docs/decoding-reference.md / jcause N10.0; the most complete copy wins).
    REQUIRE(table.weapons.size() == 44u);
    CHECK(table.source_copies == 5);
    // The deterministic "most complete copy" rule may select any of the five
    // shipped copies; the id must be one of the documented five.
    const std::uint32_t shipped_copies[] = {50644393u, 1088724268u, 1735800371u, 1873745143u,
                                            2450377448u};
    bool known_copy = false;
    for (const std::uint32_t id : shipped_copies) {
        known_copy = known_copy || id == table.source_record;
    }
    CHECK(known_copy);
    CHECK(table.source_rejected == 0);
    CHECK(table.property_count == 2018u);
    CHECK(table.unknown_property_count == 1u);
    CHECK(table.invalid_property_count == 0u);
    REQUIRE(table.root_properties.size() == 1u);
    CHECK(table.root_properties[0].name == "weaponcount");
    CHECK(table.root_properties[0].state == JcWeaponPropertyState::unknown);
    for (std::size_t i = 0; i < table.weapons.size(); ++i) {
        CHECK(table.weapons[i].id == static_cast<int>(i) + 1);
        CHECK(table.by_id(static_cast<int>(i) + 1) == &table.weapons[i]);
    }

    // Deterministic reparse and hash.
    auto again = jc_load_weapon_table(reader.value());
    REQUIRE(again);
    CHECK(again.value().canonical_hash() == table.canonical_hash());

    // Field census (printed only in the opt-in corpus run).
    std::cout << jc_dump_weapon_table(table);
    for (const JcWeaponRecord &weapon : table.weapons) {
        CHECK_FALSE(weapon.name.empty());
        // Mounted rows may carry no RBMDL at all; a named model is a shipped
        // `.rbm` reference (weapons or a vehicle-mounted gun under Vehicles\).
        if (!weapon.model.empty()) {
            CHECK(weapon.model.size() > 4);
            CHECK(weapon.model.compare(weapon.model.size() - 4, 4, ".rbm") == 0);
        }
        CHECK(weapon.pellets >= 1);
        CHECK(weapon.native.projectile_flight.provenance == JCProvenance::native);
        CHECK_FALSE(weapon.native.projectile_flight.resolved);
    }

    // A few named rows verbatim (docs section N10.0).
    const JcWeaponRecord *rifle = table.by_id(2);
    REQUIRE(rifle != nullptr);
    CHECK(rifle->name == "Assault Rifle");
    CHECK(rifle->display_name == "ADLER FF M-72");
    CHECK(rifle->model == "Weapons\\WEAP_006_lod4.rbm");
    CHECK(rifle->damage_player == Catch::Approx(40.0f));
    CHECK(rifle->range == Catch::Approx(100.0f));
    CHECK(rifle->fire_interval == Catch::Approx(0.15f));
    CHECK(rifle->magazine == 30);

    const JcWeaponRecord *smg = table.by_id(13);
    REQUIRE(smg != nullptr);
    CHECK(smg->name == "1H SMG");
    CHECK(smg->display_name == "AVIV SCARAB");
    CHECK(smg->damage_ai == Catch::Approx(25.0f));
    CHECK(smg->range == Catch::Approx(80.0f));
    CHECK(smg->aim_range_ai == Catch::Approx(40.0f));
    CHECK(smg->fire_interval == Catch::Approx(0.05f));
    CHECK(smg->magazine == 30);

    const JcWeaponRecord *revolver = table.by_id(12);
    REQUIRE(revolver != nullptr);
    CHECK(revolver->name == "Revolver");
    CHECK(revolver->magazine == 6);

    const JcWeaponRecord *launcher = table.by_id(17);
    REQUIRE(launcher != nullptr);
    CHECK(launcher->name == "Grenade Launcher");
    CHECK(launcher->damage_ai == Catch::Approx(1400.0f));
    CHECK(launcher->range == Catch::Approx(150.0f));
    CHECK(launcher->magazine == 8);
    CHECK(launcher->area_radius == Catch::Approx(10.0f));
}
