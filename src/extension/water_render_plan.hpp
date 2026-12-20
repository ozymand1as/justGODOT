#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// W2.4 water rendering plan — pure plan layer (no Godot types, no I/O, no
// wall clock). The Godot-side ShaderMaterial builder lives in
// extension/material_builder.hpp (build_water_material / water_render_report);
// this file is the pure half, unit-tested without a running engine
// (tests/cpp/test_water_render_plan.cpp).
//
// Evidence: docs/decoding-reference.md section 5.5 (water):
//  - the grid constant c6 = (tile_x, 70, tile_z, 32): water level 70 m and
//    32 m tiles (decoded); world = (v0.x*32+c6.x, 70, v0.y*32+c6.z).
//  - the captured grid: 28 strips (13 x 572 + 15 x 44 primitives), 7,136
//    real triangles / 8,096 with degenerates, 4,132 vertices, 21,408
//    indices; primitive_count = 2N^2 - 6 for N = 17 or 5; the high table
//    selects N=17 within 112 m else N=5.
//  - the general clipmap: levels 5..12 (32..4096 m), 8x8 cells per level,
//    window floor(eye/size)-4 .. +3, origin grid_index*size; the sea mask
//    keeps cells with centre or any corner below 70 m; fully owned coarse
//    cells drop; recentre on 32 m eye crossings; reserve 512 tiles x 289
//    vertices, 786,432 indices; frame-4230 builds 406 tiles / 26,432 real
//    triangles, the default start is 375 tiles / 31,200.
//  - t3: record 2815089603, 128^2 A8R8G8B8 one mip, sampled world.xz*0.1,
//    mirror-U/clamp-V. out.rgb = t1*t3 + 2*v0; the frame-4230 verdict is
//    t1 = 0 at draw, so the water is exactly 2*v0. Planar reflection
//    exists but is default off and measured worse.
//  - the water level in the A1M1 scene is -4.217 because the source origin
//    Y is 74.217 (scene-local; the global sea level stays 70).
//
// Provenance discipline (docs/implementation-plan.md 1.3): the captured
// grid counts, the clipmap rule, the primitive formula, the texture record
// and the reflection verdict are DECODED (capture evidence / guest verdict).
// The strip -> grid layout of the captured patch is NOT decoded (it is an
// A/B capture): the scene coverage below is a labelled NATIVE reconstruction
// (a fixed plane over the island + an ocean margin; the clipmap remains the
// original runtime rule, deferred). Shore foam: section 5.5 states no
// decoded foam rule (foam appears only in the native `auto` composition), so
// foam is DEFERRED with a documented seam — never fabricated. A native value
// is never promoted to decoded.
// ---------------------------------------------------------------------------

namespace just_godot {

// The decoded water t3 detail record (section 5.5): 128^2 A8R8G8B8, one mip.
inline constexpr std::uint32_t kJcWaterDetailRecordId = 2815089603u;

// The decoded water grid constants (section 5.5): 32 m tiles. The water
// LEVEL is single-sourced in runtime/world_terrain.hpp
// (kJCTerrainWaterLevelMeters = 70, decoded §5.5 sea c6.y) — never
// re-derived here.
inline constexpr float kJcWaterTileSizeMeters = 32.0f;

// One tile of the water surface geometry plan (all fields decoded capture /
// clipmap evidence unless the note says otherwise).
struct JcWaterGeometryPlan {
    // --- decoded grid constants (§5.5) ---
    float water_level_m = 0.0f;        // sea c6.y = 70 (decoded; single-sourced
                                       // from kJCTerrainWaterLevelMeters)
    float tile_size_m = 0.0f;          // c6.z = 32 (decoded)
    std::int32_t strip_count = 0;      // 28 captured strips (decoded)
    std::int32_t high_strip_count = 0; // 13 strips at N=17 (decoded)
    std::int32_t low_strip_count = 0;  // 15 strips at N=5 (decoded)
    std::int32_t high_grid_n = 0;      // N=17 within 112 m (decoded)
    std::int32_t low_grid_n = 0;       // N=5 beyond 112 m (decoded)
    std::int32_t high_proximity_m = 0; // the 112 m high-table threshold (decoded)
    std::int32_t high_primitives = 0;  // 2*17^2-6 = 572 (decoded formula)
    std::int32_t low_primitives = 0;   // 2*5^2-6 = 44 (decoded formula)
    // --- decoded captured-grid census (§5.5; the frame-4230 A/B patch) ---
    std::int32_t captured_real_triangles = 0;             // 7,136
    std::int32_t captured_triangles_with_degenerates = 0; // 8,096
    std::int32_t captured_vertices = 0;                   // 4,132
    std::int32_t captured_indices = 0;                    // 21,408
    // --- decoded clipmap rule (§5.5; the original runtime rule) ---
    std::int32_t clipmap_level_min = 0;         // level 5 (32 m)
    std::int32_t clipmap_level_max = 0;         // level 12 (4096 m)
    std::int32_t clipmap_cells_per_axis = 0;    // 8x8 cells per level
    std::int32_t clipmap_window_min = 0;        // floor(eye/size)-4
    std::int32_t clipmap_window_max = 0;        // +3
    std::int32_t recentre_step_m = 0;           // 32 m eye crossing
    std::int32_t reserve_tiles = 0;             // 512
    std::int32_t reserve_vertices_per_tile = 0; // 289
    std::int32_t reserve_indices = 0;           // 786,432
    std::int32_t frame4230_tiles = 0;           // 406
    std::int32_t frame4230_real_triangles = 0;  // 26,432
    std::int32_t default_start_tiles = 0;       // 375
    std::int32_t default_start_triangles = 0;   // 31,200
    // --- provenance ---
    // decoded: every field above is captured/clipmap evidence (section 5.5).
    // The strip -> grid layout of the captured patch is NOT decoded (an A/B
    // capture); reconstructing it is native (see the scene coverage below).
    JCProvenance capture_provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// The native scene coverage rule (W2.4): the simplest correct water surface
// for the scene — ONE fixed plane at the decoded water level covering the
// island extent plus an ocean margin. The original runtime rule is the
// clipmap above (deferred runtime geometry, P2); a single quad is the
// cheapest surface that covers every sea view the default camera far
// reaches. Extent: the 32768 m island (§5.1) plus 2 x 4096 m of ocean
// margin (4096 m is the coarsest clipmap level, §5.5 levels 5..12), so the
// plane spans 40960 m per axis centred on the world origin. NATIVE.
struct JcWaterSceneCoverage {
    float level_m = 0.0f;         // the decoded water level (70)
    float extent_m = 0.0f;        // 40960 (island + 2 x 4096 margin)
    float island_extent_m = 0.0f; // 32768 (§5.1)
    float ocean_margin_m = 0.0f;  // 4096 (the coarsest clipmap level)
    std::string_view rule = {};   // the coverage rule text
    JCProvenance provenance = JCProvenance::native;
};

// The decoded t3 texture plan (section 5.5).
struct JcWaterTexturePlan {
    std::uint32_t record_id = 0;      // 2815089603 (decoded)
    std::uint32_t width = 0;          // 128 (decoded)
    std::uint32_t height = 0;         // 128 (decoded)
    std::uint32_t mip_count = 0;      // one mip (decoded)
    std::string_view format = {};     // "A8R8G8B8" (decoded)
    float uv_scale = 0.0f;            // oT0 = world.xz*0.1 (decoded)
    std::string_view addressing = {}; // mirror-U/clamp-V (decoded)
    std::string_view note = {};       // the shader's clamp-both-axes approximation
    JCProvenance provenance = JCProvenance::decoded;
};

// The decoded jc_water.gdshader constants the builder sets (section 5.5;
// the gdshader defaults already carry c8/c9 — the plan pins them so a value
// change is a deliberate edit, the terrain-plan rule). The fresnel scale
// 1.1 / bias -0.1 (§5.5 oD0.rgb) live in the shader itself (no uniforms);
// they are noted, not set.
struct JcWaterShaderConstants {
    std::array<float, 3> c8 = {};    // §5.5 fresnel bias vector (decoded)
    std::array<float, 3> c9 = {};    // §5.5 fresnel tint (decoded)
    float reflection_enabled = 0.0f; // §5.5 verdict: default off (decoded)
    JCProvenance provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// The water geometry plan (static; deterministic).
const JcWaterGeometryPlan &jc_water_geometry_plan() noexcept;

// The native scene coverage rule (static; deterministic).
const JcWaterSceneCoverage &jc_water_scene_coverage() noexcept;

// The decoded t3 texture plan (static; deterministic).
const JcWaterTexturePlan &jc_water_texture_plan() noexcept;

// The decoded jc_water shader constants (static; deterministic).
const JcWaterShaderConstants &jc_water_shader_constants() noexcept;

// --- t3 level-0 resolution ---------------------------------------------------

// One decoded level-0 of the water t3 record (section 5.5): tightly packed
// top-down RGBA8 plus the container label that produced it ("dds" or
// "raw_a8r8g8b8") and the level dimensions.
struct JcWaterDetailLevel0 {
    std::vector<std::uint8_t> rgba;
    std::string_view container = {};
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Decodes level 0 of the water t3 record (record 2815089603, section 5.5)
// from the record bytes, trying in order:
//  (a) a DDS container ("DDS " magic; jc_decode_dds — the level-0 extent is
//      the decoder's; the section documents 128^2 A8R8G8B8 one mip);
//  (b) raw 128^2 A8R8G8B8 (the section 4.1 memory order B,G,R,A swizzled
//      to the decoder's RGBA output — the same rule jc_decode_dds applies;
//      the level is the documented 128^2).
// The container label says which path produced the bytes (the corpus census
// reports it). Errors: malformed (no DDS magic and fewer than 128^2*4
// bytes, or a DDS decode failure — forwarded). Pure; no I/O; no Godot.
JCResult<JcWaterDetailLevel0> jc_water_detail_level0(std::span<const std::uint8_t> record_bytes);

// Canonical FNV-1a hash over the whole water render plan (geometry + scene
// coverage + texture + shader constants, in canonical field order):
// deterministic for the same bytes, changes with any intentional edit (the
// tests pin the value as a change detector). Additive: it never enters the
// W2.2 terrain plan hash.
std::uint64_t jc_water_render_plan_hash() noexcept;

} // namespace just_godot
