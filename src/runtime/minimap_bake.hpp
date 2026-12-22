#pragma once

#include "assets/rds_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"
#include "runtime/hud_plan.hpp"
#include "runtime/minimap_plan.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Minimap world-data bake (docs/known-gaps-plan.md C5 `minimap.tile_bake`).
//
// The guest minimap base is an 8x8 grid of 512^2 render-target tiles (one per
// 4096 m cell) whose bake is undecodable (M79 behind [0xd4d3d8], no M80 trace)
// -- never fabricated here. This module is the labelled world-data bake: what
// the guest bake effectively renders, drawn into the decoded 512-texel grid
// (origin -16384, span 32768 m, 64 m per texel; decoding-reference 6.1):
//
//  - terrain height + slope shading from the assembled heightfield,
//  - water from the caller's coverage or the decoded water level,
//  - roads from the decoded `.rds` spline graph,
//  - building footprints from the assembled instance transforms.
//
// Provenance per layer (plan section 1.3 vocabulary):
//  - terrain: the heightfield samples are decoded (GlobalHeights); the
//    10-stop colour ramp is the native oracle-fitted equivalent
//    (decoding-reference 6.4) and the slope shade is a native rule over the
//    decoded gradient.
//  - water: the water level (70 m) is decoded (decoding-reference 5.5); a
//    caller coverage grid is carried verbatim; the height-band coverage rule
//    and the water tint are native.
//  - roads: the `.rds` splines are decoded (section 2.9); the stroke width,
//    colour and alpha are native (the existing road raster rule).
//  - footprints: the instance transforms are decoded `.blo` records; the
//    footprint rectangle rule (caller-supplied half extents, optional yaw) is
//    native -- a mesh bound is not in the plan.
//
// Determinism: identical inputs -> bit-identical RGBA and identical canonical
// hash (FNV-1a over a fixed field order; no wall clock, no hash-container
// iteration, no floating-point reduction order changes). The per-layer texel
// hash is finalized row-major over a visited mask, so it is independent of
// the order in which strokes touched a texel.
// ---------------------------------------------------------------------------

// One building footprint assembled from an instance transform: a yaw-rotated
// axis-aligned rectangle in the world XZ plane. `half_x`/`half_z` are the
// rectangle's half extents in metres before the yaw rotation.
struct JcMinimapFootprint {
    double x = 0.0;
    double z = 0.0;
    double half_x = 0.0;
    double half_z = 0.0;
    double rotation_rad = 0.0;
};

// Optional water coverage sampled over the map grid: one byte per sample
// (0 = land, 255 = full water). The grid maps its full extent onto
// [origin_x, origin_x + span_x] x [origin_z, origin_z + span_z]; texel centres
// are sampled bilinearly. An empty sample span means "derive coverage from the
// heightfield and the decoded water level".
struct JcMinimapWaterCoverage {
    std::span<const std::uint8_t> samples;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double origin_x = -16384.0;
    double origin_z = -16384.0;
    double span_x = 32768.0;
    double span_z = 32768.0;
};

// The world window the bake raster covers. The default is the decoded PDA
// grid (origin -16384, span 32768 m, 512 texels, 64 m per texel; decoding-
// reference 6.1). The guest minimap base is 512^2 render-target tiles, one per
// 4096 m cell (decoding-reference 6.2), i.e. 8 m per texel, so a caller that
// wants the guest detail passes the camera tile window at that resolution.
struct JcMinimapBakeWindow {
    double origin_x = -16384.0;
    double origin_z = -16384.0;
    double span_x = 32768.0;
    double span_z = 32768.0;
    std::uint32_t texels = 512;
};

// Everything one bake consumes. Every source is optional: absent sources leave
// their layer out (the layer row is still reported with zero coverage), never
// fabricated.
struct JcMinimapBakeInput {
    // The assembled heightfield (decoded GlobalHeights grid). Null when the
    // bake has no terrain source.
    const TerrainHeightfield *heightfield = nullptr;
    // Height scale model applied to the u16 samples. The production drawn
    // path is the default; the guest byte model is A/B research only.
    TerrainHeightModel height_model = TerrainHeightModel::kDrawnU16;
    // Decoded `.rds` splines (jun<island>.rds). The stroke uses the control
    // points as a straight polyline (decoding-reference section 2.9).
    std::span<const RdsSpline> roads;
    JcMinimapWaterCoverage water;
    std::span<const JcMinimapFootprint> footprints;
    // Decoded sea level (decoding-reference 5.5: sea c6.y = 70 world).
    double water_level_m = 70.0;
    // World window of the raster (defaults to the decoded PDA grid).
    JcMinimapBakeWindow window;
};

// Stable layer identity, bottom to top.
enum class JcMinimapBakeLayer : std::uint8_t {
    terrain = 0,
    water = 1,
    roads = 2,
    footprints = 3,
    count = 4,
};

const char *jc_minimap_bake_layer_name(JcMinimapBakeLayer layer) noexcept;

// One layer's provenance and determinism record.
struct JcMinimapBakeLayerReport {
    JcMinimapBakeLayer layer = JcMinimapBakeLayer::terrain;
    std::string name;
    // Provenance of the rendered layer as a whole: the render is a native
    // rule over decoded inputs, so every layer is `native`; `source` names the
    // decoded input and `evidence` states the split explicitly.
    JcHudProvenance provenance = JcHudProvenance::native;
    std::string source;
    std::string evidence;
    std::size_t covered_texels = 0;
    // FNV-1a over (texel index, final RGBA) for every covered texel, row-major.
    std::uint64_t texel_hash = 0;
};

// One baked map: the RGBA image on the decoded grid plus the layer records.
struct JcMinimapBake {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // World window of the raster (the input window; echoed for the caller).
    double origin_x = 0.0;
    double origin_z = 0.0;
    double span_x = 0.0;
    double span_z = 0.0;
    std::vector<std::uint8_t> rgba;               // width * height * 4, row-major
    std::vector<JcMinimapBakeLayerReport> layers; // enum order, 4 rows
    std::uint64_t hash = 0;
};

// The camera-relative tile window in decoded texels. The guest bakes 8x8
// tiles of 512^2 per 4096 m cell; one guest tile is 64 decoded texels
// (4096 m / 64 m). The window is centred on the camera's tile and clamped to
// the 512-texel grid. tiles_x/tiles_y are clamped to [1, 8]. A non-finite
// camera position yields the full grid. Provenance: the tile size and the
// 8x8 count are decoded (8x8 of 4096 m); the centring/clamping rule is native.
struct JcMinimapTileWindow {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t w = 512;
    std::int32_t h = 512;
};

// Decoded texels per guest tile: 4096 m / 64 m.
inline constexpr std::int32_t kJcMinimapTileTexels = 64;
// Decoded guest tile grid per axis (8x8 tiles of 4096 m over 32768 m).
inline constexpr std::uint32_t kJcMinimapTileCount = 8;

JcMinimapTileWindow jc_minimap_tile_window(double camera_x, double camera_z,
                                           std::uint32_t tiles_x = kJcMinimapTileCount,
                                           std::uint32_t tiles_y = kJcMinimapTileCount) noexcept;

// Bakes the world data into the decoded grid. Errors: (malformed) when the
// heightfield is not the decoded 512x512 grid or the water coverage grid is
// inconsistent (zero extent with samples, or sample count != width*height);
// (invalid_argument) for a non-finite water level, footprint or coverage
// extent. A bake with no source at all is valid: the ocean base only.
JCResult<JcMinimapBake> jc_bake_minimap(const JcMinimapBakeInput &input);

// Canonical FNV-1a over (width, height, every RGBA byte, every layer row).
std::uint64_t jc_minimap_bake_hash(const JcMinimapBake &bake) noexcept;

// FNV-1a over the window rect and the RGBA bytes inside it (row-major). The
// window is clamped to the bake; an empty intersection hashes just the rect.
std::uint64_t jc_minimap_window_hash(const JcMinimapBake &bake,
                                     const JcMinimapTileWindow &window) noexcept;

} // namespace just_godot
