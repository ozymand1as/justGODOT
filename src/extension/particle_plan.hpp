#pragma once

#include "assets/particle_reader.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// W2.7 particle/effect plan - pure plan layer (no Godot types, no I/O, no wall
// clock). The Godot-side presentation lives in godot/scripts/particle_layer.gd;
// this file is the pure half, unit-tested without a running engine
// (tests/cpp/test_particle_plan.cpp).
//
// Evidence: docs/decoding-reference.md section 5.9.
//  - DECODED (shipped bytes): the particles.bl catalog resources (269), the
//    effect document fields with evidenced global ids (size, opacity, force,
//    damping, colour deltas, animation begin/end/loop/fps, module windows,
//    blend, lifetime, radius), the authored texture paths and the 13 atlas
//    identities (record id, size, frame grid).
//  - NATIVE (labelled, never promoted): the effect-name -> behaviour
//    classification (muzzle/shell/impact/explosion/water ring/bubble/generic),
//    the material-family choice, the event -> atlas defaults, the procedural
//    fallback curves (section 5.9 documents the four-layer fallback shape but
//    its constants are the native approximation) and the decal quad template.
//    No shipped decal record table exists.
// ---------------------------------------------------------------------------

// The presentation behaviours the shipped effect names cover (native
// classification; fixed order = emission/report order).
enum class JcParticleBehaviour : std::uint8_t {
    muzzle = 0,
    shell = 1,
    impact = 2,
    explosion = 3,
    water_ring = 4,
    bubble = 5,
    generic = 6,
};

inline constexpr std::size_t kJcParticleBehaviourCount = 7;

// Stable lowercase name; out-of-range reads "unknown".
const char *jc_particle_behaviour_name(JcParticleBehaviour behaviour) noexcept;

// The material families the particle plan routes to (the two W2.7 shaders):
// emissive (jc_emissive.gdshader: additive/unlit atlas billboards) and decal
// (jc_decal.gdshader: alpha-blended ground decals).
enum class JcParticleMaterialFamily : std::uint8_t {
    emissive = 0,
    decal = 1,
};

const char *jc_particle_material_family_name(JcParticleMaterialFamily family) noexcept;

// Native name-token classification (documented rule, section 5.9 evidence):
//   shell      : the name contains "shell"
//   muzzle     : contains "muzzle" or starts with "mf_front"
//   impact     : contains "bullet_hit", starts with "bullit" or contains
//                "bullet_lib"
//   water_ring : contains "water_ring", "watersplash" or "cardrop_water"
//   bubble     : contains "bubble" or is exactly "360_water_6_1" (the decoded
//                bubble effect)
//   explosion  : contains "exp" or "bomb"
//   generic    : everything else (fire, smoke, dirt, fog, ...)
JcParticleBehaviour jc_classify_particle_behaviour(std::string_view name) noexcept;

// Native material-family classification: decal when the effect name contains
// "decal" or one of its module class names contains "Decal"; emissive
// otherwise. No shipped effect is a decal record (census reports zero).
JcParticleMaterialFamily jc_classify_particle_material(std::string_view name,
                                                       const JcParticleDocument *document) noexcept;

// One decoded field of an effect with its provenance. `property_id` is the
// shipped global id (0 for the atlas identity row, which is a content join).
struct JcParticleFieldEvidence {
    std::string_view field;
    std::int32_t property_id = 0;
    JCProvenance provenance = JCProvenance::decoded;
};

// One effect definition: a catalog resource enriched by its joined document
// (or a sub-effect document with no catalog row).
struct JcParticleEffect {
    std::string name;         // catalog resource name ("Muzzleflash.xml")
    std::string display_name; // document display name ("Muzzleflash")
    std::uint32_t document_record = 0;
    bool catalog_matched = true; // false for a document with no catalog row
    bool has_document = false;

    JcParticleBehaviour behaviour = JcParticleBehaviour::generic;
    JcParticleMaterialFamily material = JcParticleMaterialFamily::emissive;

    // Atlas join (decoded identity when atlas_record != 0).
    std::string texture;
    std::uint32_t atlas_record = 0;
    std::uint32_t atlas_width = 0;
    std::uint32_t atlas_height = 0;
    std::uint32_t atlas_columns = 1;
    std::uint32_t atlas_rows = 1;
    std::uint32_t frame_count = 1;
    bool additive = false;

    // Document semantics: has_* is true only when the shipped field exists.
    bool has_size = false;
    float size = 0.0f;
    bool has_lifetime = false;
    float lifetime = 0.0f;
    bool has_radius = false;
    float radius = 0.0f;
    bool has_opacity = false;
    float opacity = 0.0f;
    bool has_damping = false;
    float damping = 0.0f;
    bool has_force = false;
    float force_lateral_a = 0.0f;
    float force_vertical = 0.0f;
    float force_lateral_b = 0.0f;
    bool has_color = false;
    float color_red = 0.0f;
    float color_green = 0.0f;
    float color_blue = 0.0f;
    bool has_animation = false;
    int anim_begin_frame = 0;
    int anim_end_frame = 0;
    bool loop = false;
    float fps = 0.0f;
    bool has_blend = false;
    bool additive_blend = false;

    // Provenance: the catalog name and document fields are decoded; the atlas
    // identity is a decoded content join; behaviour/material/event defaults
    // are native.
    JCProvenance name_provenance = JCProvenance::decoded;
    JCProvenance document_provenance = JCProvenance::unknown;
    JCProvenance behaviour_provenance = JCProvenance::native;
    JCProvenance material_provenance = JCProvenance::native;
    JCProvenance atlas_provenance = JCProvenance::unknown;
    JCProvenance blend_provenance = JCProvenance::native;
    std::vector<JcParticleFieldEvidence> evidence;
    std::vector<std::string> notes;
};

// One native procedural fallback per behaviour kind: the labelled replacement
// when no decoded record exists (section 5.9's four-layer fallback shape).
inline constexpr std::uint32_t kJcParticleFallbackMaxPerBurst = 96;

struct JcParticleFallback {
    JcParticleBehaviour behaviour = JcParticleBehaviour::generic;
    std::string_view name; // "procedural_muzzle", ...
    bool additive = false;
    float lifetime = 0.5f; // seconds
    float gravity = -9.8f; // m/s^2 vertical
    float drag = 2.0f;
    float start_size = 0.2f; // metres
    float end_size = 0.05f;
    float start_alpha = 0.8f;
    std::array<std::string_view, 4> layers{"flash", "smoke", "spark", "dust"};
    JCProvenance provenance = JCProvenance::native;
    std::string_view note;
};

// The seven fallback definitions in behaviour order.
std::span<const JcParticleFallback> jc_particle_fallbacks() noexcept;

// The fallback of one behaviour (never null: the table covers every kind).
const JcParticleFallback *jc_particle_fallback(JcParticleBehaviour behaviour) noexcept;

// The native decal quad template: a camera-independent ground quad carrying
// the jc_decal material. No shipped decal record table is decoded, so every
// value here is native.
struct JcParticleDecalQuad {
    float size = 0.35f;    // metres (native)
    float lifetime = 8.0f; // seconds (native)
    bool fade = true;      // alpha falls to zero over the lifetime
    bool alpha_blend = true;
    JCProvenance provenance = JCProvenance::native;
};

JcParticleDecalQuad jc_particle_decal_template() noexcept;

// One decal produced by the plan: an effect classified into the decal family.
struct JcParticleDecal {
    std::string name;
    std::uint32_t document_record = 0;
    JcParticleDecalQuad quad;
    JCProvenance provenance = JCProvenance::native;
};

// The presentation events the runtime emits (native mapping; the event names
// are the layer contract).
enum class JcParticleEvent : std::uint8_t {
    muzzle_flash = 0,
    shell_eject = 1,
    bullet_impact = 2,
    explosion = 3,
    water_ring = 4,
    water_bubble = 5,
    water_spray = 6,
};

inline constexpr std::size_t kJcParticleEventCount = 7;

const char *jc_particle_event_name(JcParticleEvent event) noexcept;

// The behaviour one event prefers (native mapping).
JcParticleBehaviour jc_particle_behaviour_for_event(JcParticleEvent event) noexcept;

// The decoded atlas identity the event uses when no effect record resolves
// (native mapping to a decoded identity; 0 = untextured).
std::uint32_t jc_particle_event_atlas(JcParticleEvent event) noexcept;

// Per-behaviour and per-join census of one plan.
struct JcParticleCensus {
    std::uint32_t catalog_resources = 0;
    std::uint32_t documents = 0;
    std::uint32_t documents_named = 0;
    std::uint32_t documents_matched = 0;
    std::uint32_t documents_unmatched = 0;
    std::uint32_t duplicate_names = 0;
    std::uint32_t effects = 0;
    std::uint32_t sub_effects = 0;
    std::array<std::uint32_t, kJcParticleBehaviourCount> behaviour_counts{};
    std::uint32_t atlas_resolved = 0;
    std::uint32_t atlas_missing = 0;
    std::uint32_t decal_effects = 0;
    std::uint32_t animated_effects = 0;
    std::uint32_t additive_effects = 0;
    std::uint32_t fallback_effects = 0; // catalog effects with no document
    std::uint32_t fallback_kinds = 0;
};

// Plan inputs. Defaults keep every shipped family.
struct JcParticlePlanOptions {
    bool include_sub_effects = true;
    bool include_decals = true;
};

// The complete particle plan.
struct JcParticlePlan {
    JcParticlePlanOptions options;
    std::vector<JcParticleEffect> effects;     // catalog order
    std::vector<JcParticleEffect> sub_effects; // document order, no catalog row
    std::vector<JcParticleDecal> decals;
    std::vector<JcParticleFallback> fallbacks;
    JcParticleCensus census;
    std::uint64_t catalog_hash = 0;
    std::uint64_t documents_hash = 0;
    std::uint64_t hash = 0;
};

// Builds the deterministic plan: catalog effects in file order joined to their
// documents by display-name stem, sub-effects, decal quads, the seven
// procedural fallbacks and the census. `documents` may be null (catalog-only
// plan: every effect keeps its native fallback). Errors (invalid_argument):
// an empty catalog or more effects than the shipped-data cap.
JCResult<JcParticlePlan> jc_plan_particles(const JcParticleCatalog &catalog,
                                           const JcParticleDocumentSet *documents = nullptr,
                                           const JcParticlePlanOptions &options = {});

// FNV-1a 64 over the canonical plan encoding (options, input hashes, effects in
// order, sub-effects, decals, fallbacks, census): deterministic and sensitive
// to every field.
std::uint64_t jc_particle_plan_hash(const JcParticlePlan &plan) noexcept;

// Finds the effect (catalog effects, then sub-effects) for one event. The
// native preference order is: the documented effect stem of the event
// (muzzleflash, bullitshells, bullet_hit, air_exp_fire, water_rings, bubbles),
// then any effect of the event's behaviour. Returns nullptr when the plan has
// neither: the caller then uses jc_particle_fallback() and the event atlas.
const JcParticleEffect *jc_particle_plan_find(const JcParticlePlan &plan,
                                              JcParticleEvent event) noexcept;

} // namespace just_godot
