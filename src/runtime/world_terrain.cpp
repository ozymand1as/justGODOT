#include "runtime/world_terrain.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

namespace just_godot {
namespace {

JCError make_error(JCErrorCode code, std::string source, std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::move(source);
    error.offset = 0; // no byte stream at this layer: validation failures carry no offset
    error.reason = std::move(reason);
    return error;
}

// --- canonical hash (FNV-1a 64, fixed field order; the mission_world_map
// hash pattern: floats as IEEE-754 bit patterns, no map iteration) ---------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;
constexpr std::string_view kTerrainPlanDomain = "jc_terrain_world_plan";

std::uint64_t fnv_feed(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t mix_u32(std::uint64_t hash, std::uint32_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t mix_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t mix_float(std::uint64_t hash, float value) noexcept {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return mix_u32(hash, bits);
}

std::uint64_t mix_text(std::uint64_t hash, std::string_view text) noexcept {
    hash = mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    return fnv_feed(hash, text.data(), text.size());
}

std::uint64_t mix_bytes(std::uint64_t hash, std::span<const std::uint8_t> bytes) noexcept {
    hash = mix_u64(hash, static_cast<std::uint64_t>(bytes.size()));
    return fnv_feed(hash, bytes.data(), bytes.size());
}

} // namespace

// --- rect -> chunk enumeration ------------------------------------------------

std::vector<TerrainWorldChunkRef> jc_terrain_rect_chunks(const MissionTerrainRect &rect,
                                                         float origin_x, float origin_z,
                                                         float cell_size) noexcept {
    std::vector<TerrainWorldChunkRef> chunks;
    if (!rect.valid)
        return chunks;
    // Degenerate frames cannot intersect anything deterministically; the
    // collision layer rejects these inputs upstream, so an empty list is the
    // inert outcome here (never a crash, never a wrap).
    if (!std::isfinite(origin_x) || !std::isfinite(origin_z) || !std::isfinite(cell_size) ||
        cell_size <= 0.0f)
        return chunks;

    // The rect's closed world node span (the sample rectangle already carries
    // the reference's -1/+1 padding; the span endpoints are sample positions).
    const float min_x = origin_x + static_cast<float>(rect.first_sample_x) * cell_size;
    const float max_x = origin_x + static_cast<float>(rect.last_sample_x) * cell_size;
    const float min_z = origin_z + static_cast<float>(rect.first_sample_z) * cell_size;
    const float max_z = origin_z + static_cast<float>(rect.last_sample_z) * cell_size;
    if (!std::isfinite(min_x) || !std::isfinite(max_x) || !std::isfinite(min_z) ||
        !std::isfinite(max_z))
        return chunks;

    const float span = kTerrainChunkWorldSizeMeters;
    // Ascending index order: row-major over the 64x64 grid (jc_terrain_chunk_index).
    for (std::uint32_t row = 0; row < kTerrainChunkGridSide; ++row) {
        const float chunk_min_z = origin_z + static_cast<float>(row) * span;
        const float chunk_max_z = chunk_min_z + span;
        // Closed-interval intersection: a boundary touch counts.
        if (chunk_max_z < min_z || chunk_min_z > max_z)
            continue;
        for (std::uint32_t col = 0; col < kTerrainChunkGridSide; ++col) {
            const float chunk_min_x = origin_x + static_cast<float>(col) * span;
            const float chunk_max_x = chunk_min_x + span;
            if (chunk_max_x < min_x || chunk_min_x > max_x)
                continue;
            TerrainWorldChunkRef chunk;
            chunk.index = jc_terrain_chunk_index(col, row);
            chunk.col = col;
            chunk.row = row;
            chunk.min_world_x = chunk_min_x;
            chunk.min_world_z = chunk_min_z;
            chunk.max_world_x = chunk_max_x;
            chunk.max_world_z = chunk_max_z;
            chunks.push_back(chunk);
        }
    }
    return chunks;
}

// --- the terrain world plan ------------------------------------------------------

namespace {

// FNV-1a over the u16 samples, row-major (the decoded grid's own order).
std::uint64_t hash_height_samples(const TerrainHeightfield &field) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = mix_bytes(hash, std::span<const std::uint8_t>(
                               reinterpret_cast<const std::uint8_t *>(field.samples.data()),
                               field.samples.size() * sizeof(std::uint16_t)));
    return hash;
}

std::uint64_t canonical_plan_hash(const TerrainWorldPlan &plan) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = mix_text(hash, kTerrainPlanDomain);
    hash = mix_u32(hash, plan.record_id);
    hash = mix_u32(hash, plan.grid_width);
    hash = mix_u32(hash, plan.grid_height);
    hash = mix_float(hash, plan.origin_x);
    hash = mix_float(hash, plan.origin_z);
    hash = mix_float(hash, plan.cell_size);
    hash = mix_u64(hash, plan.heights_hash);
    // Collision layout + byte hash (the grid itself is covered by
    // collision_byte_hash; the layout fields are mixed explicitly).
    hash = mix_u32(hash, plan.collision.sample_count);
    hash = mix_float(hash, plan.collision.node_spacing);
    hash = mix_float(hash, plan.collision.terrain_origin[0]);
    hash = mix_float(hash, plan.collision.terrain_origin[1]);
    hash = mix_float(hash, plan.collision.terrain_origin[2]);
    hash = mix_float(hash, plan.collision.scene_origin[0]);
    hash = mix_float(hash, plan.collision.scene_origin[1]);
    hash = mix_float(hash, plan.collision.scene_origin[2]);
    hash = mix_float(hash, plan.collision.jolt_offset[0]);
    hash = mix_float(hash, plan.collision.jolt_offset[1]);
    hash = mix_float(hash, plan.collision.jolt_offset[2]);
    hash = mix_float(hash, plan.collision.max_quantization_error);
    hash = mix_u64(hash, plan.collision_byte_hash);
    // Drawn patch request.
    hash = mix_u32(hash, plan.patch_origin_x);
    hash = mix_u32(hash, plan.patch_origin_z);
    hash = mix_u32(hash, plan.patch_width);
    hash = mix_u32(hash, plan.patch_height);
    hash = mix_u32(hash, static_cast<std::uint32_t>(plan.drawn_slot));
    // Rect + chunk enumeration.
    hash = mix_u32(hash, plan.rect_valid ? 1u : 0u);
    hash = mix_u32(hash, static_cast<std::uint32_t>(plan.rect.first_sample_x));
    hash = mix_u32(hash, static_cast<std::uint32_t>(plan.rect.first_sample_z));
    hash = mix_u32(hash, static_cast<std::uint32_t>(plan.rect.last_sample_x));
    hash = mix_u32(hash, static_cast<std::uint32_t>(plan.rect.last_sample_z));
    hash = mix_float(hash, plan.rect.min_world_x);
    hash = mix_float(hash, plan.rect.min_world_z);
    hash = mix_float(hash, plan.rect.max_world_x);
    hash = mix_float(hash, plan.rect.max_world_z);
    hash = mix_u64(hash, plan.rect.position_count);
    hash = mix_u64(hash, static_cast<std::uint64_t>(plan.chunks.size()));
    for (const TerrainWorldChunkRef &chunk : plan.chunks) {
        hash = mix_u32(hash, chunk.index);
        hash = mix_u32(hash, chunk.col);
        hash = mix_u32(hash, chunk.row);
        hash = mix_float(hash, chunk.min_world_x);
        hash = mix_float(hash, chunk.min_world_z);
        hash = mix_float(hash, chunk.max_world_x);
        hash = mix_float(hash, chunk.max_world_z);
    }
    // Water level.
    hash = mix_float(hash, plan.water_level);
    return hash;
}

} // namespace

JCResult<TerrainWorldPlan> jc_build_terrain_plan(const TerrainHeightfield &field,
                                                 const JCTerrainPlanDesc &desc) {
    // The collision layer validates the grid (perfect square, >= 2x2) and the
    // frame (finite origins, positive cell size) and runs the labelled D1
    // pipeline; its errors pass through unchanged.
    auto built = jc_terrain_collision_build(
        field, JCTerrainCollisionBuildDesc{desc.scene_origin, desc.collision_slot});
    if (!built.has_value())
        return JCResult<TerrainWorldPlan>::err(built.error());
    TerrainWorldPlan plan;
    plan.collision = std::move(built.value());

    // --- capsule ground support (W4.3; decision D1 byte path) ---
    // A copy of the parsed field (the plan is a value type: the session
    // copies it and owns the copy). The Physics slot's scale model is forced
    // to kGuestByte so the player capsule controller's bilinear sampling
    // runs on the guest byte grid ("bilinear samples the byte grid", section
    // 5.1): D1 makes terrain collision for physics consumers BYTE heights,
    // and the capsule is a physics consumer. The field's other slots keep
    // the caller's configuration untouched (the drawn path stays its own
    // slot, M72). Labelled native wiring over the decoded models — see the
    // TerrainWorldPlan::capsule_field comment for the surface difference vs
    // the Jolt body and the 512x512 sampling contract.
    plan.capsule_field = field;
    plan.capsule_field->sources.set_model(TerrainSourceSlot::Physics,
                                          TerrainHeightModel::kGuestByte);

    // --- heightfield summary ---
    // The collision build above validated a perfect-square grid; the side is
    // the exact integer square root (sqrt is exact for the decoded 512x512
    // and every synthetic gate grid; the correction loops make the integer
    // result exact for any size).
    plan.record_id = field.record_id;
    const std::uint64_t total_samples = field.samples.size();
    std::uint64_t side = static_cast<std::uint64_t>(std::sqrt(static_cast<double>(total_samples)));
    while (side * side < total_samples)
        ++side;
    while (side > 0 && side * side > total_samples)
        --side;
    plan.grid_width = static_cast<std::uint32_t>(side);
    plan.grid_height = static_cast<std::uint32_t>(side);
    plan.origin_x = field.origin_x;
    plan.origin_z = field.origin_z;
    plan.cell_size = field.cell_size;
    plan.heights_hash = hash_height_samples(field);
    plan.collision_byte_hash =
        mix_bytes(kFnvOffsetBasis, std::span<const std::uint8_t>(plan.collision.bytes));

    // --- drawn patch request: the rect when valid, else the whole island ---
    plan.drawn_slot = desc.drawn_slot;
    if (desc.rect.valid) {
        plan.rect_valid = true;
        plan.rect = desc.rect;
        plan.patch_origin_x = static_cast<std::uint32_t>(desc.rect.first_sample_x);
        plan.patch_origin_z = static_cast<std::uint32_t>(desc.rect.first_sample_z);
        plan.patch_width =
            static_cast<std::uint32_t>(desc.rect.last_sample_x - desc.rect.first_sample_x);
        plan.patch_height =
            static_cast<std::uint32_t>(desc.rect.last_sample_z - desc.rect.first_sample_z);
        plan.chunks =
            jc_terrain_rect_chunks(desc.rect, field.origin_x, field.origin_z, field.cell_size);
    } else {
        plan.rect_valid = false;
        plan.patch_origin_x = 0;
        plan.patch_origin_z = 0;
        plan.patch_width = plan.grid_width > 0 ? plan.grid_width - 1 : 0;
        plan.patch_height = plan.grid_height > 0 ? plan.grid_height - 1 : 0;
    }

    // --- water + identity ---
    plan.water_level = kJCTerrainWaterLevelMeters;
    plan.canonical_hash = canonical_plan_hash(plan);
    return JCResult<TerrainWorldPlan>::ok(std::move(plan));
}

JCResult<TerrainWorldPlan> jc_build_terrain_plan_from_archive(const ArchiveReader &reader,
                                                              const JCTerrainPlanDesc &desc) {
    const auto record = reader.find_record(kTerrainGlobalHeightsRecordId);
    if (!record.has_value()) {
        return JCResult<TerrainWorldPlan>::err(
            make_error(JCErrorCode::out_of_range, "pc.tab",
                       "terrain height record " + std::to_string(kTerrainGlobalHeightsRecordId) +
                           " not found in the archive"));
    }
    auto payload = reader.read_payload(*record);
    if (!payload.has_value())
        return JCResult<TerrainWorldPlan>::err(payload.error());
    auto field = jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    if (!field.has_value())
        return JCResult<TerrainWorldPlan>::err(field.error());
    // The parser leaves record_id at 0 (it validates size, not identity); the
    // canonical selector is the record id we resolved through.
    field.value().record_id = kTerrainGlobalHeightsRecordId;
    return jc_build_terrain_plan(field.value(), desc);
}

} // namespace just_godot
