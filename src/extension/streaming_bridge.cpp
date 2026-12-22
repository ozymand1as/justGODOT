#include "extension/streaming_bridge.hpp"

#include "assets/blo_reader.hpp"
#include "assets/lod_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "assets/texture_decoder.hpp"
#include "core/provenance.hpp"
#include "extension/material_builder.hpp"
#include "extension/mesh_bridge.hpp"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/multi_mesh.hpp>
#include <godot_cpp/classes/multi_mesh_instance3d.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/basis.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

// ---------------------------------------------------------------------------
// W1.5 chunk-streaming wiring implementation (docs/playability-plan.md W1.5).
// Provenance: native reimplementation for the scheduling/queue/placeholder
// layers (see the header); the decoded inputs (chunk table/spans, DXT1 base
// bytes, .blo/.lod/.rbm payloads) keep their decoded provenance.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

std::uint16_t le16(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[0]) |
                                      (static_cast<std::uint16_t>(bytes[1]) << 8));
}

std::uint32_t le32(const std::uint8_t *bytes) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint32_t>(bytes[0]) |
                                      (static_cast<std::uint32_t>(bytes[1]) << 8) |
                                      (static_cast<std::uint32_t>(bytes[2]) << 16) |
                                      (static_cast<std::uint32_t>(bytes[3]) << 24));
}

// Floor division for negative dividends (the C++ / operator truncates toward
// zero; the cell/chunk grids need the mathematical floor). Deterministic.
std::int64_t floor_div(std::int64_t value, std::int64_t divisor) noexcept {
    if (value >= 0) {
        return value / divisor;
    }
    return -(((-value) + divisor - 1) / divisor);
}

} // namespace

JcChunkCell jc_stream_cell_from_metres(float x_metres, float z_metres) noexcept {
    // The session's phase-2 rule (game_session.cpp game_cell_coordinate):
    // floor(metres / 64), clamped into the int32 cell range (defensive; the
    // simulation never approaches it). Labelled native (see the header).
    const double cell_x = std::floor(static_cast<double>(x_metres) / kJCStreamCellMeters);
    const double cell_z = std::floor(static_cast<double>(z_metres) / kJCStreamCellMeters);
    return JcChunkCell{static_cast<std::int32_t>(std::clamp(cell_x, -2147483648.0, 2147483647.0)),
                       static_cast<std::int32_t>(std::clamp(cell_z, -2147483648.0, 2147483647.0))};
}

std::optional<std::pair<std::uint32_t, std::uint32_t>>
jc_stream_cell_to_terrain_chunk(const JcChunkCell &cell) noexcept {
    // The cell's world span is [cell * 64, (cell + 1) * 64) metres; the chunk
    // grid starts at -16384 m with 512 m cells, so the chunk column is
    // floor((cell * 64 + 16384) / 512) = floor((cell + 256) / 8) (the 64 m
    // cell grid and the 512 m chunk grid share the -16384 m origin).
    const std::int64_t col = floor_div(static_cast<std::int64_t>(cell.x) + 256, 8);
    const std::int64_t row = floor_div(static_cast<std::int64_t>(cell.z) + 256, 8);
    if (col < 0 || col > 63 || row < 0 || row > 63) {
        return std::nullopt; // off-island: the caller reports a labelled skip
    }
    return std::make_pair(static_cast<std::uint32_t>(col), static_cast<std::uint32_t>(row));
}

JCResult<std::vector<std::uint8_t>> jc_stream_decode_dxt1_span(std::span<const std::uint8_t> bytes,
                                                               std::uint32_t width,
                                                               std::uint32_t height) {
    if (width == 0 || height == 0 || (width % 4) != 0 || (height % 4) != 0) {
        JCError error;
        error.code = JCErrorCode::invalid_argument;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "DXT1 span dimensions must be nonzero multiples of 4";
        return JCResult<std::vector<std::uint8_t>>::err(std::move(error));
    }
    const std::size_t blocks_x = width / 4;
    const std::size_t blocks_y = height / 4;
    const std::size_t needed = blocks_x * blocks_y * 8;
    if (bytes.size() < needed) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "streaming_bridge";
        error.offset = bytes.size();
        error.reason = "DXT1 span truncated: need " + std::to_string(needed) + " bytes, got " +
                       std::to_string(bytes.size());
        return JCResult<std::vector<std::uint8_t>>::err(std::move(error));
    }
    // The decoded block rule (docs/decoding-reference.md section 4.1; the same
    // rule texture_decoder.cpp applies inside a DDS container): c0/c1 5:6:5
    // endpoints -> the shared jc_dxt_color_palette, then the 32-bit index word
    // (2 bits per texel, pixel = py * 4 + px). Top-down RGBA8 out.
    std::vector<std::uint8_t> rgba;
    rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (std::size_t block_y = 0; block_y < blocks_y; ++block_y) {
        for (std::size_t block_x = 0; block_x < blocks_x; ++block_x) {
            const std::uint8_t *block = bytes.data() + (block_y * blocks_x + block_x) * 8;
            const DxtColorPalette palette =
                jc_dxt_color_palette(le16(block), le16(block + 2), false);
            const std::uint32_t indices = le32(block + 4);
            for (std::uint32_t py = 0; py < 4; ++py) {
                for (std::uint32_t px = 0; px < 4; ++px) {
                    const std::uint32_t pixel = py * 4u + px;
                    const Rgba8 &color = palette.colors[(indices >> (pixel * 2u)) & 0x3u];
                    std::uint8_t *out =
                        &rgba[((block_y * 4 + py) * width + (block_x * 4 + px)) * 4];
                    out[0] = color.r;
                    out[1] = color.g;
                    out[2] = color.b;
                    out[3] = color.a;
                }
            }
        }
    }
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(rgba));
}

JCResult<std::vector<std::uint8_t>> jc_stream_decode_dxt5_span(std::span<const std::uint8_t> bytes,
                                                               std::uint32_t width,
                                                               std::uint32_t height) {
    if (width == 0 || height == 0 || (width % 4) != 0 || (height % 4) != 0) {
        JCError error;
        error.code = JCErrorCode::invalid_argument;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "DXT5 span dimensions must be nonzero multiples of 4";
        return JCResult<std::vector<std::uint8_t>>::err(std::move(error));
    }
    const std::size_t blocks_x = width / 4;
    const std::size_t blocks_y = height / 4;
    const std::size_t needed = blocks_x * blocks_y * 16;
    if (bytes.size() < needed) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "streaming_bridge";
        error.offset = bytes.size();
        error.reason = "DXT5 span truncated: need " + std::to_string(needed) + " bytes, got " +
                       std::to_string(bytes.size());
        return JCResult<std::vector<std::uint8_t>>::err(std::move(error));
    }
    // The decoded block rule (docs/decoding-reference.md section 4.1; the same
    // rule texture_decoder.cpp applies inside a DDS container): alpha0/alpha1
    // + 48 bits of 3-bit selectors + c0/c1 5:6:5 endpoints -> the shared
    // jc_dxt_color_palette / jc_dxt5_alpha_texel, then the 32-bit colour
    // index word (2 bits per texel, pixel = py * 4 + px). Top-down RGBA8 out.
    std::vector<std::uint8_t> rgba;
    rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (std::size_t block_y = 0; block_y < blocks_y; ++block_y) {
        for (std::size_t block_x = 0; block_x < blocks_x; ++block_x) {
            const std::uint8_t *block = bytes.data() + (block_y * blocks_x + block_x) * 16;
            const std::uint32_t a0 = block[0];
            const std::uint32_t a1 = block[1];
            std::uint64_t alpha_bits = 0;
            for (std::uint32_t byte = 0; byte < 6; ++byte) {
                alpha_bits |= static_cast<std::uint64_t>(block[2u + byte]) << (byte * 8u);
            }
            const DxtColorPalette palette =
                jc_dxt_color_palette(le16(block + 8), le16(block + 10), true);
            const std::uint32_t indices = le32(block + 12);
            for (std::uint32_t py = 0; py < 4; ++py) {
                for (std::uint32_t px = 0; px < 4; ++px) {
                    const std::uint32_t pixel = py * 4u + px;
                    const Rgba8 &color = palette.colors[(indices >> (pixel * 2u)) & 0x3u];
                    std::uint8_t *out =
                        &rgba[((block_y * 4 + py) * width + (block_x * 4 + px)) * 4];
                    out[0] = color.r;
                    out[1] = color.g;
                    out[2] = color.b;
                    out[3] = jc_dxt5_alpha_texel(
                        static_cast<std::uint8_t>(a0), static_cast<std::uint8_t>(a1),
                        static_cast<std::uint8_t>((alpha_bits >> (pixel * 3u)) & 0x7u));
                }
            }
        }
    }
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(rgba));
}

std::uint32_t jc_stream_lod_level_index(std::size_t level_count, float distance_meters) noexcept {
    if (level_count == 0) {
        return 0; // the caller reports the record unplaceable (never fabricated)
    }
    if (distance_meters <= kJCStreamLodBandNearMeters) {
        return 0;
    }
    if (distance_meters <= kJCStreamLodBandFarMeters) {
        return static_cast<std::uint32_t>(std::min<std::size_t>(1, level_count - 1));
    }
    return static_cast<std::uint32_t>(level_count - 1);
}

JcChunkCell jc_stream_record_cell(const JcWorldTransform &transform) noexcept {
    return jc_stream_cell_from_metres(transform.translation[0], transform.translation[2]);
}

JcStreamInstanceBatchPlan jc_plan_stream_instance_batch(const JcWorldScenePlan &scene,
                                                        JcChunkCell cell) noexcept {
    // The native per-cell partition: a placed record joins the cell's batch
    // when its world translation falls in the cell (jc_stream_record_cell).
    // Skipped/nested placements never join (the scene plan decided them).
    // Groups keep first-seen order over (lod, rbm, lod level) — the identical
    // (lod, rbm, material) key the batching rule names; the linear scan is
    // deterministic and bounded by the batch size.
    JcStreamInstanceBatchPlan plan;
    for (std::size_t index = 0; index < scene.placements.size(); ++index) {
        const JcWorldPlacement &placement = scene.placements[index];
        if (!placement.placed) {
            continue;
        }
        const JcChunkCell record_cell = jc_stream_record_cell(placement.transform);
        if (record_cell.x != cell.x || record_cell.z != cell.z) {
            continue;
        }
        plan.placements.push_back(index);
        bool grouped = false;
        for (JcStreamInstanceGroup &group : plan.groups) {
            if (group.lod_reference == placement.lod_reference &&
                group.rbm_reference == placement.rbm_reference &&
                group.lod_level_index == placement.lod_level_index) {
                group.placement_indices.push_back(index);
                grouped = true;
                break;
            }
        }
        if (!grouped) {
            JcStreamInstanceGroup group;
            group.lod_reference = placement.lod_reference;
            group.rbm_reference = placement.rbm_reference;
            group.lod_level_index = placement.lod_level_index;
            group.placement_indices.push_back(index);
            plan.groups.push_back(std::move(group));
        }
    }
    return plan;
}

std::uint32_t jc_prop_lod_level_index(std::uint32_t lod_levels, float distance_meters) noexcept {
    // The native band policy shared with the streaming LOD (the .lod float is
    // not a threshold; docs section 2.3): near -> 0, far -> 1, beyond -> the
    // last decoded level. 0 levels is treated as the base-only chain.
    const std::uint32_t levels = lod_levels == 0 ? 1 : lod_levels;
    std::uint32_t band = 0;
    if (distance_meters > kJCStreamLodBandNearMeters) {
        band = 1;
    }
    if (distance_meters > kJCStreamLodBandFarMeters) {
        band = 2;
    }
    return std::min(band, levels - 1);
}

namespace {

// FNV-1a 64-bit over the plan's canonical fields (little-endian u32 words).
constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

void fnv_mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        hash ^= static_cast<std::uint64_t>((value >> shift) & 0xffu);
        hash *= kFnvPrime;
    }
}

void fnv_mix_string(std::uint64_t &hash, const std::string &text) noexcept {
    for (const char character : text) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(character));
        hash *= kFnvPrime;
    }
}

} // namespace

JcPropBatchPlan jc_plan_prop_batches(std::span<const JcPropBatchItem> items,
                                     const JcPropBatchBudget &budget) noexcept {
    JcPropBatchPlan plan;
    const std::uint32_t max_instances = std::max<std::uint32_t>(budget.max_instances_per_batch, 1);
    // 1. First-seen (family, LOD level) grouping in item order. The map only
    //    speeds the lookup; iteration is over the ordered vector, so no
    //    map-iteration order leaks into the result.
    std::vector<JcPropBatchGroup> keyed;
    std::map<std::pair<std::string, std::uint32_t>, std::size_t> lookup;
    for (std::size_t index = 0; index < items.size(); ++index) {
        const JcPropBatchItem &item = items[index];
        const std::uint32_t lod = jc_prop_lod_level_index(item.lod_levels, item.distance_meters);
        const auto key = std::make_pair(item.family, lod);
        auto found = lookup.find(key);
        if (found == lookup.end()) {
            JcPropBatchGroup group;
            group.family = item.family;
            group.lod_level = lod;
            found = lookup.emplace(key, keyed.size()).first;
            keyed.push_back(std::move(group));
        }
        keyed[found->second].item_indices.push_back(static_cast<std::uint32_t>(index));
    }
    // 2. The budget flush rule: split every key's item list into consecutive
    //    batches of at most max_instances, in key order. A full batch with
    //    more items behind it is a flush. The max_batches cap drops the tail
    //    deterministically and counts it.
    for (const JcPropBatchGroup &full : keyed) {
        for (std::size_t begin = 0; begin < full.item_indices.size(); begin += max_instances) {
            const std::size_t remaining = full.item_indices.size() - begin;
            if (budget.max_batches != 0 && plan.batch_count >= budget.max_batches) {
                plan.dropped_batches +=
                    static_cast<std::uint32_t>((remaining + max_instances - 1) / max_instances);
                plan.dropped_instances += static_cast<std::uint32_t>(remaining);
                break;
            }
            JcPropBatchGroup group;
            group.family = full.family;
            group.lod_level = full.lod_level;
            group.batch = plan.batch_count++;
            const std::size_t end = std::min(begin + max_instances, full.item_indices.size());
            group.item_indices.assign(full.item_indices.begin() +
                                          static_cast<std::ptrdiff_t>(begin),
                                      full.item_indices.begin() + static_cast<std::ptrdiff_t>(end));
            std::uint64_t group_triangles = 0;
            for (const std::uint32_t item_index : group.item_indices) {
                group_triangles += items[item_index].triangles;
            }
            if (group.item_indices.size() >= 2) {
                plan.batched_instances += static_cast<std::uint32_t>(group.item_indices.size());
                plan.batched_triangles += group_triangles;
            } else {
                ++plan.single_instances;
                plan.single_triangles += group_triangles;
            }
            plan.groups.push_back(std::move(group));
            if (end < full.item_indices.size()) {
                ++plan.flushed_batches;
            }
        }
    }
    // 3. The deterministic plan digest (attach order, family, LOD, items).
    std::uint64_t hash = kFnvOffsetBasis;
    for (const JcPropBatchGroup &group : plan.groups) {
        fnv_mix_string(hash, group.family);
        fnv_mix_u32(hash, group.lod_level);
        fnv_mix_u32(hash, group.batch);
        for (const std::uint32_t item_index : group.item_indices) {
            fnv_mix_u32(hash, item_index);
        }
    }
    plan.plan_hash = hash;
    return plan;
}

JcPropBatchStats jc_prop_batch_stats(const JcPropBatchPlan &plan) noexcept {
    JcPropBatchStats stats;
    stats.meshes = static_cast<std::uint64_t>(plan.batched_instances) +
                   static_cast<std::uint64_t>(plan.single_instances);
    stats.draws = plan.batch_count;
    stats.triangles = plan.batched_triangles + plan.single_triangles;
    stats.dropped_instances = plan.dropped_instances;
    stats.plan_hash = plan.plan_hash;
    return stats;
}

JcChunkStreamerConfig jc_stream_production_config() noexcept {
    // The defaults are kept where they exist (budget, max_load_retries);
    // the radii/capacity/rearm are the documented native production choices
    // (see the header comment on this function).
    JcChunkStreamerConfig config;
    config.max_live_chunks = 64;
    config.load_radius = 2;
    config.live_margin = 1;
    config.rearm_ticks = 240;
    return config;
}

JCResult<const std::vector<std::uint8_t> *> JcArchiveChunkLoader::ensure_record() const {
    using Res = JCResult<const std::vector<std::uint8_t> *>;
    if (record_.has_value()) {
        return Res::ok(&*record_);
    }
    if (reader_ == nullptr) {
        JCError error;
        error.code = JCErrorCode::io;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "no archive reader attached";
        return Res::err(std::move(error));
    }
    const auto record = reader_->find_record(kTerrainChunkStreamRecordId);
    if (!record.has_value()) {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "terrain chunk record " + std::to_string(kTerrainChunkStreamRecordId) +
                       " not found in the archive";
        return Res::err(std::move(error));
    }
    auto payload = reader_->read_payload(record.value());
    if (!payload.has_value()) {
        return Res::err(payload.error());
    }
    ++record_loads_;
    record_ = std::move(payload.value());
    return Res::ok(&*record_);
}

JCResult<const TerrainChunkTable *> JcArchiveChunkLoader::ensure_table() const {
    using Res = JCResult<const TerrainChunkTable *>;
    if (table_.has_value()) {
        return Res::ok(&*table_);
    }
    auto record = ensure_record();
    if (!record.has_value()) {
        return Res::err(record.error());
    }
    auto table = jc_parse_terrain_chunk_table(*record.value(), "GlobalTerrainData_PC.dat");
    if (!table.has_value()) {
        return Res::err(table.error());
    }
    table_ = std::move(table.value());
    return Res::ok(&*table_);
}

JCResult<std::vector<std::uint8_t>> JcArchiveChunkLoader::load(const JcChunkKey &key) {
    using Res = JCResult<std::vector<std::uint8_t>>;
    if (key.kind == JcChunkKind::Instances) {
        // The documented production seam: no per-cell .blo instance source
        // exists (the shipped inventory is whole-world and W1.4 places it in
        // full; owner: the W2.2/W6 increment). A structured error keeps the
        // streamer's labelled failure/abandon path — never fabricated bytes.
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "no per-cell .blo instance source (the shipped inventory is "
                       "whole-world; owner: W2.2/W6)";
        return Res::err(std::move(error));
    }
    const JcChunkCell cell{key.x, key.z};
    const auto chunk = jc_stream_cell_to_terrain_chunk(cell);
    if (!chunk.has_value()) {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "cell (" + std::to_string(key.x) + ", " + std::to_string(key.z) +
                       ") is outside the 64x64 terrain chunk grid";
        return Res::err(std::move(error));
    }
    auto table = ensure_table();
    if (!table.has_value()) {
        return Res::err(table.error());
    }
    auto span = table.value()->chunk_span(chunk->first, chunk->second);
    if (!span.has_value()) {
        return Res::err(span.error());
    }
    auto record = ensure_record();
    if (!record.has_value()) {
        return Res::err(record.error());
    }
    const std::span<const std::uint8_t> bytes =
        jc_terrain_record_span(*record.value(), span.value());
    std::vector<std::uint8_t> out(bytes.begin(), bytes.end());
    return Res::ok(std::move(out));
}

JCResult<TerrainChunk> JcArchiveChunkLoader::resolve_terrain_chunk(const JcChunkCell &cell) const {
    using Res = JCResult<TerrainChunk>;
    const auto chunk = jc_stream_cell_to_terrain_chunk(cell);
    if (!chunk.has_value()) {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "cell (" + std::to_string(cell.x) + ", " + std::to_string(cell.z) +
                       ") is outside the 64x64 terrain chunk grid";
        return Res::err(std::move(error));
    }
    auto table = ensure_table();
    if (!table.has_value()) {
        return Res::err(table.error());
    }
    auto record = ensure_record();
    if (!record.has_value()) {
        return Res::err(record.error());
    }
    return jc_parse_terrain_chunk(*table.value(), *record.value(),
                                  jc_terrain_chunk_index(chunk->first, chunk->second),
                                  "GlobalTerrainData_PC.dat");
}

JCResult<std::vector<std::uint8_t>>
JcArchiveChunkLoader::resolve_terrain_base_rgba(const JcChunkCell &cell) const {
    using Res = JCResult<std::vector<std::uint8_t>>;
    auto chunk_result = resolve_terrain_chunk(cell);
    if (!chunk_result.has_value()) {
        return Res::err(chunk_result.error());
    }
    const TerrainChunk &terrain_chunk = chunk_result.value();
    if (terrain_chunk.base.size != kTerrainChunkBaseTileBytes) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "streaming_bridge";
        error.offset = terrain_chunk.base.offset;
        error.reason = "terrain chunk base tile is " + std::to_string(terrain_chunk.base.size) +
                       " bytes, expected " + std::to_string(kTerrainChunkBaseTileBytes);
        return Res::err(std::move(error));
    }
    auto record = ensure_record();
    if (!record.has_value()) {
        return Res::err(record.error());
    }
    const std::span<const std::uint8_t> base =
        jc_terrain_record_span(*record.value(), terrain_chunk.base);
    return jc_stream_decode_dxt1_span(base, kTerrainChunkTileSide, kTerrainChunkTileSide);
}

JCResult<std::vector<std::uint8_t>>
JcArchiveChunkLoader::resolve_terrain_weight_rgba(const JcChunkCell &cell) const {
    using Res = JCResult<std::vector<std::uint8_t>>;
    auto chunk_result = resolve_terrain_chunk(cell);
    if (!chunk_result.has_value()) {
        return Res::err(chunk_result.error());
    }
    const TerrainChunk &terrain_chunk = chunk_result.value();
    if (terrain_chunk.normal.size != kTerrainChunkNormalTileBytes) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "streaming_bridge";
        error.offset = terrain_chunk.normal.offset;
        error.reason = "terrain chunk weight tile is " + std::to_string(terrain_chunk.normal.size) +
                       " bytes, expected " + std::to_string(kTerrainChunkNormalTileBytes);
        return Res::err(std::move(error));
    }
    auto record = ensure_record();
    if (!record.has_value()) {
        return Res::err(record.error());
    }
    // The section 5.2 t3 material-weight tile: the chunk's 128^2 DXT5 span
    // (the section 5.1 "normal" tile), decoded by the section 4.1 block rule.
    const std::span<const std::uint8_t> normal =
        jc_terrain_record_span(*record.value(), terrain_chunk.normal);
    return jc_stream_decode_dxt5_span(normal, kTerrainChunkTileSide, kTerrainChunkTileSide);
}

JCResult<just_godot::JcTerrainDetailLevel0>
JcArchiveChunkLoader::resolve_terrain_detail_rgba() const {
    using Res = JCResult<just_godot::JcTerrainDetailLevel0>;
    if (detail_.has_value()) {
        return Res::ok(*detail_);
    }
    if (reader_ == nullptr) {
        JCError error;
        error.code = JCErrorCode::io;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "no archive reader attached";
        return Res::err(std::move(error));
    }
    const auto record = reader_->find_record(kJcTerrainDetailRecordId);
    if (!record.has_value()) {
        JCError error;
        error.code = JCErrorCode::out_of_range;
        error.source = "streaming_bridge";
        error.offset = 0;
        error.reason = "terrain detail record " + std::to_string(kJcTerrainDetailRecordId) +
                       " not found in the archive";
        return Res::err(std::move(error));
    }
    auto payload = reader_->read_payload(record.value());
    if (!payload.has_value()) {
        return Res::err(payload.error());
    }
    auto level0 = jc_terrain_detail_level0(payload.value());
    if (!level0.has_value()) {
        return Res::err(level0.error());
    }
    detail_ = level0.value();
    return Res::ok(*detail_);
}

} // namespace just_godot

namespace godot {

// The pure streaming seam's domain types (the world_assembler.cpp pattern):
// individual using-declarations keep the Godot-facing bodies readable without
// qualifying every symbol.
using just_godot::ArchiveReader;
using just_godot::jc_chunk_cell_distance;
using just_godot::jc_lod_basename;
using just_godot::jc_parse_blo;
using just_godot::jc_parse_lod;
using just_godot::jc_parse_rbm;
using just_godot::jc_plan_stream_instance_batch;
using just_godot::jc_plan_world_scene;
using just_godot::jc_provenance_name;
using just_godot::jc_rbm_plan_mesh;
using just_godot::jc_stream_cell_from_metres;
using just_godot::jc_stream_cell_to_terrain_chunk;
using just_godot::jc_stream_lod_level_index;
using just_godot::jc_terrain_chunk_index;
using just_godot::jc_terrain_chunk_origin;
using just_godot::jc_terrain_record_span;
using just_godot::JcArchiveChunkLoader;
using just_godot::JCAssetResolver;
using just_godot::JcChunkCell;
using just_godot::JcChunkKey;
using just_godot::JcChunkKind;
using just_godot::JcChunkStreamer;
using just_godot::JcChunkStreamerConfig;
using just_godot::JCProvenance;
using just_godot::JcStreamInstanceBatchPlan;
using just_godot::JcStreamInstanceGroup;
using just_godot::JcTerrainDetailLevel0;
using just_godot::JcWorldAssetLookup;
using just_godot::JcWorldPlacement;
using just_godot::JcWorldScenePlan;
using just_godot::JcWorldTransform;
using just_godot::kJCStreamCellMeters;
using just_godot::kTerrainChunkBaseTileBytes;
using just_godot::kTerrainChunkNormalTileBytes;
using just_godot::kTerrainChunkTileSide;
using just_godot::kTerrainChunkWorldSizeMeters;

namespace {

PackedByteArray packed_from_rgba(const std::vector<std::uint8_t> &bytes) {
    // The empty-array-safe copy pattern the other bridges use.
    PackedByteArray out;
    out.resize(static_cast<int64_t>(bytes.size()));
    if (!bytes.empty()) {
        std::memcpy(out.ptrw(), bytes.data(), bytes.size());
    }
    return out;
}

// Builds one streamed terrain chunk node: the flat 512 m quad with the
// caller's material (W2.2: the decoded jc_terrain_ps11 ShaderMaterial when
// the builder succeeds, else the labelled StandardMaterial3D placeholder
// that stands for it). The chunk's decoded 128^2 DXT1 base keeps its decoded
// provenance through the caller's texture. The quad geometry stays the W1.5
// streaming skeleton (flat at y = 0; the W1.3 drawn patch mesh remains the
// drawn terrain — height sampling for the streamed quad is a separate,
// documented increment, never guessed here). The node is unparented: the
// caller adds it to the scene.
MeshInstance3D *make_terrain_chunk_node(std::uint32_t col, std::uint32_t row,
                                        const Ref<Material> &material,
                                        const String &material_provenance,
                                        const String &material_kind,
                                        const String &material_reason) {
    Ref<ArrayMesh> mesh;
    mesh.instantiate();
    // The flat placeholder quad: local [0, 512]^2 on XZ at y = 0 (the W1.3
    // patch mesh is the current visual terrain; the streamed quad is the W2.2
    // streaming skeleton — height sampling is W2.2's job, never guessed here).
    PackedVector3Array vertices;
    vertices.push_back(Vector3(0.0f, 0.0f, 0.0f));
    vertices.push_back(Vector3(0.0f, 0.0f, kTerrainChunkWorldSizeMeters));
    vertices.push_back(Vector3(kTerrainChunkWorldSizeMeters, 0.0f, kTerrainChunkWorldSizeMeters));
    vertices.push_back(Vector3(kTerrainChunkWorldSizeMeters, 0.0f, 0.0f));
    PackedVector3Array normals;
    for (int i = 0; i < 4; ++i) {
        normals.push_back(Vector3(0.0f, 1.0f, 0.0f));
    }
    PackedVector2Array uvs;
    uvs.push_back(Vector2(0.0f, 0.0f));
    uvs.push_back(Vector2(0.0f, 1.0f));
    uvs.push_back(Vector2(1.0f, 1.0f));
    uvs.push_back(Vector2(1.0f, 0.0f));
    PackedInt32Array indices;
    indices.push_back(0);
    indices.push_back(1);
    indices.push_back(2);
    indices.push_back(0);
    indices.push_back(2);
    indices.push_back(3);
    Array arrays;
    arrays.resize(Mesh::ARRAY_MAX);
    arrays[Mesh::ARRAY_VERTEX] = vertices;
    arrays[Mesh::ARRAY_NORMAL] = normals;
    arrays[Mesh::ARRAY_TEX_UV] = uvs;
    arrays[Mesh::ARRAY_INDEX] = indices;
    mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
    mesh->surface_set_material(0, material);

    MeshInstance3D *node = memnew(MeshInstance3D);
    node->set_name(String("TerrainChunk_") + String::num_int64(static_cast<int64_t>(col)) +
                   String("_") + String::num_int64(static_cast<int64_t>(row)));
    node->set_mesh(mesh);
    // World placement: the chunk origin on the decoded 512 m grid
    // (jc_terrain_chunk_origin, docs section 5.1); the quad's local span is
    // [0, 512]^2, so the node transform carries the origin.
    const float origin_x = jc_terrain_chunk_origin(col);
    const float origin_z = jc_terrain_chunk_origin(row);
    node->set_transform(Transform3D(Basis(), Vector3(origin_x, 0.0f, origin_z)));
    node->set_meta(StringName("chunk_index"),
                   static_cast<int64_t>(jc_terrain_chunk_index(col, row)));
    node->set_meta(StringName("chunk_col"), static_cast<int64_t>(col));
    node->set_meta(StringName("chunk_row"), static_cast<int64_t>(row));
    // The albedo bytes are decoded (the DXT1 block rule over shipped bytes);
    // the material carries the W2.2 disposition the caller resolved (decoded
    // shader material, or the labelled native placeholder that stands in).
    node->set_meta(StringName("texture_provenance"),
                   String(std::string(jc_provenance_name(JCProvenance::decoded)).c_str()));
    node->set_meta(StringName("material_provenance"), material_provenance);
    node->set_meta(StringName("terrain_material_kind"), material_kind);
    if (!material_reason.is_empty()) {
        node->set_meta(StringName("terrain_material_reason"), material_reason);
    }
    node->set_meta(StringName("stream_provenance"), String("native"));
    return node;
}

// Builds one Godot ImageTexture from tightly packed top-down RGBA8 (the
// decoder output contract, docs/decoding-reference.md section 4.1). Null on
// a dimension/byte mismatch or an engine-side failure (defensive; the
// callers report, never crash).
Ref<Texture2D> texture_from_rgba8(const std::vector<std::uint8_t> &rgba, std::uint32_t side) {
    if (rgba.size() != static_cast<std::size_t>(side) * side * 4) {
        return Ref<Texture2D>();
    }
    Ref<Image> image =
        Image::create_from_data(static_cast<int32_t>(side), static_cast<int32_t>(side), false,
                                Image::FORMAT_RGBA8, packed_from_rgba(rgba));
    if (image.is_null()) {
        return Ref<Texture2D>();
    }
    return ImageTexture::create_from_image(image);
}

// Builds one Transform3D from a placement's column-major basis + translation
// (the same convention make_instance_node uses in world_assembler.cpp).
Transform3D transform_from_world(const JcWorldTransform &transform) {
    const Basis basis(
        Vector3(transform.basis_columns[0], transform.basis_columns[3], transform.basis_columns[6]),
        Vector3(transform.basis_columns[1], transform.basis_columns[4], transform.basis_columns[7]),
        Vector3(transform.basis_columns[2], transform.basis_columns[5],
                transform.basis_columns[8]));
    return Transform3D(basis, Vector3(transform.translation[0], transform.translation[1],
                                      transform.translation[2]));
}

} // namespace

JCStreamingBridge::~JCStreamingBridge() {
    teardown();
}

void JCStreamingBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("drain_pending"), &JCStreamingBridge::drain_pending);
    ClassDB::bind_method(D_METHOD("push_observer_event", "x", "z", "terrain", "attached", "tick"),
                         &JCStreamingBridge::push_observer_event);
    ClassDB::bind_method(D_METHOD("set_player_cell", "x_metres", "z_metres"),
                         &JCStreamingBridge::set_player_cell);
    ClassDB::bind_method(D_METHOD("stats"), &JCStreamingBridge::stats);
}

void JCStreamingBridge::configure(const std::shared_ptr<ArchiveReader> &reader,
                                  const std::shared_ptr<const JCAssetResolver> &resolver,
                                  Node *parent, const JcChunkStreamerConfig &config) {
    // A reconfigure releases the previous stack first (the caller must have
    // detached its streamer from the session — JCGameBridge::stop_streaming).
    if (streamer_ != nullptr) {
        streamer_.reset();
    }
    config_ = config;
    resolver_ = resolver;
    parent_ = parent;
    loader_ = JcArchiveChunkLoader(reader);
    // W2.2: the detail-texture cache belongs to the previous loader; reset it
    // so the new stack re-resolves against the new archive.
    terrain_detail_texture_ = Ref<Texture2D>();
    terrain_detail_attempted_ = false;
    terrain_detail_disposition_ = String("not_attempted");
    terrain_detail_reason_ = String();
    streamer_ = std::make_unique<JcChunkStreamer>(loader_, config_);
    streamer_->set_observer(this);
}

void JCStreamingBridge::teardown() {
    // Free every still-live node deterministically (the parent tree may stay
    // alive; stop_streaming runs before the mission root is freed — the
    // documented contract). queue_free is the detach path; teardown frees
    // immediately so a shutdown never leaks or dangles. Terrain chunk nodes
    // are shared across cells: they are freed ONCE each via the node map
    // (the live_ entries only carry the pointer).
    for (auto &[chunk_index, node] : terrain_chunk_nodes_) {
        if (node != nullptr) {
            if (node->get_parent() != nullptr) {
                node->get_parent()->remove_child(node);
            }
            memdelete(node);
            ++nodes_freed_;
        }
    }
    terrain_chunk_nodes_.clear();
    terrain_chunk_refs_.clear();
    for (auto &[key, chunk] : live_) {
        if (!chunk.terrain && chunk.node != nullptr) {
            if (chunk.node->get_parent() != nullptr) {
                chunk.node->get_parent()->remove_child(chunk.node);
            }
            memdelete(chunk.node);
            ++nodes_freed_;
        }
    }
    live_.clear();
    pending_.clear();
    streamer_.reset();
}

void JCStreamingBridge::set_player_cell(float x_metres, float z_metres) {
    player_cell_ = jc_stream_cell_from_metres(x_metres, z_metres);
    has_player_cell_ = true;
}

void JCStreamingBridge::on_chunk_attached(const JcChunkKey &key, std::uint64_t tick) {
    // Observer contract: push only — never call back into the streamer. The
    // node materialization happens in drain_pending (main thread, bounded).
    pending_.push_back(PendingEvent{key, true, tick});
    ++attached_total_;
}

void JCStreamingBridge::on_chunk_detached(const JcChunkKey &key, std::uint64_t tick) {
    pending_.push_back(PendingEvent{key, false, tick});
    ++detached_total_;
}

Dictionary JCStreamingBridge::drain_pending() {
    Dictionary result;
    // One bounded batch per call (kDrainBatchDefault events, FIFO in the
    // streamer's emit order). Event GENERATION is bounded by the streamer's
    // per-tick attach/eviction budgets; this bound caps the per-frame
    // materialization work. The remainder waits for the next call.
    std::uint32_t drained = 0;
    last_drain_order_.clear();
    while (!pending_.empty() && drained < kDrainBatchDefault) {
        const PendingEvent event = pending_.front();
        pending_.pop_front();
        // The pinned attach order: the observable drain order is the queue's
        // FIFO order (the streamer emits in canonical cell-major key order),
        // never the order a decode happened to finish in.
        last_drain_order_.push_back(
            std::string(event.key.kind == JcChunkKind::Terrain ? "terrain:" : "instances:") +
            std::to_string(event.key.x) + ":" + std::to_string(event.key.z) + ":" +
            (event.attached ? "attach" : "detach"));
        if (event.attached) {
            drain_attach(event);
        } else {
            drain_detach(event);
        }
        ++drained;
    }
    drained_ += drained;
    result["disposition"] = String("ok");
    result["drained"] = static_cast<int64_t>(drained);
    result["pending"] = static_cast<int64_t>(pending_.size());
    result["error"] = Dictionary();
    return result;
}

Dictionary JCStreamingBridge::push_observer_event(int64_t x, int64_t z, bool terrain, bool attached,
                                                  int64_t tick) {
    // Diagnostics/test seam: inject one observer event (the production events
    // come from the streamer's advance). The streamer is never touched.
    Dictionary result;
    JcChunkKey key;
    key.x = static_cast<std::int32_t>(x);
    key.z = static_cast<std::int32_t>(z);
    key.kind = terrain ? JcChunkKind::Terrain : JcChunkKind::Instances;
    pending_.push_back(
        PendingEvent{key, attached, tick < 0 ? 0 : static_cast<std::uint64_t>(tick)});
    result["disposition"] = String("ok");
    result["queued"] = static_cast<int64_t>(pending_.size());
    result["error"] = Dictionary();
    return result;
}

Dictionary JCStreamingBridge::stats() const {
    Dictionary config;
    config["load_radius"] = static_cast<int64_t>(config_.load_radius);
    config["live_margin"] = static_cast<int64_t>(config_.live_margin);
    config["max_live_chunks"] = static_cast<int64_t>(config_.max_live_chunks);
    config["max_load_retries"] = static_cast<int64_t>(config_.max_load_retries);
    config["rearm_ticks"] = static_cast<int64_t>(config_.rearm_ticks);
    config["budget_enqueues_per_tick"] = static_cast<int64_t>(config_.budget.enqueues_per_tick);
    config["budget_reads_per_tick"] = static_cast<int64_t>(config_.budget.reads_per_tick);
    config["budget_decode_ops_per_tick"] = static_cast<int64_t>(config_.budget.decode_ops_per_tick);
    config["budget_attaches_per_tick"] = static_cast<int64_t>(config_.budget.attaches_per_tick);
    config["budget_evictions_per_tick"] = static_cast<int64_t>(config_.budget.evictions_per_tick);

    Dictionary result;
    result["active"] = active();
    result["pending"] = static_cast<int64_t>(pending_.size());
    result["live"] = static_cast<int64_t>(live_.size());
    result["attached_total"] = static_cast<int64_t>(attached_total_);
    result["detached_total"] = static_cast<int64_t>(detached_total_);
    result["drained"] = static_cast<int64_t>(drained_);
    result["nodes_built"] = static_cast<int64_t>(nodes_built_);
    result["nodes_skipped"] = static_cast<int64_t>(nodes_skipped_);
    result["nodes_freed"] = static_cast<int64_t>(nodes_freed_);
    result["terrain_shader_materials"] = static_cast<int64_t>(terrain_shader_materials_);
    result["terrain_fallback_materials"] = static_cast<int64_t>(terrain_fallback_materials_);
    result["terrain_detail_disposition"] = terrain_detail_disposition_;
    result["streamer_live"] =
        static_cast<int64_t>(streamer_ != nullptr ? streamer_->live_count() : 0);
    result["streamer_tick"] = static_cast<int64_t>(streamer_ != nullptr ? streamer_->tick() : 0);
    result["has_player_cell"] = has_player_cell_;
    // W13.1 chunk batching: the terrain quad nodes are shared per 512 m chunk
    // (one node serves every live cell inside it) and the instances path
    // groups records into MultiMesh batches; these counters expose both.
    result["terrain_chunk_nodes"] = static_cast<int64_t>(terrain_chunk_nodes_.size());
    result["terrain_shared_cells"] = [&]() {
        std::int64_t total = 0;
        for (const auto &entry : terrain_chunk_refs_) {
            total += static_cast<std::int64_t>(entry.second);
        }
        return total;
    }();
    result["instance_multimesh_groups"] = static_cast<int64_t>(instance_multimesh_groups_);
    result["instance_single_groups"] = static_cast<int64_t>(instance_single_groups_);
    result["drain_batch_limit"] = static_cast<int64_t>(kDrainBatchDefault);
    Array drain_order;
    for (const std::string &entry : last_drain_order_) {
        drain_order.push_back(String(entry.c_str()));
    }
    result["last_drain_order"] = drain_order;
    result["config"] = config;
    return result;
}

float JCStreamingBridge::lod_distance_meters(const JcChunkCell &cell) const noexcept {
    if (!has_player_cell_) {
        // The documented native fallback: before the first player-cell feed
        // the near band applies (level 0 first placeable) — never fabricated.
        return 0.0f;
    }
    return static_cast<float>(jc_chunk_cell_distance(player_cell_, cell)) * kJCStreamCellMeters;
}

Ref<Texture2D> JCStreamingBridge::ensure_terrain_detail_texture() {
    // W2.2: the shared t1 terrain detail texture (record 3939513569, section
    // 5.2) resolves once per configured stack; every terrain chunk shares it.
    // A failure is a labelled disposition (the diagnostic checker stands in
    // at build time) — never a crash, never fabricated bytes.
    if (terrain_detail_attempted_) {
        return terrain_detail_texture_;
    }
    terrain_detail_attempted_ = true;
    auto detail = loader_.resolve_terrain_detail_rgba();
    if (!detail.has_value()) {
        terrain_detail_disposition_ = String("missing");
        terrain_detail_reason_ = String(detail.error().reason.c_str());
        return Ref<Texture2D>();
    }
    const JcTerrainDetailLevel0 &level0 = detail.value();
    if (level0.rgba.size() != static_cast<std::size_t>(level0.width) * level0.height * 4) {
        terrain_detail_disposition_ = String("missing");
        terrain_detail_reason_ = String("detail level-0 byte count mismatch (defensive)");
        return Ref<Texture2D>();
    }
    Ref<Image> image = Image::create_from_data(static_cast<int32_t>(level0.width),
                                               static_cast<int32_t>(level0.height), false,
                                               Image::FORMAT_RGBA8, packed_from_rgba(level0.rgba));
    if (image.is_null()) {
        terrain_detail_disposition_ = String("missing");
        terrain_detail_reason_ = String("detail image build failed (defensive)");
        return Ref<Texture2D>();
    }
    terrain_detail_texture_ = ImageTexture::create_from_image(image);
    terrain_detail_disposition_ = String("resolved");
    terrain_detail_reason_ = String(std::string(level0.container).c_str());
    return terrain_detail_texture_;
}

void JCStreamingBridge::drain_attach(const PendingEvent &event) {
    if (event.key.kind == JcChunkKind::Terrain) {
        attach_terrain_chunk(event.key);
    } else {
        attach_instance_chunk(event.key);
    }
}

void JCStreamingBridge::drain_detach(const PendingEvent &event) {
    free_live_chunk(event.key);
}

void JCStreamingBridge::attach_terrain_chunk(const JcChunkKey &key) {
    const JcChunkCell cell{key.x, key.z};
    const auto chunk = jc_stream_cell_to_terrain_chunk(cell);
    if (!chunk.has_value()) {
        ++nodes_skipped_; // off-island cell: labelled skip, never fabricated
        return;
    }
    // The attach-time albedo: the chunk's decoded 128^2 DXT1 base (the record
    // cache keeps repeated attaches cheap). Unresolvable content is a counted
    // labelled skip — never fabricated.
    auto rgba = loader_.resolve_terrain_base_rgba(cell);
    if (!rgba.has_value()) {
        ++nodes_skipped_;
        return;
    }
    Ref<Texture2D> base_texture = texture_from_rgba8(rgba.value(), kTerrainChunkTileSide);
    if (!base_texture.is_valid()) {
        ++nodes_skipped_; // defensive image-build failure: labelled skip
        return;
    }
    const std::uint32_t chunk_index = jc_terrain_chunk_index(chunk->first, chunk->second);
    // Several 64 m cells share one 512 m chunk node: reference-counted per
    // chunk index (the first live cell builds it, the last detach frees it).
    // Every live cell's LiveChunk carries the SAME node pointer, so the entry
    // whose detach drops the count to zero always holds a valid pointer.
    const auto shared_it = terrain_chunk_nodes_.find(chunk_index);
    if (shared_it != terrain_chunk_nodes_.end() && shared_it->second != nullptr) {
        terrain_chunk_refs_[chunk_index] += 1;
        live_[key] = LiveChunk{shared_it->second, chunk_index, true};
        return;
    }
    // W2.2 material: the decoded jc_terrain_ps11 composition (section 5.2)
    // over the chunk's t0 base + t3 weight tiles and the shared t1 detail
    // texture (record 3939513569, resolved once). A missing weight/detail
    // stands the diagnostic checker in (documented fallback, never a crash);
    // the StandardMaterial3D placeholder stands only when the shader cannot
    // build (unmapped family / shader load failure).
    Ref<Texture2D> weight_texture;
    bool weight_missing = true;
    auto weight = loader_.resolve_terrain_weight_rgba(cell);
    if (weight.has_value()) {
        weight_texture = texture_from_rgba8(weight.value(), kTerrainChunkTileSide);
        weight_missing = !weight_texture.is_valid();
    }
    Ref<Texture2D> detail_texture = ensure_terrain_detail_texture();
    Dictionary built = JCMaterialBuilder::build_terrain_ps11_material(
        base_texture, weight_texture, detail_texture, false, weight_missing,
        !detail_texture.is_valid());
    // Material (not BaseMaterial3D): the decoded jc_terrain_ps11 material is a
    // ShaderMaterial, which is not a BaseMaterial3D subclass; typing the Ref as
    // BaseMaterial3D silently dropped it to null.
    Ref<Material> material;
    String material_provenance = String("native");
    String material_kind = String("standard");
    String material_reason;
    if (bool(built.get("built", false))) {
        material = built["material"];
        material_provenance = built.get("provenance", String("native"));
        material_kind = String("shader");
        ++terrain_shader_materials_;
    } else {
        material_reason = built.get("reason", String());
        Ref<StandardMaterial3D> fallback;
        fallback.instantiate();
        fallback->set_texture(BaseMaterial3D::TEXTURE_ALBEDO, base_texture);
        // The placeholder keeps the W1.5 skeleton policy (cull disabled: the
        // quad stays visible from every side until the shader material lands).
        fallback->set_cull_mode(BaseMaterial3D::CULL_DISABLED);
        material = fallback;
        ++terrain_fallback_materials_;
    }
    MeshInstance3D *node = make_terrain_chunk_node(
        chunk->first, chunk->second, material, material_provenance, material_kind, material_reason);
    if (node == nullptr) {
        ++nodes_skipped_; // defensive: labelled skip
        return;
    }
    if (parent_ != nullptr) {
        parent_->add_child(node);
    }
    terrain_chunk_nodes_[chunk_index] = node;
    terrain_chunk_refs_[chunk_index] = 1;
    live_[key] = LiveChunk{node, chunk_index, true};
    ++nodes_built_;
}

void JCStreamingBridge::attach_instance_chunk(const JcChunkKey &key) {
    // The instances path fetches the cell's .blo payload through the same
    // loader the streamer's read stage uses (idempotent; the streamer keeps
    // only the raw bytes, so the attach re-fetches). Production: no per-cell
    // source exists (JcArchiveChunkLoader returns the documented
    // out_of_range), so every production instances attach is a counted
    // labelled skip. The build path below runs whenever a loader supplies
    // bytes (a future per-cell source; the pure planning is pinned by
    // tests/cpp/test_streaming_wiring.cpp).
    auto bytes = loader_.load(key);
    if (!bytes.has_value()) {
        ++nodes_skipped_;
        return;
    }
    auto file = jc_parse_blo(bytes.value(), "stream_instances");
    if (!file.has_value()) {
        ++nodes_skipped_;
        return;
    }
    // The lod/rbm resolution cache: the planning seam parses immediately but
    // the span must stay valid for the whole call, so resolved bytes are
    // cached per basename (deterministic, bounded by the batch).
    std::map<std::string, std::vector<std::uint8_t>> cache;
    auto resolve_cached =
        [&](std::string_view name) -> std::optional<std::span<const std::uint8_t>> {
        const std::string key_name(name);
        auto cached = cache.find(key_name);
        if (cached != cache.end()) {
            return std::span<const std::uint8_t>(cached->second);
        }
        if (resolver_ == nullptr) {
            return std::nullopt;
        }
        auto resolved = resolver_->resolve(key_name);
        if (!resolved.has_value() || !resolved.value().has_value()) {
            // Basename retry: the archive resolver matches entry names, and
            // the stored references are full paths (the assembler's lookup
            // contract passes basenames; both forms are tried, first match).
            const std::string basename(jc_lod_basename(key_name));
            if (basename != key_name) {
                resolved = resolver_->resolve(basename);
            }
        }
        if (!resolved.has_value() || !resolved.value().has_value()) {
            return std::nullopt;
        }
        auto inserted = cache.emplace(std::move(key_name), std::move(resolved.value().value()));
        return std::span<const std::uint8_t>(inserted.first->second);
    };
    JcWorldAssetLookup lookup;
    lookup.lod = resolve_cached;
    lookup.rbm = resolve_cached;
    const JcWorldScenePlan scene = jc_plan_world_scene(file.value(), lookup);
    const JcStreamInstanceBatchPlan batch =
        jc_plan_stream_instance_batch(scene, JcChunkCell{key.x, key.z});
    if (batch.placements.empty()) {
        // The cell carries no records of this container: nothing to build
        // (not a content failure; no node, no skip).
        return;
    }
    // The batch container: one Node3D per instances chunk key; the group/
    // instance nodes are its children (tree ownership until the detach).
    Node3D *container = memnew(Node3D);
    container->set_name(String("Instances_") + String::num_int64(key.x) + String("_") +
                        String::num_int64(key.z));
    container->set_meta(StringName("stream_provenance"), String("native"));
    if (parent_ != nullptr) {
        parent_->add_child(container);
    }
    const float distance = lod_distance_meters(JcChunkCell{key.x, key.z});
    std::size_t ordinal = 0;
    for (const JcStreamInstanceGroup &group : batch.groups) {
        // The native LOD band policy: the chunk-level distance selects the
        // level index; the first placeable level at or beyond it wins (a
        // record with none is a labelled skip, never fabricated).
        const std::optional<std::span<const std::uint8_t>> lod_bytes =
            resolve_cached(jc_lod_basename(group.lod_reference));
        std::size_t level_index = group.lod_level_index;
        std::span<const std::uint8_t> rbm_bytes;
        if (lod_bytes.has_value()) {
            auto lod = jc_parse_lod(lod_bytes.value(), "stream_lod");
            if (lod.has_value()) {
                const std::uint32_t band =
                    jc_stream_lod_level_index(lod.value().levels.size(), distance);
                for (std::size_t level = band; level < lod.value().levels.size(); ++level) {
                    if (lod.value().levels[level].placeholder) {
                        continue;
                    }
                    const std::string rbm_basename(
                        jc_lod_basename(lod.value().levels[level].reference));
                    const std::optional<std::span<const std::uint8_t>> candidate =
                        resolve_cached(rbm_basename);
                    if (!candidate.has_value()) {
                        continue;
                    }
                    auto model = jc_parse_rbm(candidate.value(), rbm_basename);
                    if (!model.has_value()) {
                        continue;
                    }
                    if (jc_rbm_plan_mesh(model.value()).built_count == 0) {
                        continue;
                    }
                    level_index = level;
                    rbm_bytes = candidate.value();
                    break;
                }
            }
        }
        if (rbm_bytes.empty()) {
            // No placeable level at or beyond the band: labelled skips.
            nodes_skipped_ += group.placement_indices.size();
            continue;
        }
        // The mesh is built once per group (the mesh bridge's basic native
        // materials — the W2.1 material system supersedes them).
        PackedByteArray rbm_packed;
        rbm_packed.resize(static_cast<int64_t>(rbm_bytes.size()));
        if (!rbm_bytes.empty()) {
            std::memcpy(rbm_packed.ptrw(), rbm_bytes.data(), rbm_bytes.size());
        }
        const Dictionary built = JCMeshBridge::build_from_rbm_bytes(rbm_packed, false);
        Ref<Mesh> mesh = built["mesh"];
        if (!mesh.is_valid()) {
            nodes_skipped_ += group.placement_indices.size();
            continue;
        }
        if (group.placement_indices.size() >= 2) {
            // MultiMesh batching: identical (lod, rbm, material) groups of two
            // or more become ONE MultiMeshInstance3D (the narrowest batching;
            // labelled native — actor_bridge.hpp documents MultiMesh as a
            // deferred seam, this is the streaming-side implementation).
            Ref<MultiMesh> multimesh;
            multimesh.instantiate();
            multimesh->set_mesh(mesh);
            multimesh->set_instance_count(static_cast<int32_t>(group.placement_indices.size()));
            std::int32_t instance = 0;
            for (const std::size_t placement_index : group.placement_indices) {
                const JcWorldPlacement &placement = scene.placements[placement_index];
                multimesh->set_instance_transform(instance,
                                                  transform_from_world(placement.transform));
                ++instance;
            }
            MultiMeshInstance3D *node = memnew(MultiMeshInstance3D);
            node->set_name(String("StreamGroup_") +
                           String::num_int64(static_cast<int64_t>(ordinal)));
            node->set_multimesh(multimesh);
            node->set_meta(StringName("lod_reference"), String(group.lod_reference.c_str()));
            node->set_meta(StringName("rbm_reference"), String(group.rbm_reference.c_str()));
            node->set_meta(StringName("instance_count"),
                           static_cast<int64_t>(group.placement_indices.size()));
            node->set_meta(StringName("material_provenance"), String("native"));
            node->set_meta(StringName("stream_provenance"), String("native"));
            container->add_child(node);
            ++nodes_built_;
            ++instance_multimesh_groups_;
        } else {
            const std::size_t placement_index = group.placement_indices.front();
            const JcWorldPlacement &placement = scene.placements[placement_index];
            MeshInstance3D *node = memnew(MeshInstance3D);
            node->set_name(String("StreamInstance_") +
                           String::num_int64(static_cast<int64_t>(ordinal)));
            node->set_mesh(mesh);
            node->set_transform(transform_from_world(placement.transform));
            node->set_meta(StringName("lod_reference"), String(group.lod_reference.c_str()));
            node->set_meta(StringName("rbm_reference"), String(group.rbm_reference.c_str()));
            node->set_meta(StringName("material_provenance"), String("native"));
            node->set_meta(StringName("stream_provenance"), String("native"));
            container->add_child(node);
            ++nodes_built_;
            ++instance_single_groups_;
        }
        ++ordinal;
    }
    live_[key] = LiveChunk{container, 0, false};
}

void JCStreamingBridge::free_live_chunk(const JcChunkKey &key) {
    const auto it = live_.find(key);
    if (it == live_.end()) {
        return; // nothing live for this key (a skip or an empty batch): no-op
    }
    const LiveChunk chunk = it->second;
    if (chunk.terrain) {
        const auto refs_it = terrain_chunk_refs_.find(chunk.chunk_index);
        if (refs_it != terrain_chunk_refs_.end() && refs_it->second > 0) {
            refs_it->second -= 1;
            if (refs_it->second == 0) {
                // The last live cell of this 512 m chunk: free the shared node
                // (every live entry carried the same pointer; exactly this
                // detach frees it — no double free).
                const auto node_it = terrain_chunk_nodes_.find(chunk.chunk_index);
                Node3D *node = node_it != terrain_chunk_nodes_.end() ? node_it->second : chunk.node;
                if (node != nullptr) {
                    if (node->get_parent() != nullptr) {
                        node->queue_free();
                    } else {
                        memdelete(node);
                    }
                    ++nodes_freed_;
                }
                terrain_chunk_nodes_.erase(chunk.chunk_index);
                terrain_chunk_refs_.erase(refs_it);
            }
            // A shared node still live for other cells stays (no free).
        }
    } else if (chunk.node != nullptr) {
        if (chunk.node->get_parent() != nullptr) {
            chunk.node->queue_free();
        } else {
            memdelete(chunk.node);
        }
        ++nodes_freed_;
    }
    live_.erase(it);
}

} // namespace godot
