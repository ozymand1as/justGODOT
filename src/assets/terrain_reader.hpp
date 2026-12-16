#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// GlobalHeights heightfield reader — M4.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. The parser
// consumes one complete GlobalHeights.raw payload as a byte span and returns
// immutable typed data; the world loader (a later layer) locates the record
// through jc_archive and applies the source selector per subsystem.
//
// Format evidence: docs/decoding-reference.md section 5.1 (Global heightfield
// and terrain textures). Repository layout: docs/implementation-plan.md
// section 3.2 (assets/terrain_reader), section 5.3 (terrain: independent
// source selectors, kDrawnU16 production default, kGuestByte A/B-only),
// section 10 (byte tests plus the optional corpus), section 13 (contracts,
// one-term-per-thing, raw fields preserved) and milestone M4.
//
// Conventions:
// - GlobalHeights.raw is archive record kTerrainGlobalHeightsRecordId
//   (672811098 in the shipped build): 512×512 little-endian u16, 524,288
//   bytes, world origin (-16384, -16384), 64 m cells, row-major
//   samples[z*512+x]. Every integer read goes through explicit LE assembly;
//   the host byte order is never assumed.
// - The u16 grid is preserved losslessly. Scale models are SEPARATE named
//   configurations (kDrawnU16, kReworkU16, kGuestByte) and are never merged
//   into one subsystem-wide constant: plan section 5.3 forbids switching a
//   single subsystem to byte heights and calling it fidelity. The rework
//   production alternative sample/256*7.0 stays its own config value.
// - Source slots drawn, ground, physics, planner and cache are independent
//   (rework M72) and all default to kDrawnU16. kGuestByte is unwired by
//   default and available only for A/B research; its usage is labelled
//   native, while kDrawnU16 is the production (decoded) path.
// - Authored spawn/objective/proxy `.blo` positions fit u16 better than byte
//   (authored-u16 median -0.452 m vs authored-byte +2.477 m, n=17), so
//   shipped authored Y is u16-fitted. That evidence is why the selector
//   default stays kDrawnU16; it is not a selector change.
// - Guest fallback quantization is world*65535/1785 with truncation; the
//   block-fill rounding path (guest 0x521c00) remains unexecuted, so the
//   documented quantization bound stays at one step, 1785/65535 ≈ 0.027237 m
//   (kTerrainQuantizationStepMeters).
// - Caps bound every allocation before stream bytes are inspected (the grid
//   is one fixed 524,288-byte payload; the cache block is one fixed 0x808
//   bytes). The formats have no recursion.
// - Successful parses carry JCProvenance::decoded (docs section 1.3).
// ---------------------------------------------------------------------------

// --- GlobalHeights record and grid (docs section 5.1) ----------------------

inline constexpr std::uint32_t kTerrainGlobalHeightsRecordId = 672811098u;
inline constexpr std::uint32_t kTerrainGridWidth = 512;
inline constexpr std::uint32_t kTerrainGridHeight = 512;
inline constexpr std::uint32_t kTerrainGridSampleCount =
    kTerrainGridWidth * kTerrainGridHeight;                                     // 262144
inline constexpr std::uint32_t kTerrainGridBytes = kTerrainGridSampleCount * 2; // 524288
inline constexpr float kTerrainOriginX = -16384.0f;
inline constexpr float kTerrainOriginZ = -16384.0f;
inline constexpr float kTerrainCellSize = 64.0f;

// --- Height scale models (docs section 5.1, plan section 5.3) --------------
//
// One named configuration per documented formula. The constants are never
// merged: kDrawnU16 is the original-tree/production scale, kReworkU16 is the
// rework production alternative, kGuestByte is the guest byte-cache path
// (A/B research only). kTerrainHeightScale is the same kDrawnU16 ratio in the
// ×256 form used by the original tree's field of that name (≈ 6.9728).

inline constexpr float kTerrainHeightScale = 1785.0f * 256.0f / 65535.0f; // ≈ 6.9728 (×256 form)
inline constexpr float kTerrainDrawnU16Scale = 1785.0f / 65535.0f;        // kDrawnU16 per-sample
inline constexpr float kTerrainReworkU16Scale =
    7.0f / 256.0f; // kReworkU16 per-sample (sample/256*7.0)
inline constexpr float kTerrainGuestByteScale = 7.0000005f; // kGuestByte getter (byte * scale)
inline constexpr std::uint32_t kTerrainGuestByteCacheBytes =
    kTerrainGridSampleCount; // 512×512 = 262144

// How one u16 sample becomes a world height. Separate named configurations;
// see the scale-model block above for the evidence of each formula.
enum class TerrainHeightModel : std::uint8_t {
    kDrawnU16,  // production default (original tree): sample * 1785/65535
    kReworkU16, // rework production alternative: sample/256 * 7.0 (separate config value)
    kGuestByte, // A/B research only (unwired by default): (sample >> 8) * 7.0000005
};

// Returns the stable lowercase name of a scale model ("drawn-u16", ...).
const char *jc_terrain_height_model_name(TerrainHeightModel model) noexcept;

// Parses the exact name returned by jc_terrain_height_model_name; returns
// nullopt for any other input.
std::optional<TerrainHeightModel> jc_terrain_height_model_from_name(std::string_view name) noexcept;

// Provenance of a scale-model choice (docs section 5.1, plan section 5.3):
// kDrawnU16 is the production path built on decoded original-tree evidence;
// kReworkU16 and kGuestByte are named native configurations kept separate
// (kGuestByte usage is native/A-B research, never promoted to decoded).
JCProvenance jc_terrain_height_model_provenance(TerrainHeightModel model) noexcept;

// --- Source selector (docs section 5.1 rework M72, plan section 5.3) -------

// Independent per-subsystem source slots. Rework M72 landed all five slots
// defaulting to kDrawnU16 after failed migrations; kGuestByte stays unwired
// by default and is available only for A/B research.
enum class TerrainSourceSlot : std::uint8_t {
    Drawn,   // drawn mesh (u16, production)
    Ground,  // ground/overlay surface
    Physics, // collision/physics
    Planner, // route planner
    Cache,   // 4 m cache render
};

inline constexpr std::size_t kTerrainSourceSlotCount = 5;

// Returns the stable lowercase name of a source slot ("drawn", ...).
const char *jc_terrain_source_slot_name(TerrainSourceSlot slot) noexcept;

// Parses the exact name returned by jc_terrain_source_slot_name; returns
// nullopt for any other input.
std::optional<TerrainSourceSlot> jc_terrain_source_slot_from_name(std::string_view name) noexcept;

// Per-subsystem source selection: one independent slot per subsystem, each
// holding a scale model. Every slot defaults to kDrawnU16 (rework M72).
struct TerrainSourceSelector {
    std::array<TerrainHeightModel, kTerrainSourceSlotCount> slots{}; // all kDrawnU16

    // Returns the model selected for `slot`. An out-of-range slot value
    // returns kDrawnU16 (the safe production default) rather than reading
    // out of bounds.
    TerrainHeightModel model(TerrainSourceSlot slot) const noexcept {
        const auto index = static_cast<std::size_t>(slot);
        if (index >= slots.size())
            return TerrainHeightModel::kDrawnU16;
        return slots[index];
    }

    // Sets the model for `slot`. An out-of-range slot value is a no-op.
    void set_model(TerrainSourceSlot slot, TerrainHeightModel model) noexcept {
        const auto index = static_cast<std::size_t>(slot);
        if (index >= slots.size())
            return;
        slots[index] = model;
    }
};

// --- The decoded heightfield ------------------------------------------------

// A parsed GlobalHeights payload (docs section 5.1). The u16 grid is the
// lossless decoded form; scale/slot configuration is explicit and named,
// never baked into the samples.
struct TerrainHeightfield {
    // Raw 512×512 u16 samples, row-major samples[z*512+x]. Preserved
    // losslessly: no scale model is applied in place and the guest byte
    // truncation is never written back (plan section 5.3).
    std::vector<std::uint16_t> samples;
    // World position of sample (0,0) and the cell size in metres.
    float origin_x = kTerrainOriginX;
    float origin_z = kTerrainOriginZ;
    float cell_size = kTerrainCellSize;
    // Per-subsystem source selection; every slot defaults to kDrawnU16.
    TerrainSourceSelector sources;
    // Archive record id when the caller knows it (GlobalHeights.raw is
    // kTerrainGlobalHeightsRecordId); 0 when the payload came from elsewhere.
    std::uint32_t record_id = 0;
    // Shipped-format bytes decoded losslessly: JCProvenance::decoded. The
    // scale-model choice is a named configuration, not a provenance claim
    // about the grid (jc_terrain_height_model_provenance).
    JCProvenance provenance = JCProvenance::decoded;
};

// Parses one complete GlobalHeights.raw payload.
// Inputs: bytes = the full record payload; source = label carried on errors.
// Outputs: JCResult<TerrainHeightfield> with the 262144 lossless u16 samples
// (row-major samples[z*512+x]), the fixed origin (-16384, -16384), the 64 m
// cell size, a selector defaulting every slot to kDrawnU16 and
// JCProvenance::decoded. record_id stays 0: the pure parser does not know
// the archive; the caller matches kTerrainGlobalHeightsRecordId.
// Errors (malformed): input shorter than 524,288 bytes ("short") or longer
// ("oversized"). The size is validated before any allocation.
// Provenance: decoded.
JCResult<TerrainHeightfield> jc_parse_global_heights(std::span<const std::uint8_t> bytes,
                                                     std::string_view source = "GlobalHeights.raw");

// --- Sample scaling and the guest byte path (docs section 5.1) -------------

// Scales one raw u16 sample to a world height under a named model. Pure;
// the models keep their separate documented constants (never merged):
//   kDrawnU16:  sample * 1785/65535
//   kReworkU16: sample/256 * 7.0 (bit-identical to sample * (7/256) in
//               float32: both forms are exact)
//   kGuestByte: (sample >> 8) * 7.0000005 (the guest byte truncation)
// An out-of-range model value returns 0.0 (unreachable for valid enums).
float jc_terrain_scale_sample(std::uint16_t sample, TerrainHeightModel model) noexcept;

// Node delta drawn−guest (docs section 5.1): (u16 & 0xff)/256 * 7, the
// measured per-node height difference between the drawn u16 path (the
// sample/256*7 form) and the guest byte getter (byte*7.0000005). Range
// 0–6.9727 m (corpus mean 3.2576 m). Pure evidence helper.
float jc_terrain_drawn_guest_delta(std::uint16_t sample) noexcept;

// Guest byte conversion (docs section 5.1, guest loader 0x523200): the
// guest truncates every u16 sample with >> 8 into a 512×512 byte cache
// (262144/262144 samples exact). This is the guest's own truncation; the
// decoded u16 grid is never modified.
std::uint8_t jc_terrain_guest_byte(std::uint16_t sample) noexcept;

// Builds the guest 512×512 byte cache: byte[z*512+x] = samples[z*512+x] >> 8,
// 262,144 bytes for 262,144 samples (the exact 262144/262144 guest count).
// Inputs: field = a parsed heightfield. Outputs: the byte cache.
// Errors (malformed): field.samples is not exactly 262,144 entries.
// Provenance: decoded (the truncation is the guest loader's own behavior).
JCResult<std::vector<std::uint8_t>> jc_terrain_guest_byte_cache(const TerrainHeightfield &field);

// Guest height getter (docs section 5.1, guest 0x5235d0): returns
// byte_cache[(ix&511) + ((iz&511)<<9)] * 7.0000005 for grid indices ix/iz.
// Negative or oversized indices wrap through the guest's &511 mask (the
// guest getter is toroidal); the u16 bilinear path rejects out-of-span
// worlds instead (jc_terrain_sample_bilinear). Returns 0.0 for a field
// whose samples are not exactly 262,144 entries. Pure; no allocation.
float jc_terrain_guest_getter(const TerrainHeightfield &field, std::int32_t ix,
                              std::int32_t iz) noexcept;

// --- Bilinear sampling (docs section 5.1) -----------------------------------

// Bilinear world height at (world_x, world_z) under `slot`'s selected model.
// Four nodes per docs section 5.1: a=(x0,z0), b=(x1,z0), c=(x0,z1),
// d=(x1,z1); the model's scale applies per node (kGuestByte truncates each
// node to the guest byte grid first, then blends the byte heights —
// "bilinear samples the byte grid"). Within the span the neighbour indices
// clamp at the far edge (x1 = min(x0+1, 511)), so the island-edge nodes are
// sampled without out-of-bounds reads.
// Inputs: field = a parsed heightfield; slot = the subsystem's source slot.
// Outputs: JCResult<float> with the world height in metres.
// Errors (invalid_argument): non-finite world_x/world_z or a field whose
// samples are not exactly 262,144 entries (malformed). (out_of_range):
// (world_x, world_z) outside the node span
// [origin, origin + (512-1)*cell] on either axis. The final 64 m ring
// (world > 16320) lies outside the node span; the guest getter's &511 wrap
// is a separate behaviour (jc_terrain_guest_getter), not this path.
// Provenance: follows the slot's scale model (jc_terrain_height_model_
// provenance); the grid itself is decoded.
JCResult<float> jc_terrain_sample_bilinear(const TerrainHeightfield &field, float world_x,
                                           float world_z, TerrainSourceSlot slot);

// --- 4 m cache block (docs section 5.1) -------------------------------------
//
// The runtime 4 m cache block is 8 header bytes + a 32×32 u16 grid = 0x808
// bytes, covering 128 m (32 cells of 4 m). Key = (block_x&31) +
// (block_z&31)*32 (the guest key space wraps modulo 32 blocks per axis).
// Cell within block = ((world+16384)&127)>>2; index = cell_x + cell_z*32.
// Height = value*7/256 in the byte model, value*1785/65535 in the
// original-tree model.

inline constexpr std::uint32_t kTerrainCacheBlockBytes = 0x808;
inline constexpr std::uint32_t kTerrainCacheHeaderBytes = 8;
inline constexpr std::uint32_t kTerrainCacheCellsPerSide = 32;
inline constexpr std::uint32_t kTerrainCacheCellsPerBlock =
    kTerrainCacheCellsPerSide * kTerrainCacheCellsPerSide;      // 1024
inline constexpr std::uint32_t kTerrainCacheBlocksPerSide = 32; // key space wraps mod 32
inline constexpr float kTerrainCacheBlockWorldSize = 128.0f;
inline constexpr float kTerrainCacheCellSize = 4.0f;
inline constexpr float kTerrainWorldHeightRange = 1785.0f;
// One quantization step of world*65535/1785: the documented guest fallback
// bound (0.027237 m). The block-fill rounding path (guest 0x521c00) remains
// unexecuted in this build, so this bound stands.
inline constexpr float kTerrainQuantizationStepMeters = 1785.0f / 65535.0f;

// One 4 m cache cell located in world space: the global 128 m block, its
// modulo-32 key, the 4 m cell within the block and the block-internal index.
struct TerrainCacheCell {
    std::uint32_t block_x = 0; // global 128 m block index, 0..255
    std::uint32_t block_z = 0;
    std::uint32_t block_key = 0; // (block_x&31) + (block_z&31)*32
    std::uint32_t cell_x = 0;    // ((world_x+16384)&127)>>2
    std::uint32_t cell_z = 0;
    std::uint32_t index = 0; // cell_x + cell_z*32
};

// Locates the 4 m cache cell containing (world_x, world_z) (docs section 5.1
// cell/key math; the guest's integer masks ((world+16384)&127)>>2 are
// equivalent to this float form for in-range inputs).
// Inputs: finite world coordinates. Outputs: true and the filled cell for
// positions inside the island [−16384, 16384) on both axes.
// Returns false (out untouched) for non-finite coordinates or positions
// outside the island: the guest masks would wrap them silently, this helper
// rejects instead so callers never alias a far block onto a near one. Pure.
bool jc_terrain_cache_cell(float world_x, float world_z, TerrainCacheCell &out) noexcept;

// One encoded/decoded 4 m cache block: the 8-byte header preserved verbatim
// (its contents are not decoded by the docs, so it is never coerced into a
// guessed structure — plan section 13.1) plus the 32×32 u16 values in
// index order (cell_x + cell_z*32).
struct TerrainCacheBlock {
    std::array<std::uint8_t, kTerrainCacheHeaderBytes> header{};
    std::array<std::uint16_t, kTerrainCacheCellsPerBlock> values{};
};

// Encodes one cache block to exactly 0x808 bytes: the header verbatim, then
// 1024 little-endian u16 in index order. Pure; no bounds possible (fixed
// format). Provenance: the encoding itself is structural; the values are
// whatever the caller supplies (typically decoded block bytes).
std::vector<std::uint8_t> jc_terrain_encode_cache_block(const TerrainCacheBlock &block);

// Decodes one cache block. Inputs: bytes = exactly 0x808 bytes.
// Outputs: JCResult<TerrainCacheBlock> with the verbatim header and the u16
// values in index order.
// Errors (malformed): input shorter than 0x808 bytes ("short") or longer
// ("oversized"). Provenance: decoded.
JCResult<TerrainCacheBlock> jc_terrain_decode_cache_block(std::span<const std::uint8_t> bytes);

// World height of one 4 m cache-block u16 value under a named model (docs
// section 5.1): kDrawnU16 uses the original-tree model value*1785/65535;
// the byte model value*7/256 is shared by kGuestByte and kReworkU16 (the
// rework per-sample formula sample/256*7.0 has the same value form; the two
// models differ at the sample level, not at the cache-value level).
// An out-of-range model value returns 0.0. Pure.
float jc_terrain_cache_value_to_world(std::uint16_t value, TerrainHeightModel model) noexcept;

// Guest fallback quantization (docs section 5.1): value = world_y *
// 65535/1785 with TRUNCATION, clamped to [0, 65535]; non-finite input
// yields 0. The inverse is value*1785/65535 (jc_terrain_cache_value_to_world
// under kDrawnU16), so the round-trip error stays below one quantization
// step, 1785/65535 ≈ 0.027237 m (kTerrainQuantizationStepMeters) — the
// documented bound while the block-fill rounding path (guest 0x521c00)
// remains unexecuted. Pure.
std::uint16_t jc_terrain_guest_fallback_quantize(float world_y) noexcept;

// --- Terrain patch triangles (docs section 5.1) -----------------------------

// Which of a cell's two triangles contains a fractional point. The cell's
// corners in fraction space are a=(0,0), b=(1,0), c=(0,1), d=(1,1); the
// point (fx, fz) splits into triangle a-b-c when fx+fz <= 1, else b-d-c
// (docs section 5.1). Pure geometric rule; callers pass in-cell fractions.
enum class TerrainCellTriangle : std::uint8_t {
    Abc, // a-b-c (fx+fz <= 1)
    Bdc, // b-d-c (fx+fz > 1)
};

// Returns the triangle of a unit cell containing (fx, fz): a-b-c when
// fx+fz <= 1, else b-d-c. Pure.
TerrainCellTriangle jc_terrain_cell_triangle(float fx, float fz) noexcept;

// Generates the per-cell mesh indices for a terrain patch of the 512×512
// grid (docs section 5.1: "mesh indices per cell a,b,c and b,d,c"). The
// patch covers samples [origin_x, origin_x+patch_width) ×
// [origin_z, origin_z+patch_height); vertex (x,z) has patch-local index
// (z-origin_z)*patch_width + (x-origin_x). Each of the (patch_width-1) ×
// (patch_height-1) cells emits two triangles in cell order (z outer, x
// inner): (a,b,c) = (v00, v10, v01) then (b,d,c) = (v10, v11, v01).
// Inputs: patch origin and size in samples.
// Outputs: JCResult with the flat index list (6 indices per cell; the full
// 512×512 grid yields 511*511*6 = 1,566,726 indices, bounded by the format).
// Errors (invalid_argument): either dimension smaller than 2, or the patch
// leaving the 512×512 grid. Validated before allocation.
// Provenance: structural (index topology only; heights come from the
// selected scale model at build time).
JCResult<std::vector<std::uint32_t>> jc_terrain_patch_indices(std::uint32_t origin_x,
                                                              std::uint32_t origin_z,
                                                              std::uint32_t patch_width,
                                                              std::uint32_t patch_height);

// --- Runtime collision shape (docs section 5.1) -----------------------------

// The runtime collision/cache shape parameters (docs section 5.1): 144×144
// at 4 m, extent 572×1785×572, one wrapper child, no vertex/index buffer
// (the shape is procedural — vertices are generated on demand, never
// stored). (144-1)*4 = 572 is the X/Z extent.
struct TerrainRuntimeShape {
    std::uint32_t grid_width = 144;
    std::uint32_t grid_height = 144;
    float cell_size = 4.0f;
    std::array<float, 3> extent{572.0f, 1785.0f, 572.0f}; // x, y, z
    std::uint32_t wrapper_children = 1;
    bool has_vertex_buffer = false; // procedural: no stored vertices
    bool has_index_buffer = false;  // procedural: no stored indices
};

inline constexpr std::uint32_t kTerrainRuntimeShapeGridWidth = 144;
inline constexpr std::uint32_t kTerrainRuntimeShapeGridHeight = 144;
inline constexpr float kTerrainRuntimeShapeCellSize = 4.0f;
inline constexpr float kTerrainRuntimeShapeExtentX = 572.0f; // (144-1) * 4
inline constexpr float kTerrainRuntimeShapeExtentY = 1785.0f;
inline constexpr float kTerrainRuntimeShapeExtentZ = 572.0f;
inline constexpr std::uint32_t kTerrainRuntimeShapeWrapperChildren = 1;

// Returns the documented runtime shape parameters (docs section 5.1). Pure;
// a value copy of the fixed configuration.
TerrainRuntimeShape jc_terrain_runtime_shape() noexcept;

} // namespace just_godot
