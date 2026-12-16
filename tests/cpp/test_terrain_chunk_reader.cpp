// GlobalTerrainData chunk reader tests: synthetic byte fixtures only, so the
// suite is CI-safe without the original installation. Fixture layouts follow
// docs/decoding-reference.md sections 5.1 (chunk table, per-chunk layout) and
// 5.3 (material descriptor, layer mapping, COLOR3/COLOR4). The optional
// full-corpus check is an opt-in TEST_CASE at the bottom that skips itself
// when JC_GAME_ROOT is unset; it reads the installation read-only and commits
// nothing.
#include "archive/archive_reader.hpp"
#include "assets/terrain_chunk_reader.hpp"
#include "assets/texture_decoder.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian writers (synthetic fixtures only) -------------------------

void put_u8(Bytes &out, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void put_u16(Bytes &out, std::uint64_t value) {
    put_u8(out, value);
    put_u8(out, value >> 8);
}

void put_u32(Bytes &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        put_u8(out, value >> shift);
}

// --- descriptor fixtures (docs section 5.3) ----------------------------------

// Single-run descriptor: pair 5 = {id 5, run 128}; every row consumes exactly
// one symbol, so rows[z] = z and rle_length = 128.
Bytes make_single_run_descriptor(std::uint8_t material_id = 5, std::uint8_t run = 128,
                                 std::uint8_t pair_index = 5) {
    Bytes descriptor;
    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row)
        put_u16(descriptor, row);
    for (std::uint32_t pair = 0; pair < kTerrainMaterialPairs; ++pair) {
        if (pair == pair_index)
            put_u16(descriptor, static_cast<std::uint8_t>(run) << 8 | material_id);
        else
            put_u16(descriptor, 0);
    }
    put_u32(descriptor, kTerrainMaterialRows); // rle_length = 128
    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row)
        put_u8(descriptor, pair_index);
    for (std::size_t i = 0; i < kTerrainMaterialGridBytes; ++i)
        put_u8(descriptor, static_cast<std::uint8_t>(i * 7 + 3)); // colour
    for (std::size_t i = 0; i < kTerrainMaterialGridBytes; ++i)
        put_u8(descriptor, static_cast<std::uint8_t>(i * 37 + 11)); // lut_index
    return descriptor;
}

// Two-run descriptor: pairs[3] = {id 3, run 2}, pairs[4] = {id 4, run 126};
// every row is the symbol pair [3, 4], so rows[z] = 2z and rle_length = 256.
Bytes make_two_run_descriptor() {
    Bytes descriptor;
    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row)
        put_u16(descriptor, row * 2);
    for (std::uint32_t pair = 0; pair < kTerrainMaterialPairs; ++pair) {
        if (pair == 3)
            put_u16(descriptor, (2u << 8) | 3u); // id 3, run 2
        else if (pair == 4)
            put_u16(descriptor, (126u << 8) | 4u); // id 4, run 126
        else
            put_u16(descriptor, 0);
    }
    put_u32(descriptor, kTerrainMaterialRows * 2); // rle_length = 256
    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row) {
        put_u8(descriptor, 3);
        put_u8(descriptor, 4);
    }
    for (std::size_t i = 0; i < kTerrainMaterialGridBytes; ++i)
        put_u8(descriptor, static_cast<std::uint8_t>(i));
    for (std::size_t i = 0; i < kTerrainMaterialGridBytes; ++i)
        put_u8(descriptor, static_cast<std::uint8_t>(255 - i));
    return descriptor;
}

// --- chunk and record fixtures (docs section 5.1) ----------------------------

// A chunk: descriptor, optional geometry, base DXT1 (8,192 B of a flat fill),
// a constant-alpha DXT5 candidate normal (16,384 B: every 16-byte block shares
// its 8-byte alpha prefix) and a small tail. The geometry pattern is
// non-constant at the 16-byte block stride so it can never false-positive as
// a normal candidate.
struct ChunkFixture {
    Bytes bytes;
    std::size_t descriptor_bytes = 0;
    std::size_t geometry_bytes = 0;
    std::size_t tail_bytes = 0;
};

ChunkFixture make_chunk(const Bytes &descriptor, std::size_t geometry = 0, std::size_t tail = 37,
                        bool valid_normal = true) {
    ChunkFixture fixture;
    fixture.descriptor_bytes = descriptor.size();
    fixture.geometry_bytes = geometry;
    fixture.tail_bytes = tail;
    fixture.bytes = descriptor;
    for (std::size_t i = 0; i < geometry; ++i)
        put_u8(fixture.bytes, static_cast<std::uint8_t>(i * 31 + 7));
    for (std::size_t i = 0; i < kTerrainChunkBaseTileBytes; ++i)
        put_u8(fixture.bytes, 0x33);
    for (std::size_t block = 0; block < kTerrainChunkNormalTileBytes / 16; ++block) {
        if (valid_normal) {
            // Constant-alpha DXT5 candidate: [alpha0][alpha1][6 selectors]
            // repeated, then 8 bytes of colour.
            put_u8(fixture.bytes, 0xff);
            put_u8(fixture.bytes, 0x01);
            for (int i = 0; i < 6; ++i)
                put_u8(fixture.bytes, 0);
        } else {
            // Both halves vary per block, so no 16-byte-stride window (not
            // even a shifted one) can validate as a constant-alpha DXT5.
            for (int i = 0; i < 8; ++i)
                put_u8(fixture.bytes, static_cast<std::uint8_t>(block * 13 + i * 5));
            for (int i = 0; i < 8; ++i)
                put_u8(fixture.bytes, static_cast<std::uint8_t>(block * 7 + i * 11 + 3));
            continue;
        }
        for (int i = 0; i < 8; ++i)
            put_u8(fixture.bytes, 0x77);
    }
    for (std::size_t i = 0; i < tail; ++i)
        put_u8(fixture.bytes, static_cast<std::uint8_t>(i * 3 + 1));
    return fixture;
}

// Writes one little-endian u32 at a fixed position (fixture tables only).
void put_u32_at(Bytes &out, std::size_t pos, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        out[pos + shift / 8] = static_cast<std::uint8_t>(value >> shift);
}

// A record holding one chunk at `start_index`: table entries at or before it
// point at the data start (empty chunks), entries after it point just past
// the chunk. A few trailing bytes keep the last table offset strictly inside
// the record (every chunk start must be inside).
Bytes make_record_with_chunk(const Bytes &chunk, std::uint32_t start_index) {
    Bytes record(kTerrainChunkDataStart, 0);
    record.insert(record.end(), chunk.begin(), chunk.end());
    record.resize(record.size() + 16, 0);
    const std::uint64_t chunk_end =
        kTerrainChunkDataStart + static_cast<std::uint64_t>(chunk.size());
    for (std::uint32_t i = 0; i < kTerrainChunkCount; ++i) {
        const std::uint64_t offset = i <= start_index ? kTerrainChunkDataStart : chunk_end;
        put_u32_at(record, i * 4u, offset);
    }
    return record;
}

// A table-only record with a uniform chunk stride and optional trailing bytes,
// for table/mapping tests.
Bytes make_stride_record(std::uint32_t stride, std::size_t tail = 0) {
    Bytes record(
        kTerrainChunkDataStart + static_cast<std::size_t>(kTerrainChunkCount) * stride + tail, 0);
    for (std::uint32_t i = 0; i < kTerrainChunkCount; ++i) {
        const std::uint64_t offset =
            kTerrainChunkDataStart + static_cast<std::uint64_t>(i) * stride;
        put_u32_at(record, i * 4u, offset);
    }
    return record;
}

// FNV-1a 64 over a byte span (the documented raw hashes).
std::uint64_t fnv1a64(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 0x100000001b3ull;
    }
    return hash;
}

// --- synthetic DDS wrapper for the optional corpus mean check ----------------

Bytes make_dds_dxt1(std::uint32_t width, std::uint32_t height,
                    std::span<const std::uint8_t> payload) {
    Bytes out;
    out.insert(out.end(), {'D', 'D', 'S', ' '});
    put_u32(out, 124); // dwSize
    put_u32(out, 0x00000001u | 0x00000002u | 0x00000004u |
                     0x00001000u); // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    put_u32(out, height);
    put_u32(out, width);
    put_u32(out, 0); // dwPitchOrLinearSize
    put_u32(out, 0); // dwDepth
    put_u32(out, 0); // dwMipMapCount (single level: flag clear)
    for (int i = 0; i < 11; ++i)
        put_u32(out, 0);
    put_u32(out, 32);          // pixel format size
    put_u32(out, 0x00000004u); // DDPCAPS_FOURCC
    put_u32(out, 0x31545844u); // DXT1
    put_u32(out, 4);           // bits
    for (int i = 0; i < 4; ++i)
        put_u32(out, 0);       // masks
    put_u32(out, 0x00001000u); // dwCaps
    put_u32(out, 0);           // caps2
    put_u32(out, 0);           // caps3
    put_u32(out, 0);           // caps4
    put_u32(out, 0);           // reserved2
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

} // namespace

// --- Chunk table (docs section 5.1) ------------------------------------------

TEST_CASE("terrain chunk table parses a valid record", "[terrain][chunk]") {
    auto record = make_stride_record(0x100);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);
    REQUIRE(table.value().provenance == JCProvenance::decoded);
    REQUIRE(table.value().record_size == record.size());
    REQUIRE(table.value().offsets[0] == kTerrainChunkDataStart);
    REQUIRE(table.value().offsets[kTerrainChunkCount - 1] ==
            kTerrainChunkDataStart + 4095u * 0x100u);
}

TEST_CASE("terrain chunk table rejects short records", "[terrain][chunk]") {
    const Bytes empty;
    auto short_empty = jc_parse_terrain_chunk_table(empty, "fixture.dat");
    REQUIRE_FALSE(short_empty);
    REQUIRE(short_empty.error().code == JCErrorCode::malformed);

    // Table present but no data start: still shorter than 0x8000.
    Bytes table_only(kTerrainChunkOffsetTableBytes, 0);
    auto short_table = jc_parse_terrain_chunk_table(table_only, "fixture.dat");
    REQUIRE_FALSE(short_table);
    REQUIRE(short_table.error().code == JCErrorCode::malformed);

    Bytes almost(kTerrainChunkDataStart - 1, 0);
    auto short_almost = jc_parse_terrain_chunk_table(almost, "fixture.dat");
    REQUIRE_FALSE(short_almost);
    REQUIRE(short_almost.error().code == JCErrorCode::malformed);
}

TEST_CASE("terrain chunk table rejects bad ranges", "[terrain][chunk]") {
    // First offset before the data start.
    {
        auto record = make_stride_record(0x100);
        put_u32_at(record, 0, kTerrainChunkDataStart - 1);
        auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
        REQUIRE_FALSE(table);
        REQUIRE(table.error().code == JCErrorCode::malformed);
        REQUIRE(table.error().reason.find("data start") != std::string::npos);
    }
    // Non-monotonic offsets.
    {
        auto record = make_stride_record(0x100);
        put_u32_at(record, 5 * 4u, 0x8000 + 3 * 0x100);
        auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
        REQUIRE_FALSE(table);
        REQUIRE(table.error().code == JCErrorCode::malformed);
        REQUIRE(table.error().reason.find("monotonic") != std::string::npos);
    }
    // Last offset outside the record.
    {
        auto record = make_stride_record(0x100);
        put_u32_at(record, 4095u * 4u, record.size() + 1);
        auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
        REQUIRE_FALSE(table);
        REQUIRE(table.error().code == JCErrorCode::malformed);
        REQUIRE(table.error().reason.find("outside the record") != std::string::npos);
    }
}

TEST_CASE("terrain chunk table accepts an oversized record", "[terrain][chunk]") {
    // The record size defines the last chunk: trailing bytes are absorbed.
    auto record = make_stride_record(0x100, 500);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);
    auto last = table.value().chunk_span_at(kTerrainChunkCount - 1);
    REQUIRE(last);
    REQUIRE(last.value().size == 0x100 + 500);
    REQUIRE(last.value().end() == record.size());
}

TEST_CASE("terrain chunk table maps (col,row) to chunk spans incl. corners", "[terrain][chunk]") {
    auto record = make_stride_record(0x100);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);
    const TerrainChunkTable &parsed = table.value();

    REQUIRE(jc_terrain_chunk_index(60, 4) == 316);

    const std::pair<std::uint32_t, std::uint32_t> corners[] = {
        {0, 0}, {63, 0}, {0, 63}, {63, 63}, {60, 4}};
    for (const auto &[col, row] : corners) {
        auto span = parsed.chunk_span(col, row);
        REQUIRE(span);
        const std::uint32_t index = jc_terrain_chunk_index(col, row);
        REQUIRE(span.value().offset == kTerrainChunkDataStart + index * 0x100u);
        REQUIRE(span.value().size == 0x100);
        auto by_index = parsed.chunk_span_at(index);
        REQUIRE(by_index);
        REQUIRE(by_index.value().offset == span.value().offset);
    }

    auto bad_col = parsed.chunk_span(64, 0);
    REQUIRE_FALSE(bad_col);
    REQUIRE(bad_col.error().code == JCErrorCode::invalid_argument);
    auto bad_row = parsed.chunk_span(0, 64);
    REQUIRE_FALSE(bad_row);
    REQUIRE(bad_row.error().code == JCErrorCode::invalid_argument);
    auto bad_index = parsed.chunk_span_at(kTerrainChunkCount);
    REQUIRE_FALSE(bad_index);
    REQUIRE(bad_index.error().code == JCErrorCode::invalid_argument);
}

// --- Material descriptor (docs section 5.3) ----------------------------------

TEST_CASE("material descriptor fields sit at their documented offsets", "[terrain][chunk]") {
    auto descriptor_bytes = make_single_run_descriptor();
    REQUIRE(descriptor_bytes.size() == kTerrainMaterialDescriptorFixedBytes + kTerrainMaterialRows);
    auto descriptor = jc_parse_terrain_material_descriptor(descriptor_bytes, "fixture.dat");
    REQUIRE(descriptor);
    const TerrainMaterialDescriptor &parsed = descriptor.value();

    // rows: u16[128] @0, monotonic, rows[127] = 127.
    REQUIRE(parsed.rows[0] == 0);
    REQUIRE(parsed.rows[64] == 64);
    REQUIRE(parsed.rows[127] == 127);
    // pairs: u16[256] @256; pair 5 = {id 5, run 128}.
    REQUIRE((parsed.pairs[5] & 0xffu) == 5);
    REQUIRE((parsed.pairs[5] >> 8) == 128);
    REQUIRE(parsed.pairs[0] == 0);
    // rle_length: u32 @768.
    REQUIRE(parsed.rle_length == 128);
    // rle: @772, 128 bytes of symbol 5.
    REQUIRE(parsed.rle.size() == 128);
    REQUIRE(parsed.rle[0] == 5);
    REQUIRE(parsed.rle[127] == 5);
    // colour[256] and lut_index[256] follow the rle stream; lut_index is
    // preserved raw (codebook absent), never coerced.
    REQUIRE(parsed.colour[0] == 3);
    REQUIRE(parsed.colour[1] == 10);
    REQUIRE(parsed.colour[255] == static_cast<std::uint8_t>(255 * 7 + 3));
    REQUIRE(parsed.lut_index[0] == 11);
    REQUIRE(parsed.lut_index[255] == static_cast<std::uint8_t>(255 * 37 + 11));
    // Total size and provenance.
    REQUIRE(parsed.total_bytes() == 1284 + 128);
    REQUIRE(parsed.provenance == JCProvenance::decoded);
    REQUIRE(parsed.codebook_provenance == JCProvenance::fallback);
}

TEST_CASE("material descriptor rejects malformed input", "[terrain][chunk]") {
    // Truncated fixed part.
    {
        auto truncated = make_single_run_descriptor();
        truncated.resize(1283);
        auto descriptor = jc_parse_terrain_material_descriptor(truncated, "fixture.dat");
        REQUIRE_FALSE(descriptor);
        REQUIRE(descriptor.error().code == JCErrorCode::malformed);
        REQUIRE(descriptor.error().reason.find("truncated") != std::string::npos);
    }
    // rle_length runs past the chunk (cap before allocation).
    {
        auto bytes = make_single_run_descriptor();
        put_u32_at(bytes, kTerrainMaterialRleLengthOffset, 0xfffffff0u);
        auto descriptor = jc_parse_terrain_material_descriptor(bytes, "fixture.dat");
        REQUIRE_FALSE(descriptor);
        REQUIRE(descriptor.error().code == JCErrorCode::malformed);
        REQUIRE(descriptor.error().reason.find("past the chunk") != std::string::npos);
    }
    // rle_length does not cover the last row: rows stay monotonic
    // (rows[126] = 63, rows[127] = 100) but rle_length = 50 < 100.
    {
        Bytes bytes;
        for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row)
            put_u16(bytes, row == 127 ? 100 : static_cast<std::uint16_t>(row / 2));
        for (std::uint32_t pair = 0; pair < kTerrainMaterialPairs; ++pair)
            put_u16(bytes, 0);
        put_u32(bytes, 50); // rle_length = 50 < rows[127] = 100
        for (std::size_t i = 0; i < 50 + 512; ++i)
            put_u8(bytes, 0);
        auto descriptor = jc_parse_terrain_material_descriptor(bytes, "fixture.dat");
        REQUIRE_FALSE(descriptor);
        REQUIRE(descriptor.error().code == JCErrorCode::malformed);
        REQUIRE(descriptor.error().reason.find("cover the last row") != std::string::npos);
    }
    // Non-monotonic rows: rows[0] = 9, rows[1] = 5 (little-endian bytes).
    {
        auto bytes = make_single_run_descriptor();
        bytes[0] = 9;
        bytes[1] = 0;
        bytes[2] = 5;
        bytes[3] = 0;
        auto descriptor = jc_parse_terrain_material_descriptor(bytes, "fixture.dat");
        REQUIRE_FALSE(descriptor);
        REQUIRE(descriptor.error().code == JCErrorCode::malformed);
        REQUIRE(descriptor.error().reason.find("monotonic") != std::string::npos);
    }
    // Row walk overruns the stream (zero run length never covers a cell).
    {
        Bytes bytes;
        for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row)
            put_u16(bytes, 0);
        for (std::uint32_t pair = 0; pair < kTerrainMaterialPairs; ++pair)
            put_u16(bytes, 0); // every run length 0
        put_u32(bytes, 1);     // rle_length = 1
        put_u8(bytes, 0);      // one symbol with run 0
        for (std::size_t i = 0; i < 512; ++i)
            put_u8(bytes, 0);
        auto descriptor = jc_parse_terrain_material_descriptor(bytes, "fixture.dat");
        REQUIRE_FALSE(descriptor);
        REQUIRE(descriptor.error().code == JCErrorCode::malformed);
        REQUIRE(descriptor.error().reason.find("overruns") != std::string::npos);
    }
}

// --- Layer lookup and clamp (docs section 5.3) -------------------------------

TEST_CASE("layer lookup table matches docs exactly and clamps 0..7", "[terrain][chunk]") {
    const std::array<std::uint8_t, 32> expected = {0, 1, 2, 7, 4, 5, 6, 7, 4, 1, 2, 2, 1, 1, 3, 7,
                                                   1, 0, 0, 0, 3, 1, 2, 1, 1, 1, 3, 3, 3, 3, 6, 3};
    REQUIRE(kTerrainMaterialLayerLut == expected);

    for (std::uint32_t raw = 0; raw < 256; ++raw) {
        const std::uint8_t expected_layer = kTerrainMaterialLayerLut[raw & kTerrainMaterialIdMask];
        REQUIRE(jc_terrain_material_layer(static_cast<std::uint8_t>(raw)) == expected_layer);
    }
    // Mask: 0x85 behaves as 0x05 -> LUT[5] = 5; 0xff as 0x1f -> LUT[31] = 3.
    REQUIRE(jc_terrain_material_layer(0x85) == 5);
    REQUIRE(jc_terrain_material_layer(0xff) == 3);

    // Runtime clamp 0..7.
    for (std::uint32_t layer = 0; layer <= 7; ++layer)
        REQUIRE(jc_terrain_layer_clamp(static_cast<std::uint8_t>(layer)) == layer);
    REQUIRE(jc_terrain_layer_clamp(8) == 7);
    REQUIRE(jc_terrain_layer_clamp(255) == 7);
}

// --- RLE expansion (docs section 5.3) ----------------------------------------

TEST_CASE("RLE expansion fills the 128x128 grid", "[terrain][chunk]") {
    // Single run: every cell is raw id 5 -> layer LUT[5] = 5.
    {
        auto descriptor =
            jc_parse_terrain_material_descriptor(make_single_run_descriptor(), "fixture.dat");
        REQUIRE(descriptor);
        auto grid = jc_terrain_expand_material_rle(descriptor.value(), "fixture.dat");
        REQUIRE(grid);
        REQUIRE(grid.value().provenance == JCProvenance::decoded);
        for (std::size_t i = 0; i < kTerrainMaterialLayerGridCells; ++i) {
            REQUIRE(grid.value().raw_ids[i] == 5);
            REQUIRE(grid.value().layers[i] == 5);
        }
    }
    // Two runs: cells 0..1 are id 3 (layer 7), cells 2..127 are id 4
    // (layer 4), per row; grid order is [z * 128 + x].
    {
        auto descriptor =
            jc_parse_terrain_material_descriptor(make_two_run_descriptor(), "fixture.dat");
        REQUIRE(descriptor);
        auto grid = jc_terrain_expand_material_rle(descriptor.value(), "fixture.dat");
        REQUIRE(grid);
        for (std::uint32_t z = 0; z < 128; ++z) {
            const std::size_t row = static_cast<std::size_t>(z) * 128;
            REQUIRE(grid.value().raw_ids[row + 0] == 3);
            REQUIRE(grid.value().raw_ids[row + 1] == 3);
            REQUIRE(grid.value().layers[row + 0] == 7);
            REQUIRE(grid.value().layers[row + 1] == 7);
            REQUIRE(grid.value().raw_ids[row + 2] == 4);
            REQUIRE(grid.value().raw_ids[row + 127] == 4);
            REQUIRE(grid.value().layers[row + 127] == 4);
        }
    }
    // Mask: pair id 0x85 stays raw 0x85 but maps to layer LUT[5] = 5.
    {
        auto descriptor = jc_parse_terrain_material_descriptor(
            make_single_run_descriptor(0x85, 128, 9), "fixture.dat");
        REQUIRE(descriptor);
        auto grid = jc_terrain_expand_material_rle(descriptor.value(), "fixture.dat");
        REQUIRE(grid);
        REQUIRE(grid.value().raw_ids[0] == 0x85);
        REQUIRE(grid.value().layers[0] == 5);
    }
    // Malformed expansion: a hand-modified descriptor whose runs never cover
    // a cell fails the walk.
    {
        auto descriptor =
            jc_parse_terrain_material_descriptor(make_single_run_descriptor(), "fixture.dat");
        REQUIRE(descriptor);
        descriptor.value().pairs[5] = 5; // id 5, run length 0
        auto grid = jc_terrain_expand_material_rle(descriptor.value(), "fixture.dat");
        REQUIRE_FALSE(grid);
        REQUIRE(grid.error().code == JCErrorCode::malformed);
    }
}

// --- Chunk parse and spans (docs sections 5.1/5.3) ---------------------------

TEST_CASE("chunk parse exposes descriptor and texture spans", "[terrain][chunk]") {
    auto chunk_fixture = make_chunk(make_single_run_descriptor());
    auto record = make_record_with_chunk(chunk_fixture.bytes, 316);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);

    auto chunk =
        jc_parse_terrain_chunk(table.value(), record, jc_terrain_chunk_index(60, 4), "fixture.dat");
    REQUIRE(chunk);
    const TerrainChunk &parsed = chunk.value();
    REQUIRE(parsed.index == 316);
    REQUIRE(parsed.offset == kTerrainChunkDataStart);
    REQUIRE(parsed.size == chunk_fixture.bytes.size());
    REQUIRE(parsed.provenance == JCProvenance::decoded);
    REQUIRE(parsed.geometry_provenance == JCProvenance::unknown);

    // Descriptor: rle_length 128 -> total 1412 bytes.
    REQUIRE(parsed.material.rle_length == 128);
    REQUIRE(parsed.material.total_bytes() == 1412);

    // Empty-geometry chunk: the pair starts at the descriptor end.
    const JCOffset anchor = parsed.offset + kTerrainMaterialDescriptorFixedBytes + 128;
    REQUIRE(parsed.geometry.size == 0);
    REQUIRE(parsed.base.offset == anchor);
    REQUIRE(parsed.base.size == kTerrainChunkBaseTileBytes);
    REQUIRE(parsed.normal.offset == anchor + kTerrainChunkBaseTileBytes);
    REQUIRE(parsed.normal.size == kTerrainChunkNormalTileBytes);
    REQUIRE(parsed.normal.offset ==
            parsed.base.offset + kTerrainChunkBaseTileBytes); // pair adjacency
    REQUIRE(parsed.tail.offset == parsed.normal.offset + kTerrainChunkNormalTileBytes);
    REQUIRE(parsed.tail.size == chunk_fixture.tail_bytes);
    REQUIRE(parsed.tail.end() == parsed.offset + parsed.size);

    // Spans address the record bytes verbatim.
    auto base_bytes = jc_terrain_record_span(record, parsed.base);
    REQUIRE(base_bytes.size() == kTerrainChunkBaseTileBytes);
    auto normal_bytes = jc_terrain_record_span(record, parsed.normal);
    REQUIRE(normal_bytes.size() == kTerrainChunkNormalTileBytes);
    auto tail_bytes = jc_terrain_record_span(record, parsed.tail);
    REQUIRE(tail_bytes.size() == chunk_fixture.tail_bytes);
}

TEST_CASE("chunk parse preserves a non-empty geometry span raw", "[terrain][chunk]") {
    constexpr std::size_t geometry_size = 100;
    auto chunk_fixture = make_chunk(make_single_run_descriptor(), geometry_size);
    auto record = make_record_with_chunk(chunk_fixture.bytes, 316);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);
    auto chunk = jc_parse_terrain_chunk(table.value(), record, 316, "fixture.dat");
    REQUIRE(chunk);

    const TerrainChunk &parsed = chunk.value();
    const JCOffset anchor =
        parsed.offset + kTerrainMaterialDescriptorFixedBytes + parsed.material.rle_length;
    REQUIRE(parsed.geometry.offset == anchor);
    REQUIRE(parsed.geometry.size == geometry_size);
    REQUIRE(parsed.base.offset == anchor + geometry_size);

    // The geometry bytes are preserved verbatim (unknown structure, never
    // decoded or coerced).
    auto geometry = jc_terrain_record_span(record, parsed.geometry);
    REQUIRE(geometry.size() == geometry_size);
    for (std::size_t i = 0; i < geometry_size; ++i)
        REQUIRE(geometry[i] == static_cast<std::uint8_t>(i * 31 + 7));
    REQUIRE(parsed.geometry_provenance == JCProvenance::unknown);
}

TEST_CASE("chunk parse rejects a chunk without a valid pair", "[terrain][chunk]") {
    // A non-periodic "normal" never validates as a DXT5 candidate.
    auto chunk_fixture = make_chunk(make_single_run_descriptor(), 0, 37, false);
    auto record = make_record_with_chunk(chunk_fixture.bytes, 316);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);
    auto chunk = jc_parse_terrain_chunk(table.value(), record, 316, "fixture.dat");
    REQUIRE_FALSE(chunk);
    REQUIRE(chunk.error().code == JCErrorCode::malformed);
    REQUIRE(chunk.error().reason.find("pair") != std::string::npos);
}

TEST_CASE("chunk parse rejects out-of-range and broken chunks", "[terrain][chunk]") {
    auto chunk_fixture = make_chunk(make_single_run_descriptor());
    auto record = make_record_with_chunk(chunk_fixture.bytes, 316);
    auto table = jc_parse_terrain_chunk_table(record, "fixture.dat");
    REQUIRE(table);

    auto out_of_range =
        jc_parse_terrain_chunk(table.value(), record, kTerrainChunkCount, "fixture.dat");
    REQUIRE_FALSE(out_of_range);
    REQUIRE(out_of_range.error().code == JCErrorCode::invalid_argument);

    // Empty chunks (zero size) fail the descriptor bound, not the table.
    auto empty_chunk = jc_parse_terrain_chunk(table.value(), record, 0, "fixture.dat");
    REQUIRE_FALSE(empty_chunk);
    REQUIRE(empty_chunk.error().code == JCErrorCode::malformed);
}

TEST_CASE("jc_terrain_record_span returns record bytes and empty outside", "[terrain][chunk]") {
    const Bytes record(64, 0xab);
    auto inside = jc_terrain_record_span(record, TerrainByteSpan{8, 16});
    REQUIRE(inside.size() == 16);
    REQUIRE(inside.data() == record.data() + 8);
    auto outside = jc_terrain_record_span(record, TerrainByteSpan{56, 16});
    REQUIRE(outside.empty());
    auto past = jc_terrain_record_span(record, TerrainByteSpan{64, 1});
    REQUIRE(past.empty());
}

// --- Per-chunk UV (docs section 5.1) -----------------------------------------

TEST_CASE("per-chunk UV maps world to the 512 m grid", "[terrain][chunk]") {
    // Chunk grid origins: -16384 + coord * 512.
    REQUIRE(jc_terrain_chunk_origin(0) == Approx(-16384.0f));
    REQUIRE(jc_terrain_chunk_origin(60) == Approx(14336.0f));
    REQUIRE(jc_terrain_chunk_origin(4) == Approx(-14336.0f));
    REQUIRE(jc_terrain_chunk_origin(63) == Approx(15872.0f));

    // UV = (world - chunk_origin) / 512; frame-4230's first terrain draw is
    // chunk 316 (col 60, row 4) with origin (14336, -14336).
    auto corner = jc_terrain_chunk_uv_at(60, 4, 14336.0f, -14336.0f);
    REQUIRE(corner.first == Approx(0.0f));
    REQUIRE(corner.second == Approx(0.0f));
    auto far = jc_terrain_chunk_uv_at(60, 4, 14848.0f, -13824.0f);
    REQUIRE(far.first == Approx(1.0f));
    REQUIRE(far.second == Approx(1.0f));
    auto mid = jc_terrain_chunk_uv_at(60, 4, 14592.0f, -14080.0f);
    REQUIRE(mid.first == Approx(0.5f));
    REQUIRE(mid.second == Approx(0.5f));

    // Tiles: 8x8 cells of 16x16 texels, one per 64 m terrain cell; the base
    // mip is one level.
    REQUIRE(kTerrainChunkTileCellsPerSide * kTerrainChunkTileCellMeters ==
            kTerrainChunkWorldSizeMeters);
    REQUIRE(kTerrainChunkTileCellTexels * kTerrainChunkTileCellsPerSide == kTerrainChunkTileSide);
    REQUIRE(kTerrainChunkTileSide == 128);
}

// --- Vertex colour derivation (docs section 5.3) ------------------------------

TEST_CASE("COLOR3.x clamps (colour+64,128,255)/255", "[terrain][chunk]") {
    // Validation target: the captured frame-4231 COLOR3 matched 1,734/1,734
    // vertices with this derivation.
    REQUIRE(jc_terrain_colour3_x(0) == Approx(128.0f / 255.0f));
    REQUIRE(jc_terrain_colour3_x(63) == Approx(128.0f / 255.0f));
    REQUIRE(jc_terrain_colour3_x(64) == Approx(128.0f / 255.0f));
    REQUIRE(jc_terrain_colour3_x(100) == Approx(164.0f / 255.0f));
    REQUIRE(jc_terrain_colour3_x(191) == Approx(1.0f));
    REQUIRE(jc_terrain_colour3_x(255) == Approx(1.0f));
    // Chunk 316's colour[0] = 209 reference byte.
    REQUIRE(jc_terrain_colour3_x(209) == Approx(255.0f / 255.0f));
}

TEST_CASE("COLOR4 = 63 * neighbour count", "[terrain][chunk]") {
    // Per-layer coverage weights 0/63/126/189/252; counts above 4 clamp.
    REQUIRE(jc_terrain_colour4(0) == 0);
    REQUIRE(jc_terrain_colour4(1) == 63);
    REQUIRE(jc_terrain_colour4(2) == 126);
    REQUIRE(jc_terrain_colour4(3) == 189);
    REQUIRE(jc_terrain_colour4(4) == 252);
    REQUIRE(jc_terrain_colour4(5) == 252);
    REQUIRE(jc_terrain_colour4(255) == 252);

    // Neighbour count on a decoded grid: a uniform layer-2 cell has all four
    // +-2 m neighbours sharing the layer.
    std::array<std::uint8_t, kTerrainMaterialLayerGridCells> layers{};
    layers.fill(2);
    REQUIRE(jc_terrain_colour4_neighbour_count(layers, 5, 5, 2) == 4);
    REQUIRE(jc_terrain_colour4(jc_terrain_colour4_neighbour_count(layers, 5, 5, 2)) == 252);

    // A corner cell counts only its in-grid neighbours: (0,0) with layer 0
    // has (1,0) and (0,1) in grid; make (1,0) layer 1 so only (0,1) shares.
    layers.fill(0);
    layers[1] = 1; // (x=1, z=0)
    REQUIRE(jc_terrain_colour4_neighbour_count(layers, 0, 0, 0) == 1);
    REQUIRE(jc_terrain_colour4(jc_terrain_colour4_neighbour_count(layers, 0, 0, 0)) == 63);

    // A mismatching neighbourhood counts zero; out-of-range counts zero.
    REQUIRE(jc_terrain_colour4_neighbour_count(layers, 0, 0, 3) == 0);
    REQUIRE(jc_terrain_colour4_neighbour_count(layers, 128, 0, 0) == 0);
    REQUIRE(jc_terrain_colour4_neighbour_count(layers, 0, 200, 0) == 0);
}

TEST_CASE("layer maps to BGRA channel", "[terrain][chunk]") {
    const std::array<std::uint8_t, 8> expected = {2, 1, 0, 3, 6, 5, 4, 7};
    REQUIRE(kTerrainLayerBgraChannel == expected);
    for (std::uint32_t layer = 0; layer < 8; ++layer)
        REQUIRE(jc_terrain_layer_bgra_channel(static_cast<std::uint8_t>(layer)) == expected[layer]);
    // Runtime clamp applies before the mapping.
    REQUIRE(jc_terrain_layer_bgra_channel(8) == 7);
    REQUIRE(jc_terrain_layer_bgra_channel(255) == 7);
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: GlobalTerrainData_PC.dat record 1335310099 parses when "
          "JC_GAME_ROOT is set",
          "[terrain][chunk][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab"))
        dir /= "Archives";
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    const auto record = reader.value().find_record(kTerrainChunkStreamRecordId);
    REQUIRE(record.has_value());
    auto payload = reader.value().read_payload(*record);
    REQUIRE(payload);
    // Exact shipped record size: 186,218,496 bytes.
    REQUIRE(payload.value().size() == kTerrainChunkStreamRecordBytes);

    // The u32[4096] table parses; data starts at 0x8000.
    auto table = jc_parse_terrain_chunk_table(payload.value(), "GlobalTerrainData_PC.dat");
    REQUIRE(table);
    REQUIRE(table.value().offsets[0] == kTerrainChunkDataStart);

    // Frame-4230's first terrain draw: chunk 316 = col 60, row 4, record
    // offset 0x00D0F000, size 0xD000.
    REQUIRE(table.value().offsets[316] == 0x00D0F000u);
    auto span = table.value().chunk_span(60, 4);
    REQUIRE(span);
    REQUIRE(span.value().offset == 0x00D0F000);
    REQUIRE(span.value().size == 0xD000);

    auto chunk =
        jc_parse_terrain_chunk(table.value(), payload.value(), 316, "GlobalTerrainData_PC.dat");
    REQUIRE(chunk);
    INFO("chunk 316 parsed: rle_length=" << chunk.value().material.rle_length);

    // Decoded descriptor references (chunk 316).
    REQUIRE(chunk.value().material.rle_length == 4965);
    REQUIRE(chunk.value().material.rows[127] == 4925);
    REQUIRE(chunk.value().material.colour[0] == 209);

    // Texture pair offsets: base record 0x00D10869, normal 0x00D12869; the
    // under-specified geometry span is empty in the shipped record.
    REQUIRE(chunk.value().base.offset == 0x00D10869);
    REQUIRE(chunk.value().normal.offset == 0x00D12869);
    REQUIRE(chunk.value().geometry.size == 0);
    REQUIRE(chunk.value().base.size == kTerrainChunkBaseTileBytes);
    REQUIRE(chunk.value().normal.size == kTerrainChunkNormalTileBytes);

    // Raw FNV-1a 64 hashes of the shipped tiles.
    auto base_bytes = jc_terrain_record_span(payload.value(), chunk.value().base);
    auto normal_bytes = jc_terrain_record_span(payload.value(), chunk.value().normal);
    REQUIRE(base_bytes.size() == kTerrainChunkBaseTileBytes);
    REQUIRE(normal_bytes.size() == kTerrainChunkNormalTileBytes);
    REQUIRE(fnv1a64(base_bytes) == 0x9fbcec45c84ba0eeull);
    REQUIRE(fnv1a64(normal_bytes) == 0x1603097f4903c424ull);

    // The record lives in pc0.arc at file offset 0x14000, so the base tile
    // pc0 offset is 0x00D24869.
    auto range = reader.value().map_record(*record);
    REQUIRE(range);
    REQUIRE(range.value().archive_name == "pc0.arc");
    REQUIRE(range.value().file_offset == 0x14000);
    INFO("base pc0 offset: 0x" << std::hex
                               << (range.value().file_offset + chunk.value().base.offset));
    REQUIRE(range.value().file_offset + chunk.value().base.offset == 0x00D24869);

    // Decoded mean of the base DXT1 (one mip) via the existing texture
    // decoder: reference (89.7615, 86.8045, 68.7975).
    auto dds = make_dds_dxt1(kTerrainChunkTileSide, kTerrainChunkTileSide, base_bytes);
    auto texture = jc_decode_dds(dds, "chunk-316-base.dds");
    REQUIRE(texture);
    REQUIRE_FALSE(texture.value().levels.empty());
    const TextureLevel &level = texture.value().levels[0];
    REQUIRE(level.width == kTerrainChunkTileSide);
    REQUIRE(level.height == kTerrainChunkTileSide);
    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
    const std::size_t texels = static_cast<std::size_t>(level.width) * level.height;
    REQUIRE(level.rgba.size() == texels * 4u);
    for (std::size_t i = 0; i < texels; ++i) {
        sum_r += level.rgba[i * 4u + 0];
        sum_g += level.rgba[i * 4u + 1];
        sum_b += level.rgba[i * 4u + 2];
    }
    REQUIRE(sum_r / texels == Approx(89.7615).epsilon(0.001));
    REQUIRE(sum_g / texels == Approx(86.8045).epsilon(0.001));
    REQUIRE(sum_b / texels == Approx(68.7975).epsilon(0.001));

    // The RLE expands to the 128x128 grid; report a few sampled cells.
    auto grid = jc_terrain_expand_material_rle(chunk.value().material, "GlobalTerrainData_PC.dat");
    REQUIRE(grid);
    INFO("layer grid cell (0,0): raw=" << static_cast<int>(grid.value().raw_ids[0])
                                       << " layer=" << static_cast<int>(grid.value().layers[0]));
    const std::size_t cell_64_64 = 64 * 128 + 64;
    INFO("layer grid cell (64,64): raw=" << static_cast<int>(grid.value().raw_ids[cell_64_64])
                                         << " layer="
                                         << static_cast<int>(grid.value().layers[cell_64_64]));
    SUCCEED("GlobalTerrainData record parsed with zero failures");
}
