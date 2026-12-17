// Step 4 (docs/next-steps.md): terrain heightfield collision — the pure data
// layer. See src/physics/terrain_collision.hpp for the full contract, the D1
// byte-resolution decision and the per-stage provenance labels. No Jolt, no
// Godot, no clock here: the Jolt body is created by JCPhysicsWorld.

#include "physics/terrain_collision.hpp"

#include <cmath>
#include <utility>

namespace just_godot {
namespace {

JCError make_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "jc_terrain_collision";
    error.offset = 0; // no byte stream: validation failures carry no offset
    error.reason = std::move(reason);
    return error;
}

// The perfect-square grid side of a sample count, or 0 when the count is not
// a perfect square (deterministic integer sqrt; the decoded grid is 512).
std::uint32_t square_grid_side(std::size_t sample_count) noexcept {
    if (sample_count == 0)
        return 0;
    const std::uint32_t guess =
        static_cast<std::uint32_t>(std::sqrt(static_cast<double>(sample_count)));
    // Correct the rounding both ways (sqrt is exact for the sizes involved;
    // the correction keeps the check exact regardless).
    for (std::uint32_t candidate = guess; candidate > 0; --candidate) {
        const std::uint64_t squared = static_cast<std::uint64_t>(candidate) * candidate;
        if (squared == sample_count)
            return candidate;
        if (squared < sample_count)
            break;
    }
    return 0;
}

} // namespace

JCResult<std::vector<float>> jc_terrain_collision_analytic_heights(const TerrainHeightfield &field,
                                                                   TerrainSourceSlot slot) {
    const std::uint32_t width = square_grid_side(field.samples.size());
    if (width == 0)
        return JCResult<std::vector<float>>::err(make_error(
            JCErrorCode::malformed, "terrain samples are empty or not a perfect square"));

    const TerrainHeightModel model = field.sources.model(slot);
    std::vector<float> heights;
    heights.reserve(field.samples.size());
    for (const std::uint16_t sample : field.samples)
        heights.push_back(jc_terrain_scale_sample(sample, model));
    return JCResult<std::vector<float>>::ok(std::move(heights));
}

std::vector<float> jc_terrain_collision_resample_2x(std::span<const float> src,
                                                    std::uint32_t count) {
    if (count < 2 || src.size() != static_cast<std::size_t>(count) * count)
        return {};

    const std::uint32_t out_count = 2 * count - 1;
    std::vector<float> out;
    out.resize(static_cast<std::size_t>(out_count) * out_count);

    for (std::uint32_t b = 0; b < out_count; ++b) {
        for (std::uint32_t a = 0; a < out_count; ++a) {
            const std::uint32_t i0 = a / 2;
            const std::uint32_t j0 = b / 2;
            const bool odd_x = (a & 1u) != 0;
            const bool odd_z = (b & 1u) != 0;
            const std::size_t dst = static_cast<std::size_t>(b) * out_count + a;

            if (!odd_x && !odd_z) {
                // Original grid node: copied bit-exactly.
                out[dst] = src[static_cast<std::size_t>(j0) * count + i0];
                continue;
            }
            if (!odd_z) {
                // X midpoint: the average of the two x-neighbours.
                out[dst] = (src[static_cast<std::size_t>(j0) * count + i0] +
                            src[static_cast<std::size_t>(j0) * count + i0 + 1]) *
                           0.5f;
                continue;
            }
            if (!odd_x) {
                // Z midpoint: the average of the two z-neighbours.
                out[dst] = (src[static_cast<std::size_t>(j0) * count + i0] +
                            src[static_cast<std::size_t>(j0 + 1) * count + i0]) *
                           0.5f;
                continue;
            }
            // Cell midpoint: the average of the four surrounding nodes in
            // the fixed order ((h00 + h10) + h01) + h11, times 0.25.
            const float h00 = src[static_cast<std::size_t>(j0) * count + i0];
            const float h10 = src[static_cast<std::size_t>(j0) * count + i0 + 1];
            const float h01 = src[static_cast<std::size_t>(j0 + 1) * count + i0];
            const float h11 = src[static_cast<std::size_t>(j0 + 1) * count + i0 + 1];
            out[dst] = (((h00 + h10) + h01) + h11) * 0.25f;
        }
    }
    return out;
}

JCResult<JCTerrainCollisionHeightfield>
jc_terrain_collision_build(const TerrainHeightfield &field,
                           const JCTerrainCollisionBuildDesc &desc) {
    for (float component : desc.scene_origin) {
        if (!std::isfinite(component))
            return JCResult<JCTerrainCollisionHeightfield>::err(make_error(
                JCErrorCode::invalid_argument, "scene_origin has a non-finite component"));
    }
    if (!std::isfinite(field.cell_size) || !(field.cell_size > 0.0f))
        return JCResult<JCTerrainCollisionHeightfield>::err(
            make_error(JCErrorCode::invalid_argument, "terrain cell_size must be finite and > 0"));
    if (!std::isfinite(field.origin_x) || !std::isfinite(field.origin_z))
        return JCResult<JCTerrainCollisionHeightfield>::err(
            make_error(JCErrorCode::invalid_argument, "terrain origin has a non-finite component"));

    // Stage 1: the analytic surface (the decoded grid under the slot's model).
    JCResult<std::vector<float>> analytic = jc_terrain_collision_analytic_heights(field, desc.slot);
    if (!analytic)
        return JCResult<JCTerrainCollisionHeightfield>::err(std::move(analytic.error()));

    const std::uint32_t width = square_grid_side(field.samples.size());
    if (width < 2)
        return JCResult<JCTerrainCollisionHeightfield>::err(
            make_error(JCErrorCode::malformed, "terrain grid must have at least 2x2 samples"));

    // Stage 2: the 2x resample to 32 m nodes (section 7.7/section 1007).
    std::vector<float> resampled = jc_terrain_collision_resample_2x(analytic.value(), width);
    const std::uint32_t sample_count = 2 * width - 1;

    // Stage 3: byte quantization (D1, section 5.1) + the measured error.
    const std::size_t node_count = static_cast<std::size_t>(sample_count) * sample_count;
    JCTerrainCollisionHeightfield built;
    built.bytes.resize(node_count);
    built.samples.resize(node_count);
    built.sample_count = sample_count;
    built.node_spacing = field.cell_size / static_cast<float>(kJCTerrainCollisionResampleFactor);
    built.max_quantization_error = 0.0f;

    float worst = 0.0f;
    for (std::size_t i = 0; i < node_count; ++i) {
        const std::uint8_t byte = jc_terrain_collision_quantize_byte(resampled[i]);
        built.bytes[i] = byte;
        const float height = jc_terrain_collision_dequantize_byte(byte);
        built.samples[i] = height;
        const float error = std::fabs(resampled[i] - height);
        if (error > worst)
            worst = error;
    }
    built.max_quantization_error = worst;

    // Stage 4: the section 1007 placement (terrain origin from the data,
    // never guessed; the offset includes -scene_origin.y).
    built.terrain_origin = jc_terrain_collision_terrain_origin(field);
    built.scene_origin = desc.scene_origin;
    built.jolt_offset = jc_terrain_collision_jolt_offset(built.terrain_origin, desc.scene_origin);

    return JCResult<JCTerrainCollisionHeightfield>::ok(std::move(built));
}

} // namespace just_godot
