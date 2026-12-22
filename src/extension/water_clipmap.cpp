#include "extension/water_clipmap.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string_view>

// ---------------------------------------------------------------------------
// W14.12 (C1) water clipmap geometry plan — pure implementation. The rule is
// the decoded section 5.5 clipmap (see the header): 8x8 window per level,
// finer-level ownership cut, centre/corner sea mask, 112 m 3D proximity split.
// The strip layout reproduces the decoded primitive_count = 2N^2-6 formula.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

// Appends bytes to the FNV-1a state (the water_render_plan.cpp hash rule).
void fnv_append(std::uint64_t &hash, std::string_view bytes) noexcept {
    for (const char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
        hash *= 0x100000001b3ULL;
    }
}

void fnv_append_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    const std::uint8_t bytes[4] = {
        static_cast<std::uint8_t>(value),
        static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value >> 16),
        static_cast<std::uint8_t>(value >> 24),
    };
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(bytes), 4));
}

void fnv_append_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    fnv_append_u32(hash, static_cast<std::uint32_t>(value));
}

void fnv_append_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    fnv_append_u32(hash, bits);
}

float level_size(const std::int32_t level) noexcept {
    return std::ldexp(1.0f, level);
}

std::int32_t real_triangles_for(const std::int32_t grid_n) noexcept {
    return 2 * (grid_n - 1) * (grid_n - 1);
}

std::int32_t strip_primitives_for(const std::int32_t grid_n) noexcept {
    return 2 * grid_n * grid_n - 6;
}

} // namespace

JcWaterClipmapPlan jc_water_clipmap_plan(const JcWaterClipmapEye &eye, float sea_level_world,
                                         float scene_origin_y, const JcWaterMask &is_water) {
    JcWaterClipmapPlan plan;
    plan.eye = eye;
    plan.sea_level_world = sea_level_world;
    plan.scene_origin_y = scene_origin_y;
    plan.note = "§5.5 clipmap: levels 5..12, 8x8 window -4..+3, finer-level ownership cut, "
                "centre/corner sea mask, N=17 within 112 m else 5 (3D eye distance). The strip "
                "layout reproduces primitive_count = 2N^2-6 (2(N-1)^2 real triangles).";

    const bool finite = std::isfinite(eye.x) && std::isfinite(eye.y) && std::isfinite(eye.z) &&
                        std::isfinite(sea_level_world) && std::isfinite(scene_origin_y);
    const auto anchor = jc_water_clipmap_anchor(eye);
    plan.anchor_x = anchor[0];
    plan.anchor_z = anchor[1];
    if (!finite) {
        // Empty plan: still hashed deterministically below.
        std::uint64_t hash = 0xcbf29ce484222325ULL;
        fnv_append(hash, "jc_water_clipmap/v1");
        fnv_append_f32(hash, eye.x);
        fnv_append_f32(hash, eye.y);
        fnv_append_f32(hash, eye.z);
        fnv_append_f32(hash, sea_level_world);
        fnv_append_f32(hash, scene_origin_y);
        plan.hash = hash;
        return plan;
    }

    constexpr std::int32_t kHalf = kJcWaterClipmapCellsPerAxis / 2; // 4
    std::array<std::int32_t, kJcWaterClipmapCoarsestLevel + 1> base_x{};
    std::array<std::int32_t, kJcWaterClipmapCoarsestLevel + 1> base_z{};

    for (std::int32_t level = kJcWaterClipmapFinestLevel; level <= kJcWaterClipmapCoarsestLevel;
         ++level) {
        const float size = level_size(level);
        base_x[static_cast<std::size_t>(level)] =
            static_cast<std::int32_t>(std::floor(eye.x / size));
        base_z[static_cast<std::size_t>(level)] =
            static_cast<std::int32_t>(std::floor(eye.z / size));
        const std::int32_t bx = base_x[static_cast<std::size_t>(level)];
        const std::int32_t bz = base_z[static_cast<std::size_t>(level)];
        for (std::int32_t gz = bz + kJcWaterClipmapWindowMin; gz <= bz + kJcWaterClipmapWindowMax;
             ++gz) {
            for (std::int32_t gx = bx + kJcWaterClipmapWindowMin;
                 gx <= bx + kJcWaterClipmapWindowMax; ++gx) {
                const float origin_x = static_cast<float>(gx) * size;
                const float origin_z = static_cast<float>(gz) * size;

                // A coarser cell is dropped only when fully inside a finer
                // level's footprint; a partially covered boundary cell stays.
                bool owned_by_finer = false;
                for (std::int32_t finer = kJcWaterClipmapFinestLevel; finer < level; ++finer) {
                    const float finer_size = level_size(finer);
                    const float left =
                        static_cast<float>(base_x[static_cast<std::size_t>(finer)] - kHalf) *
                        finer_size;
                    const float right =
                        static_cast<float>(base_x[static_cast<std::size_t>(finer)] + kHalf) *
                        finer_size;
                    const float top =
                        static_cast<float>(base_z[static_cast<std::size_t>(finer)] - kHalf) *
                        finer_size;
                    const float bottom =
                        static_cast<float>(base_z[static_cast<std::size_t>(finer)] + kHalf) *
                        finer_size;
                    if (origin_x >= left && origin_x + size <= right && origin_z >= top &&
                        origin_z + size <= bottom) {
                        owned_by_finer = true;
                        break;
                    }
                }
                if (owned_by_finer) {
                    continue;
                }

                const float inset = std::min(size * 0.01f, 0.25f);
                const float centre_x = origin_x + size * 0.5f;
                const float centre_z = origin_z + size * 0.5f;
                const bool wet = !is_water || is_water(centre_x, centre_z) ||
                                 is_water(origin_x + inset, origin_z + inset) ||
                                 is_water(origin_x + size - inset, origin_z + inset) ||
                                 is_water(origin_x + inset, origin_z + size - inset) ||
                                 is_water(origin_x + size - inset, origin_z + size - inset);
                if (!wet) {
                    continue;
                }

                const float dx = centre_x - eye.x;
                const float dz = centre_z - eye.z;
                const float dy = sea_level_world - eye.y;
                const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                const std::int32_t grid_n = distance <= kJcWaterClipmapHighDetailDistanceM
                                                ? kJcWaterClipmapHighGridN
                                                : kJcWaterClipmapLowGridN;
                JcWaterClipmapTile tile;
                tile.level = level;
                tile.origin_x = origin_x;
                tile.origin_z = origin_z;
                tile.size = size;
                tile.grid_n = grid_n;
                tile.real_triangles = real_triangles_for(grid_n);
                tile.strip_primitives = strip_primitives_for(grid_n);
                plan.tiles.push_back(tile);
            }
        }
    }

    for (const JcWaterClipmapTile &tile : plan.tiles) {
        plan.high_tiles += tile.grid_n == kJcWaterClipmapHighGridN ? 1 : 0;
        plan.low_tiles += tile.grid_n == kJcWaterClipmapLowGridN ? 1 : 0;
        plan.real_triangles += tile.real_triangles;
        plan.strip_primitives += tile.strip_primitives;
    }

    // Canonical hash over the whole plan in fixed field order.
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_water_clipmap/v1");
    fnv_append_f32(hash, plan.eye.x);
    fnv_append_f32(hash, plan.eye.y);
    fnv_append_f32(hash, plan.eye.z);
    fnv_append_f32(hash, plan.sea_level_world);
    fnv_append_f32(hash, plan.scene_origin_y);
    fnv_append_i32(hash, plan.anchor_x);
    fnv_append_i32(hash, plan.anchor_z);
    fnv_append_i32(hash, static_cast<std::int32_t>(plan.tiles.size()));
    for (const JcWaterClipmapTile &tile : plan.tiles) {
        fnv_append_i32(hash, tile.level);
        fnv_append_f32(hash, tile.origin_x);
        fnv_append_f32(hash, tile.origin_z);
        fnv_append_f32(hash, tile.size);
        fnv_append_i32(hash, tile.grid_n);
    }
    plan.hash = hash;
    return plan;
}

JcWaterClipmapMesh jc_water_clipmap_mesh(const JcWaterClipmapPlan &plan) {
    JcWaterClipmapMesh mesh;
    for (const JcWaterClipmapTile &tile : plan.tiles) {
        const std::int32_t side = tile.grid_n;
        if (side < 2) {
            continue;
        }
        const std::uint32_t first_vertex = static_cast<std::uint32_t>(mesh.vertices.size());
        const float step = tile.size / static_cast<float>(side - 1);
        // The sub-millimetre per-level drop (coarse-to-fine z-fighting bias).
        const float tile_y = plan.sea_level_world -
                             0.001f * static_cast<float>(tile.level - kJcWaterClipmapFinestLevel);
        for (std::int32_t row = 0; row < side; ++row) {
            for (std::int32_t column = 0; column < side; ++column) {
                JcWaterClipmapVertex vertex;
                vertex.x = tile.origin_x + step * static_cast<float>(column);
                vertex.y = tile_y;
                vertex.z = tile.origin_z + step * static_cast<float>(row);
                mesh.vertices.push_back(vertex);
            }
        }
        if (!mesh.indices.empty()) {
            // Stitch this tile's strip to the previous one: four indices that
            // produce only degenerate triangles.
            const std::uint32_t last = mesh.indices.back();
            mesh.indices.push_back(last);
            mesh.indices.push_back(last);
            mesh.indices.push_back(first_vertex);
            mesh.indices.push_back(first_vertex);
        }
        // Serpentine quad bands: one interleaved strip per band, alternating
        // between the two rows (a strip must alternate rows per column; two
        // whole rows in sequence would emit only collinear/connector
        // slivers). The direction alternates per band; two degenerate indices
        // join consecutive bands. Indices per tile = 2N^2-4.
        for (std::int32_t band = 0; band + 1 < side; ++band) {
            if (band > 0) {
                const std::uint32_t last = mesh.indices.back();
                mesh.indices.push_back(last);
                mesh.indices.push_back(last);
            }
            for (std::int32_t k = 0; k < side; ++k) {
                const std::int32_t column = (band % 2 == 0) ? k : side - 1 - k;
                // Alternate the two rows per band: the serpentine direction
                // reversal would otherwise flip the winding of every other
                // band (half the quads would be back-facing and culled).
                const std::int32_t near_row = (band % 2 == 0) ? band : band + 1;
                const std::int32_t far_row = (band % 2 == 0) ? band + 1 : band;
                mesh.indices.push_back(first_vertex +
                                       static_cast<std::uint32_t>(near_row * side + column));
                mesh.indices.push_back(first_vertex +
                                       static_cast<std::uint32_t>(far_row * side + column));
            }
        }
        mesh.real_triangles += real_triangles_for(side);
        mesh.strip_primitives += strip_primitives_for(side);
    }

    // The mesh hash: every vertex bit and every index, in order.
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_water_clipmap_mesh/v1");
    fnv_append_u32(hash, static_cast<std::uint32_t>(mesh.vertices.size()));
    for (const JcWaterClipmapVertex &vertex : mesh.vertices) {
        fnv_append_f32(hash, vertex.x);
        fnv_append_f32(hash, vertex.y);
        fnv_append_f32(hash, vertex.z);
    }
    fnv_append_u32(hash, static_cast<std::uint32_t>(mesh.indices.size()));
    for (const std::uint32_t index : mesh.indices) {
        fnv_append_u32(hash, index);
    }
    mesh.hash = hash;
    return mesh;
}

std::array<std::int32_t, 2> jc_water_clipmap_anchor(const JcWaterClipmapEye &eye) noexcept {
    if (!std::isfinite(eye.x) || !std::isfinite(eye.z)) {
        return {0, 0};
    }
    return {static_cast<std::int32_t>(std::floor(eye.x / kJcWaterClipmapRecentreStepM)),
            static_cast<std::int32_t>(std::floor(eye.z / kJcWaterClipmapRecentreStepM))};
}

bool jc_water_clipmap_needs_recentre(const JcWaterClipmapEye &eye,
                                     const std::array<std::int32_t, 2> &anchor) noexcept {
    const std::array<std::int32_t, 2> current = jc_water_clipmap_anchor(eye);
    return current[0] != anchor[0] || current[1] != anchor[1];
}

} // namespace just_godot
