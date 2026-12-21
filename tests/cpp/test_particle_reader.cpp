// W2.7 particle asset reader tests (docs/playability-plan.md W2.7;
// docs/decoding-reference.md section 5.9): the particles.bl catalog over a
// synthetic Raw Property fixture, the XML-style effect document parser,
// document sniffing, the catalog/document stem join, the decoded atlas
// identity table and the structured malformed-document errors.
//
// Synthetic fixtures only - no original asset bytes, no Godot, no clock.

#include "archive/raw_property_reader.hpp"
#include "assets/particle_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

void push_u8(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void push_u16(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
}

void push_u32(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
    push_u8(bytes, value >> 16);
    push_u8(bytes, value >> 24);
}

void push_i32(Bytes &bytes, std::int32_t value) {
    push_u32(bytes, static_cast<std::uint32_t>(value));
}

void push_ascii(Bytes &bytes, std::string_view text) {
    for (const char character : text)
        bytes.push_back(static_cast<std::uint8_t>(character));
}

void append(Bytes &bytes, std::span<const std::uint8_t> other) {
    bytes.insert(bytes.end(), other.begin(), other.end());
}

Bytes var_i32(std::int32_t value) {
    Bytes bytes;
    push_u8(bytes, 1);
    push_i32(bytes, value);
    return bytes;
}

Bytes var_byte_string(std::string_view text) {
    Bytes bytes;
    push_u8(bytes, 3);
    push_u16(bytes, static_cast<std::uint32_t>(text.size()));
    push_ascii(bytes, text);
    return bytes;
}

// One hashed-variant section (type 5): id/value pairs.
Bytes hashed_variants_section(const std::vector<std::pair<std::uint32_t, Bytes>> &variants) {
    Bytes bytes;
    push_u16(bytes, 5);
    push_u16(bytes, static_cast<std::uint32_t>(variants.size()));
    for (const auto &[id, payload] : variants) {
        push_u32(bytes, id);
        append(bytes, payload);
    }
    return bytes;
}

// One hashed-children section (type 4): id/node pairs.
Bytes hashed_children_section(const std::vector<std::pair<std::uint32_t, Bytes>> &children) {
    Bytes bytes;
    push_u16(bytes, 4);
    push_u16(bytes, static_cast<std::uint32_t>(children.size()));
    for (const auto &[id, node] : children) {
        push_u32(bytes, id);
        append(bytes, node);
    }
    return bytes;
}

// A node from sections.
Bytes node_of(const std::vector<Bytes> &sections) {
    Bytes bytes;
    push_u8(bytes, static_cast<std::uint32_t>(sections.size()));
    for (const Bytes &section : sections)
        append(bytes, section);
    return bytes;
}

// One CParticleResource root: hashed child wrapper 0x59427258 carrying the
// four documented hashed variants.
Bytes resource_root(std::string_view name, std::int32_t index = 0) {
    Bytes wrapper = node_of({hashed_variants_section({
        {kJcParticleCatalogNameId, var_byte_string(name)},
        {kJcParticleCatalogIndexId, var_i32(index)},
        {kJcParticleCatalogResourceClassId, var_byte_string("CParticleResource1")},
        {kJcParticleCatalogEditorClassId, var_byte_string("CParticleResource")},
    })});
    return node_of({hashed_children_section({{kJcParticleCatalogWrapperId, wrapper}})});
}

// The `inst` term root: a tag section (type 3) with the four bytes "inst".
Bytes inst_root() {
    Bytes bytes;
    push_u16(bytes, 3);
    push_u16(bytes, 4);
    push_ascii(bytes, "inst");
    return node_of({bytes});
}

std::span<const std::uint8_t> bytes_of(std::string_view text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

const std::string kMuzzleDocument =
    "<value name=\"188828019\" type=\"string\">textures\\particles\\muzzleflash.dds</value>\r\n"
    "<value name=\"264868527\" type=\"int\">1</value>\r\n"
    "<value name=\"885763919\" type=\"float\">0.04998779297</value>\r\n"
    "<value name=\"904936557\" type=\"float\">1.41015625</value>\r\n"
    "<value name=\"-1191454578\" type=\"string\">Muzzleflash</value>\r\n"
    "<object name=\"1764539977\">\r\n"
    "<value name=\"1465916588\" type=\"float\">0</value>\r\n"
    "<value name=\"-1446761661\" type=\"float\">1</value>\r\n"
    "<value name=\"-565564544\" type=\"float\">-4.01953125</value>\r\n"
    "<value name=\"-275702508\" type=\"string\">CParticleVisualSize</value>\r\n"
    "</object>\r\n"
    "<object name=\"-538459425\">\r\n"
    "<value name=\"1592028711\" type=\"float\">1.398</value>\r\n"
    "<value name=\"-1990883246\" type=\"float\">0.25</value>\r\n"
    "<value name=\"-275702508\" type=\"string\">CParticlePhysicalForce</value>\r\n"
    "</object>\r\n";

} // namespace

TEST_CASE("particle reader: particles.bl catalog parses and de-duplicates", "[particle_reader]") {
    Bytes payload;
    append(payload, resource_root("FireMedium_Static.xml"));
    append(payload, inst_root());
    append(payload, resource_root("Muzzleflash.xml", 0));
    append(payload, inst_root());
    // A duplicate display name must fold into the first resource.
    append(payload, resource_root("muzzleflash.xml"));
    const auto catalog = jc_parse_particle_catalog(payload);
    REQUIRE(catalog.has_value());
    CHECK(catalog.value().resources.size() == 2);
    CHECK(catalog.value().resources[0].name == "FireMedium_Static.xml");
    CHECK(catalog.value().resources[0].editor_class == "CParticleResource");
    CHECK(catalog.value().resources[0].resource_class == "CParticleResource1");
    CHECK(catalog.value().resources[1].name == "Muzzleflash.xml");
    CHECK(catalog.value().node_count == 8); // 3 resource roots + wrappers + 2 inst roots
    CHECK(catalog.value().variant_count == 12);
    CHECK(catalog.value().hash != 0);
    CHECK(catalog.value().find("muzzleflash.xml") != nullptr);
    CHECK(catalog.value().find("absent.xml") == nullptr);

    // Deterministic and sensitive to the payload.
    const auto again = jc_parse_particle_catalog(payload);
    REQUIRE(again.has_value());
    CHECK(again.value().hash == catalog.value().hash);
    Bytes renamed;
    append(renamed, resource_root("FireMedium_Static.xml"));
    append(renamed, inst_root());
    append(renamed, resource_root("Muzzleflash_Big.xml", 0));
    append(renamed, inst_root());
    const auto changed = jc_parse_particle_catalog(renamed);
    REQUIRE(changed.has_value());
    CHECK(changed.value().hash != catalog.value().hash);
}

TEST_CASE("particle reader: catalog rejects an empty Raw Property payload", "[particle_reader]") {
    const Bytes empty;
    const auto catalog = jc_parse_particle_catalog(empty);
    // An empty input is an empty root list: valid bytes, zero resources.
    REQUIRE(catalog.has_value());
    CHECK(catalog.value().resources.empty());
}

TEST_CASE("particle reader: document parses loose values and modules", "[particle_reader]") {
    const auto document = jc_parse_particle_document(bytes_of(kMuzzleDocument), 42, "fixture");
    REQUIRE(document.has_value());
    CHECK(document.value().record_id == 42);
    CHECK(document.value().name == "Muzzleflash");
    CHECK(document.value().texture == "textures\\particles\\muzzleflash.dds");
    CHECK(document.value().modules.size() == 2);
    REQUIRE(document.value().find(kJcParticleFieldEffectLifetime) != nullptr);
    CHECK(document.value().find(kJcParticleFieldEffectLifetime)->number ==
          Catch::Approx(0.04998779297));
    const JcParticleModule *size = document.value().module("CParticleVisualSize");
    REQUIRE(size != nullptr);
    CHECK(size->object_id == 1764539977);
    REQUIRE(size->find(kJcParticleFieldVisualSize) != nullptr);
    CHECK(size->find(kJcParticleFieldVisualSize)->number == Catch::Approx(-4.01953125f));
    const JcParticleModule *force = document.value().module("CParticlePhysicalForce");
    REQUIRE(force != nullptr);
    CHECK(force->find(kJcParticleFieldForceVertical)->number == Catch::Approx(1.398f));
    CHECK(document.value().string_count() == 4); // 2 loose + 2 module class strings
}

TEST_CASE("particle reader: malformed documents report structured errors", "[particle_reader]") {
    const auto check_error = [](std::string_view text, JCErrorCode code) {
        const auto document = jc_parse_particle_document(bytes_of(text), 0, "bad.xml");
        REQUIRE_FALSE(document.has_value());
        CHECK(document.error().code == code);
        CHECK(document.error().source == "bad.xml");
    };
    // A balanced document is valid (no error).
    CHECK(jc_parse_particle_document(bytes_of("<value name=\"1\" type=\"int\">1</value>"))
              .has_value());
    check_error("<value name=\"1\" type=\"int\">1", JCErrorCode::malformed);     // unterminated
    check_error("<value name=1 type=\"int\">1</value>", JCErrorCode::malformed); // unquoted
    check_error("<object name=\"1\"><value name=\"2\" type=\"int\">2</object>",
                JCErrorCode::malformed);             // mismatched close
    check_error("</value>", JCErrorCode::malformed); // close without open
    check_error("stray text", JCErrorCode::malformed);

    // A value type outside the shipped set is kept as text, not an error.
    const auto other =
        jc_parse_particle_document(bytes_of("<value name=\"7\" type=\"vector\">1 2 3</value>"));
    REQUIRE(other.has_value());
    REQUIRE(other.value().fields.size() == 1);
    CHECK(other.value().fields[0].type == JcParticleFieldType::other);
    CHECK(other.value().fields[0].text == "1 2 3");
}

TEST_CASE("particle reader: document sniff accepts loose values and numeric objects",
          "[particle_reader]") {
    CHECK(jc_looks_like_particle_document(bytes_of("<value name=\"1\" type=\"int\">0</value>")));
    CHECK(jc_looks_like_particle_document(bytes_of("<object name=\"-538459425\">")));
    CHECK_FALSE(jc_looks_like_particle_document(bytes_of("<object name=\"weapons\">")));
    CHECK_FALSE(jc_looks_like_particle_document(bytes_of("<object>")));
    CHECK_FALSE(jc_looks_like_particle_document(bytes_of("plain text")));
    CHECK(jc_looks_like_particle_document(bytes_of("  \r\n<value name=\"2\"")));
}

TEST_CASE("particle reader: document joins the catalog by name stem", "[particle_reader]") {
    Bytes payload;
    append(payload, resource_root("Muzzleflash.xml"));
    append(payload, resource_root("Bullit_Rock.xml"));
    const auto catalog = jc_parse_particle_catalog(payload);
    REQUIRE(catalog.has_value());
    const auto document = jc_parse_particle_document(bytes_of(kMuzzleDocument));
    REQUIRE(document.has_value());
    CHECK(jc_join_particle_document(catalog.value(), document.value()) == 0);

    JcParticleDocument renamed = document.value();
    renamed.name = "bullit_rock";
    CHECK(jc_join_particle_document(catalog.value(), renamed) == 1);

    renamed.name = "no_such_effect";
    CHECK(jc_join_particle_document(catalog.value(), renamed) == -1);

    JcParticleDocument unnamed = document.value();
    unnamed.name.clear();
    CHECK(jc_join_particle_document(catalog.value(), unnamed) == -1);
}

TEST_CASE("particle reader: decoded atlas identity table", "[particle_reader]") {
    const std::span<const JcParticleAtlas> atlases = jc_particle_atlas_table();
    REQUIRE(atlases.size() == 13);
    // Section 5.9 table order and the first/last records.
    CHECK(atlases.front().name == "360_exp_1_fire.dds");
    CHECK(atlases.front().record_id == 2316394093u);
    CHECK(atlases.back().name == "360_fire_1.dds");
    CHECK(atlases.back().record_id == 4271741128u);
    for (const JcParticleAtlas &atlas : atlases) {
        CHECK(atlas.record_id != 0);
        CHECK(atlas.width > 0);
        CHECK(atlas.height > 0);
        CHECK(jc_particle_atlas_frame_count(atlas) >= 1);
        CHECK(atlas.identity_provenance == JCProvenance::decoded);
    }

    // Join by full authored path, base name, either separator and any case.
    const JcParticleAtlas *ring = jc_find_particle_atlas("textures\\particles\\water_ring.dds");
    REQUIRE(ring != nullptr);
    CHECK(ring->record_id == 2679611970u);
    CHECK(ring->columns == 4);
    CHECK(ring->rows == 1);
    CHECK(jc_particle_atlas_frame_count(*ring) == 4);
    CHECK(jc_find_particle_atlas("textures/particles/BUBBLE.DDS") != nullptr);
    CHECK(jc_find_particle_atlas("bubble.dds") != nullptr);
    CHECK(jc_find_particle_atlas("textures\\particles\\unknown.dds") == nullptr);
    CHECK(jc_find_particle_atlas("") == nullptr);

    // The document-agreed blends are decoded; the rest keep the native default.
    CHECK(ring->blend_provenance == JCProvenance::decoded);
    CHECK_FALSE(ring->additive);
    const JcParticleAtlas *muzzle = jc_find_particle_atlas("muzzleflash.dds");
    REQUIRE(muzzle != nullptr);
    CHECK(muzzle->blend_provenance == JCProvenance::native);
    CHECK(muzzle->additive);
}
