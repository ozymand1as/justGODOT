#pragma once

#include "assets/terrain_reader.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// C++ -> Godot terrain bridge — M4.
//
// Turns one decoded GlobalHeights heightfield (jc_parse_global_heights ->
// TerrainHeightfield, pure C++) into a Godot terrain mesh whose triangles
// exactly match what collision will use. Design: docs/implementation-plan.md
// section 5.3 ("Geometry and collision triangles use the same diagonal and
// source") and docs/decoding-reference.md section 5.1.
//
// Layering (plan section 5.1, same as the mesh bridge): the heightfield reader
// stays pure and the bridge is the only place that creates Godot resources.
// The file has two halves:
//
// - A pure planning seam (namespace just_godot, no Godot types): one triangle
//   plan per patch — world-space vertex positions, the per-cell indices from
//   jc_terrain_patch_indices (the same call the collision path will make),
//   upward vertex normals and chunk-relative UVs. It is unit-tested without a
//   running engine (tests/cpp/test_terrain_bridge.cpp). The M8 Jolt collision
//   layer consumes the same plan; it is exposed, not hidden.
// - The Godot-facing JCTerrainBridge class: it validates the world-space
//   patch request, calls the seam, fills the vertex arrays and builds the
//   ArrayMesh plus the placeholder material and the plan dictionary.
//
// Triangle agreement (plan section 5.3): the plan's index list IS the output
// of jc_terrain_patch_indices — per cell the triangles (a,b,c) then (b,d,c),
// sharing the b-c diagonal (kTerrainPatchDiagonal). jc_terrain_cell_triangle
// picks a-b-c when fx+fz <= 1, else b-d-c, for a fractional point in the
// cell; the plan carries both triangles of every cell, so the drawn mesh and
// the collision shape read one identical triangle list. The plan is built
// with an explicit ArrayMesh surface, NOT ArrayTerrain: ArrayTerrain
// triangulates automatically and could split cells differently, breaking
// drawn/collision agreement by construction.
//
// Conventions:
// - World positions are metres, Y-up, no axis conversion. Vertex heights use
//   the selected source slot's scale model (default kDrawnU16:
//   sample * 1785/65535); the models keep their separate documented
//   constants and are never merged (docs section 5.1).
// - UVs are chunk-relative on the GlobalTerrainData 512 m chunk grid anchored
//   at the heightfield origin: (world - chunk_origin) / 512 per axis (docs
//   section 5.1), ready for the later chunk-texture step.
// - Patch boundaries reject, never wrap: a patch leaving the 512x512 grid or
//   a non-finite/out-of-node-span origin is an error, matching
//   jc_terrain_sample_bilinear and jc_terrain_cache_cell. The guest &511
//   toroidal wrap (jc_terrain_guest_getter) is a separate path and is never
//   merged into this one.
// - No ground textures or materials are invented here: GlobalTerrainData
//   chunk textures are a later step. The surface carries a basic placeholder
//   StandardMaterial3D with "native" provenance.
// ---------------------------------------------------------------------------

namespace just_godot {

// The per-cell triangle pair of a patch is (a,b,c) and (b,d,c) (docs section
// 5.1: "mesh indices per cell a,b,c and b,d,c"); both triangles contain the
// b-c edge, so b-c is the cell diagonal the drawn mesh and the collision
// shape share.
inline constexpr std::string_view kTerrainPatchDiagonal = "bc";

// GlobalTerrainData chunk size in metres: chunks are 512 m squares on a grid
// anchored at the heightfield origin, and per-chunk UV is
// (world - chunk_origin) / 512 (docs section 5.1). The plan's UVs use this
// chunk grid so the later texture step samples chunk textures directly.
inline constexpr float kTerrainChunkWorldSize = 512.0f;

// One planned terrain patch: the single triangle plan shared by the drawn
// ArrayMesh and the collision shape (plan section 5.3). Vertices are
// row-major, vertex_index = z*patch_width + x over the patch's sample grid;
// positions are world-space metres, Y-up, no axis conversion.
struct TerrainPatchPlan {
    // Patch extent in samples (patch_width/patch_height are >= 2).
    std::uint32_t origin_x = 0;
    std::uint32_t origin_z = 0;
    std::uint32_t patch_width = 0;
    std::uint32_t patch_height = 0;
    // World frame: position of sample (origin_x, origin_z) in metres and the
    // metres-per-sample cell size (copied from the field).
    float origin_world_x = 0.0f;
    float origin_world_z = 0.0f;
    float cell_size = 0.0f;
    // Source selection: the slot the heights were scaled through and the
    // scale model that slot holds (field.sources.model(slot)).
    TerrainSourceSlot slot = TerrainSourceSlot::Drawn;
    TerrainHeightModel model = TerrainHeightModel::kDrawnU16;
    // Geometry: parallel per-vertex arrays plus the index list.
    std::vector<std::array<float, 3>> positions; // world-space Y-up metres
    std::vector<std::array<float, 3>> normals;   // upward, unit-length vertex normals
    std::vector<std::array<float, 2>> uvs;       // chunk-relative UVs in [0,1)
    std::vector<std::uint32_t> indices;          // jc_terrain_patch_indices output
    std::uint32_t vertex_count = 0;
    std::uint32_t triangle_count = 0;
    std::uint32_t index_count = 0;
    // Provenance: the grid itself is decoded; the scale model carries its own
    // label (jc_terrain_height_model_provenance).
    JCProvenance grid_provenance = JCProvenance::unknown;
    JCProvenance scale_provenance = JCProvenance::unknown;
};

// Plans one terrain patch of the 512x512 grid. Pure: inspects the decoded
// field only, creates nothing, and is deterministic (identical input yields
// identical bytes). Heights are scaled through the slot's model
// (jc_terrain_scale_sample); indices are exactly jc_terrain_patch_indices'
// output, so the plan is the shared drawn/collision triangle list. Normals
// are area-weighted face normals oriented upward (the decoded index order
// winds each triangle clockwise seen from above in a right-handed Y-up
// system; a heightfield graph has one upward normal per face). UVs are
// chunk-relative on the 512 m GlobalTerrainData grid anchored at the field
// origin.
// Inputs: field = a parsed heightfield; origin/size = the patch corner and
// extent in samples (same units as jc_terrain_patch_indices); slot = the
// source slot whose scale model scales the heights.
// Outputs: JCResult with the plan.
// Errors (malformed): field.samples is not exactly 262,144 entries.
// (invalid_argument): a non-finite field origin/cell size, a cell size that
// is not positive, or a patch extent jc_terrain_patch_indices rejects
// (smaller than 2x2 samples, or leaving the 512x512 grid).
// Provenance: the grid is decoded; the scale model carries its own label.
JCResult<TerrainPatchPlan> jc_terrain_plan_patch(const TerrainHeightfield &field,
                                                 std::uint32_t origin_x, std::uint32_t origin_z,
                                                 std::uint32_t patch_width,
                                                 std::uint32_t patch_height,
                                                 TerrainSourceSlot slot);

} // namespace just_godot

namespace godot {

// Godot-facing terrain bridge: turns raw GlobalHeights bytes into an
// ArrayMesh plus its triangle plan. Stateless; the method is static and
// returns structured results instead of crashing or printing.
class JCTerrainBridge : public RefCounted {
    GDCLASS(JCTerrainBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Builds one terrain patch mesh from one complete GlobalHeights entry.
    // bytes: the full record payload as jc_parse_global_heights accepts it
    // (524,288 bytes); origin_x/origin_z: the patch corner in world metres —
    // it must be finite, land exactly on the cell_size sample grid and lie
    // inside the heightfield node span (off-grid or out-of-span origins are
    // rejected, never wrapped); size: cells per side the patch spans (>= 1,
    // so the patch covers (size+1)^2 samples, (size+1)^2 vertices and
    // size*size*2 triangles); source_slot_name: one of "drawn", "ground",
    // "physics", "planner" or "cache" (default "drawn"), selecting which
    // independent scale model scales the heights.
    // Returns a Dictionary:
    //   "mesh":                 ArrayMesh (one surface, explicit per-cell
    //                           triangles), or null when the request failed;
    //   "plan":                 Dictionary with vertex_count, normal_count,
    //                           triangle_count, index_count, the sample-space
    //                           origin/extent, the world frame, source_slot,
    //                           height_model, diagonal ("bc") and the
    //                           grid/scale provenance labels; empty on error;
    //   "disposition":          "ok" or "error";
    //   "material_provenance":  "native" when a mesh was built (the surface
    //                           carries a basic placeholder material), "" on
    //                           error;
    //   "error":                empty Dictionary on success, otherwise
    //                           {code, source, offset, reason, formatted}.
    // On any failure the mesh is null and the error Dictionary explains the
    // failure; the call never crashes and never writes engine state.
    static Dictionary build_patch_from_heightfield_bytes(const PackedByteArray &bytes,
                                                         float origin_x, float origin_z,
                                                         int64_t size, String source_slot_name);
};

} // namespace godot
