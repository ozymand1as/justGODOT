#include "extension/water_render_plan.hpp"

#include "assets/texture_decoder.hpp"
#include "runtime/world_terrain.hpp" // kJCTerrainWaterLevelMeters (the single-sourced decoded level)

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

// ---------------------------------------------------------------------------
// W2.4 water rendering plan — pure implementation. Evidence: docs/
// decoding-reference.md section 5.5 (water): the grid constant c6 =
// (tile_x, 70, tile_z, 32), the captured 28-strip grid census, the clipmap
// rule, the t3 record 2815089603 (128^2 A8R8G8B8 one mip), the 2*v0
// frame-4230 verdict and the reflection-default-off verdict. The gdshader
// files are the decoded composition and are never touched here.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

// Appends bytes to the FNV-1a state (the material_plan.cpp /
// terrain_material_plan.cpp hash rule).
void fnv_append(std::uint64_t &hash, std::string_view bytes) noexcept {
    for (const char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
        hash *= 0x100000001b3ULL;
    }
}

// Appends one little-endian u32 to the FNV-1a state.
void fnv_append_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    const std::uint8_t bytes[4] = {
        static_cast<std::uint8_t>(value),
        static_cast<std::uint8_t>(value >> 8),
        static_cast<std::uint8_t>(value >> 16),
        static_cast<std::uint8_t>(value >> 24),
    };
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(bytes), 4));
}

// Appends one little-endian i32 to the FNV-1a state.
void fnv_append_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    fnv_append_u32(hash, static_cast<std::uint32_t>(value));
}

// Appends the raw bits of one float to the FNV-1a state.
void fnv_append_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    fnv_append_u32(hash, bits);
}

} // namespace

const JcWaterGeometryPlan &jc_water_geometry_plan() noexcept {
    // The captured 28-strip grid + the clipmap rule (section 5.5). The
    // primitive formula primitive_count = 2N^2 - 6 gives 572 for N=17 and
    // 44 for N=5 (the captured strip counts match). The strip -> grid
    // layout is NOT decoded (an A/B capture): the scene coverage below is
    // the labelled native reconstruction.
    static const JcWaterGeometryPlan kPlan = {
        kJCTerrainWaterLevelMeters, // water_level_m (sea c6.y = 70, decoded)
        kJcWaterTileSizeMeters,     // tile_size_m (c6.z = 32)
        28,                         // strip_count (captured)
        13,                         // high_strip_count (N=17 strips)
        15,                         // low_strip_count (N=5 strips)
        17,                         // high_grid_n (within 112 m)
        5,                          // low_grid_n (beyond 112 m)
        112,                        // high_proximity_m
        2 * 17 * 17 - 6,            // high_primitives = 572 (2N^2-6)
        2 * 5 * 5 - 6,              // low_primitives = 44 (2N^2-6)
        7136,                       // captured_real_triangles
        8096,                       // captured_triangles_with_degenerates
        4132,                       // captured_vertices
        21408,                      // captured_indices
        5,                          // clipmap_level_min (32 m)
        12,                         // clipmap_level_max (4096 m)
        8,                          // clipmap_cells_per_axis (8x8)
        -4,                         // clipmap_window_min
        3,                          // clipmap_window_max
        32,                         // recentre_step_m
        512,                        // reserve_tiles
        289,                        // reserve_vertices_per_tile
        786432,                     // reserve_indices
        406,                        // frame4230_tiles
        26432,                      // frame4230_real_triangles
        375,                        // default_start_tiles
        31200,                      // default_start_triangles
        JCProvenance::decoded,
        "§5.5 captured grid: 28 strips (13x572 + 15x44 primitives, "
        "primitive_count = 2N^2-6, N=17 within 112 m else N=5); the "
        "clipmap (levels 5..12, 8x8 cells, window -4..+3, centre/corner sea "
        "mask, 32 m recentre) is the original runtime rule, now implemented "
        "in extension/water_clipmap.hpp (W14.12). The captured strip's raw "
        "index bytes are not decoded (A/B capture); the strip layout is the "
        "documented native reconstruction and the single-plane scene "
        "coverage is the labelled fallback.",
    };
    return kPlan;
}

const JcWaterSceneCoverage &jc_water_scene_coverage() noexcept {
    // The native scene coverage rule: one fixed plane at the decoded water
    // level over the island + an ocean margin. The water LEVEL itself is
    // decoded (kJCTerrainWaterLevelMeters, runtime/world_terrain.hpp —
    // §5.5 sea c6.y = 70); the extent rule is native.
    static const JcWaterSceneCoverage kCoverage = {
        kJCTerrainWaterLevelMeters, // level_m (decoded 70)
        32768.0f + 2.0f * 4096.0f,  // extent_m = 40960
        32768.0f,                   // island_extent_m (§5.1)
        4096.0f,                    // ocean_margin_m (coarsest clipmap level, §5.5)
        "LABELLED FALLBACK: one fixed plane at the decoded water level (70) "
        "covering the 32768 m island (§5.1) plus a 4096 m ocean margin per "
        "axis (4096 m = the coarsest clipmap level, §5.5), used only when "
        "the terrain heightfield is unavailable. The original runtime rule "
        "is the §5.5 clipmap, implemented in extension/water_clipmap.hpp "
        "(W14.12: levels 5..12, 8x8 window, 112 m split, 32 m recentre). The "
        "A1M1 scene-local water level (-4.217, source origin Y 74.217) comes "
        "from the mission world assembly; the global sea level is the "
        "fallback.",
        JCProvenance::native,
    };
    return kCoverage;
}

const JcWaterTexturePlan &jc_water_texture_plan() noexcept {
    // The decoded t3 detail texture (section 5.5): record 2815089603,
    // 128^2 A8R8G8B8 one mip, sampled world.xz*0.1, mirror-U/clamp-V.
    static const JcWaterTexturePlan kTexture = {
        kJcWaterDetailRecordId,
        128,
        128,
        1,
        "A8R8G8B8",
        0.1f, // oT0 = world.xz*0.1 (§5.5)
        "mirror_u_clamp_v",
        "§5.5 t3: record 2815089603, 128^2 A8R8G8B8 one mip, sampled "
        "world.xz*0.1, mirror-U/clamp-V, texbem-perturbed (the native "
        "perturbation is approximate). jc_water.gdshader samples both axes "
        "clamped (sampler hints cannot mix axes — labelled approximation).",
        JCProvenance::decoded,
    };
    return kTexture;
}

const JcWaterShaderConstants &jc_water_shader_constants() noexcept {
    // The decoded jc_water constants the builder sets (section 5.5). The
    // gdshader defaults already carry c8/c9 verbatim; the plan pins them so
    // a value change is a deliberate edit. reflection_enabled stays 0: the
    // frame-4230 verdict is t1 = 0 at draw (water = exactly 2*v0) and the
    // planar pass is default off, measured worse.
    static const JcWaterShaderConstants kConstants = {
        {0.293598f, 0.814033f, 0.501149f}, // c8 (§5.5 fresnel bias)
        {0.154765f, 0.144245f, 0.140208f}, // c9 (§5.5 fresnel tint)
        0.0f,                              // reflection_enabled (§5.5 verdict)
        JCProvenance::decoded,
        "§5.5: c8/c9 are the decoded fresnel bias/tint (the gdshader "
        "defaults carry them verbatim); the fresnel scale 1.1 / bias -0.1 "
        "live in the shader (no uniforms — noted, not set). "
        "reflection_enabled = 0: the frame-4230 verdict (t1 = 0 at draw, "
        "water = exactly 2*v0) and the planar pass default off.",
    };
    return kConstants;
}

JCResult<JcWaterDetailLevel0> jc_water_detail_level0(std::span<const std::uint8_t> record_bytes) {
    using Res = JCResult<JcWaterDetailLevel0>;
    // Path (a): a DDS container ("DDS " magic — the same decisive-magic rule
    // the terrain detail resolver applies). The level-0 extent is the
    // decoder's; the section documents 128^2 A8R8G8B8 one mip.
    if (record_bytes.size() >= 4 && std::memcmp(record_bytes.data(), "DDS ", 4) == 0) {
        auto decoded = jc_decode_dds(record_bytes, "water_detail_t3");
        if (decoded.has_value()) {
            const Texture &texture = decoded.value();
            const TextureLevel &level = texture.level(0, 0);
            JcWaterDetailLevel0 out;
            out.rgba = level.rgba;
            out.container = "dds";
            out.width = level.width;
            out.height = level.height;
            return Res::ok(std::move(out));
        }
        // A DDS-magic record that fails to decode is a malformed record,
        // never silently retried as raw (the magic is decisive).
        return Res::err(decoded.error());
    }
    // Path (b): raw 128^2 A8R8G8B8 (the section 4.1 memory order B,G,R,A
    // swizzled to the decoder's RGBA output — the same rule
    // jc_decode_dds applies; the level is the documented 128^2).
    constexpr std::uint32_t kWaterSide = 128;
    constexpr std::size_t kRawBytes = static_cast<std::size_t>(kWaterSide) * kWaterSide * 4;
    if (record_bytes.size() < kRawBytes) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "water_render_plan";
        error.offset = record_bytes.size();
        error.reason = "water t3 record is neither a DDS nor " + std::to_string(kRawBytes) +
                       " raw A8R8G8B8 bytes";
        return Res::err(std::move(error));
    }
    JcWaterDetailLevel0 out;
    out.rgba.resize(kRawBytes);
    out.container = "raw_a8r8g8b8";
    out.width = kWaterSide;
    out.height = kWaterSide;
    for (std::uint32_t y = 0; y < kWaterSide; ++y) {
        for (std::uint32_t x = 0; x < kWaterSide; ++x) {
            const std::size_t source = (static_cast<std::size_t>(y) * kWaterSide + x) * 4;
            std::uint8_t *out_pixel = &out.rgba[(static_cast<std::size_t>(y) * kWaterSide + x) * 4];
            // Stored B,G,R,A -> output R,G,B,A (the section 4.1 rule).
            out_pixel[0] = record_bytes[source + 2];
            out_pixel[1] = record_bytes[source + 1];
            out_pixel[2] = record_bytes[source + 0];
            out_pixel[3] = record_bytes[source + 3];
        }
    }
    return Res::ok(std::move(out));
}

std::uint64_t jc_water_render_plan_hash() noexcept {
    // FNV-1a over the canonical encoding of every plan field, in the order
    // geometry -> coverage -> texture -> shader constants (the
    // terrain_material_plan.cpp hash rule: fields separated by a 0xFF byte
    // so no two tables collide by field-boundary shift).
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_water_render_plan/v1");
    const JcWaterGeometryPlan &geometry = jc_water_geometry_plan();
    fnv_append_f32(hash, geometry.water_level_m);
    fnv_append_f32(hash, geometry.tile_size_m);
    fnv_append_i32(hash, geometry.strip_count);
    fnv_append_i32(hash, geometry.high_strip_count);
    fnv_append_i32(hash, geometry.low_strip_count);
    fnv_append_i32(hash, geometry.high_grid_n);
    fnv_append_i32(hash, geometry.low_grid_n);
    fnv_append_i32(hash, geometry.high_proximity_m);
    fnv_append_i32(hash, geometry.high_primitives);
    fnv_append_i32(hash, geometry.low_primitives);
    fnv_append_i32(hash, geometry.captured_real_triangles);
    fnv_append_i32(hash, geometry.captured_triangles_with_degenerates);
    fnv_append_i32(hash, geometry.captured_vertices);
    fnv_append_i32(hash, geometry.captured_indices);
    fnv_append_i32(hash, geometry.clipmap_level_min);
    fnv_append_i32(hash, geometry.clipmap_level_max);
    fnv_append_i32(hash, geometry.clipmap_cells_per_axis);
    fnv_append_i32(hash, geometry.clipmap_window_min);
    fnv_append_i32(hash, geometry.clipmap_window_max);
    fnv_append_i32(hash, geometry.recentre_step_m);
    fnv_append_i32(hash, geometry.reserve_tiles);
    fnv_append_i32(hash, geometry.reserve_vertices_per_tile);
    fnv_append_i32(hash, geometry.reserve_indices);
    fnv_append_i32(hash, geometry.frame4230_tiles);
    fnv_append_i32(hash, geometry.frame4230_real_triangles);
    fnv_append_i32(hash, geometry.default_start_tiles);
    fnv_append_i32(hash, geometry.default_start_triangles);
    const std::uint8_t capture_prov = static_cast<std::uint8_t>(geometry.capture_provenance);
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&capture_prov), 1));
    fnv_append(hash, "\xff");
    fnv_append(hash, geometry.note);
    fnv_append(hash, "\xff");
    const JcWaterSceneCoverage &coverage = jc_water_scene_coverage();
    fnv_append_f32(hash, coverage.level_m);
    fnv_append_f32(hash, coverage.extent_m);
    fnv_append_f32(hash, coverage.island_extent_m);
    fnv_append_f32(hash, coverage.ocean_margin_m);
    const std::uint8_t coverage_prov = static_cast<std::uint8_t>(coverage.provenance);
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&coverage_prov), 1));
    fnv_append(hash, "\xff");
    fnv_append(hash, coverage.rule);
    fnv_append(hash, "\xff");
    const JcWaterTexturePlan &texture = jc_water_texture_plan();
    fnv_append_u32(hash, texture.record_id);
    fnv_append_u32(hash, texture.width);
    fnv_append_u32(hash, texture.height);
    fnv_append_u32(hash, texture.mip_count);
    fnv_append(hash, texture.format);
    fnv_append(hash, "\xff");
    fnv_append_f32(hash, texture.uv_scale);
    fnv_append(hash, texture.addressing);
    fnv_append(hash, "\xff");
    const std::uint8_t texture_prov = static_cast<std::uint8_t>(texture.provenance);
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&texture_prov), 1));
    fnv_append(hash, "\xff");
    fnv_append(hash, texture.note);
    fnv_append(hash, "\xff");
    const JcWaterShaderConstants &constants = jc_water_shader_constants();
    for (const float value : constants.c8) {
        fnv_append_f32(hash, value);
    }
    for (const float value : constants.c9) {
        fnv_append_f32(hash, value);
    }
    fnv_append_f32(hash, constants.reflection_enabled);
    const std::uint8_t constants_prov = static_cast<std::uint8_t>(constants.provenance);
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&constants_prov), 1));
    fnv_append(hash, "\xff");
    fnv_append(hash, constants.note);
    fnv_append(hash, "\xff");
    return hash;
}

} // namespace just_godot
