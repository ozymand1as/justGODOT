// W2.7 particle plan tests (docs/playability-plan.md W2.7;
// docs/decoding-reference.md section 5.9): behaviour/material classification,
// catalog/document join, atlas joins, procedural fallbacks, decal quads, event
// mapping, canonical hash determinism and the opt-in corpus plan that
// self-skips without JC_GAME_ROOT.
//
// Synthetic fixtures only: documents are inline XML text and the catalog is
// built directly; the corpus case reads the original installation.

#include "archive/archive_reader.hpp"
#include "assets/particle_reader.hpp"
#include "extension/particle_plan.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

std::span<const std::uint8_t> bytes_of(std::string_view text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

const std::string kMuzzleDocument =
    "<value name=\"188828019\" type=\"string\">textures\\particles\\muzzleflash.dds</value>\r\n"
    "<value name=\"264868527\" type=\"int\">1</value>\r\n"
    "<value name=\"885763919\" type=\"float\">0.05</value>\r\n"
    "<value name=\"904936557\" type=\"float\">1.41</value>\r\n"
    "<value name=\"-1191454578\" type=\"string\">Muzzleflash</value>\r\n"
    "<object name=\"1\">\r\n"
    "<value name=\"-565564544\" type=\"float\">0.5</value>\r\n"
    "<value name=\"-275702508\" type=\"string\">CParticleVisualSize</value>\r\n"
    "</object>\r\n";

const std::string kBubbleDocument =
    "<value name=\"188828019\" type=\"string\">textures\\particles\\bubble.dds</value>\r\n"
    "<value name=\"885763919\" type=\"float\">1.5</value>\r\n"
    "<value name=\"-1191454578\" type=\"string\">bubbles</value>\r\n"
    "<object name=\"2\">\r\n"
    "<value name=\"1592028711\" type=\"float\">1.398</value>\r\n"
    "<value name=\"-275702508\" type=\"string\">CParticlePhysicalForce</value>\r\n"
    "</object>\r\n";

const std::string kDecalDocument =
    "<value name=\"188828019\" type=\"string\">textures\\particles\\bullethits.dds</value>\r\n"
    "<value name=\"-1191454578\" type=\"string\">decal_blood</value>\r\n";

const std::string kSubEffectDocument =
    "<value name=\"188828019\" type=\"string\">textures\\particles\\explosion.dds</value>\r\n"
    "<value name=\"885763919\" type=\"float\">0.9</value>\r\n"
    "<value name=\"-1191454578\" type=\"string\">air_exp_fire</value>\r\n";

JcParticleCatalog make_catalog() {
    JcParticleCatalog catalog;
    catalog.resources = {
        {"Muzzleflash.xml", "CParticleResource", "CParticleResource1", 0},
        {"bubbles.xml", "CParticleResource", "CParticleResource1", 0},
        {"decal_blood.xml", "CParticleResource", "CParticleResource1", 0},
        {"no_document.xml", "CParticleResource", "CParticleResource1", 0},
    };
    catalog.node_count = 8;
    catalog.variant_count = 16;
    catalog.hash = 0x1234;
    return catalog;
}

JcParticleDocumentSet make_documents() {
    JcParticleDocumentSet set;
    for (const std::string *text :
         {&kMuzzleDocument, &kBubbleDocument, &kDecalDocument, &kSubEffectDocument}) {
        auto document = jc_parse_particle_document(bytes_of(*text), 100 + set.documents.size());
        REQUIRE(document.has_value());
        set.documents.push_back(std::move(document.value()));
    }
    set.scanned_records = 4;
    set.candidates = 4;
    set.hash = 0x5678;
    return set;
}

} // namespace

TEST_CASE("particle plan: behaviour classification follows the documented tokens",
          "[particle_plan]") {
    CHECK(jc_classify_particle_behaviour("Muzzleflash.xml") == JcParticleBehaviour::muzzle);
    CHECK(jc_classify_particle_behaviour("mf_front_firemedium.xml") == JcParticleBehaviour::muzzle);
    CHECK(jc_classify_particle_behaviour("BullitShells.xml") == JcParticleBehaviour::shell);
    CHECK(jc_classify_particle_behaviour("bullet_hit_metal.xml") == JcParticleBehaviour::impact);
    CHECK(jc_classify_particle_behaviour("Bullit_Rock.xml") == JcParticleBehaviour::impact);
    CHECK(jc_classify_particle_behaviour("bullet_lib_smoke.xml") == JcParticleBehaviour::impact);
    CHECK(jc_classify_particle_behaviour("water_rings.xml") == JcParticleBehaviour::water_ring);
    CHECK(jc_classify_particle_behaviour("enginewatersplash.xml") ==
          JcParticleBehaviour::water_ring);
    CHECK(jc_classify_particle_behaviour("bubbles.xml") == JcParticleBehaviour::bubble);
    CHECK(jc_classify_particle_behaviour("360_water_6_1.xml") == JcParticleBehaviour::bubble);
    CHECK(jc_classify_particle_behaviour("360_exp_1_1.xml") == JcParticleBehaviour::explosion);
    CHECK(jc_classify_particle_behaviour("water_bomb.xml") == JcParticleBehaviour::explosion);
    CHECK(jc_classify_particle_behaviour("FireMedium_Static.xml") == JcParticleBehaviour::generic);
    CHECK(jc_classify_particle_behaviour("") == JcParticleBehaviour::generic);
    for (std::size_t i = 0; i < kJcParticleBehaviourCount; ++i) {
        const std::string_view name =
            jc_particle_behaviour_name(static_cast<JcParticleBehaviour>(i));
        CHECK_FALSE(name.empty());
        CHECK(name != "unknown");
    }
    CHECK(std::string_view(jc_particle_behaviour_name(
              static_cast<JcParticleBehaviour>(kJcParticleBehaviourCount))) == "unknown");
}

TEST_CASE("particle plan: material family is emissive unless a decal token exists",
          "[particle_plan]") {
    CHECK(jc_classify_particle_material("Muzzleflash.xml", nullptr) ==
          JcParticleMaterialFamily::emissive);
    CHECK(jc_classify_particle_material("decal_blood.xml", nullptr) ==
          JcParticleMaterialFamily::decal);
    auto document = jc_parse_particle_document(bytes_of(
        "<value name=\"-1191454578\" type=\"string\">x</value>\r\n"
        "<object name=\"1\"><value name=\"-275702508\" type=\"string\">DecalOverlay</value>"
        "</object>\r\n"));
    REQUIRE(document.has_value());
    CHECK(jc_classify_particle_material("x.xml", &document.value()) ==
          JcParticleMaterialFamily::decal);
    CHECK(std::string_view(jc_particle_material_family_name(JcParticleMaterialFamily::emissive)) ==
          "emissive");
    CHECK(std::string_view(jc_particle_material_family_name(JcParticleMaterialFamily::decal)) ==
          "decal");
}

TEST_CASE("particle plan: catalog documents join and resolve the atlas", "[particle_plan]") {
    const JcParticleCatalog catalog = make_catalog();
    const JcParticleDocumentSet documents = make_documents();
    const auto planned = jc_plan_particles(catalog, &documents);
    REQUIRE(planned.has_value());
    const JcParticlePlan &plan = planned.value();
    REQUIRE(plan.effects.size() == 4);
    REQUIRE(plan.sub_effects.size() == 1);

    // Catalog order is kept; each matched effect carries its document.
    CHECK(plan.effects[0].name == "Muzzleflash.xml");
    CHECK(plan.effects[0].has_document);
    CHECK(plan.effects[0].display_name == "Muzzleflash");
    CHECK(plan.effects[0].behaviour == JcParticleBehaviour::muzzle);
    CHECK(plan.effects[0].atlas_record == 800229024u);
    CHECK(plan.effects[0].atlas_columns == 1);
    CHECK(plan.effects[0].atlas_rows == 1);
    CHECK(plan.effects[0].has_size);
    CHECK(plan.effects[0].size == 0.5f);
    CHECK(plan.effects[0].has_lifetime);
    CHECK(plan.effects[0].lifetime == 0.05f);
    CHECK(plan.effects[0].has_radius);
    CHECK(plan.effects[0].has_blend);
    CHECK(plan.effects[0].additive);
    CHECK(plan.effects[0].document_provenance == JCProvenance::decoded);
    CHECK(plan.effects[0].atlas_provenance == JCProvenance::decoded);

    // The bubble keeps its decoded upward force and alpha atlas.
    CHECK(plan.effects[1].behaviour == JcParticleBehaviour::bubble);
    CHECK(plan.effects[1].has_force);
    CHECK(plan.effects[1].force_vertical == 1.398f);
    CHECK(plan.effects[1].atlas_record == 4190819503u);
    CHECK_FALSE(plan.effects[1].additive);

    // The decal effect produces one native decal quad.
    CHECK(plan.effects[2].material == JcParticleMaterialFamily::decal);
    REQUIRE(plan.decals.size() == 1);
    CHECK(plan.decals[0].name == "decal_blood.xml");
    CHECK(plan.decals[0].quad.provenance == JCProvenance::native);
    CHECK(plan.decals[0].quad.size == jc_particle_decal_template().size);

    // No document: the effect stays a labelled native fallback.
    CHECK_FALSE(plan.effects[3].has_document);
    CHECK(plan.effects[3].atlas_record == 0);

    // The sub-effect document has no catalog row but is kept in document order.
    CHECK_FALSE(plan.sub_effects[0].catalog_matched);
    CHECK(plan.sub_effects[0].display_name == "air_exp_fire");
    CHECK(plan.sub_effects[0].behaviour == JcParticleBehaviour::explosion);
    CHECK(plan.sub_effects[0].atlas_record == 739804280u);

    // Census.
    CHECK(plan.census.catalog_resources == 4);
    CHECK(plan.census.documents == 4);
    CHECK(plan.census.documents_named == 4);
    CHECK(plan.census.documents_matched == 3);
    CHECK(plan.census.documents_unmatched == 1);
    CHECK(plan.census.duplicate_names == 0);
    CHECK(plan.census.effects == 4);
    CHECK(plan.census.sub_effects == 1);
    CHECK(plan.census.atlas_resolved == 4);
    CHECK(plan.census.atlas_missing == 0);
    CHECK(plan.census.decal_effects == 1);
    CHECK(plan.census.fallback_effects == 1);
    CHECK(plan.census.behaviour_counts[static_cast<std::size_t>(JcParticleBehaviour::muzzle)] == 1);
    CHECK(plan.census.behaviour_counts[static_cast<std::size_t>(JcParticleBehaviour::bubble)] == 1);
    CHECK(plan.hash != 0);
}

TEST_CASE("particle plan: every behaviour has a native procedural fallback", "[particle_plan]") {
    const std::span<const JcParticleFallback> fallbacks = jc_particle_fallbacks();
    REQUIRE(fallbacks.size() == kJcParticleBehaviourCount);
    for (std::size_t i = 0; i < fallbacks.size(); ++i) {
        CHECK(fallbacks[i].behaviour == static_cast<JcParticleBehaviour>(i));
        CHECK_FALSE(fallbacks[i].name.empty());
        CHECK(fallbacks[i].provenance == JCProvenance::native);
        CHECK(fallbacks[i].layers.size() == 4);
        CHECK(fallbacks[i].lifetime > 0.0f);
        CHECK(jc_particle_fallback(static_cast<JcParticleBehaviour>(i)) == &fallbacks[i]);
    }
    // Out of range clamps to the last row instead of reading past the table.
    CHECK(jc_particle_fallback(static_cast<JcParticleBehaviour>(99)) == &fallbacks.back());
}

TEST_CASE("particle plan: events map to behaviours and decoded atlas identities",
          "[particle_plan]") {
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::muzzle_flash) ==
          JcParticleBehaviour::muzzle);
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::shell_eject) ==
          JcParticleBehaviour::shell);
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::bullet_impact) ==
          JcParticleBehaviour::impact);
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::explosion) ==
          JcParticleBehaviour::explosion);
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::water_ring) ==
          JcParticleBehaviour::water_ring);
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::water_bubble) ==
          JcParticleBehaviour::bubble);
    CHECK(jc_particle_behaviour_for_event(JcParticleEvent::water_spray) ==
          JcParticleBehaviour::generic);
    for (std::size_t i = 0; i < kJcParticleEventCount; ++i) {
        const auto event = static_cast<JcParticleEvent>(i);
        CHECK(jc_particle_event_atlas(event) != 0);
    }
    CHECK(std::string_view(jc_particle_event_name(
              static_cast<JcParticleEvent>(kJcParticleEventCount))) == "unknown");

    // The plan lookup prefers the event's behaviour and never fabricates one.
    const auto planned = jc_plan_particles(make_catalog(), nullptr);
    REQUIRE(planned.has_value());
    const JcParticleEffect *muzzle =
        jc_particle_plan_find(planned.value(), JcParticleEvent::muzzle_flash);
    REQUIRE(muzzle != nullptr);
    CHECK(muzzle->name == "Muzzleflash.xml");
    const JcParticleEffect *bubble =
        jc_particle_plan_find(planned.value(), JcParticleEvent::water_bubble);
    REQUIRE(bubble != nullptr);
    CHECK(bubble->name == "bubbles.xml");
    // No explosion effect exists in the catalog-only plan: nullptr, never a
    // fabricated effect (the caller uses the fallback definition).
    CHECK(jc_particle_plan_find(planned.value(), JcParticleEvent::explosion) == nullptr);
    CHECK(jc_particle_plan_find(planned.value(), JcParticleEvent::shell_eject) ==
          nullptr); // no shell effect in the catalog-only plan
}

TEST_CASE("particle plan: a catalog-only plan keeps every effect a fallback", "[particle_plan]") {
    const auto planned = jc_plan_particles(make_catalog(), nullptr);
    REQUIRE(planned.has_value());
    const JcParticlePlan &plan = planned.value();
    CHECK(plan.effects.size() == 4);
    CHECK(plan.sub_effects.empty());
    // The decal family classifies from the authored name alone: one native
    // decal quad, no decoded decal record.
    REQUIRE(plan.decals.size() == 1);
    CHECK(plan.decals[0].name == "decal_blood.xml");
    CHECK(plan.decals[0].quad.provenance == JCProvenance::native);
    CHECK(plan.census.documents == 0);
    CHECK(plan.census.documents_matched == 0);
    CHECK(plan.census.fallback_effects == 4);
    CHECK(plan.census.fallback_kinds == kJcParticleBehaviourCount);
    CHECK(plan.documents_hash == 0);
    for (const JcParticleEffect &effect : plan.effects) {
        CHECK_FALSE(effect.has_document);
        CHECK(effect.atlas_record == 0);
        CHECK(effect.behaviour_provenance == JCProvenance::native);
    }
    // Effects still classify from the authored catalog names.
    CHECK(plan.effects[0].behaviour == JcParticleBehaviour::muzzle);
    CHECK(plan.effects[1].behaviour == JcParticleBehaviour::bubble);
}

TEST_CASE("particle plan: hash is deterministic and field-sensitive", "[particle_plan]") {
    const JcParticleCatalog catalog = make_catalog();
    const JcParticleDocumentSet documents = make_documents();
    const auto first = jc_plan_particles(catalog, &documents);
    const auto second = jc_plan_particles(catalog, &documents);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    CHECK(first.value().hash == second.value().hash);
    CHECK(jc_particle_plan_hash(first.value()) == first.value().hash);

    // Flip one document float: the hash must change.
    JcParticleDocumentSet changed = documents;
    for (JcParticleField &field : changed.documents[0].fields) {
        if (field.id == kJcParticleFieldEffectLifetime)
            field.number = 0.25;
    }
    changed.hash ^= 0x1;
    const auto third = jc_plan_particles(catalog, &changed);
    REQUIRE(third.has_value());
    CHECK(third.value().hash != first.value().hash);

    // Options are part of the canonical encoding.
    JcParticlePlanOptions options;
    options.include_sub_effects = false;
    const auto without_sub = jc_plan_particles(catalog, &documents, options);
    REQUIRE(without_sub.has_value());
    CHECK(without_sub.value().sub_effects.empty());
    CHECK(without_sub.value().hash != first.value().hash);
}

TEST_CASE("particle plan: an empty catalog is a structured error", "[particle_plan]") {
    const JcParticleCatalog empty;
    const auto planned = jc_plan_particles(empty, nullptr);
    REQUIRE_FALSE(planned.has_value());
    CHECK(planned.error().code == JCErrorCode::invalid_argument);
    CHECK(planned.error().source == "particle_plan");
}

TEST_CASE("particle plan: real particles.bl census (corpus)", "[particle_plan][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr || *root == '\0') {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    const std::filesystem::path archives = std::filesystem::path(root) / "Archives";
    auto reader = ArchiveReader::open_directory(archives);
    if (!reader) {
        INFO("skipped: JC_GAME_ROOT has no readable Archives/ directory");
        return;
    }
    auto catalog = jc_load_particle_catalog(reader.value());
    REQUIRE(catalog.has_value());
    // Section 5.9: 269 CParticleResource rows, 807 nodes, 1,076 variants.
    CHECK(catalog.value().resources.size() == 269);
    CHECK(catalog.value().node_count == 807);
    CHECK(catalog.value().variant_count == 1076);
    CHECK(catalog.value().hash != 0);

    // The same bytes parse identically twice.
    const auto again = jc_load_particle_catalog(reader.value());
    REQUIRE(again.has_value());
    CHECK(again.value().hash == catalog.value().hash);

    auto documents = jc_load_particle_documents(reader.value());
    REQUIRE(documents.has_value());
    const auto planned = jc_plan_particles(catalog.value(), &documents.value());
    REQUIRE(planned.has_value());
    const JcParticlePlan &plan = planned.value();
    // Section 5.9: 254/269 resources matched and 15 resources without a
    // document. The sub-effect count is reported, not pinned: the reference
    // parser's stricter 96-byte head sniff counted 25, this lenient sniff
    // accepts every numeric-root document (26 in the reference install).
    CHECK(plan.census.documents_matched == 254);
    CHECK(plan.census.fallback_effects == 15);
    CHECK(plan.census.documents_unmatched >= 25);
    CHECK(plan.effects.size() == 269);
    CHECK(plan.sub_effects.size() == plan.census.documents_unmatched);
    CHECK(plan.fallbacks.size() == kJcParticleBehaviourCount);
    CHECK(plan.decals.empty()); // no shipped effect is a decal record
    CHECK(plan.census.atlas_resolved > 0);
    CHECK(plan.hash != 0);
    // Documented stem preferences resolve on the real catalog.
    const JcParticleEffect *ring = jc_particle_plan_find(plan, JcParticleEvent::water_ring);
    REQUIRE(ring != nullptr);
    CHECK(ring->name == "water_rings.xml");
    const JcParticleEffect *explosion = jc_particle_plan_find(plan, JcParticleEvent::explosion);
    REQUIRE(explosion != nullptr);
    CHECK(explosion->name == "air_exp_fire.xml");

    // Deterministic across an independent scan and plan.
    auto documents_again = jc_load_particle_documents(reader.value());
    REQUIRE(documents_again.has_value());
    CHECK(documents_again.value().hash == documents.value().hash);
    const auto planned_again = jc_plan_particles(catalog.value(), &documents_again.value());
    REQUIRE(planned_again.has_value());
    CHECK(planned_again.value().hash == plan.hash);

    INFO("corpus census: effects=" << plan.census.effects << " sub=" << plan.census.sub_effects
                                   << " matched=" << plan.census.documents_matched
                                   << " atlas_resolved=" << plan.census.atlas_resolved
                                   << " atlas_missing=" << plan.census.atlas_missing << " fallback="
                                   << plan.census.fallback_effects << " hash=" << plan.hash);
}
