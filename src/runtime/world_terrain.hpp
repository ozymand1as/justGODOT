#pragma once

#include "archive/archive_reader.hpp"
#include "assets/terrain_chunk_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"
#include "mission/mission_world_map.hpp"
#include "physics/terrain_collision.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// W1.3 (docs/playability-plan.md): the terrain world loader — the pure data
// layer that turns the decoded GlobalHeights heightfield into the one
// deterministic terrain plan the session, the physics world and the Godot
// scene all consume: the byte-quantized collision heightfield (decision D1,
// src/physics/terrain_collision.hpp), the parsed heightfield copy the player
// capsule controller samples for ground support (W4.3, D1 byte path), the
// drawn-patch request (the u16 drawn path, materialized by JCTerrainBridge
// on the Godot side), the GlobalTerrainData chunk enumeration for a terrain
// rect and the water level.
//
// Layering: pure C++ — no Godot, no Jolt, no wall clock, no hidden state.
// The collision pipeline is the labelled step-4 layer (terrain_collision.hpp:
// analytic heights -> 2x resample to 32 m nodes -> byte quantization ->
// section 1007 placement); this module adds the archive resolution, the
// rect->chunk enumeration, the drawn-patch request and the canonical hash.
// The GlobalTerrainData chunk DECODE (DXT1 base + DXT5 normal + material
// descriptors) is W2.2 — this step only enumerates which chunks a rect
// intersects (indices + world spans), never reads or decodes their pixels.
//
// Determinism: identical heightfield bytes + identical plan description ->
// bit-identical plan (the collision layer is bit-exact per its header; the
// chunk enumeration and the canonical hash are fixed-order integer/float
// expressions). No wall clock, no hash-container iteration.
//
// Provenance: the heightfield grid and the chunk grid are decoded
// (docs/decoding-reference.md sections 5.1); the collision resolution is D1
// (byte heights — docs/handoff.md); the drawn path is u16 (M71/M72: the
// drawn overlay is u16, authored placements are u16-fitted and are never
// re-grounded); the water level is decoded (section 5.5: sea c6.y = 70);
// the rect->chunk enumeration is a native derivation over decoded inputs
// (the chunk grid and the terrain rect rule are both decoded; the
// intersection arithmetic is the labelled native rule of this module).
// ---------------------------------------------------------------------------

// The world water level in metres (docs/playability-plan.md W1.3/W2.4/W4.5;
// docs/decoding-reference.md section 5.5: sea c6.y = 70 world). One named
// constant, consumed by the terrain plan, the water render (W2.4) and the
// water locomotion (W4.3); never re-derived per consumer. Provenance:
// decoded.
inline constexpr float kJCTerrainWaterLevelMeters = 70.0f;

// The terrain body sentinel: the value JCGameSession::terrain_body() returns
// when the terrain plan is stored but no physics world was attached (no
// collision body exists). Distinct from every valid body handle (handles are
// body-pool indices).
inline constexpr std::uint32_t kJCTerrainNoBody = 0xFFFFFFFFu;

// --- rect -> chunk enumeration (W1.3; chunk decode is W2.2) -----------------

// One GlobalTerrainData chunk of the 64x64 grid (docs/decoding-reference.md
// section 5.1: 512 m chunks over the 32768 m island, index = row * 64 + col)
// intersecting a terrain rect. The world span is the chunk's closed 512 m
// cell [origin + col*512, origin + (col+1)*512] per axis.
struct TerrainWorldChunkRef {
    std::uint32_t index = 0; // jc_terrain_chunk_index(col, row)
    std::uint32_t col = 0;
    std::uint32_t row = 0;
    float min_world_x = 0.0f;
    float min_world_z = 0.0f;
    float max_world_x = 0.0f;
    float max_world_z = 0.0f;
};

// Enumerates the 64x64 GlobalTerrainData chunks intersecting a terrain rect,
// in ascending index order (row-major over the chunk grid). The rect's world
// span is the closed node span [origin + first*cell, origin + last*cell] per
// axis (the sample rectangle of mission_world_map already carries the
// reference's -1/+1 padding); a chunk intersects when its closed 512 m cell
// shares at least one point with that span (a boundary touch counts). An
// invalid rect yields an empty list. Pure; deterministic.
// Inputs: rect = the mission terrain rect; origin_x/origin_z + cell_size =
// the heightfield frame the rect samples index (the decoded island frame:
// (-16384, -16384) at 64 m).
// Provenance: the chunk grid, the 512 m size and the rect rule are decoded
// (section 5.1 + the W1.2 terrain_rect rule); the intersection arithmetic is
// native.
std::vector<TerrainWorldChunkRef> jc_terrain_rect_chunks(const MissionTerrainRect &rect,
                                                         float origin_x, float origin_z,
                                                         float cell_size) noexcept;

// --- the terrain world plan ---------------------------------------------------

// One build description. Contracts:
// - scene_origin is the scene anchor of the section 1007 terrain Jolt offset
//   (terrain_collision.hpp: jolt_offset = terrain.origin - scene_origin;
//   default {0,0,0} = the scene uses absolute terrain-data coordinates —
//   the labelled native convention of the collision layer). Non-finite
//   components are rejected by the collision build.
// - collision_slot / drawn_slot select the source slots whose scale models
//   scale the decoded u16 grid: collision defaults to Physics and drawn to
//   Drawn (both kDrawnU16 under rework M72 — the collision path quantizes to
//   the guest byte grid per D1 whatever the slot's u16 model; the drawn path
//   is the u16 drawn overlay, M71/M72).
// - rect scopes the drawn patch request and the chunk enumeration; an
//   invalid rect means the whole island (patch = the full grid, no chunks).
struct JCTerrainPlanDesc {
    std::array<float, 3> scene_origin{};
    TerrainSourceSlot collision_slot = TerrainSourceSlot::Physics;
    TerrainSourceSlot drawn_slot = TerrainSourceSlot::Drawn;
    MissionTerrainRect rect;
};

// The deterministic terrain world plan (W1.3). Value type: the session copies
// it; the Godot side reads the patch request and materializes the mesh.
struct TerrainWorldPlan {
    // --- heightfield summary (decoded grid) ---
    std::uint32_t record_id = 0;  // source archive record (0 when synthetic)
    std::uint32_t grid_width = 0; // samples per axis (perfect square)
    std::uint32_t grid_height = 0;
    float origin_x = 0.0f; // world position of sample (0,0)
    float origin_z = 0.0f;
    float cell_size = 0.0f;         // metres per sample
    std::uint64_t heights_hash = 0; // FNV-1a over the u16 samples, row-major

    // --- collision (decision D1: byte heights) ---
    // The full step-4 collision heightfield: byte grid, dequantized samples,
    // node layout, data-derived terrain origin, section 1007 jolt offset and
    // the measured max quantization error (terrain_collision.hpp).
    JCTerrainCollisionHeightfield collision;
    // FNV-1a over collision.bytes (the byte collision grid, row-major).
    std::uint64_t collision_byte_hash = 0;

    // --- capsule ground support (W4.3; decision D1 byte path) ---
    // A copy of the parsed heightfield the player capsule controller
    // (JCCapsuleCollisionWorld::set_terrain, W4.3 session wiring) samples
    // for player ground contact. The Physics slot's scale model is forced to
    // kGuestByte at build time: D1 makes terrain collision for physics
    // consumers BYTE heights (docs/handoff.md decision D1: "byte collision
    // heightfield + u16 drawn overlay"; player ground contact is part of
    // what D1 unblocks), and jc_terrain_sample_bilinear's kGuestByte path
    // is the decoded guest byte rule ("bilinear samples the byte grid",
    // docs/decoding-reference.md section 5.1). The Jolt body keeps the
    // 2x-resampled byte pipeline above; the two byte surfaces can differ by
    // up to one byte step per node (64 m-node bilinear sampling vs the 32 m
    // resample + floor quantization) — both are byte-quantized and the
    // documented D1 error bound covers the difference (labelled native
    // wiring over the decoded models). NOT part of canonical_hash: the
    // field is derived from the same decoded samples heights_hash covers
    // and the slot selection is configuration, not content. Lifetime: the
    // session copies the plan and owns this field for as long as it lives;
    // a collision world borrowing it (set_terrain) must not outlive that
    // session. Sampling contract: jc_terrain_sample_bilinear samples only
    // the decoded 512x512 grid (262144 samples); plans built on smaller
    // synthetic grids carry the field but capsule ground sampling fails
    // there (the capsule has no terrain support; static boxes still
    // support it).
    std::optional<TerrainHeightfield> capsule_field;

    // --- drawn patch request (the u16 drawn path) ---
    // The patch JCTerrainBridge::build_patch_from_heightfield_bytes
    // materializes: sample-space corner + cells per side. Whole island when
    // the rect is invalid; the rect when valid. The mesh itself is built on
    // the Godot side from the same heightfield bytes (the plan never carries
    // vertex arrays — the pure layer stays allocation-bounded).
    std::uint32_t patch_origin_x = 0; // sample-space corner
    std::uint32_t patch_origin_z = 0;
    std::uint32_t patch_width = 0;  // cells per side (patch spans width+1 samples)
    std::uint32_t patch_height = 0; // cells per side
    TerrainSourceSlot drawn_slot = TerrainSourceSlot::Drawn;

    // --- rect + chunk enumeration (W2.2 consumes the chunk list) ---
    bool rect_valid = false;
    MissionTerrainRect rect;
    // Ascending index order; empty when the rect is invalid.
    std::vector<TerrainWorldChunkRef> chunks;

    // --- water ---
    float water_level = kJCTerrainWaterLevelMeters;

    // --- identity ---
    // Canonical FNV-1a 64 hash over the whole plan in a fixed field order
    // (no map iteration): identical inputs -> identical hash. Covers the
    // heightfield hash, the collision layout + byte hash, the patch request,
    // the rect, every chunk ref and the water level.
    std::uint64_t canonical_hash = 0;
};

// Builds the terrain world plan from one parsed heightfield. Pure;
// deterministic; the collision stage is the bit-exact step-4 layer.
// Inputs: field = a parsed heightfield (any perfect-square grid >= 2x2; the
// decoded island is 512x512 at 64 m); desc = the build description.
// Outputs: JCResult with the plan (hash computed over every field).
// Errors (malformed): samples empty or not a perfect square (forwarded from
// the collision build). (invalid_argument): a non-finite scene_origin or
// field frame (forwarded).
// Provenance: see the module header.
JCResult<TerrainWorldPlan> jc_build_terrain_plan(const TerrainHeightfield &field,
                                                 const JCTerrainPlanDesc &desc);

// Resolves the GlobalHeights record (kTerrainGlobalHeightsRecordId) from an
// open archive, parses it and builds the plan. The reader is borrowed and
// must outlive the call; the payload is read once and released with the
// plan. Errors: (out_of_range) when the record is absent (the reason names
// the record id — never fabricated); forwarded parse/collision errors
// (malformed/invalid_argument) otherwise. Pure of clock and hidden state.
// Provenance: decoded (the record identity is the canonical selector).
JCResult<TerrainWorldPlan> jc_build_terrain_plan_from_archive(const ArchiveReader &reader,
                                                              const JCTerrainPlanDesc &desc);

} // namespace just_godot
