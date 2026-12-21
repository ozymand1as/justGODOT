#include "extension/particle_plan.hpp"

#include "core/jc_error.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {
namespace {

// --- small helpers ---------------------------------------------------------

std::uint64_t fnv1a(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

std::uint64_t hash_u32(std::uint64_t hash, std::uint32_t value) noexcept {
    const std::array<std::uint8_t, 4> bytes{static_cast<std::uint8_t>(value & 0xffu),
                                            static_cast<std::uint8_t>((value >> 8) & 0xffu),
                                            static_cast<std::uint8_t>((value >> 16) & 0xffu),
                                            static_cast<std::uint8_t>((value >> 24) & 0xffu)};
    return fnv1a(hash, bytes.data(), bytes.size());
}

std::uint64_t hash_i32(std::uint64_t hash, std::int32_t value) noexcept {
    return hash_u32(hash, static_cast<std::uint32_t>(value));
}

std::uint64_t hash_float(std::uint64_t hash, float value) noexcept {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return hash_u32(hash, bits);
}

std::uint64_t hash_bool(std::uint64_t hash, bool value) noexcept {
    return hash_u32(hash, value ? 1u : 0u);
}

std::uint64_t hash_string(std::uint64_t hash, std::string_view text) noexcept {
    hash = hash_u32(hash, static_cast<std::uint32_t>(text.size()));
    return fnv1a(hash, text.data(), text.size());
}

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool contains(std::string_view text, std::string_view needle) noexcept {
    return text.find(needle) != std::string_view::npos;
}

std::string_view stem_of(std::string_view name) noexcept {
    const std::size_t dot = name.find_last_of('.');
    return dot == std::string_view::npos ? name : name.substr(0, dot);
}

std::string document_key(const JcParticleDocument &document) {
    std::string key = lower_ascii(document.name);
    while (!key.empty() &&
           (key.back() == ' ' || key.back() == '\t' || key.back() == '\r' || key.back() == '\n'))
        key.pop_back();
    return key;
}

JCError plan_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "particle_plan";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

} // namespace

const char *jc_particle_behaviour_name(JcParticleBehaviour behaviour) noexcept {
    switch (behaviour) {
    case JcParticleBehaviour::muzzle:
        return "muzzle";
    case JcParticleBehaviour::shell:
        return "shell";
    case JcParticleBehaviour::impact:
        return "impact";
    case JcParticleBehaviour::explosion:
        return "explosion";
    case JcParticleBehaviour::water_ring:
        return "water_ring";
    case JcParticleBehaviour::bubble:
        return "bubble";
    case JcParticleBehaviour::generic:
        return "generic";
    }
    return "unknown";
}

const char *jc_particle_material_family_name(JcParticleMaterialFamily family) noexcept {
    switch (family) {
    case JcParticleMaterialFamily::emissive:
        return "emissive";
    case JcParticleMaterialFamily::decal:
        return "decal";
    }
    return "unknown";
}

JcParticleBehaviour jc_classify_particle_behaviour(std::string_view name) noexcept {
    // Native name-token policy (documented in the header). The shipped names
    // are the only inputs; no behaviour table is shipped.
    std::string key = lower_ascii(name);
    const std::string_view stem = stem_of(key);
    if (contains(key, "shell"))
        return JcParticleBehaviour::shell;
    if (contains(key, "muzzle") || stem.rfind("mf_front", 0) == 0)
        return JcParticleBehaviour::muzzle;
    if (contains(key, "bullet_hit") || stem.rfind("bullit", 0) == 0 || contains(key, "bullet_lib"))
        return JcParticleBehaviour::impact;
    if (contains(key, "water_ring") || contains(key, "watersplash") ||
        contains(key, "cardrop_water"))
        return JcParticleBehaviour::water_ring;
    if (contains(key, "bubble") || stem == "360_water_6_1")
        return JcParticleBehaviour::bubble;
    if (contains(key, "exp") || contains(key, "bomb"))
        return JcParticleBehaviour::explosion;
    return JcParticleBehaviour::generic;
}

JcParticleMaterialFamily
jc_classify_particle_material(std::string_view name, const JcParticleDocument *document) noexcept {
    if (contains(lower_ascii(name), "decal"))
        return JcParticleMaterialFamily::decal;
    if (document != nullptr) {
        for (const JcParticleModule &module : document->modules) {
            if (contains(lower_ascii(module.class_name), "decal"))
                return JcParticleMaterialFamily::decal;
        }
    }
    return JcParticleMaterialFamily::emissive;
}

// --- fallback table --------------------------------------------------------

namespace {

// Native procedural fallbacks (section 5.9 documents the four-layer shape:
// flash/smoke/spark/dust, splitmix64 seeds, max 96 per burst, integrator
// `age`, gravity, `velocity *= 1/(1+drag*dt)`, expiry at lifetime,
// `size = start+(end-start)*age/lifetime`, `fade = 1-age/lifetime`,
// camera-facing basis). The constants below are the native approximation,
// except where a note cites a decoded shipped value (casing gravity, water
// ring / bubble lifetimes and the bubble upward force).
constexpr std::array<JcParticleFallback, kJcParticleBehaviourCount> kFallbacks{{
    {JcParticleBehaviour::muzzle,
     "procedural_muzzle",
     true,
     0.08f,
     0.0f,
     4.0f,
     0.25f,
     0.05f,
     0.9f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: short additive flash; no decoded muzzle document is guaranteed"},
    {JcParticleBehaviour::shell,
     "procedural_shell",
     false,
     0.6f,
     -9.8125f,
     0.5f,
     0.05f,
     0.04f,
     1.0f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: casing gravity -9.8125 reuses the decoded CParticlePhysicalForce value"},
    {JcParticleBehaviour::impact,
     "procedural_impact",
     false,
     0.25f,
     -9.8f,
     2.0f,
     0.08f,
     0.02f,
     0.8f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: material hit mapping is the documented native policy"},
    {JcParticleBehaviour::explosion,
     "procedural_explosion",
     true,
     0.9f,
     0.0f,
     1.5f,
     1.2f,
     0.3f,
     1.0f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: fire/smoke/flash/spark burst; generic explosions prefer air_exp_*"},
    {JcParticleBehaviour::water_ring,
     "procedural_water_ring",
     false,
     2.22656f,
     0.0f,
     1.0f,
     0.56f,
     0.9f,
     0.5f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: lifetime 2.22656 s reuses the decoded water_rings effect"},
    {JcParticleBehaviour::bubble,
     "procedural_bubble",
     false,
     1.5f,
     1.398f,
     0.2f,
     0.2f,
     0.35f,
     0.5f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: lifetime 1.5 s and upward force 1.398 reuse the decoded 360_water_6_1 bubble"},
    {JcParticleBehaviour::generic,
     "procedural_generic",
     false,
     0.5f,
     -9.8f,
     2.0f,
     0.2f,
     0.05f,
     0.7f,
     {"flash", "smoke", "spark", "dust"},
     JCProvenance::native,
     "native: generic four-layer fallback"},
}};

} // namespace

std::span<const JcParticleFallback> jc_particle_fallbacks() noexcept {
    return kFallbacks;
}

const JcParticleFallback *jc_particle_fallback(JcParticleBehaviour behaviour) noexcept {
    const std::size_t index = static_cast<std::size_t>(behaviour);
    if (index >= kFallbacks.size())
        return &kFallbacks.back();
    return &kFallbacks[index];
}

JcParticleDecalQuad jc_particle_decal_template() noexcept {
    return JcParticleDecalQuad{};
}

// --- event mapping ---------------------------------------------------------

const char *jc_particle_event_name(JcParticleEvent event) noexcept {
    switch (event) {
    case JcParticleEvent::muzzle_flash:
        return "muzzle_flash";
    case JcParticleEvent::shell_eject:
        return "shell_eject";
    case JcParticleEvent::bullet_impact:
        return "bullet_impact";
    case JcParticleEvent::explosion:
        return "explosion";
    case JcParticleEvent::water_ring:
        return "water_ring";
    case JcParticleEvent::water_bubble:
        return "water_bubble";
    case JcParticleEvent::water_spray:
        return "water_spray";
    }
    return "unknown";
}

JcParticleBehaviour jc_particle_behaviour_for_event(JcParticleEvent event) noexcept {
    switch (event) {
    case JcParticleEvent::muzzle_flash:
        return JcParticleBehaviour::muzzle;
    case JcParticleEvent::shell_eject:
        return JcParticleBehaviour::shell;
    case JcParticleEvent::bullet_impact:
        return JcParticleBehaviour::impact;
    case JcParticleEvent::explosion:
        return JcParticleBehaviour::explosion;
    case JcParticleEvent::water_ring:
        return JcParticleBehaviour::water_ring;
    case JcParticleEvent::water_bubble:
        return JcParticleBehaviour::bubble;
    case JcParticleEvent::water_spray:
        return JcParticleBehaviour::generic;
    }
    return JcParticleBehaviour::generic;
}

std::uint32_t jc_particle_event_atlas(JcParticleEvent event) noexcept {
    // Native event -> atlas mapping over the decoded identities (section 5.9).
    switch (event) {
    case JcParticleEvent::muzzle_flash:
        return 800229024u; // muzzleflash.dds, additive
    case JcParticleEvent::shell_eject:
        return 1315712553u; // bulletsshells.dds, 4x4
    case JcParticleEvent::bullet_impact:
        return 3916760559u; // bullethits.dds, 4x1
    case JcParticleEvent::explosion:
        return 2316394093u; // 360_exp_1_fire.dds, 8x8 additive
    case JcParticleEvent::water_ring:
        return 2679611970u; // water_ring.dds, 4x1
    case JcParticleEvent::water_bubble:
        return 4190819503u; // bubble.dds
    case JcParticleEvent::water_spray:
        return 662255893u; // particle_water.dds
    }
    return 0;
}

// --- effect construction ---------------------------------------------------

namespace {

void add_evidence(JcParticleEffect &effect, std::string_view field, std::int32_t id,
                  JCProvenance provenance) {
    for (const JcParticleFieldEvidence &existing : effect.evidence) {
        if (existing.field == field)
            return;
    }
    JcParticleFieldEvidence evidence;
    evidence.field = field;
    evidence.property_id = id;
    evidence.provenance = provenance;
    effect.evidence.push_back(evidence);
}

float number_of(const JcParticleField *field) noexcept {
    if (field == nullptr)
        return 0.0f;
    if (field->type != JcParticleFieldType::integer && field->type != JcParticleFieldType::floating)
        return 0.0f;
    return static_cast<float>(field->number);
}

void fill_atlas(JcParticleEffect &effect) {
    const JcParticleAtlas *atlas = jc_find_particle_atlas(effect.texture);
    if (atlas == nullptr) {
        if (effect.texture.empty()) {
            effect.atlas_provenance = JCProvenance::unknown;
            effect.notes.emplace_back("no texture path string; procedural billboard");
        } else {
            effect.atlas_provenance = JCProvenance::fallback;
            effect.notes.emplace_back(
                "authored texture path has no decoded atlas identity; the procedural "
                "billboard stands in");
        }
        return;
    }
    effect.atlas_record = atlas->record_id;
    effect.atlas_width = atlas->width;
    effect.atlas_height = atlas->height;
    effect.atlas_columns = atlas->columns;
    effect.atlas_rows = atlas->rows;
    effect.frame_count = jc_particle_atlas_frame_count(*atlas);
    effect.additive = atlas->additive;
    effect.atlas_provenance = atlas->identity_provenance;
    effect.blend_provenance = atlas->blend_provenance;
    if (!atlas->blend_evidence.empty())
        effect.notes.emplace_back(atlas->blend_evidence);
    add_evidence(effect, "atlas", 0, atlas->identity_provenance);
}

void fill_from_document(JcParticleEffect &effect, const JcParticleDocument &document) {
    effect.has_document = true;
    effect.display_name = document.name;
    effect.document_record = document.record_id;
    effect.document_provenance = JCProvenance::decoded;

    if (const JcParticleField *field = document.find(kJcParticleFieldTexture);
        field != nullptr && field->type == JcParticleFieldType::string)
        effect.texture = field->text;
    fill_atlas(effect);

    for (const JcParticleModule &module : document.modules) {
        if (module.class_name == "CParticleVisualSize") {
            if (const JcParticleField *field = module.find(kJcParticleFieldVisualSize)) {
                effect.has_size = true;
                effect.size = number_of(field);
                add_evidence(effect, "size", kJcParticleFieldVisualSize, JCProvenance::decoded);
            }
        } else if (module.class_name == "CParticleVisualOpacity") {
            if (const JcParticleField *field = module.find(kJcParticleFieldVisualOpacity)) {
                effect.has_opacity = true;
                effect.opacity = number_of(field);
                add_evidence(effect, "opacity", kJcParticleFieldVisualOpacity,
                             JCProvenance::decoded);
            }
        } else if (module.class_name == "CParticlePhysicalDamping") {
            if (const JcParticleField *field = module.find(kJcParticleFieldPhysicalDamping)) {
                effect.has_damping = true;
                effect.damping = number_of(field);
                add_evidence(effect, "damping", kJcParticleFieldPhysicalDamping,
                             JCProvenance::decoded);
            }
        } else if (module.class_name == "CParticlePhysicalForce") {
            const float lateral_a = number_of(module.find(kJcParticleFieldForceLateralA));
            const float vertical = number_of(module.find(kJcParticleFieldForceVertical));
            const float lateral_b = number_of(module.find(kJcParticleFieldForceLateralB));
            // Several force windows can exist; keep the first non-zero
            // vertical component (the bubble rise) like the reference.
            if (!effect.has_force) {
                effect.has_force = true;
                effect.force_lateral_a = lateral_a;
                effect.force_vertical = vertical;
                effect.force_lateral_b = lateral_b;
            } else if (effect.force_vertical == 0.0f && vertical != 0.0f) {
                effect.force_vertical = vertical;
            }
            add_evidence(effect, "force", kJcParticleFieldForceVertical, JCProvenance::decoded);
        } else if (module.class_name == "CParticleVisualColor") {
            const JcParticleField *red = module.find(kJcParticleFieldColorRed);
            const JcParticleField *green = module.find(kJcParticleFieldColorGreen);
            const JcParticleField *blue = module.find(kJcParticleFieldColorBlue);
            if (red != nullptr || green != nullptr || blue != nullptr) {
                effect.has_color = true;
                effect.color_red = number_of(red);
                effect.color_green = number_of(green);
                effect.color_blue = number_of(blue);
                add_evidence(effect, "color", kJcParticleFieldColorRed, JCProvenance::decoded);
            }
        } else if (module.class_name == "CParticleVisualAnimation") {
            const JcParticleField *begin = module.find(kJcParticleFieldAnimBegin);
            const JcParticleField *end = module.find(kJcParticleFieldAnimEnd);
            const JcParticleField *loop = module.find(kJcParticleFieldAnimLoop);
            const JcParticleField *fps = module.find(kJcParticleFieldAnimFps);
            if (begin != nullptr || end != nullptr || loop != nullptr || fps != nullptr) {
                effect.has_animation = true;
                effect.anim_begin_frame = static_cast<int>(number_of(begin));
                effect.anim_end_frame = static_cast<int>(number_of(end));
                effect.loop = number_of(loop) != 0.0f;
                effect.fps = number_of(fps);
                add_evidence(effect, "animation", kJcParticleFieldAnimBegin, JCProvenance::decoded);
            }
        }
    }

    if (const JcParticleField *field = document.find(kJcParticleFieldEffectLifetime)) {
        const float value = number_of(field);
        if (value > 0.0f) {
            effect.has_lifetime = true;
            effect.lifetime = value;
            add_evidence(effect, "lifetime", kJcParticleFieldEffectLifetime, JCProvenance::decoded);
        }
    }
    if (const JcParticleField *field = document.find(kJcParticleFieldEffectRadius)) {
        const float value = number_of(field);
        if (value > 0.0f) {
            effect.has_radius = true;
            effect.radius = value;
            add_evidence(effect, "radius", kJcParticleFieldEffectRadius, JCProvenance::decoded);
        }
    }
    if (const JcParticleField *field = document.find(kJcParticleFieldEffectAdditive)) {
        effect.has_blend = true;
        effect.additive_blend = number_of(field) != 0.0f;
        add_evidence(effect, "blend", kJcParticleFieldEffectAdditive, JCProvenance::decoded);
        if (effect.atlas_record != 0 && effect.additive != effect.additive_blend)
            effect.notes.emplace_back(
                "document blend field 264868527 disagrees with the atlas blend; the atlas "
                "blend is used");
    }
    if (effect.atlas_record == 0 && effect.has_blend) {
        effect.additive = effect.additive_blend;
        effect.blend_provenance = JCProvenance::decoded;
    }

    if (document.modules.empty())
        effect.notes.emplace_back("document carries no CParticle modules");
}

JcParticleEffect make_effect(std::string_view name) {
    JcParticleEffect effect;
    effect.name = std::string(name);
    effect.behaviour = jc_classify_particle_behaviour(name);
    effect.material = jc_classify_particle_material(name, nullptr);
    return effect;
}

} // namespace

// --- plan build ------------------------------------------------------------

JCResult<JcParticlePlan> jc_plan_particles(const JcParticleCatalog &catalog,
                                           const JcParticleDocumentSet *documents,
                                           const JcParticlePlanOptions &options) {
    if (catalog.resources.empty())
        return JCResult<JcParticlePlan>::err(
            plan_error(JCErrorCode::invalid_argument, "particle catalog is empty"));
    const std::size_t document_count = documents != nullptr ? documents->documents.size() : 0;
    if (catalog.resources.size() + document_count > kJcParticleMaxDocuments)
        return JCResult<JcParticlePlan>::err(
            plan_error(JCErrorCode::invalid_argument,
                       "particle catalog plus documents exceed the " +
                           std::to_string(kJcParticleMaxDocuments) + " effect cap"));

    JcParticlePlan plan;
    plan.options = options;
    plan.catalog_hash = catalog.hash;
    plan.documents_hash = documents != nullptr ? documents->hash : 0;
    plan.census.catalog_resources = static_cast<std::uint32_t>(catalog.resources.size());
    plan.census.documents = static_cast<std::uint32_t>(document_count);
    plan.census.duplicate_names = 0;

    // Name index over the documents (first wins; duplicates counted).
    std::vector<int> first_by_document(document_count, -1);
    std::vector<int> document_of_catalog(catalog.resources.size(), -1);
    std::vector<std::string> keys(document_count);
    for (std::size_t i = 0; i < document_count; ++i) {
        const JcParticleDocument &document = documents->documents[i];
        keys[i] = document_key(document);
        if (document.name.empty()) {
            first_by_document[i] = -1;
            continue;
        }
        ++plan.census.documents_named;
        bool duplicate = false;
        for (std::size_t j = 0; j < i; ++j) {
            if (!keys[j].empty() && keys[j] == keys[i]) {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            ++plan.census.duplicate_names;
        first_by_document[i] = duplicate ? -1 : static_cast<int>(i);
    }
    for (std::size_t i = 0; i < catalog.resources.size(); ++i) {
        const std::string catalog_key =
            lower_ascii(std::string(stem_of(catalog.resources[i].name)));
        for (std::size_t j = 0; j < document_count; ++j) {
            if (first_by_document[j] >= 0 && keys[j] == catalog_key) {
                document_of_catalog[i] = static_cast<int>(j);
                break;
            }
        }
        if (document_of_catalog[i] >= 0)
            ++plan.census.documents_matched;
    }

    // Sub-effect documents: unique named documents with no catalog row.
    std::vector<std::size_t> sub_effect_documents;
    for (std::size_t j = 0; j < document_count; ++j) {
        if (first_by_document[j] < 0)
            continue;
        bool matched = false;
        for (std::size_t i = 0; i < catalog.resources.size(); ++i) {
            if (document_of_catalog[i] == static_cast<int>(j)) {
                matched = true;
                break;
            }
        }
        if (matched)
            continue;
        ++plan.census.documents_unmatched;
        sub_effect_documents.push_back(j);
    }

    // 1. Catalog effects in file order.
    plan.effects.reserve(catalog.resources.size());
    for (std::size_t i = 0; i < catalog.resources.size(); ++i) {
        JcParticleEffect effect = make_effect(catalog.resources[i].name);
        if (document_of_catalog[i] >= 0) {
            const JcParticleDocument &document =
                documents->documents[static_cast<std::size_t>(document_of_catalog[i])];
            fill_from_document(effect, document);
            effect.material = jc_classify_particle_material(effect.name, &document);
        } else {
            effect.notes.emplace_back("no shipped document; native fallback definition");
        }
        plan.effects.push_back(std::move(effect));
    }

    // 2. Sub-effects: named documents with no catalog resource.
    if (options.include_sub_effects && documents != nullptr) {
        for (const std::size_t j : sub_effect_documents) {
            const JcParticleDocument &document = documents->documents[j];
            JcParticleEffect effect = make_effect(document.name);
            effect.catalog_matched = false;
            fill_from_document(effect, document);
            effect.material = jc_classify_particle_material(effect.name, &document);
            plan.sub_effects.push_back(std::move(effect));
        }
    }

    // 3. Decal quads for the decal family (native template).
    if (options.include_decals) {
        const JcParticleDecalQuad quad = jc_particle_decal_template();
        for (const JcParticleEffect &effect : plan.effects) {
            if (effect.material != JcParticleMaterialFamily::decal)
                continue;
            JcParticleDecal decal;
            decal.name = effect.name;
            decal.document_record = effect.document_record;
            decal.quad = quad;
            if (effect.has_size)
                decal.quad.size = effect.size;
            plan.decals.push_back(std::move(decal));
        }
        for (const JcParticleEffect &effect : plan.sub_effects) {
            if (effect.material != JcParticleMaterialFamily::decal)
                continue;
            JcParticleDecal decal;
            decal.name = effect.name;
            decal.document_record = effect.document_record;
            decal.quad = quad;
            if (effect.has_size)
                decal.quad.size = effect.size;
            plan.decals.push_back(std::move(decal));
        }
    }

    // 4. The seven procedural fallbacks.
    plan.fallbacks.assign(kFallbacks.begin(), kFallbacks.end());

    // 5. Census.
    plan.census.effects = static_cast<std::uint32_t>(plan.effects.size());
    plan.census.sub_effects = static_cast<std::uint32_t>(plan.sub_effects.size());
    plan.census.fallback_kinds = static_cast<std::uint32_t>(plan.fallbacks.size());
    for (const JcParticleEffect &effect : plan.effects) {
        ++plan.census.behaviour_counts[static_cast<std::size_t>(effect.behaviour)];
        if (!effect.has_document)
            ++plan.census.fallback_effects;
    }
    for (const JcParticleEffect &effect : plan.sub_effects)
        ++plan.census.behaviour_counts[static_cast<std::size_t>(effect.behaviour)];
    for (const JcParticleEffect &effect : plan.effects) {
        if (effect.atlas_record != 0)
            ++plan.census.atlas_resolved;
        else if (effect.has_document)
            ++plan.census.atlas_missing;
    }
    for (const JcParticleEffect &effect : plan.sub_effects) {
        if (effect.atlas_record != 0)
            ++plan.census.atlas_resolved;
        else
            ++plan.census.atlas_missing;
    }
    for (const JcParticleEffect &effect : plan.effects) {
        if (effect.material == JcParticleMaterialFamily::decal)
            ++plan.census.decal_effects;
        if (effect.has_animation)
            ++plan.census.animated_effects;
        if (effect.additive)
            ++plan.census.additive_effects;
    }
    for (const JcParticleEffect &effect : plan.sub_effects) {
        if (effect.material == JcParticleMaterialFamily::decal)
            ++plan.census.decal_effects;
        if (effect.has_animation)
            ++plan.census.animated_effects;
        if (effect.additive)
            ++plan.census.additive_effects;
    }

    plan.hash = jc_particle_plan_hash(plan);
    return JCResult<JcParticlePlan>::ok(std::move(plan));
}

// --- canonical hash --------------------------------------------------------

std::uint64_t jc_particle_plan_hash(const JcParticlePlan &plan) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    hash = hash_bool(hash, plan.options.include_sub_effects);
    hash = hash_bool(hash, plan.options.include_decals);
    hash = hash_u32(hash, static_cast<std::uint32_t>(plan.catalog_hash));
    hash = hash_u32(hash, static_cast<std::uint32_t>(plan.catalog_hash >> 32));
    hash = hash_u32(hash, static_cast<std::uint32_t>(plan.documents_hash));
    hash = hash_u32(hash, static_cast<std::uint32_t>(plan.documents_hash >> 32));

    const auto hash_effect = [&hash](const JcParticleEffect &effect) {
        hash = hash_string(hash, effect.name);
        hash = hash_string(hash, effect.display_name);
        hash = hash_u32(hash, effect.document_record);
        hash = hash_bool(hash, effect.catalog_matched);
        hash = hash_bool(hash, effect.has_document);
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.behaviour));
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.material));
        hash = hash_string(hash, effect.texture);
        hash = hash_u32(hash, effect.atlas_record);
        hash = hash_u32(hash, effect.atlas_width);
        hash = hash_u32(hash, effect.atlas_height);
        hash = hash_u32(hash, effect.atlas_columns);
        hash = hash_u32(hash, effect.atlas_rows);
        hash = hash_u32(hash, effect.frame_count);
        hash = hash_bool(hash, effect.additive);
        hash = hash_bool(hash, effect.has_size);
        hash = hash_float(hash, effect.size);
        hash = hash_bool(hash, effect.has_lifetime);
        hash = hash_float(hash, effect.lifetime);
        hash = hash_bool(hash, effect.has_radius);
        hash = hash_float(hash, effect.radius);
        hash = hash_bool(hash, effect.has_opacity);
        hash = hash_float(hash, effect.opacity);
        hash = hash_bool(hash, effect.has_damping);
        hash = hash_float(hash, effect.damping);
        hash = hash_bool(hash, effect.has_force);
        hash = hash_float(hash, effect.force_lateral_a);
        hash = hash_float(hash, effect.force_vertical);
        hash = hash_float(hash, effect.force_lateral_b);
        hash = hash_bool(hash, effect.has_color);
        hash = hash_float(hash, effect.color_red);
        hash = hash_float(hash, effect.color_green);
        hash = hash_float(hash, effect.color_blue);
        hash = hash_bool(hash, effect.has_animation);
        hash = hash_i32(hash, effect.anim_begin_frame);
        hash = hash_i32(hash, effect.anim_end_frame);
        hash = hash_bool(hash, effect.loop);
        hash = hash_float(hash, effect.fps);
        hash = hash_bool(hash, effect.has_blend);
        hash = hash_bool(hash, effect.additive_blend);
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.name_provenance));
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.document_provenance));
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.behaviour_provenance));
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.material_provenance));
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.atlas_provenance));
        hash = hash_u32(hash, static_cast<std::uint32_t>(effect.blend_provenance));
        for (const JcParticleFieldEvidence &evidence : effect.evidence) {
            hash = hash_string(hash, evidence.field);
            hash = hash_i32(hash, evidence.property_id);
            hash = hash_u32(hash, static_cast<std::uint32_t>(evidence.provenance));
        }
        for (const std::string &note : effect.notes)
            hash = hash_string(hash, note);
    };
    for (const JcParticleEffect &effect : plan.effects)
        hash_effect(effect);
    for (const JcParticleEffect &effect : plan.sub_effects)
        hash_effect(effect);
    for (const JcParticleDecal &decal : plan.decals) {
        hash = hash_string(hash, decal.name);
        hash = hash_u32(hash, decal.document_record);
        hash = hash_float(hash, decal.quad.size);
        hash = hash_float(hash, decal.quad.lifetime);
        hash = hash_bool(hash, decal.quad.fade);
        hash = hash_bool(hash, decal.quad.alpha_blend);
        hash = hash_u32(hash, static_cast<std::uint32_t>(decal.provenance));
    }
    for (const JcParticleFallback &fallback : plan.fallbacks) {
        hash = hash_u32(hash, static_cast<std::uint32_t>(fallback.behaviour));
        hash = hash_string(hash, fallback.name);
        hash = hash_bool(hash, fallback.additive);
        hash = hash_float(hash, fallback.lifetime);
        hash = hash_float(hash, fallback.gravity);
        hash = hash_float(hash, fallback.drag);
        hash = hash_float(hash, fallback.start_size);
        hash = hash_float(hash, fallback.end_size);
        hash = hash_float(hash, fallback.start_alpha);
        for (const std::string_view layer : fallback.layers)
            hash = hash_string(hash, layer);
        hash = hash_u32(hash, static_cast<std::uint32_t>(fallback.provenance));
        hash = hash_string(hash, fallback.note);
    }
    hash = hash_u32(hash, plan.census.catalog_resources);
    hash = hash_u32(hash, plan.census.documents);
    hash = hash_u32(hash, plan.census.documents_named);
    hash = hash_u32(hash, plan.census.documents_matched);
    hash = hash_u32(hash, plan.census.documents_unmatched);
    hash = hash_u32(hash, plan.census.duplicate_names);
    hash = hash_u32(hash, plan.census.effects);
    hash = hash_u32(hash, plan.census.sub_effects);
    for (const std::uint32_t count : plan.census.behaviour_counts)
        hash = hash_u32(hash, count);
    hash = hash_u32(hash, plan.census.atlas_resolved);
    hash = hash_u32(hash, plan.census.atlas_missing);
    hash = hash_u32(hash, plan.census.decal_effects);
    hash = hash_u32(hash, plan.census.animated_effects);
    hash = hash_u32(hash, plan.census.additive_effects);
    hash = hash_u32(hash, plan.census.fallback_effects);
    hash = hash_u32(hash, plan.census.fallback_kinds);
    return hash;
}

// --- event lookup ----------------------------------------------------------

const JcParticleEffect *jc_particle_plan_find(const JcParticlePlan &plan,
                                              JcParticleEvent event) noexcept {
    // Native preference: the documented effect stem for the event, then any
    // effect of the event's behaviour (catalog effects before sub-effects).
    std::string_view preferred;
    switch (event) {
    case JcParticleEvent::muzzle_flash:
        preferred = "muzzleflash";
        break;
    case JcParticleEvent::shell_eject:
        preferred = "bullitshells";
        break;
    case JcParticleEvent::bullet_impact:
        preferred = "bullet_hit";
        break;
    case JcParticleEvent::explosion:
        preferred = "air_exp_fire";
        break;
    case JcParticleEvent::water_ring:
        preferred = "water_rings";
        break;
    case JcParticleEvent::water_bubble:
        preferred = "bubbles";
        break;
    case JcParticleEvent::water_spray:
        break;
    }
    if (!preferred.empty()) {
        for (const JcParticleEffect &effect : plan.effects) {
            if (stem_of(effect.name) == preferred)
                return &effect;
        }
        for (const JcParticleEffect &effect : plan.sub_effects) {
            if (stem_of(effect.name) == preferred)
                return &effect;
        }
    }
    const JcParticleBehaviour wanted = jc_particle_behaviour_for_event(event);
    for (const JcParticleEffect &effect : plan.effects) {
        if (effect.behaviour == wanted)
            return &effect;
    }
    for (const JcParticleEffect &effect : plan.sub_effects) {
        if (effect.behaviour == wanted)
            return &effect;
    }
    return nullptr;
}

} // namespace just_godot
