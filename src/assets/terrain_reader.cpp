#include "assets/terrain_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace just_godot {

namespace {

// Explicit little-endian u16 assembly: the host byte order is never assumed
// (docs section 5.1: GlobalHeights.raw is little-endian u16).
std::uint16_t read_u16_le(const std::uint8_t *p) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(p[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8));
}

void append_u16_le(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

JCError terrain_error(JCErrorCode code, std::string_view source, JCOffset offset,
                      std::string reason) {
    JCError error;
    error.code = code;
    error.source = source.empty() ? std::string("terrain") : std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

} // namespace

const char *jc_terrain_height_model_name(TerrainHeightModel model) noexcept {
    switch (model) {
    case TerrainHeightModel::kDrawnU16:
        return "drawn-u16";
    case TerrainHeightModel::kReworkU16:
        return "rework-u16";
    case TerrainHeightModel::kGuestByte:
        return "guest-byte";
    }
    return "unknown";
}

std::optional<TerrainHeightModel>
jc_terrain_height_model_from_name(std::string_view name) noexcept {
    if (name == "drawn-u16")
        return TerrainHeightModel::kDrawnU16;
    if (name == "rework-u16")
        return TerrainHeightModel::kReworkU16;
    if (name == "guest-byte")
        return TerrainHeightModel::kGuestByte;
    return std::nullopt;
}

JCProvenance jc_terrain_height_model_provenance(TerrainHeightModel model) noexcept {
    switch (model) {
    case TerrainHeightModel::kDrawnU16:
        // Production default: the original-tree scale is decoded format
        // evidence (the kTerrainHeightScale field; W1 VB capture and the
        // .blo regression pin sample*1785/65535).
        return JCProvenance::decoded;
    case TerrainHeightModel::kReworkU16:
    case TerrainHeightModel::kGuestByte:
        // Named native configurations kept separate from production
        // (plan section 5.3). kGuestByte usage is native/A-B research and
        // is never promoted to decoded.
        return JCProvenance::native;
    }
    return JCProvenance::unknown;
}

const char *jc_terrain_source_slot_name(TerrainSourceSlot slot) noexcept {
    switch (slot) {
    case TerrainSourceSlot::Drawn:
        return "drawn";
    case TerrainSourceSlot::Ground:
        return "ground";
    case TerrainSourceSlot::Physics:
        return "physics";
    case TerrainSourceSlot::Planner:
        return "planner";
    case TerrainSourceSlot::Cache:
        return "cache";
    }
    return "unknown";
}

std::optional<TerrainSourceSlot> jc_terrain_source_slot_from_name(std::string_view name) noexcept {
    if (name == "drawn")
        return TerrainSourceSlot::Drawn;
    if (name == "ground")
        return TerrainSourceSlot::Ground;
    if (name == "physics")
        return TerrainSourceSlot::Physics;
    if (name == "planner")
        return TerrainSourceSlot::Planner;
    if (name == "cache")
        return TerrainSourceSlot::Cache;
    return std::nullopt;
}

JCResult<TerrainHeightfield> jc_parse_global_heights(std::span<const std::uint8_t> bytes,
                                                     std::string_view source) {
    // Size bounds are checked before any allocation: the record is exactly
    // 512×512 LE u16 = 524,288 bytes (docs section 5.1).
    if (bytes.size() != kTerrainGridBytes) {
        const bool short_payload = bytes.size() < kTerrainGridBytes;
        return JCResult<TerrainHeightfield>::err(terrain_error(
            JCErrorCode::malformed, source, 0,
            "expected " + std::to_string(kTerrainGridBytes) + " bytes (512x512 u16), got " +
                std::to_string(bytes.size()) + (short_payload ? " (short)" : " (oversized)")));
    }

    TerrainHeightfield field;
    field.samples.resize(kTerrainGridSampleCount); // bounded by the validated size
    for (std::size_t i = 0; i < kTerrainGridSampleCount; ++i)
        field.samples[i] = read_u16_le(bytes.data() + i * 2);
    // origin_x/z and cell_size keep their fixed decoded defaults; sources
    // keeps every slot at kDrawnU16; provenance stays decoded.
    return JCResult<TerrainHeightfield>::ok(std::move(field));
}

float jc_terrain_scale_sample(std::uint16_t sample, TerrainHeightModel model) noexcept {
    switch (model) {
    case TerrainHeightModel::kDrawnU16:
        // docs section 5.1: world_y = sample * 1785/65535 (original tree;
        // kTerrainHeightScale is the same ratio in ×256 form).
        return static_cast<float>(sample) * kTerrainDrawnU16Scale;
    case TerrainHeightModel::kReworkU16:
        // docs section 5.1: rework production alternative sample/256*7.0.
        // sample*(7/256) is bit-identical in float32: both forms are exact
        // (sample/256 is a power-of-two scaling, sample*7 <= 458745 < 2^24).
        return static_cast<float>(sample) * kTerrainReworkU16Scale;
    case TerrainHeightModel::kGuestByte:
        // docs section 5.1: guest getter returns byte * 7.0000005 with
        // byte = sample >> 8 (guest loader 0x523200 truncation).
        return static_cast<float>(sample >> 8) * kTerrainGuestByteScale;
    }
    return 0.0f;
}

float jc_terrain_drawn_guest_delta(std::uint16_t sample) noexcept {
    // docs section 5.1: node delta drawn−guest = (u16 & 0xff)/256 * 7
    // (0–6.9727 m, corpus mean 3.2576 m).
    return static_cast<float>(sample & 0xFFu) / 256.0f * 7.0f;
}

std::uint8_t jc_terrain_guest_byte(std::uint16_t sample) noexcept {
    // docs section 5.1: the guest loader keeps the high byte (u16 >> 8).
    return static_cast<std::uint8_t>(sample >> 8);
}

JCResult<std::vector<std::uint8_t>> jc_terrain_guest_byte_cache(const TerrainHeightfield &field) {
    if (field.samples.size() != kTerrainGridSampleCount) {
        return JCResult<std::vector<std::uint8_t>>::err(
            terrain_error(JCErrorCode::malformed, "terrain", 0,
                          "heightfield grid is empty or malformed: expected " +
                              std::to_string(kTerrainGridSampleCount) + " samples, got " +
                              std::to_string(field.samples.size())));
    }
    std::vector<std::uint8_t> cache;
    cache.reserve(kTerrainGuestByteCacheBytes);
    for (std::uint16_t sample : field.samples)
        cache.push_back(jc_terrain_guest_byte(sample));
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(cache));
}

float jc_terrain_guest_getter(const TerrainHeightfield &field, std::int32_t ix,
                              std::int32_t iz) noexcept {
    if (field.samples.size() != kTerrainGridSampleCount)
        return 0.0f;
    // docs section 5.1 (guest 0x5235d0): index (ix&511)+((iz&511)<<9); the
    // &511 mask wraps negative/oversized indices toroidally, exactly as the
    // guest getter does. C++20 two's-complement & gives the same result.
    const std::size_t wrapped =
        (static_cast<std::uint32_t>(ix) & 511u) + ((static_cast<std::uint32_t>(iz) & 511u) << 9);
    const std::uint8_t byte = jc_terrain_guest_byte(field.samples[wrapped]);
    return static_cast<float>(byte) * kTerrainGuestByteScale;
}

JCResult<float> jc_terrain_sample_bilinear(const TerrainHeightfield &field, float world_x,
                                           float world_z, TerrainSourceSlot slot) {
    if (!std::isfinite(world_x) || !std::isfinite(world_z)) {
        return JCResult<float>::err(
            terrain_error(JCErrorCode::invalid_argument, "terrain", 0,
                          "bilinear sample requires finite world coordinates, got (" +
                              std::to_string(world_x) + ", " + std::to_string(world_z) + ")"));
    }
    if (field.samples.size() != kTerrainGridSampleCount) {
        return JCResult<float>::err(
            terrain_error(JCErrorCode::malformed, "terrain", 0,
                          "heightfield grid is empty or malformed: expected " +
                              std::to_string(kTerrainGridSampleCount) + " samples, got " +
                              std::to_string(field.samples.size())));
    }
    if (field.cell_size <= 0.0f) {
        return JCResult<float>::err(terrain_error(JCErrorCode::invalid_argument, "terrain", 0,
                                                  "cell_size must be positive"));
    }

    // Grid coordinates; the valid span is the node span
    // [origin, origin + (512-1)*cell] on each axis.
    const float gx = (world_x - field.origin_x) / field.cell_size;
    const float gz = (world_z - field.origin_z) / field.cell_size;
    const float last_x = static_cast<float>(kTerrainGridWidth - 1);
    const float last_z = static_cast<float>(kTerrainGridHeight - 1);
    if (gx < 0.0f || gx > last_x || gz < 0.0f || gz > last_z) {
        return JCResult<float>::err(terrain_error(
            JCErrorCode::out_of_range, "terrain", 0,
            "world (" + std::to_string(world_x) + ", " + std::to_string(world_z) +
                ") is outside the heightfield node span [" + std::to_string(field.origin_x) + ", " +
                std::to_string(field.origin_x + last_x * field.cell_size) + "] x [" +
                std::to_string(field.origin_z) + ", " +
                std::to_string(field.origin_z + last_z * field.cell_size) + "]"));
    }

    const auto x0 = static_cast<std::size_t>(gx);
    const auto z0 = static_cast<std::size_t>(gz);
    // Far-edge clamp: the neighbour never reads past the last node, so the
    // island-edge nodes sample without out-of-bounds access.
    const auto last_index_x = kTerrainGridWidth - 1;
    const auto last_index_z = kTerrainGridHeight - 1;
    const std::size_t x1 = (x0 + 1 < last_index_x) ? x0 + 1 : last_index_x;
    const std::size_t z1 = (z0 + 1 < last_index_z) ? z0 + 1 : last_index_z;
    const float fx = gx - static_cast<float>(x0);
    const float fz = gz - static_cast<float>(z0);

    // Four nodes (docs section 5.1): a=(x0,z0), b=(x1,z0), c=(x0,z1),
    // d=(x1,z1). The slot's scale model applies per node; kGuestByte
    // truncates each node to the guest byte grid first (bilinear samples the
    // byte grid), the u16 models scale the raw sample.
    const TerrainHeightModel model = field.sources.model(slot);
    const auto node = [&](std::size_t x, std::size_t z) {
        return jc_terrain_scale_sample(field.samples[z * kTerrainGridWidth + x], model);
    };
    const float ha = node(x0, z0);
    const float hb = node(x1, z0);
    const float hc = node(x0, z1);
    const float hd = node(x1, z1);
    const float height = ha * (1.0f - fx) * (1.0f - fz) + hb * fx * (1.0f - fz) +
                         hc * (1.0f - fx) * fz + hd * fx * fz;
    return JCResult<float>::ok(height);
}

std::vector<std::uint8_t> jc_terrain_encode_cache_block(const TerrainCacheBlock &block) {
    std::vector<std::uint8_t> out;
    out.reserve(kTerrainCacheBlockBytes);
    for (std::uint8_t byte : block.header)
        out.push_back(byte);
    for (std::uint16_t value : block.values)
        append_u16_le(out, value);
    return out;
}

JCResult<TerrainCacheBlock> jc_terrain_decode_cache_block(std::span<const std::uint8_t> bytes) {
    // Size bounds are checked before any allocation: the block is exactly
    // 0x808 bytes (docs section 5.1).
    if (bytes.size() != kTerrainCacheBlockBytes) {
        const bool short_block = bytes.size() < kTerrainCacheBlockBytes;
        return JCResult<TerrainCacheBlock>::err(terrain_error(
            JCErrorCode::malformed, "terrain", 0,
            "expected " + std::to_string(kTerrainCacheBlockBytes) +
                " bytes (8-byte header + 32x32 u16), got " + std::to_string(bytes.size()) +
                (short_block ? " (short)" : " (oversized)")));
    }

    TerrainCacheBlock block;
    for (std::size_t i = 0; i < block.header.size(); ++i)
        block.header[i] = bytes[i];
    for (std::size_t i = 0; i < block.values.size(); ++i)
        block.values[i] = read_u16_le(bytes.data() + kTerrainCacheHeaderBytes + i * 2);
    return JCResult<TerrainCacheBlock>::ok(block);
}

bool jc_terrain_cache_cell(float world_x, float world_z, TerrainCacheCell &out) noexcept {
    if (!std::isfinite(world_x) || !std::isfinite(world_z))
        return false;
    // Island-local coordinates; the island is [−16384, 16384) per axis
    // (docs section 5.1: origin (-16384, -16384), 512×512 cells of 64 m).
    const float local_x = world_x - kTerrainOriginX;
    const float local_z = world_z - kTerrainOriginZ;
    if (local_x < 0.0f || local_z < 0.0f || local_x >= 32768.0f || local_z >= 32768.0f)
        return false;

    // Global 128 m block, then the 4 m cell within the block. The docs give
    // the integer guest form cell = ((world+16384)&127)>>2; this float form
    // is equivalent for in-range inputs (the min() clamps the far edge where
    // float rounding could otherwise reach cell 32).
    out.block_x = static_cast<std::uint32_t>(local_x / kTerrainCacheBlockWorldSize);
    out.block_z = static_cast<std::uint32_t>(local_z / kTerrainCacheBlockWorldSize);
    const float block_local_x =
        local_x - static_cast<float>(out.block_x) * kTerrainCacheBlockWorldSize;
    const float block_local_z =
        local_z - static_cast<float>(out.block_z) * kTerrainCacheBlockWorldSize;
    out.cell_x =
        std::min<std::uint32_t>(kTerrainCacheCellsPerSide - 1,
                                static_cast<std::uint32_t>(block_local_x / kTerrainCacheCellSize));
    out.cell_z =
        std::min<std::uint32_t>(kTerrainCacheCellsPerSide - 1,
                                static_cast<std::uint32_t>(block_local_z / kTerrainCacheCellSize));
    // Key wraps modulo 32 blocks per axis (docs section 5.1).
    out.block_key = (out.block_x & (kTerrainCacheBlocksPerSide - 1)) +
                    (out.block_z & (kTerrainCacheBlocksPerSide - 1)) * kTerrainCacheBlocksPerSide;
    out.index = out.cell_x + out.cell_z * kTerrainCacheCellsPerSide;
    return true;
}

float jc_terrain_cache_value_to_world(std::uint16_t value, TerrainHeightModel model) noexcept {
    switch (model) {
    case TerrainHeightModel::kDrawnU16:
        // Original-tree model (docs section 5.1): value*1785/65535; the
        // legacy terrain-cache scale is the same ratio.
        return static_cast<float>(value) * kTerrainDrawnU16Scale;
    case TerrainHeightModel::kReworkU16:
    case TerrainHeightModel::kGuestByte:
        // Byte model (docs section 5.1): value*7/256. The rework per-sample
        // formula sample/256*7.0 has the same value form; the two models
        // differ at the sample level (byte truncation + 7.0000005 vs exact
        // /256*7), not at the cache-value level.
        return static_cast<float>(value) * kTerrainReworkU16Scale;
    }
    return 0.0f;
}

std::uint16_t jc_terrain_guest_fallback_quantize(float world_y) noexcept {
    if (!std::isfinite(world_y))
        return 0;
    // docs section 5.1: guest fallback quantization is world*65535/1785
    // with truncation. Clamp before truncating so negatives saturate to 0
    // and worlds above the 1785 m range saturate to 65535. The truncation
    // keeps the round-trip error below one quantization step
    // (1785/65535 ≈ 0.027237 m, kTerrainQuantizationStepMeters) while the
    // block-fill rounding path (guest 0x521c00) remains unexecuted.
    const float scaled = world_y * 65535.0f / kTerrainWorldHeightRange;
    const float clamped = scaled < 0.0f ? 0.0f : (scaled > 65535.0f ? 65535.0f : scaled);
    return static_cast<std::uint16_t>(clamped); // truncation toward zero
}

TerrainCellTriangle jc_terrain_cell_triangle(float fx, float fz) noexcept {
    // docs section 5.1: triangle split is a-b-c when fx+fz <= 1, else b-d-c.
    return (fx + fz <= 1.0f) ? TerrainCellTriangle::Abc : TerrainCellTriangle::Bdc;
}

JCResult<std::vector<std::uint32_t>> jc_terrain_patch_indices(std::uint32_t origin_x,
                                                              std::uint32_t origin_z,
                                                              std::uint32_t patch_width,
                                                              std::uint32_t patch_height) {
    if (patch_width < 2 || patch_height < 2) {
        return JCResult<std::vector<std::uint32_t>>::err(
            terrain_error(JCErrorCode::invalid_argument, "terrain", 0,
                          "patch must span at least 2x2 samples (one cell), got " +
                              std::to_string(patch_width) + "x" + std::to_string(patch_height)));
    }
    if (origin_x >= kTerrainGridWidth || origin_z >= kTerrainGridHeight ||
        patch_width > kTerrainGridWidth - origin_x ||
        patch_height > kTerrainGridHeight - origin_z) {
        return JCResult<std::vector<std::uint32_t>>::err(
            terrain_error(JCErrorCode::invalid_argument, "terrain", 0,
                          "patch [" + std::to_string(origin_x) + "," + std::to_string(origin_z) +
                              ")+[" + std::to_string(patch_width) + "x" +
                              std::to_string(patch_height) + "] leaves the 512x512 grid"));
    }

    // Bounds are validated before allocation: the index count is fixed by
    // the patch size (6 indices per cell).
    const std::size_t cells = static_cast<std::size_t>(patch_width - 1) * (patch_height - 1);
    std::vector<std::uint32_t> indices;
    indices.reserve(cells * 6);
    for (std::uint32_t cz = 0; cz + 1 < patch_height; ++cz) {
        for (std::uint32_t cx = 0; cx + 1 < patch_width; ++cx) {
            // Cell corners in patch-local vertex indices: a=(x0,z0),
            // b=(x1,z0), c=(x0,z1), d=(x1,z1).
            const std::uint32_t a = cz * patch_width + cx;
            const std::uint32_t b = a + 1;
            const std::uint32_t c = a + patch_width;
            const std::uint32_t d = c + 1;
            // docs section 5.1: mesh indices per cell a,b,c and b,d,c.
            indices.push_back(a);
            indices.push_back(b);
            indices.push_back(c);
            indices.push_back(b);
            indices.push_back(d);
            indices.push_back(c);
        }
    }
    return JCResult<std::vector<std::uint32_t>>::ok(std::move(indices));
}

TerrainRuntimeShape jc_terrain_runtime_shape() noexcept {
    return TerrainRuntimeShape{};
}

} // namespace just_godot
