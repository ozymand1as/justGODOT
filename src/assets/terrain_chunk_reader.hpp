#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// GlobalTerrainData chunk reader — M4.
//
// Pure C++20 domain code: no Godot, no archive, no file I/O. The parser
// consumes one complete GlobalTerrainData_PC.dat record payload as a byte
// span and returns immutable typed data; the world loader (a later layer)
// locates the record through jc_archive and keeps the record alive while
// chunk spans reference it.
//
// Format evidence: docs/decoding-reference.md section 5.1 (Global heightfield
// and terrain textures) and section 5.3 (material descriptor and layer
// mapping). Repository layout: docs/implementation-plan.md section 3.2
// (assets/), section 5.3 (terrain), section 10 (byte tests plus the optional
// corpus), section 13 (contracts, one-term-per-thing, raw fields preserved)
// and milestone M4.
//
// Conventions:
// - GlobalTerrainData_PC.dat is archive record kTerrainChunkStreamRecordId
//   (1335310099 in the shipped build, 186,218,496 bytes): a u32[4096]
//   chunk-offset table at the page-aligned record start, then chunk data at
//   0x8000 over a 64x64 grid of 512 m chunks. index = row * 64 + col.
//   Every integer read goes through explicit little-endian assembly; the
//   host byte order is never assumed.
// - Each chunk starts with the 1,284-byte fixed material descriptor skeleton
//   plus its variable RLE stream (section 5.3): u16 rows[128], u16
//   pairs[256] ({raw material id, run length}), u32 rle_length, u8
//   rle[rle_length], u8 colour[256] (16x16 base colour, 32 m cells) and u8
//   lut_index[256]. The RLE covers 128x128 cells of 4 m; raw material ids
//   mask with 0x1f into the 32-entry layer lookup table.
// - LightCodebook.dat is ABSENT from the shipped build, so the codebook LUT
//   is zero and the colour is the base grid (a documented native/fallback
//   condition; never invent a codebook). lut_index is preserved raw for a
//   future codebook rather than coerced.
// - Per-chunk layout after the descriptor: geometry, then a 128x128 DXT1
//   base (8,192 B) immediately followed by a 128x128 DXT5 normal (16,384
//   B), then height data. The geometry structure is UNDER-SPECIFIED in the
//   docs and is preserved as a raw span; it is never decoded or guessed.
//   DXT1/DXT5 decoding itself is the existing texture_decoder's job and is
//   not repeated here: this reader exposes spans only.
// - Caps bound every allocation before stream bytes are inspected (the
//   table is a fixed 4096-entry array; the descriptor rle_length must fit
//   inside the chunk before the rle vector is filled). The format has no
//   recursion.
// - Table, descriptor, RLE and layer grids carry JCProvenance::decoded; the
//   absent-codebook zero addend is JCProvenance::fallback; the geometry span
//   is JCProvenance::unknown (raw bytes, structure not established).
// ---------------------------------------------------------------------------

// --- Record identity and chunk grid (docs section 5.1) ----------------------

inline constexpr std::uint32_t kTerrainChunkStreamRecordId = 1335310099u;
inline constexpr JCOffset kTerrainChunkStreamRecordBytes = 186218496;
inline constexpr std::uint32_t kTerrainChunkGridSide = 64;
inline constexpr std::uint32_t kTerrainChunkCount =
    kTerrainChunkGridSide * kTerrainChunkGridSide; // 4096
inline constexpr float kTerrainChunkWorldSizeMeters = 512.0f;
inline constexpr float kTerrainWorldOriginMeters = -16384.0f;

// --- Record layout (docs section 5.1) ---------------------------------------
//
// The u32[4096] offset table occupies the page-aligned record start
// [0, 0x4000); chunk data starts at 0x8000. The 0x4000..0x8000 gap holds a
// 4096-float table that this reader does not interpret (raw, unknown use).
// The last chunk ends exactly at the record end, so the record size defines
// the final chunk size.

inline constexpr JCOffset kTerrainChunkOffsetTableBytes = 0x4000;
inline constexpr JCOffset kTerrainChunkDataStart = 0x8000;

// --- Material descriptor (docs section 5.3) ---------------------------------
//
// Physical layout inside one chunk (little-endian):
//   u16 rows[128]        @0    256 B  RLE row offsets, monotonic
//   u16 pairs[256]       @256  512 B  {raw material id (low), run length (high)}
//   u32 rle_length       @768    4 B
//   u8  rle[rle_length]  @772  variable
//   u8  colour[256]      @772+rle_length       16x16 base colour, 32 m cells
//   u8  lut_index[256]   @772+rle_length+256   codebook index grid (raw)
// The fixed skeleton is 1,284 bytes (772 + 2x256); the full descriptor is
// 1,284 + rle_length bytes.

inline constexpr std::uint32_t kTerrainMaterialRows = 128;
inline constexpr std::uint32_t kTerrainMaterialPairs = 256;
inline constexpr std::size_t kTerrainMaterialRowsBytes = 256;
inline constexpr std::size_t kTerrainMaterialPairsBytes = 512;
inline constexpr std::size_t kTerrainMaterialRleLengthOffset = 768;
inline constexpr std::size_t kTerrainMaterialHeaderBytes = 772;
inline constexpr std::size_t kTerrainMaterialGridBytes = 256; // 16x16
inline constexpr std::size_t kTerrainMaterialDescriptorFixedBytes = 1284;

inline constexpr std::uint32_t kTerrainMaterialLayerGridSide = 128; // 4 m cells
inline constexpr std::size_t kTerrainMaterialLayerGridCells =
    kTerrainMaterialLayerGridSide * kTerrainMaterialLayerGridSide; // 16384
inline constexpr std::uint8_t kTerrainMaterialIdMask = 0x1f;
inline constexpr std::uint8_t kTerrainMaterialLayerMax = 7;
inline constexpr float kTerrainMaterialLayerCellMeters = 4.0f;
inline constexpr float kTerrainMaterialColourCellMeters = 32.0f;

// --- Layer lookup table (docs section 5.3) ----------------------------------
//
// Raw material id (masked 0x1f) -> runtime layer. The 32 values are the
// decoded section 5.3 table (the guest runtime's 32-entry material table,
// layer at +0x48 per the captured evidence). Every value is already within
// 0..7; jc_terrain_material_layer still applies the runtime clamp.

inline constexpr std::array<std::uint8_t, 32> kTerrainMaterialLayerLut = {
    0, 1, 2, 7, 4, 5, 6, 7, 4, 1, 2, 2, 1, 1, 3, 7, 1, 0, 0, 0, 3, 1, 2, 1, 1, 1, 3, 3, 3, 3, 6, 3};

// --- Texture pair and tiles (docs section 5.1) ------------------------------
//
// Per chunk: 128x128 DXT1 base (8,192 B) immediately followed by a 128x128
// DXT5 normal (16,384 B); the terrain base mip is one level. A 128x128 tile
// is an 8x8 grid of 16x16-texel cells, one per 64 m terrain cell. Per-chunk
// UV is (world - chunk_origin) / 512.

inline constexpr std::uint32_t kTerrainChunkTileSide = 128;
inline constexpr std::size_t kTerrainChunkBaseTileBytes = 8192;    // 128^2 DXT1
inline constexpr std::size_t kTerrainChunkNormalTileBytes = 16384; // 128^2 DXT5
inline constexpr std::uint32_t kTerrainChunkTileCellsPerSide = 8;
inline constexpr std::uint32_t kTerrainChunkTileCellTexels = 16;
inline constexpr float kTerrainChunkTileCellMeters = 64.0f;

// --- Chunk index mapping (docs section 5.1) ---------------------------------

// Maps a chunk grid cell to its flat index: row * 64 + col. Precondition:
// col < 64 and row < 64 (callers validate through TerrainChunkTable).
inline constexpr std::uint32_t jc_terrain_chunk_index(std::uint32_t col,
                                                      std::uint32_t row) noexcept {
    return row * kTerrainChunkGridSide + col;
}

// --- Record-relative byte span ----------------------------------------------

// A half-open byte span [offset, offset + size) relative to the record start.
// Spans describe where bytes live inside the record; they never copy them.
struct TerrainByteSpan {
    JCOffset offset = 0;
    JCOffset size = 0;

    // Exclusive end of the span.
    constexpr JCOffset end() const noexcept { return offset + size; }
};

// Returns the bytes of `span` inside `record`. Returns an empty span when the
// span lies outside the record (parsed spans are always inside); this keeps
// misuse inert instead of out-of-bounds.
std::span<const std::uint8_t> jc_terrain_record_span(std::span<const std::uint8_t> record,
                                                     TerrainByteSpan span) noexcept;

// --- Chunk table (docs section 5.1) -----------------------------------------

// Parsed u32[4096] chunk-offset table. Offsets are record-relative chunk
// starts, non-decreasing; chunk i spans [offsets[i], offsets[i + 1]) and the
// last chunk ends at record_size. Provenance: decoded.
struct TerrainChunkTable {
    std::array<std::uint32_t, kTerrainChunkCount> offsets{};
    JCOffset record_size = 0;
    JCProvenance provenance = JCProvenance::decoded;

    // Chunk span for grid cell (col, row). Errors: invalid_argument when col
    // or row is outside 0..63; out_of_range when the table was never parsed
    // (record_size too small). Pure lookup, no I/O.
    [[nodiscard]] JCResult<TerrainByteSpan> chunk_span(std::uint32_t col,
                                                       std::uint32_t row) const noexcept;

    // Chunk span for a flat index (jc_terrain_chunk_index). Errors:
    // invalid_argument when index >= 4096; out_of_range when the table was
    // never parsed (record_size too small). Pure lookup, no I/O.
    [[nodiscard]] JCResult<TerrainByteSpan> chunk_span_at(std::uint32_t index) const noexcept;
};

// Parses the u32[4096] table from a complete GlobalTerrainData_PC.dat record
// payload. Inputs: `record` is the full record bytes (at least
// kTerrainChunkDataStart); `source` labels errors. Outputs: TerrainChunkTable
// (decoded provenance). Errors (malformed): a record shorter than the 0x8000
// data start, a first offset before the data start, non-monotonic offsets or
// a last offset outside the record. Error offsets are record-relative byte
// positions. Caps: the table is a fixed 4096-entry array; nothing is
// allocated from stream bytes here.
[[nodiscard]] JCResult<TerrainChunkTable>
jc_parse_terrain_chunk_table(std::span<const std::uint8_t> record,
                             std::string_view source = "GlobalTerrainData_PC.dat");

// --- Material descriptor (docs section 5.3) ---------------------------------

// One parsed per-chunk material descriptor. rows/pairs/rle_length/rle/colour
// are decoded evidence; lut_index is preserved raw (LightCodebook.dat is
// absent, so the codebook addend is zero and the colour is the base grid).
// Provenance: decoded for the descriptor fields; the codebook condition is
// labelled fallback (a documented absent-content replacement, never a
// fabricated codebook).
struct TerrainMaterialDescriptor {
    std::array<std::uint16_t, kTerrainMaterialRows> rows{};
    std::array<std::uint16_t, kTerrainMaterialPairs> pairs{};
    std::uint32_t rle_length = 0;
    std::vector<std::uint8_t> rle;
    std::array<std::uint8_t, kTerrainMaterialGridBytes> colour{};
    std::array<std::uint8_t, kTerrainMaterialGridBytes> lut_index{};

    // Total descriptor size in bytes: 1,284 + rle_length.
    constexpr std::size_t total_bytes() const noexcept {
        return kTerrainMaterialDescriptorFixedBytes + rle_length;
    }

    JCProvenance provenance = JCProvenance::decoded;
    JCProvenance codebook_provenance = JCProvenance::fallback;
};

// Parses the material descriptor at the start of one chunk. Inputs: `chunk`
// are the chunk bytes (the descriptor must fit inside them); `source` labels
// errors. Outputs: TerrainMaterialDescriptor with the RLE stream validated
// against the 128x128 grid: rows monotonic, rle_length covering rows[127],
// rle_length + 512 inside the chunk BEFORE the rle vector is filled, and
// every one of the 128 rows covering 128 cells through the run table.
// Errors (malformed/invalid_argument): a truncated fixed part, non-monotonic
// rows, an rle_length that overruns the chunk or the rows, or a row walk that
// overruns the stream. Error offsets are chunk-relative byte positions.
[[nodiscard]] JCResult<TerrainMaterialDescriptor>
jc_parse_terrain_material_descriptor(std::span<const std::uint8_t> chunk,
                                     std::string_view source = "GlobalTerrainData_PC.dat");

// --- Decoded 128x128 material grid (docs section 5.3) ------------------------

// RLE expansion of one descriptor: the raw material id per 4 m cell (pair
// low byte, as shipped, unmasked) and the runtime layer per cell
// (clamp(LUT[raw & 0x1f])). Grid order is row-major [z * 128 + x].
// Provenance: decoded (the RLE is shipped bytes; the LUT is the documented
// section 5.3 table).
struct TerrainMaterialGrid {
    std::array<std::uint8_t, kTerrainMaterialLayerGridCells> raw_ids{};
    std::array<std::uint8_t, kTerrainMaterialLayerGridCells> layers{};
    JCProvenance provenance = JCProvenance::decoded;
};

// Expands a descriptor's RLE to the 128x128 grid. Inputs: a parsed
// descriptor; `source` labels errors. Outputs: TerrainMaterialGrid. Errors
// (malformed): a row walk that overruns the rle stream (possible only for a
// hand-modified descriptor; freshly parsed ones are validated). Error
// offsets are rle-stream byte positions. Fixed 16384-cell arrays; no
// allocation scales with stream bytes beyond the parsed descriptor.
[[nodiscard]] JCResult<TerrainMaterialGrid>
jc_terrain_expand_material_rle(const TerrainMaterialDescriptor &descriptor,
                               std::string_view source = "GlobalTerrainData_PC.dat");

// --- Layer lookup and clamp (docs section 5.3) -------------------------------

// Runtime layer clamp: values above 7 clamp to 7; 0..7 pass through (u8 is
// never negative). Pure, no errors.
constexpr std::uint8_t jc_terrain_layer_clamp(std::uint8_t layer) noexcept {
    return layer > kTerrainMaterialLayerMax ? kTerrainMaterialLayerMax : layer;
}

// Maps a raw material id to its runtime layer: kTerrainMaterialLayerLut[raw
// & 0x1f], clamped to 0..7 (the table values are already within 0..7). Pure,
// no errors.
constexpr std::uint8_t jc_terrain_material_layer(std::uint8_t raw_material_id) noexcept {
    return jc_terrain_layer_clamp(
        kTerrainMaterialLayerLut[raw_material_id & kTerrainMaterialIdMask]);
}

// --- Vertex colour derivation (docs section 5.3) -----------------------------
//
// COLOR3.x = clamp(colour_byte + 64, 128, 255) / 255, where colour_byte is
// the base colour grid byte (the codebook addend is zero: LightCodebook.dat
// is absent). The captured frame-4231 patch matched 1,734/1,734 vertices
// with this derivation; that count is the validation target.
//
// COLOR4 = 63 * count of the four +-2 m neighbours sharing a layer (the
// per-layer coverage weights 0/63/126/189/252). +-2 m neighbours on the 4 m
// layer grid are the four orthogonally adjacent cells; out-of-grid
// neighbours never share.
//
// Layer -> BGRA stream channel: 0->+2, 1->+1, 2->+0, 3->+3, 4->+6, 5->+5,
// 6->+4, 7->+7.

// COLOR3.x for one base colour grid byte. Pure; result within [128/255, 1].
constexpr float jc_terrain_colour3_x(std::uint8_t colour_byte) noexcept {
    const std::uint32_t biased = static_cast<std::uint32_t>(colour_byte) + 64u;
    const std::uint32_t clamped = biased < 128u ? 128u : (biased > 255u ? 255u : biased);
    return static_cast<float>(clamped) / 255.0f;
}

inline constexpr std::uint8_t kTerrainColour4LayerStep = 63;

// COLOR4 for one neighbour count: 63 * count. Counts above 4 clamp to 4
// (weights 0/63/126/189/252). Pure, no errors.
constexpr std::uint8_t jc_terrain_colour4(std::uint8_t neighbour_count) noexcept {
    const std::uint32_t count = neighbour_count > 4u ? 4u : neighbour_count;
    return static_cast<std::uint8_t>(kTerrainColour4LayerStep * count);
}

// Counts the four +-2 m neighbours of layer cell (x, z) whose layer equals
// `layer` (the drawn layer; for the cell's own coverage pass its own layer).
// Out-of-grid neighbours never count; out-of-range (x, z) count zero.
// Returns the raw count 0..4; COLOR4 = jc_terrain_colour4(count). `layers`
// is a decoded grid in [z * 128 + x] order. Pure.
constexpr std::uint8_t jc_terrain_colour4_neighbour_count(
    const std::array<std::uint8_t, kTerrainMaterialLayerGridCells> &layers, std::uint32_t x,
    std::uint32_t z, std::uint8_t layer) noexcept {
    if (x >= kTerrainMaterialLayerGridSide || z >= kTerrainMaterialLayerGridSide)
        return 0;
    std::uint32_t count = 0;
    const std::size_t row = static_cast<std::size_t>(z) * kTerrainMaterialLayerGridSide;
    if (x > 0 && layers[row + (x - 1)] == layer)
        ++count;
    if (x + 1 < kTerrainMaterialLayerGridSide && layers[row + (x + 1)] == layer)
        ++count;
    if (z > 0 && layers[row - kTerrainMaterialLayerGridSide + x] == layer)
        ++count;
    if (z + 1 < kTerrainMaterialLayerGridSide &&
        layers[row + kTerrainMaterialLayerGridSide + x] == layer)
        ++count;
    return static_cast<std::uint8_t>(count);
}

// Layer -> BGRA stream byte position (0->+2, 1->+1, 2->+0, 3->+3, 4->+6,
// 5->+5, 6->+4, 7->+7). Input layers clamp to 0..7 first. Pure, no errors.
inline constexpr std::array<std::uint8_t, 8> kTerrainLayerBgraChannel = {2, 1, 0, 3, 6, 5, 4, 7};

constexpr std::uint8_t jc_terrain_layer_bgra_channel(std::uint8_t layer) noexcept {
    return kTerrainLayerBgraChannel[jc_terrain_layer_clamp(layer)];
}

// --- Per-chunk UV (docs section 5.1) -----------------------------------------

// World origin of a chunk grid coordinate: -16384 + coord * 512 (coord is
// the chunk col for x, the chunk row for z). Pure, no errors.
constexpr float jc_terrain_chunk_origin(std::uint32_t coord) noexcept {
    return kTerrainWorldOriginMeters + static_cast<float>(coord) * kTerrainChunkWorldSizeMeters;
}

// Per-chunk UV: (world - chunk_origin) / 512 on the 512 m grid. Pure; no
// range validation (callers clip for atlas sampling).
constexpr std::pair<float, float> jc_terrain_chunk_uv(float world_x, float world_z,
                                                      float chunk_origin_x,
                                                      float chunk_origin_z) noexcept {
    return {(world_x - chunk_origin_x) / kTerrainChunkWorldSizeMeters,
            (world_z - chunk_origin_z) / kTerrainChunkWorldSizeMeters};
}

// Per-chunk UV for grid cell (col, row). Pure; no range validation.
constexpr std::pair<float, float> jc_terrain_chunk_uv_at(std::uint32_t col, std::uint32_t row,
                                                         float world_x, float world_z) noexcept {
    return jc_terrain_chunk_uv(world_x, world_z, jc_terrain_chunk_origin(col),
                               jc_terrain_chunk_origin(row));
}

// --- One parsed chunk (docs sections 5.1/5.3) --------------------------------

// One parsed GlobalTerrainData chunk. Spans are record-relative; the record
// bytes must outlive the chunk (they are never copied). `geometry` preserves
// the under-specified bytes between the descriptor and the base tile raw
// (provenance unknown; never decoded or guessed); in the shipped record the
// pair starts at the descriptor end, so geometry is empty. `tail` preserves
// the bytes after the normal tile raw (docs section 5.1 "height data"; the
// exact height/other split is unresolved, so nothing is coerced).
// Provenance: decoded for the table location, descriptor and spans.
struct TerrainChunk {
    std::uint32_t index = 0; // row * 64 + col
    JCOffset offset = 0;     // record-relative chunk start
    JCOffset size = 0;
    TerrainMaterialDescriptor material;
    TerrainByteSpan geometry;
    TerrainByteSpan base;   // 128^2 DXT1, 8,192 B (decode via texture_decoder)
    TerrainByteSpan normal; // 128^2 DXT5, 16,384 B (decode via texture_decoder)
    TerrainByteSpan tail;   // raw: height data + per-chunk data of unknown split
    JCProvenance provenance = JCProvenance::decoded;
    JCProvenance geometry_provenance = JCProvenance::unknown;
};

// Parses one chunk from a complete record. Inputs: a parsed table, the full
// record bytes, a flat chunk index and `source`. Outputs: TerrainChunk with
// the descriptor parsed, the base/normal pair located structurally and the
// geometry/tail spans preserved raw. The pair is located by scanning for the
// first position whose 16,384-byte window is a constant-alpha DXT5 candidate
// (all 1024 16-byte blocks share the first 8 bytes — the observed property
// of the shipped terrain normal maps), with the 8,192-byte base tile exactly
// before it and at or after the descriptor end. The scan starts at the
// documented primary position (base at the descriptor end; verified for all
// 4096 shipped chunks), so shipped records resolve without scanning. Errors
// (invalid_argument/malformed): an index outside 0..4095, a descriptor that
// fails validation, or no structurally valid pair inside the chunk. Table and
// range error offsets are record-relative; descriptor errors keep their
// chunk-relative offsets. DXT bytes are never decoded here.
[[nodiscard]] JCResult<TerrainChunk>
jc_parse_terrain_chunk(const TerrainChunkTable &table, std::span<const std::uint8_t> record,
                       std::uint32_t index, std::string_view source = "GlobalTerrainData_PC.dat");

} // namespace just_godot
