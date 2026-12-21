#pragma once

#include "assets/terrain_reader.hpp"
#include "assets/vegetation_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// W2.6 vegetation placement plan - pure plan layer (no Godot types, no I/O,
// no wall clock). The Godot-side instancing lives in
// godot/scripts/vegetation_layer.gd and the material/setup report in
// extension/material_builder.cpp; this file is the pure half, unit-tested
// without a running engine (tests/cpp/test_vegetation_plan.cpp).
//
// Evidence: docs/decoding-reference.md section 5.8 (vegetation):
//  - DECODED (shipped bytes): the three XML tables (record 2682598212 types,
//    3536833988 sets, 464922934 grass), the 1024^2 DXT1 land-cover map
//    (3239023034, RGBA FNV 0x103b2bfeb685082f), the TreePoint.dds point-sprite
//    atlas (1557427879) and the grass sheet (grass.dds, engine name
//    Landscape\grasses.dds). Type names, lodfile names, weighted set rows,
//    grass rectangles and the per-set maxslope/minheight/far_tree_layer fields
//    are authored data;
//  - NATIVE placement (labelled approximation, never promoted): 6,000
//    trees/bushes at 7 m within 1,000 m, nearest-first; cyan->set_1 jungle,
//    yellow->set_3 mixed, 0..5 m->set_0 palms; scale 0.78+0.44*hash01; yaw
//    2*pi*hash01; ground is the mesh minimum Y after scale; grass 1,485
//    instances in 6 of 10 types at 120 m radius, 4 m spacing. The original
//    per-tree table is not shipped; these counts are the observed native
//    system, not a recovered instance list.
//
// The plan is the deterministic scatter over the decoded land-cover map and
// heightfield, the card/billboard expansion and the fallback list. Every
// authored field is cited by name; every rule that is not authored data is
// labelled native.
// ---------------------------------------------------------------------------

// The documented native placement constants (docs section 5.8).
inline constexpr float kVegetationTreeSpacingM = 7.0f;
inline constexpr float kVegetationTreeRadiusM = 1000.0f;
inline constexpr std::uint32_t kVegetationTreeLimit = 6000;
inline constexpr float kVegetationGrassSpacingM = 4.0f;
inline constexpr float kVegetationGrassRadiusM = 120.0f;
inline constexpr std::uint32_t kVegetationGrassLimit = 1485;
// The decoded water level (section 5.5 c6.y = 70 world metres), used for the
// above-sea classification. The classification itself is the native rule.
inline constexpr float kVegetationSeaLevelM = 70.0f;
// The beach band (0..5 m above sea) that draws set_0 palms (native rule).
inline constexpr float kVegetationBeachBandM = 5.0f;
// The native density draw bounds (the jcause scatter rule).
inline constexpr float kVegetationBeachDensity = 0.10f;
inline constexpr float kVegetationLandDensityBase = 0.62f;
inline constexpr float kVegetationLandDensityGreen = 0.30f;
inline constexpr float kVegetationGrassBeachDensity = 0.18f;
inline constexpr float kVegetationGrassLandDensity = 0.75f;
// The native scale/yaw draws (docs section 5.8).
inline constexpr float kVegetationScaleBase = 0.78f;
inline constexpr float kVegetationScaleRange = 0.44f;
inline constexpr float kVegetationGrassBeachScale = 0.45f;
inline constexpr float kVegetationGrassLandScale = 0.80f;

// The decoded land-cover map (1024^2 DXT1 level 0 as RGBA8) in world space.
// The map aligns with the 512^2 x 64 m heightfield: origin (-16384,-16384),
// span 32768 m per axis (docs sections 5.1/5.8).
struct JcVegetationLandCover {
    std::span<const std::uint8_t> rgba; // width*height*4, top-down RGBA8
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    float origin_x = kTerrainOriginX;
    float origin_z = kTerrainOriginZ;
    float span_x = 32768.0f;
    float span_z = 32768.0f;

    // Nearest-texel land-cover sample; false outside the map.
    bool sample(float world_x, float world_z, std::uint8_t &r, std::uint8_t &g,
                std::uint8_t &b) const noexcept;
    // FNV-1a 64 over the pixels and the frame (provenance of the input).
    std::uint64_t hash() const noexcept;
};

// Knobs of the native scatter. Defaults are the documented constants; tests
// shrink the radii to keep fixtures small.
struct JcVegetationOptions {
    float anchor_x = 0.0f;
    float anchor_z = 0.0f;
    float sea_level = kVegetationSeaLevelM;
    std::uint32_t seed = 0x9e3779b9u;
    float tree_spacing = kVegetationTreeSpacingM;
    float tree_radius = kVegetationTreeRadiusM;
    std::uint32_t max_trees = kVegetationTreeLimit;
    float grass_spacing = kVegetationGrassSpacingM;
    float grass_radius = kVegetationGrassRadiusM;
    std::uint32_t max_grass = kVegetationGrassLimit;
    bool beach_palms = true;
    bool grass = true;
    bool expand_cards = true;
    // Multiplies both density draws (1 = the documented native rule).
    float density_scale = 1.0f;
};

// One placed tree/bush (trees vector) or grass clump (grass vector) instance.
// For a tree instance type_index indexes JcVegetationTable::types; for a grass
// instance it indexes JcVegetationTable::grass_types.
struct JcVegetationInstance {
    std::uint32_t type_index = 0;
    float x = 0.0f;
    float y = 0.0f; // ground height (mesh minimum-Y offset applies at mesh time)
    float z = 0.0f;
    float scale = 1.0f;
    float yaw = 0.0f;
    JCProvenance provenance = JCProvenance::native;
};

// One card quad: four corners in world space plus per-corner UVs.
struct JcVegetationQuad {
    std::array<std::array<float, 3>, 4> corners{};
    std::array<std::array<float, 2>, 4> uv{};
    std::array<float, 3> normal{0.0f, 1.0f, 0.0f};
};

// The CPU card expansion of one tree point (docs section 5.7
// VegetationFoliageBillboard: "billboard VS unknown; CPU card expansion from
// two longest axes; up normal"). Two crossed vertical quads carry the type's
// decoded TreePoint rectangle; when the rectangle is degenerate the full atlas
// [0,1]^2 stands in and rect_fallback is true (labelled, never a decoded rect).
struct JcVegetationCard {
    std::uint32_t type_index = 0;
    std::uint32_t instance_index = 0;
    std::array<float, 4> uv_rect{0.0f, 0.0f, 1.0f, 1.0f};
    bool rect_fallback = false;
    std::array<JcVegetationQuad, 2> quads{};
    JCProvenance provenance = JCProvenance::native;
};

// Per-type census (types in table order; grass types follow, flagged).
struct JcVegetationTypeCensus {
    std::string name;
    std::string lod;
    bool is_grass = false;
    bool has_lod_name = false;
    std::uint32_t picked = 0;        // weighted draws that selected this type
    std::uint32_t placed = 0;        // instances placed as this type
    std::uint32_t fallback_from = 0; // draws of this type that could not place
    std::uint32_t fallback_to = 0;   // instances placed here as a stand-in
};

// One labelled fallback pair: a set-referenced type whose `.lod` is a hard
// negative, and the authored stand-in the native scatter used instead.
struct JcVegetationFallback {
    std::string missing;
    std::string stand_in;
    std::string reason;
    std::uint32_t count = 0;
    JCProvenance provenance = JCProvenance::native;
};

// Counters of one placement run.
struct JcVegetationStats {
    std::uint32_t candidate_cells = 0;
    std::uint32_t skipped_water = 0;
    std::uint32_t skipped_slope = 0;
    std::uint32_t skipped_density = 0;
    std::uint32_t skipped_no_type = 0;
    std::uint32_t tree_instances = 0;
    std::uint32_t beach_palms = 0;
    std::uint32_t grass_instances = 0;
    std::uint32_t grass_types_used = 0;
    std::uint32_t fallback_instances = 0;
    std::uint32_t card_instances = 0;
    std::uint32_t card_rect_fallbacks = 0;
    std::uint32_t tree_limit = 0;
    std::uint32_t grass_limit = 0;
    std::uint64_t table_hash = 0;
    std::uint64_t land_cover_hash = 0;
    std::uint64_t heightfield_hash = 0;
};

// The complete placement plan.
struct JcVegetationPlan {
    std::vector<JcVegetationInstance> trees;
    std::vector<JcVegetationInstance> grass;
    std::vector<JcVegetationCard> cards;
    std::vector<JcVegetationTypeCensus> census;
    std::vector<JcVegetationFallback> fallbacks;
    JcVegetationStats stats;
    // Inputs (tables/map/heightfield) are decoded; the scatter and cards are
    // native approximations of the original runtime system.
    JCProvenance inputs_provenance = JCProvenance::decoded;
    JCProvenance placement_provenance = JCProvenance::native;
    std::uint64_t hash = 0;
};

// One distance-based visibility rule (native LOD policy). The tree and grass
// radii are the documented placement radii; nothing finer is decoded.
struct JcVegetationLodRule {
    std::string_view kind;
    float begin_m = 0.0f;
    float end_m = 0.0f;
    bool fade = true;
    JCProvenance provenance = JCProvenance::native;
    std::string_view note;
};

// The complete LOD rule list (tree, grass, card).
std::span<const JcVegetationLodRule> jc_vegetation_lod_rules() noexcept;

// One hard-negative fallback alias. The MISSING fact is decoded (the archive
// census has no `.lod` under that stem); the chosen stand-in is native.
struct JcVegetationFallbackAlias {
    std::string_view missing;
    std::string_view preferred; // nearest authored type in the same category
    std::string_view secondary; // used when the set has no preferred row
    std::string_view reason;
};

// The five shipped hard negatives (docs section 5.8; jcause N10.57).
std::span<const JcVegetationFallbackAlias> jc_vegetation_fallback_aliases() noexcept;

// The native set selection: the beach band takes set_0, then the land-cover
// classes choose set_1 (cyan/jungle) or set_3 (yellow/mixed), with the green
// channel breaking unmatched colours. Returns nullptr when the named set is
// absent (a labelled skip, never a fabricated set).
const JcVegetationSetRecord *jc_vegetation_select_set(const JcVegetationTable &table,
                                                      float above_sea, std::uint8_t r,
                                                      std::uint8_t g, std::uint8_t b) noexcept;

// Builds the deterministic placement plan:
// - trees: nearest-first 7 m cells inside the radius, set/density/slope ruled,
//   weighted type draw, jitter, scale/yaw draws, fallback aliasing;
// - grass: 4 m cells inside 120 m, per-set grass rows, cross-quad cards;
// - cards: two crossed quads per tree point from the type's TreePoint rect;
// - fallback list, census and the canonical plan hash.
// Inputs: the parsed table (decoded XML), the land-cover level 0 (decoded) and
// the parsed heightfield (decoded); every application rule is native.
// Errors (invalid_argument/malformed): an empty table, a bad land-cover span,
// a heightfield that is not 512^2 samples, or invalid options.
JCResult<JcVegetationPlan> jc_plan_vegetation(const JcVegetationTable &table,
                                              const JcVegetationLandCover &land_cover,
                                              const TerrainHeightfield &heightfield,
                                              const JcVegetationOptions &options = {});

// FNV-1a 64 over the canonical plan encoding (options, inputs, instances in
// order, cards, census, fallbacks): deterministic, changes with any instance.
std::uint64_t jc_vegetation_plan_hash(const JcVegetationPlan &plan) noexcept;

} // namespace just_godot
