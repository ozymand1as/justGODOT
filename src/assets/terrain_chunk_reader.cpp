#include "assets/terrain_chunk_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace just_godot {

namespace {

// Explicit little-endian assembly: the host byte order is never assumed
// (docs section 5.1: the chunk table and descriptor are little-endian).
std::uint16_t read_u16_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(p[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t read_u32_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

JCError terrain_chunk_error(JCErrorCode code, std::string_view source, JCOffset offset,
                            std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string("GlobalTerrainData_PC.dat") : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

// True when the 16,384-byte window at `at` inside `chunk` is a constant-alpha
// DXT5 candidate: every one of the 1024 16-byte blocks shares the first block's
// 8-byte alpha prefix ([alpha0][alpha1][48-bit selectors]). The shipped
// terrain normal maps store a constant/unused alpha, so this is the observed
// structural signature of the normal tile; it is a locator only and never
// decodes DXT bytes (docs sections 5.1/5.3; the tile pair is located, the
// textures stay raw spans for texture_decoder).
bool terrain_normal_alpha_candidate(std::span<const std::uint8_t> chunk, std::size_t at) noexcept {
    if (at + kTerrainChunkNormalTileBytes > chunk.size())
        return false;
    const std::uint8_t *window = chunk.data() + at;
    const std::uint8_t *first = window;
    for (std::size_t block = 1; block < kTerrainChunkNormalTileBytes / 16u; ++block) {
        const std::uint8_t *candidate = window + block * 16u;
        if (std::memcmp(candidate, first, 8) != 0)
            return false;
    }
    return true;
}

} // namespace

std::span<const std::uint8_t> jc_terrain_record_span(std::span<const std::uint8_t> record,
                                                     TerrainByteSpan span) noexcept {
    if (span.offset > record.size() || span.size > record.size() - span.offset)
        return {};
    return record.subspan(span.offset, span.size);
}

JCResult<TerrainByteSpan> TerrainChunkTable::chunk_span(std::uint32_t col,
                                                        std::uint32_t row) const noexcept {
    if (col >= kTerrainChunkGridSide || row >= kTerrainChunkGridSide)
        return JCResult<TerrainByteSpan>::err(terrain_chunk_error(
            JCErrorCode::invalid_argument, {}, 0, "chunk col/row is outside the 64x64 grid"));
    return chunk_span_at(jc_terrain_chunk_index(col, row));
}

JCResult<TerrainByteSpan> TerrainChunkTable::chunk_span_at(std::uint32_t index) const noexcept {
    if (index >= kTerrainChunkCount)
        return JCResult<TerrainByteSpan>::err(
            terrain_chunk_error(JCErrorCode::invalid_argument, {}, index,
                                "chunk index is outside the 4096-entry table"));
    const JCOffset begin = offsets[index];
    const JCOffset end = index + 1 < kTerrainChunkCount ? offsets[index + 1] : record_size;
    if (record_size <= begin || end > record_size || begin > end)
        return JCResult<TerrainByteSpan>::err(terrain_chunk_error(
            JCErrorCode::out_of_range, {}, index, "chunk span is outside the parsed record"));
    return JCResult<TerrainByteSpan>::ok(TerrainByteSpan{begin, end - begin});
}

JCResult<TerrainChunkTable> jc_parse_terrain_chunk_table(std::span<const std::uint8_t> record,
                                                         std::string_view source) {
    if (record.size() < kTerrainChunkDataStart)
        return JCResult<TerrainChunkTable>::err(
            terrain_chunk_error(JCErrorCode::malformed, source, record.size(),
                                "record is shorter than the 0x8000 data start"));

    TerrainChunkTable table;
    for (std::uint32_t i = 0; i < kTerrainChunkCount; ++i)
        table.offsets[i] = read_u32_le(record.data() + i * 4u);

    for (std::uint32_t i = 1; i < kTerrainChunkCount; ++i) {
        if (table.offsets[i] < table.offsets[i - 1])
            return JCResult<TerrainChunkTable>::err(terrain_chunk_error(
                JCErrorCode::malformed, source, i * 4u, "chunk offsets are not monotonic"));
    }
    if (table.offsets[0] < kTerrainChunkDataStart)
        return JCResult<TerrainChunkTable>::err(
            terrain_chunk_error(JCErrorCode::malformed, source, 0,
                                "first chunk offset precedes the 0x8000 data start"));
    if (table.offsets[kTerrainChunkCount - 1] >= record.size())
        return JCResult<TerrainChunkTable>::err(
            terrain_chunk_error(JCErrorCode::malformed, source, (kTerrainChunkCount - 1) * 4u,
                                "last chunk offset is outside the record"));

    table.record_size = record.size();
    table.provenance = JCProvenance::decoded;
    return JCResult<TerrainChunkTable>::ok(std::move(table));
}

JCResult<TerrainMaterialDescriptor>
jc_parse_terrain_material_descriptor(std::span<const std::uint8_t> chunk, std::string_view source) {
    if (chunk.size() < kTerrainMaterialDescriptorFixedBytes)
        return JCResult<TerrainMaterialDescriptor>::err(
            terrain_chunk_error(JCErrorCode::malformed, source, chunk.size(),
                                "descriptor fixed part (1284 bytes) is truncated"));

    const std::uint8_t *data = chunk.data();
    TerrainMaterialDescriptor descriptor;

    // u16 rows[128]: RLE row offsets, monotonic (docs section 5.3).
    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row) {
        const std::uint16_t value = read_u16_le(data + row * 2u);
        if (row > 0 && value < descriptor.rows[row - 1])
            return JCResult<TerrainMaterialDescriptor>::err(
                terrain_chunk_error(JCErrorCode::malformed, source, row * 2u,
                                    "descriptor row offsets are not monotonic"));
        descriptor.rows[row] = value;
    }

    // u16 pairs[256]: {raw material id (low byte), run length (high byte)}.
    for (std::uint32_t pair = 0; pair < kTerrainMaterialPairs; ++pair)
        descriptor.pairs[pair] = read_u16_le(data + kTerrainMaterialRowsBytes + pair * 2u);

    // u32 rle_length @768.
    descriptor.rle_length = read_u32_le(data + kTerrainMaterialRleLengthOffset);

    // Caps before allocation: the rle stream plus the colour/lut grids must
    // fit inside the chunk (1284 = 772 + 2x256, so the subtraction cannot
    // underflow once the fixed part is present).
    const std::size_t fixed_tail = 2u * kTerrainMaterialGridBytes;
    if (static_cast<std::uint64_t>(descriptor.rle_length) >
        chunk.size() - kTerrainMaterialHeaderBytes - fixed_tail)
        return JCResult<TerrainMaterialDescriptor>::err(
            terrain_chunk_error(JCErrorCode::malformed, source, kTerrainMaterialRleLengthOffset,
                                "rle_length runs past the chunk"));
    if (descriptor.rle_length < descriptor.rows[kTerrainMaterialRows - 1])
        return JCResult<TerrainMaterialDescriptor>::err(
            terrain_chunk_error(JCErrorCode::malformed, source, kTerrainMaterialRleLengthOffset,
                                "rle_length does not cover the last row"));

    // u8 rle[rle_length], then colour[256] and lut_index[256] (raw: the
    // codebook is absent, so lut_index is preserved, never coerced).
    descriptor.rle.assign(data + kTerrainMaterialHeaderBytes,
                          data + kTerrainMaterialHeaderBytes + descriptor.rle_length);
    const std::size_t colour_at = kTerrainMaterialHeaderBytes + descriptor.rle_length;
    for (std::size_t i = 0; i < kTerrainMaterialGridBytes; ++i) {
        descriptor.colour[i] = data[colour_at + i];
        descriptor.lut_index[i] = data[colour_at + kTerrainMaterialGridBytes + i];
    }

    // Structural walk: every one of the 128 rows must cover 128 cells through
    // the run table. This separates the descriptor from the payload that
    // follows it in the same chunk.
    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row) {
        std::size_t at = descriptor.rows[row];
        std::uint32_t covered = 0;
        while (covered <= kTerrainMaterialLayerGridSide - 1u) {
            if (at >= descriptor.rle.size())
                return JCResult<TerrainMaterialDescriptor>::err(terrain_chunk_error(
                    JCErrorCode::malformed, source, kTerrainMaterialHeaderBytes + at,
                    "RLE row overruns its stream"));
            covered += descriptor.pairs[descriptor.rle[at++]] >> 8;
        }
    }

    descriptor.provenance = JCProvenance::decoded;
    descriptor.codebook_provenance = JCProvenance::fallback;
    return JCResult<TerrainMaterialDescriptor>::ok(std::move(descriptor));
}

JCResult<TerrainMaterialGrid>
jc_terrain_expand_material_rle(const TerrainMaterialDescriptor &descriptor,
                               std::string_view source) {
    TerrainMaterialGrid grid;
    const std::vector<std::uint8_t> &rle = descriptor.rle;

    for (std::uint32_t row = 0; row < kTerrainMaterialRows; ++row) {
        std::size_t at = descriptor.rows[row];
        std::uint32_t cell = 0;
        while (cell < kTerrainMaterialLayerGridSide) {
            if (at >= rle.size())
                return JCResult<TerrainMaterialGrid>::err(terrain_chunk_error(
                    JCErrorCode::malformed, source, kTerrainMaterialHeaderBytes + at,
                    "RLE row overruns its stream"));
            const std::uint8_t symbol = rle[at++];
            const std::uint16_t pair = descriptor.pairs[symbol];
            const std::uint8_t raw_id = static_cast<std::uint8_t>(pair & 0xffu);
            const std::uint32_t run = pair >> 8;
            for (std::uint32_t k = 0; k < run && cell < kTerrainMaterialLayerGridSide; ++k) {
                const std::size_t index =
                    static_cast<std::size_t>(row) * kTerrainMaterialLayerGridSide + cell;
                grid.raw_ids[index] = raw_id;
                grid.layers[index] = jc_terrain_material_layer(raw_id);
                ++cell;
            }
        }
    }

    grid.provenance = JCProvenance::decoded;
    return JCResult<TerrainMaterialGrid>::ok(std::move(grid));
}

JCResult<TerrainChunk> jc_parse_terrain_chunk(const TerrainChunkTable &table,
                                              std::span<const std::uint8_t> record,
                                              std::uint32_t index, std::string_view source) {
    auto span_result = table.chunk_span_at(index);
    if (!span_result)
        return JCResult<TerrainChunk>::err(std::move(span_result.error()));
    const TerrainByteSpan chunk_span = span_result.value();
    if (chunk_span.end() > record.size())
        return JCResult<TerrainChunk>::err(terrain_chunk_error(
            JCErrorCode::malformed, source, chunk_span.offset, "chunk span exceeds the record"));

    const std::span<const std::uint8_t> chunk = record.subspan(chunk_span.offset, chunk_span.size);

    auto descriptor_result = jc_parse_terrain_material_descriptor(chunk, source);
    if (!descriptor_result)
        return JCResult<TerrainChunk>::err(std::move(descriptor_result.error()));
    TerrainMaterialDescriptor &descriptor = descriptor_result.value();

    // Locate the texture pair. The documented primary position is the
    // descriptor end (the base tile starts immediately after the descriptor;
    // verified for all 4096 shipped chunks), so the scan begins there and the
    // geometry span is empty for shipped records. Any bytes between the
    // descriptor end and the located base tile are preserved raw as the
    // under-specified geometry span (docs section 5.1).
    const JCOffset anchor = chunk_span.offset + descriptor.total_bytes();
    const JCOffset chunk_end = chunk_span.end();
    for (JCOffset at = anchor + kTerrainChunkBaseTileBytes;
         at + kTerrainChunkNormalTileBytes <= chunk_end; ++at) {
        if (!terrain_normal_alpha_candidate(chunk,
                                            static_cast<std::size_t>(at - chunk_span.offset)))
            continue;

        const JCOffset base = at - kTerrainChunkBaseTileBytes;
        TerrainChunk out;
        out.index = index;
        out.offset = chunk_span.offset;
        out.size = chunk_span.size;
        out.material = std::move(descriptor);
        out.geometry = TerrainByteSpan{anchor, base - anchor};
        out.base = TerrainByteSpan{base, kTerrainChunkBaseTileBytes};
        out.normal = TerrainByteSpan{at, kTerrainChunkNormalTileBytes};
        out.tail = TerrainByteSpan{at + kTerrainChunkNormalTileBytes,
                                   chunk_end - (at + kTerrainChunkNormalTileBytes)};
        out.provenance = JCProvenance::decoded;
        out.geometry_provenance = JCProvenance::unknown;
        return JCResult<TerrainChunk>::ok(std::move(out));
    }

    return JCResult<TerrainChunk>::err(
        terrain_chunk_error(JCErrorCode::malformed, source, chunk_span.offset,
                            "no base/normal DXT1/DXT5 pair found in chunk"));
}

} // namespace just_godot
