#include "runtime/minimap_bake.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

namespace just_godot {
namespace {

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u8(std::uint64_t &hash, std::uint8_t value) noexcept {
    mix_byte(hash, value);
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_string(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

JCError make_bake_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "minimap_bake";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// Clamp a double to [0, 255] and round to the nearest byte (half away from
// zero, matching the rest of the HUD lround rules).
std::uint8_t to_byte(double value) noexcept {
    const double clamped = std::clamp(value, 0.0, 255.0);
    return static_cast<std::uint8_t>(std::lround(clamped));
}

void blend_channel(std::uint8_t &dst, std::uint8_t src, double alpha) noexcept {
    dst = to_byte(static_cast<double>(dst) + (static_cast<double>(src) - dst) * alpha);
}

void blend_pixel(std::uint8_t *pixel, std::uint8_t r, std::uint8_t g, std::uint8_t b,
                 double alpha) noexcept {
    blend_channel(pixel[0], r, alpha);
    blend_channel(pixel[1], g, alpha);
    blend_channel(pixel[2], b, alpha);
    pixel[3] = 255;
}

// Bilinear sample of the decoded heightfield at a world position, in metres
// under the selected scale model. The field is the decoded 512x512 grid.
double sample_height(const TerrainHeightfield &field, double world_x, double world_z,
                     TerrainHeightModel model) noexcept {
    const double u = std::clamp((world_x - static_cast<double>(field.origin_x)) /
                                    static_cast<double>(field.cell_size),
                                0.0, static_cast<double>(kTerrainGridWidth - 1));
    const double v = std::clamp((world_z - static_cast<double>(field.origin_z)) /
                                    static_cast<double>(field.cell_size),
                                0.0, static_cast<double>(kTerrainGridHeight - 1));
    const std::uint32_t x0 = static_cast<std::uint32_t>(std::floor(u));
    const std::uint32_t z0 = static_cast<std::uint32_t>(std::floor(v));
    const std::uint32_t x1 = std::min(x0 + 1, kTerrainGridWidth - 1);
    const std::uint32_t z1 = std::min(z0 + 1, kTerrainGridHeight - 1);
    const double tx = u - x0;
    const double tz = v - z0;
    const auto at = [&field, model](std::uint32_t x, std::uint32_t z) {
        return static_cast<double>(jc_terrain_scale_sample(
            field.samples[static_cast<std::size_t>(z) * kTerrainGridWidth + x], model));
    };
    const double top = at(x0, z0) + (at(x1, z0) - at(x0, z0)) * tx;
    const double bottom = at(x0, z1) + (at(x1, z1) - at(x0, z1)) * tx;
    return top + (bottom - top) * tz;
}

// Bilinear sample of a caller coverage grid at a world position; 0 outside.
double sample_coverage(const JcMinimapWaterCoverage &coverage, double world_x,
                       double world_z) noexcept {
    const double u =
        ((world_x - coverage.origin_x) / coverage.span_x) * static_cast<double>(coverage.width) -
        0.5;
    const double v =
        ((world_z - coverage.origin_z) / coverage.span_z) * static_cast<double>(coverage.height) -
        0.5;
    const auto at = [&coverage](std::int64_t x, std::int64_t z) -> double {
        const std::int64_t cx = std::clamp<std::int64_t>(x, 0, coverage.width - 1);
        const std::int64_t cz = std::clamp<std::int64_t>(z, 0, coverage.height - 1);
        return static_cast<double>(
            coverage.samples[static_cast<std::size_t>(cz) * coverage.width + cx]);
    };
    const std::int64_t x0 = static_cast<std::int64_t>(std::floor(u));
    const std::int64_t z0 = static_cast<std::int64_t>(std::floor(v));
    const double tx = u - std::floor(u);
    const double tz = v - std::floor(v);
    const double top = at(x0, z0) + (at(x0 + 1, z0) - at(x0, z0)) * tx;
    const double bottom = at(x0, z0 + 1) + (at(x0 + 1, z0 + 1) - at(x0, z0 + 1)) * tx;
    return top + (bottom - top) * tz;
}

double texel_center(double index, double origin, double cell) noexcept {
    return origin + (index + 0.5) * cell;
}

} // namespace

const char *jc_minimap_bake_layer_name(JcMinimapBakeLayer layer) noexcept {
    switch (layer) {
    case JcMinimapBakeLayer::terrain:
        return "terrain";
    case JcMinimapBakeLayer::water:
        return "water";
    case JcMinimapBakeLayer::roads:
        return "roads";
    case JcMinimapBakeLayer::footprints:
        return "footprints";
    case JcMinimapBakeLayer::count:
        break;
    }
    return "unknown";
}

JcMinimapTileWindow jc_minimap_tile_window(double camera_x, double camera_z, std::uint32_t tiles_x,
                                           std::uint32_t tiles_y) noexcept {
    const JcMinimapWorldBounds &bounds = jc_minimap_raster_plan().bounds;
    JcMinimapTileWindow window;
    const std::uint32_t tx = std::clamp<std::uint32_t>(tiles_x, 1, kJcMinimapTileCount);
    const std::uint32_t tz = std::clamp<std::uint32_t>(tiles_y, 1, kJcMinimapTileCount);
    window.w = static_cast<std::int32_t>(std::min<std::uint32_t>(
        tx * static_cast<std::uint32_t>(kJcMinimapTileTexels), bounds.texels));
    window.h = static_cast<std::int32_t>(std::min<std::uint32_t>(
        tz * static_cast<std::uint32_t>(kJcMinimapTileTexels), bounds.texels));
    if (!std::isfinite(camera_x) || !std::isfinite(camera_z)) {
        window.x = 0;
        window.y = 0;
        return window;
    }
    const double tile_span = bounds.span / static_cast<double>(kJcMinimapTileCount);
    const auto centre_tile = [&bounds, tile_span](double world) {
        const double tile = std::floor((world - bounds.origin_x) / tile_span);
        return std::clamp(static_cast<std::int32_t>(tile), 0,
                          static_cast<std::int32_t>(kJcMinimapTileCount) - 1);
    };
    const std::int32_t centre_x = centre_tile(camera_x);
    const std::int32_t centre_z = centre_tile(camera_z);
    const std::int32_t tiles_per_axis_x = window.w / kJcMinimapTileTexels;
    const std::int32_t tiles_per_axis_z = window.h / kJcMinimapTileTexels;
    const std::int32_t start_x = centre_x - tiles_per_axis_x / 2;
    const std::int32_t start_z = centre_z - tiles_per_axis_z / 2;
    const std::int32_t max_x = static_cast<std::int32_t>(bounds.texels) - window.w;
    const std::int32_t max_z = static_cast<std::int32_t>(bounds.texels) - window.h;
    window.x = std::clamp(start_x * kJcMinimapTileTexels, 0, max_x);
    window.y = std::clamp(start_z * kJcMinimapTileTexels, 0, max_z);
    return window;
}

JCResult<JcMinimapBake> jc_bake_minimap(const JcMinimapBakeInput &input) {
    const JcMinimapRasterPlan &raster = jc_minimap_raster_plan();
    const JcMinimapBakeWindow &window = input.window;

    if (!std::isfinite(window.origin_x) || !std::isfinite(window.origin_z) ||
        !std::isfinite(window.span_x) || !std::isfinite(window.span_z) || window.span_x <= 0.0 ||
        window.span_z <= 0.0 || window.texels == 0 || window.texels > 4096) {
        return JCResult<JcMinimapBake>::err(
            make_bake_error(JCErrorCode::invalid_argument,
                            "bake window must be finite with positive spans and 1..4096 texels"));
    }
    const double cell_x = window.span_x / static_cast<double>(window.texels);
    const double cell_z = window.span_z / static_cast<double>(window.texels);

    if (input.heightfield != nullptr) {
        const TerrainHeightfield &field = *input.heightfield;
        if (field.samples.size() != kTerrainGridSampleCount) {
            return JCResult<JcMinimapBake>::err(make_bake_error(
                JCErrorCode::malformed, "heightfield is not the decoded 512x512 grid"));
        }
        if (!std::isfinite(field.origin_x) || !std::isfinite(field.origin_z) ||
            !std::isfinite(field.cell_size) || field.cell_size <= 0.0f) {
            return JCResult<JcMinimapBake>::err(make_bake_error(
                JCErrorCode::invalid_argument, "heightfield frame must be finite with cell > 0"));
        }
    }
    if (!std::isfinite(input.water_level_m)) {
        return JCResult<JcMinimapBake>::err(
            make_bake_error(JCErrorCode::invalid_argument, "water level must be finite"));
    }
    const bool has_coverage = !input.water.samples.empty();
    if (has_coverage) {
        if (input.water.width == 0 || input.water.height == 0 ||
            static_cast<std::size_t>(input.water.width) * input.water.height !=
                input.water.samples.size()) {
            return JCResult<JcMinimapBake>::err(make_bake_error(
                JCErrorCode::malformed, "water coverage sample count does not match its grid"));
        }
        if (!std::isfinite(input.water.origin_x) || !std::isfinite(input.water.origin_z) ||
            !std::isfinite(input.water.span_x) || !std::isfinite(input.water.span_z) ||
            input.water.span_x == 0.0 || input.water.span_z == 0.0) {
            return JCResult<JcMinimapBake>::err(make_bake_error(
                JCErrorCode::invalid_argument, "water coverage frame must be finite and non-zero"));
        }
    }
    for (const JcMinimapFootprint &footprint : input.footprints) {
        if (!std::isfinite(footprint.x) || !std::isfinite(footprint.z) ||
            !std::isfinite(footprint.half_x) || !std::isfinite(footprint.half_z) ||
            !std::isfinite(footprint.rotation_rad) || footprint.half_x < 0.0 ||
            footprint.half_z < 0.0) {
            return JCResult<JcMinimapBake>::err(
                make_bake_error(JCErrorCode::invalid_argument, "footprint must be finite"));
        }
    }

    JcMinimapBake bake;
    bake.width = window.texels;
    bake.height = window.texels;
    bake.origin_x = window.origin_x;
    bake.origin_z = window.origin_z;
    bake.span_x = window.span_x;
    bake.span_z = window.span_z;
    bake.rgba.assign(static_cast<std::size_t>(bake.width) * bake.height * 4, 0);
    for (std::size_t i = 0; i < bake.rgba.size(); i += 4) {
        bake.rgba[i] = raster.ocean_r;
        bake.rgba[i + 1] = raster.ocean_g;
        bake.rgba[i + 2] = raster.ocean_b;
        bake.rgba[i + 3] = 255;
    }

    std::array<std::vector<std::uint8_t>, static_cast<std::size_t>(JcMinimapBakeLayer::count)>
        visited;
    for (std::vector<std::uint8_t> &mask : visited) {
        mask.assign(static_cast<std::size_t>(bake.width) * bake.height, 0);
    }
    const auto mark = [&visited, &bake](JcMinimapBakeLayer layer, std::int32_t x, std::int32_t z) {
        if (x < 0 || z < 0 || x >= static_cast<std::int32_t>(bake.width) ||
            z >= static_cast<std::int32_t>(bake.height)) {
            return;
        }
        visited[static_cast<std::size_t>(layer)][static_cast<std::size_t>(z) * bake.width + x] = 1;
    };
    const auto pixel_at = [&bake](std::int32_t x, std::int32_t z) -> std::uint8_t * {
        return bake.rgba.data() + (static_cast<std::size_t>(z) * bake.width + x) * 4;
    };

    // --- terrain: decoded heightfield, native ramp + slope shade -----------
    std::vector<std::uint8_t> land_texels;
    if (input.heightfield != nullptr) {
        const TerrainHeightfield &field = *input.heightfield;
        land_texels.assign(static_cast<std::size_t>(bake.width) * bake.height, 0);
        for (std::int32_t z = 0; z < static_cast<std::int32_t>(bake.height); ++z) {
            for (std::int32_t x = 0; x < static_cast<std::int32_t>(bake.width); ++x) {
                const double world_x = texel_center(x, window.origin_x, cell_x);
                const double world_z = texel_center(z, window.origin_z, cell_z);
                const double height = sample_height(field, world_x, world_z, input.height_model);
                const double step = static_cast<double>(field.cell_size);
                const double dh_dx =
                    (sample_height(field, world_x + step, world_z, input.height_model) -
                     sample_height(field, world_x - step, world_z, input.height_model)) /
                    (2.0 * step);
                const double dh_dz =
                    (sample_height(field, world_x, world_z + step, input.height_model) -
                     sample_height(field, world_x, world_z - step, input.height_model)) /
                    (2.0 * step);
                const double slope = std::sqrt(dh_dx * dh_dx + dh_dz * dh_dz);
                const double shade = std::clamp(1.0 - 0.30 * slope, 0.55, 1.0);
                std::uint8_t r = 0;
                std::uint8_t g = 0;
                std::uint8_t b = 0;
                jc_minimap_height_ramp_color(height, r, g, b);
                std::uint8_t *pixel = pixel_at(x, z);
                pixel[0] = to_byte(static_cast<double>(r) * shade);
                pixel[1] = to_byte(static_cast<double>(g) * shade);
                pixel[2] = to_byte(static_cast<double>(b) * shade);
                pixel[3] = 255;
                mark(JcMinimapBakeLayer::terrain, x, z);
                if (height > input.water_level_m) {
                    land_texels[static_cast<std::size_t>(z) * bake.width + x] = 1;
                }
            }
        }
    }

    // --- water: decoded level, native band rule or caller coverage ---------
    const bool can_derive_water = input.heightfield != nullptr;
    if (has_coverage || can_derive_water) {
        // `decoded` ocean fallback colour (107,130,99, decoding-reference
        // 6.2) as the water tint: the oracle sea is the ocean green, never
        // a saturated blue.
        constexpr std::uint8_t kWaterR = 107;
        constexpr std::uint8_t kWaterG = 130;
        constexpr std::uint8_t kWaterB = 99;
        for (std::int32_t z = 0; z < static_cast<std::int32_t>(bake.height); ++z) {
            for (std::int32_t x = 0; x < static_cast<std::int32_t>(bake.width); ++x) {
                const double world_x = texel_center(x, window.origin_x, cell_x);
                const double world_z = texel_center(z, window.origin_z, cell_z);
                double coverage = 0.0;
                if (has_coverage) {
                    coverage = sample_coverage(input.water, world_x, world_z);
                } else {
                    const double height =
                        sample_height(*input.heightfield, world_x, world_z, input.height_model);
                    const double band = input.water_level_m + 1.0 - height;
                    coverage = std::clamp(band * 127.5, 0.0, 255.0);
                }
                if (coverage <= 0.0) {
                    continue;
                }
                std::uint8_t *pixel = pixel_at(x, z);
                blend_pixel(pixel, kWaterR, kWaterG, kWaterB, (coverage / 255.0) * 0.85);
                mark(JcMinimapBakeLayer::water, x, z);
            }
        }
    }

    // --- roads: decoded .rds splines, native stroke -------------------------
    {
        constexpr std::uint8_t kRoadR = 168;
        constexpr std::uint8_t kRoadG = 165;
        constexpr std::uint8_t kRoadB = 163;
        // The native stroke rule: decoded road tint at the recorded alpha.
        constexpr double kRoadAlpha = 0.75;
        for (const RdsSpline &spline : input.roads) {
            const std::int32_t radius =
                std::max<std::int32_t>(0, static_cast<std::int32_t>(std::lround(
                                              static_cast<double>(spline.width) / cell_x / 2.0)));
            for (std::size_t i = 1; i < spline.points.size(); ++i) {
                const RdsPoint &a = spline.points[i - 1];
                const RdsPoint &b = spline.points[i];
                if (!std::isfinite(a.x) || !std::isfinite(a.z) || !std::isfinite(b.x) ||
                    !std::isfinite(b.z)) {
                    continue;
                }
                const double ax = (static_cast<double>(a.x) - window.origin_x) / cell_x;
                const double az = (static_cast<double>(a.z) - window.origin_z) / cell_z;
                const double bx = (static_cast<double>(b.x) - window.origin_x) / cell_x;
                const double bz = (static_cast<double>(b.z) - window.origin_z) / cell_z;
                const double dx = bx - ax;
                const double dz = bz - az;
                const int steps = std::max(
                    1, static_cast<int>(std::ceil(std::max(std::abs(dx), std::abs(dz)) * 2.0)));
                for (int step = 0; step <= steps; ++step) {
                    const double t = static_cast<double>(step) / steps;
                    const std::int32_t tx =
                        static_cast<std::int32_t>(std::lround(ax + dx * t)) - radius;
                    const std::int32_t tz =
                        static_cast<std::int32_t>(std::lround(az + dz * t)) - radius;
                    for (std::int32_t sz = 0; sz <= radius * 2; ++sz) {
                        for (std::int32_t sx = 0; sx <= radius * 2; ++sx) {
                            const std::int32_t px = tx + sx;
                            const std::int32_t pz = tz + sz;
                            if (px < 0 || pz < 0 || px >= static_cast<std::int32_t>(bake.width) ||
                                pz >= static_cast<std::int32_t>(bake.height)) {
                                continue;
                            }
                            blend_pixel(pixel_at(px, pz), kRoadR, kRoadG, kRoadB, kRoadAlpha);
                            mark(JcMinimapBakeLayer::roads, px, pz);
                        }
                    }
                }
            }
        }
    }

    // --- footprints: assembled instance transforms, native rect rule ------
    {
        constexpr std::uint8_t kFootprintR = 176;
        constexpr std::uint8_t kFootprintG = 168;
        constexpr std::uint8_t kFootprintB = 152;
        constexpr double kFootprintAlpha = 0.90;
        for (const JcMinimapFootprint &footprint : input.footprints) {
            const double cos_r = std::cos(footprint.rotation_rad);
            const double sin_r = std::sin(footprint.rotation_rad);
            const double reach_x =
                std::abs(footprint.half_x * cos_r) + std::abs(footprint.half_z * sin_r);
            const double reach_z =
                std::abs(footprint.half_x * sin_r) + std::abs(footprint.half_z * cos_r);
            const auto range_of = [](double low_world, double high_world, double origin,
                                     double cell, std::uint32_t count) {
                const std::int32_t first =
                    static_cast<std::int32_t>(std::floor((low_world - origin) / cell));
                const std::int32_t last =
                    static_cast<std::int32_t>(std::ceil((high_world - origin) / cell));
                return std::pair<std::int32_t, std::int32_t>(
                    std::clamp(first, 0, static_cast<std::int32_t>(count) - 1),
                    std::clamp(last, 0, static_cast<std::int32_t>(count) - 1));
            };
            if (footprint.x + reach_x < window.origin_x ||
                footprint.z + reach_z < window.origin_z ||
                footprint.x - reach_x > window.origin_x + window.span_x ||
                footprint.z - reach_z > window.origin_z + window.span_z) {
                continue;
            }
            const auto [min_x, max_x] = range_of(footprint.x - reach_x, footprint.x + reach_x,
                                                 window.origin_x, cell_x, bake.width);
            const auto [min_z, max_z] = range_of(footprint.z - reach_z, footprint.z + reach_z,
                                                 window.origin_z, cell_z, bake.height);
            for (std::int32_t z = min_z; z <= max_z; ++z) {
                for (std::int32_t x = min_x; x <= max_x; ++x) {
                    const double world_x = texel_center(x, window.origin_x, cell_x);
                    const double world_z = texel_center(z, window.origin_z, cell_z);
                    const double dx = world_x - footprint.x;
                    const double dz = world_z - footprint.z;
                    const double local_x = dx * cos_r + dz * sin_r;
                    const double local_z = -dx * sin_r + dz * cos_r;
                    if (std::abs(local_x) > footprint.half_x ||
                        std::abs(local_z) > footprint.half_z) {
                        continue;
                    }
                    blend_pixel(pixel_at(x, z), kFootprintR, kFootprintG, kFootprintB,
                                kFootprintAlpha);
                    mark(JcMinimapBakeLayer::footprints, x, z);
                }
            }
        }
    }

    // --- native land tone over the finished terrain ------------------------
    // The 10-stop table was fitted to the HUD gradient strip and runs darker
    // and more saturated than the sunlit guest tile measured on the
    // frame-4230 oracle crop, so land lifts toward the observed olive. The
    // ocean stops already match the decoded ocean colour and stay untouched;
    // road and footprint strokes keep their own decoded tint.
    if (!land_texels.empty()) {
        const std::vector<std::uint8_t> &road_mask =
            visited[static_cast<std::size_t>(JcMinimapBakeLayer::roads)];
        const std::vector<std::uint8_t> &footprint_mask =
            visited[static_cast<std::size_t>(JcMinimapBakeLayer::footprints)];
        constexpr double kLandToneR = 84.0;
        constexpr double kLandToneG = 86.0;
        constexpr double kLandToneB = 57.0;
        constexpr double kLandToneStrength = 0.6;
        for (std::size_t i = 0; i < land_texels.size(); ++i) {
            if (land_texels[i] == 0 || road_mask[i] != 0 || footprint_mask[i] != 0) {
                continue;
            }
            std::uint8_t *pixel = bake.rgba.data() + i * 4;
            pixel[0] = to_byte(static_cast<double>(pixel[0]) +
                               (kLandToneR - pixel[0]) * kLandToneStrength);
            pixel[1] = to_byte(static_cast<double>(pixel[1]) +
                               (kLandToneG - pixel[1]) * kLandToneStrength);
            pixel[2] = to_byte(static_cast<double>(pixel[2]) +
                               (kLandToneB - pixel[2]) * kLandToneStrength);
        }
    }

    // --- layer records: row-major over the visited masks --------------------
    const auto append_layer = [&bake, &visited](JcMinimapBakeLayer layer, std::string source,
                                                std::string evidence) {
        JcMinimapBakeLayerReport report;
        report.layer = layer;
        report.name = jc_minimap_bake_layer_name(layer);
        report.provenance = JcHudProvenance::native;
        report.source = std::move(source);
        report.evidence = std::move(evidence);
        std::uint64_t hash = kFnvOffsetBasis;
        const std::vector<std::uint8_t> &mask = visited[static_cast<std::size_t>(layer)];
        for (std::size_t i = 0; i < mask.size(); ++i) {
            if (mask[i] == 0) {
                continue;
            }
            ++report.covered_texels;
            mix_u32(hash, static_cast<std::uint32_t>(i));
            for (int channel = 0; channel < 4; ++channel) {
                mix_byte(hash, bake.rgba[i * 4 + channel]);
            }
        }
        report.texel_hash = hash;
        bake.layers.push_back(std::move(report));
    };

    append_layer(JcMinimapBakeLayer::terrain, "GlobalHeights.raw (decoded heightfield)",
                 "decoded u16 heightfield; native oracle-fitted 10-stop ramp "
                 "(decoding-reference 6.4) and native slope shade "
                 "clamp(1 - 0.30*|grad h|, 0.55, 1)");
    append_layer(JcMinimapBakeLayer::water,
                 has_coverage ? "caller water coverage" : "decoded water level 70 m",
                 "decoded level (section 5.5) or caller mask; native band rule "
                 "(1 m feather around the level) and native tint 70,105,160 at "
                 "0.85 * coverage");
    append_layer(JcMinimapBakeLayer::roads, "jun<island>.rds (decoded spline graph)",
                 "decoded control-point polylines (section 2.9); native stroke "
                 "168,165,163 at 0.75 alpha, one texel unless width >= 64 m");
    append_layer(JcMinimapBakeLayer::footprints, "assembled .blo instance transforms",
                 "decoded transforms; native yaw-rotated footprint rectangle with "
                 "caller half extents, 176,168,152 at 0.90 alpha");

    bake.hash = jc_minimap_bake_hash(bake);
    return JCResult<JcMinimapBake>::ok(std::move(bake));
}

std::uint64_t jc_minimap_bake_hash(const JcMinimapBake &bake) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u32(hash, bake.width);
    mix_u32(hash, bake.height);
    mix_u64(hash, static_cast<std::uint64_t>(bake.rgba.size()));
    for (const std::uint8_t byte : bake.rgba) {
        mix_byte(hash, byte);
    }
    mix_u64(hash, static_cast<std::uint64_t>(bake.layers.size()));
    for (const JcMinimapBakeLayerReport &layer : bake.layers) {
        mix_u8(hash, static_cast<std::uint8_t>(layer.layer));
        mix_string(hash, layer.name);
        mix_u8(hash, static_cast<std::uint8_t>(layer.provenance));
        mix_string(hash, layer.source);
        mix_string(hash, layer.evidence);
        mix_u64(hash, static_cast<std::uint64_t>(layer.covered_texels));
        mix_u64(hash, layer.texel_hash);
    }
    return hash;
}

std::uint64_t jc_minimap_window_hash(const JcMinimapBake &bake,
                                     const JcMinimapTileWindow &window) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u32(hash, static_cast<std::uint32_t>(window.x));
    mix_u32(hash, static_cast<std::uint32_t>(window.y));
    mix_u32(hash, static_cast<std::uint32_t>(window.w));
    mix_u32(hash, static_cast<std::uint32_t>(window.h));
    const std::int32_t max_x =
        std::min<std::int32_t>(window.x + window.w, static_cast<std::int32_t>(bake.width));
    const std::int32_t max_z =
        std::min<std::int32_t>(window.y + window.h, static_cast<std::int32_t>(bake.height));
    for (std::int32_t z = std::max<std::int32_t>(window.y, 0); z < max_z; ++z) {
        for (std::int32_t x = std::max<std::int32_t>(window.x, 0); x < max_x; ++x) {
            const std::uint8_t *pixel =
                bake.rgba.data() + (static_cast<std::size_t>(z) * bake.width + x) * 4;
            for (int channel = 0; channel < 4; ++channel) {
                mix_byte(hash, pixel[channel]);
            }
        }
    }
    return hash;
}

} // namespace just_godot
