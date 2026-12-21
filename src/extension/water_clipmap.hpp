#pragma once

#include "core/provenance.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// W14.12 (C1) water clipmap geometry plan — pure half (no Godot types, no I/O,
// no wall clock). The caller supplies the sea mask as a predicate over world
// XZ; this file owns the decoded clipmap rule, the deterministic tile order,
// the serpentine strip layout and the canonical hashes.
//
// Evidence: docs/decoding-reference.md section 5.5 (water):
//  - levels 5..12 (size 2^level = 32..4096 m), 8x8 cells per level, window
//    floor(eye/size)-4 .. +3, cell origin grid_index*size;
//  - a coarser cell is dropped only when it is fully inside a finer level's
//    footprint (partially covered boundary cells survive);
//  - the sea mask keeps a cell when its centre or any inset corner is over
//    water; the caller's predicate decides "over water";
//  - the High table selects N=17 within 112 m of the eye (3D distance to the
//    cell centre, with dy = sea level - eye.y) and N=5 beyond;
//  - primitive_count = 2N^2-6 for one serpentine strip, i.e. 2N^2-4
//    indices, 2(N-1)^2 real triangles and 4(N-2) degenerate row-join
//    triangles; the captured census is 28 strips (13x572 + 15x44), 7,136 real
//    triangles / 8,096 with degenerates, 4,132 vertices, 21,408 indices;
//  - recentre on 32 m eye crossings; reserve 512 tiles x 289 vertices and
//    786,432 indices (8 levels x 8x8 cells);
//  - frame-4230 camera builds 406 tiles / 26,432 real triangles; the default
//    A1M1 start builds 375 / 31,200.
//
// The tile-selection rule, the strip formula and the two camera counts are
// DECODED capture evidence. The strip layout below (quad bands joined by two
// degenerate indices) is the reconstruction that reproduces the decoded
// primitive formula exactly; the captured strip's raw index bytes are not
// retained. A native value is never promoted to decoded.
// ---------------------------------------------------------------------------

namespace just_godot {

// The decoded clipmap constants (section 5.5; cross-checked against
// jc_water_geometry_plan() by the unit tests).
inline constexpr std::int32_t kJcWaterClipmapFinestLevel = 5;
inline constexpr std::int32_t kJcWaterClipmapCoarsestLevel = 12;
inline constexpr std::int32_t kJcWaterClipmapCellsPerAxis = 8;
inline constexpr std::int32_t kJcWaterClipmapWindowMin = -4;
inline constexpr std::int32_t kJcWaterClipmapWindowMax = 3;
inline constexpr float kJcWaterClipmapHighDetailDistanceM = 112.0f;
inline constexpr std::int32_t kJcWaterClipmapHighGridN = 17;
inline constexpr std::int32_t kJcWaterClipmapLowGridN = 5;
inline constexpr float kJcWaterClipmapRecentreStepM = 32.0f;
inline constexpr std::int32_t kJcWaterClipmapReserveTiles =
    (kJcWaterClipmapCoarsestLevel - kJcWaterClipmapFinestLevel + 1) * kJcWaterClipmapCellsPerAxis *
    kJcWaterClipmapCellsPerAxis; // 512
inline constexpr std::int32_t kJcWaterClipmapReserveVerticesPerTile =
    kJcWaterClipmapHighGridN * kJcWaterClipmapHighGridN; // 289
inline constexpr std::int32_t kJcWaterClipmapReserveIndices =
    kJcWaterClipmapReserveTiles * 6 * (kJcWaterClipmapHighGridN - 1) *
    (kJcWaterClipmapHighGridN - 1); // 786,432

// One eye position in world metres.
struct JcWaterClipmapEye {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// The mask predicate: true when the world XZ point is over water. It receives
// world coordinates (never a recentred frame); the caller applies its own
// heightfield comparison.
using JcWaterMask = std::function<bool(float world_x, float world_z)>;

// One selected clipmap cell (deterministic order: level ascending, then
// origin Z, then origin X).
struct JcWaterClipmapTile {
    std::int32_t level = 0; // 5..12
    float origin_x = 0.0f;  // grid_index * size
    float origin_z = 0.0f;
    float size = 0.0f;                 // 2^level
    std::int32_t grid_n = 0;           // 17 near, 5 far
    std::int32_t real_triangles = 0;   // 2*(N-1)^2
    std::int32_t strip_primitives = 0; // 2N^2-6 (decoded formula)
};

// The deterministic clipmap plan for one eye.
struct JcWaterClipmapPlan {
    JcWaterClipmapEye eye{};
    float sea_level_world = 0.0f;
    float scene_origin_y = 0.0f;
    // The 32 m recentre anchor: floor(eye/32) per axis.
    std::int32_t anchor_x = 0;
    std::int32_t anchor_z = 0;
    std::vector<JcWaterClipmapTile> tiles;
    std::int32_t high_tiles = 0;
    std::int32_t low_tiles = 0;
    std::int32_t real_triangles = 0;
    std::int32_t strip_primitives = 0;
    // Canonical FNV-1a over every field above in fixed order.
    std::uint64_t hash = 0;
    JCProvenance provenance = JCProvenance::decoded;
    std::string_view note = {};
};

// Selects the clipmap cells for one eye (section 5.5 rule):
//  - for each level 5..12, the 8x8 window floor(eye/size)-4..+3;
//  - drop a cell fully inside a finer level's window;
//  - keep a cell when the mask accepts its centre or any corner (inset
//    min(size*0.01, 0.25));
//  - N=17 when the 3D eye-to-centre distance (dy = sea_level - eye.y) is at
//    most 112 m, else N=5.
// `is_water` evaluates in world XZ; an empty mask selects every cell (open
// sea). Non-finite eye components yield an empty plan. Pure; deterministic.
// `scene_origin_y` is carried into the plan and hash only (the mask owner
// decides whether it shifts the heightfield comparison); it never changes the
// tile rule.
JcWaterClipmapPlan jc_water_clipmap_plan(const JcWaterClipmapEye &eye, float sea_level_world,
                                         float scene_origin_y, const JcWaterMask &is_water);

// One water-surface vertex in world metres. The Y is the sea level minus a
// sub-millimetre per-level drop (coarse-to-fine z-fighting bias).
struct JcWaterClipmapVertex {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// The built geometry: one triangle strip over every tile (tile order from the
// plan), N*N vertices per tile.
struct JcWaterClipmapMesh {
    std::vector<JcWaterClipmapVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::int32_t real_triangles = 0;
    std::int32_t strip_primitives = 0;
    std::uint64_t hash = 0;
};

// Builds the strip mesh for a plan. Per tile: quad bands serpentine (row r
// and r+1 traversed in the same direction, direction alternating per band);
// two degenerate indices join consecutive bands, four join consecutive tiles.
// This layout has exactly 2N^2-4 indices and 2N^2-6 primitives per tile, of
// which 2(N-1)^2 are real (the decoded formula). Pure; deterministic.
JcWaterClipmapMesh jc_water_clipmap_mesh(const JcWaterClipmapPlan &plan);

// The 32 m recentre anchor floor(eye/32) per axis (non-finite -> 0).
std::array<std::int32_t, 2> jc_water_clipmap_anchor(const JcWaterClipmapEye &eye) noexcept;

// True when the eye crossed the 32 m anchor cell since `anchor`.
bool jc_water_clipmap_needs_recentre(const JcWaterClipmapEye &eye,
                                     const std::array<std::int32_t, 2> &anchor) noexcept;

} // namespace just_godot
