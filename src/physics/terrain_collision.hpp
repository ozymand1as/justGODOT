#pragma once

#include "assets/terrain_reader.hpp"
#include "core/jc_error.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Step 4 (docs/next-steps.md): terrain heightfield collision — the pure data
// layer that turns the decoded terrain height data into the byte-quantized,
// 2x-resampled heightfield JCPhysicsWorld::add_terrain_heightfield consumes
// (docs/handoff.md decision D1, docs/decoding-reference.md sections 5.1/7.7,
// docs/next-steps.md step 4).
//
// Resolution D1 (authoritative): terrain collision uses BYTE heights — the
// runtime collision/cache is byte (docs/decoding-reference.md section 5.1:
// "Runtime collision/cache is byte; the drawn/streamed overlay is u16"). The
// u16 DRAWN overlay is rendering (step 12) and is deliberately NOT built
// here; the byte grid below is the collision truth.
//
// Pipeline (each stage is a pure function of its inputs — no wall clock, no
// container-iteration order, no hidden state):
//
//  1. Analytic surface: the decoded u16 grid (row-major samples[z*width+x])
//     scaled to world heights under the source slot's scale model (the
//     Physics slot, default kDrawnU16 — rework M72), via
//     jc_terrain_scale_sample. Provenance: decoded (section 5.1).
//  2. Resample 2x to 32 m nodes: Jolt quads split the main diagonal while
//     the analytic surface splits the anti-diagonal, so the analytic surface
//     is resampled 2x to 32 m nodes (section 7.7/section 1007; 4x harmed
//     ragdoll settling and was rejected). The resample is bilinear midpoint
//     insertion (the decoded bilinear node rule of section 5.1 applied at
//     half-cell positions — the interpolation choice itself is labelled
//     native; the 2x/32 m requirement is decoded). Original grid nodes are
//     preserved bit-exactly; midpoints blend their neighbouring nodes.
//  3. Byte quantization (D1): every resampled node is quantized to the guest
//     byte height model (section 5.1): collision height = byte *
//     7.0000005 m with byte in [0, 255], quantization truncating
//     (floor(h / 7.0000005), clamped to the byte range). Height range/scale:
//     [0, 255 * 7.0000005 = 1785.0001 m] at 7.0000005 m per byte step.
//     Per-node error for in-range heights: [0, 7.0000005) m — the collision
//     surface is never higher than the analytic surface and never lower by
//     more than one byte step (a systematic downward bias of up to one step;
//     the decoded corroboration is the measured drawn-guest node delta
//     0-6.9727 m, mean 3.2576 m, section 5.1). The builder measures the
//     actual maximum error (JCTerrainCollisionHeightfield::
//     max_quantization_error) so callers can see the realized bound.
//     Provenance: decoded (section 5.1 guest byte cache/getter); the
//     truncation matches the guest's truncating quantization chain (guest
//     fallback truncation + u16 >> 8 truncation).
//  4. Scene placement: the terrain Jolt offset is `terrain.origin -
//     scene_origin` including `-scene_origin.y` (section 7.7/section 1007).
//     terrain.origin comes from the terrain data — the heightfield origin
//     {origin_x, 0, origin_z}, never guessed (D1 resolution; the decoded
//     origin is (-16384, -16384), section 5.1; heights are absolute, so the
//     data origin's y is 0). scene_origin is the caller's scene anchor
//     (JCTerrainCollisionBuildDesc::scene_origin, default {0,0,0} = the
//     scene uses absolute terrain-data coordinates — the labelled native
//     convention of this increment; the world assembler supplies the real
//     anchor when scenes gain their own origin). The Jolt body is placed at
//     the offset, so heightfield node (i, j) lands at scene position
//     offset + (i * node_spacing, height, j * node_spacing).
//     Provenance: the offset formula and the data-derived terrain origin are
//     decoded (section 1007, section 5.1); the zero default for
//     scene_origin is native.
//
// This module is pure C++: no Jolt, no Godot, no file I/O, no clock. The
// Jolt heightfield body itself is created by JCPhysicsWorld (the only
// translation unit that includes Jolt); this layer produces the exact byte
// grid, sample layout and placement the world consumes. Determinism:
// identical terrain data + identical build description -> bit-identical
// output (every float operation is a fixed, order-stable expression; the
// byte grid is integer data).
// ---------------------------------------------------------------------------

// The resample factor: the analytic surface (64 m cells in the decoded
// grid) is resampled 2x to 32 m nodes (section 7.7/section 1007; 4x was
// rejected by ragdoll evidence). Provenance: decoded.
inline constexpr std::uint32_t kJCTerrainCollisionResampleFactor = 2;

// The guest byte height scale in metres per byte step (section 5.1 guest
// getter 0x5235d0: byte * 7.0000005). Kept verbatim as its own named
// constant — never merged with the u16 model scales (section 5.1: "Keep
// them as separate configurations; do not merge constants"). Provenance:
// decoded.
inline constexpr float kJCTerrainCollisionByteScaleMeters = 7.0000005f;

// The byte grid extent: [0, 255] bytes -> [0, 255 * 7.0000005 = 1785.0001]
// metres, matching the decoded terrain height domain (the runtime shape
// extent Y is 1785 m, section 5.1). Provenance: decoded.
inline constexpr std::uint8_t kJCTerrainCollisionByteMax = 255;
inline constexpr float kJCTerrainCollisionByteRangeMeters =
    static_cast<float>(kJCTerrainCollisionByteMax) * kJCTerrainCollisionByteScaleMeters;

// The documented per-node byte-quantization error bound for in-range heights
// [0, kJCTerrainCollisionByteRangeMeters]: truncating quantization keeps the
// collision height within [0, 7.0000005) m below the analytic height (never
// above it). Heights outside the range clamp to the boundary byte, so the
// bound covers the decoded domain only; the builder's measured
// max_quantization_error reports the realized bound for any input.
// Provenance: decoded (section 5.1; corroboration: the measured drawn-guest
// node delta 0-6.9727 m, mean 3.2576 m).
inline constexpr float kJCTerrainCollisionByteErrorBoundMeters = kJCTerrainCollisionByteScaleMeters;

// One build description. Contracts:
// - scene_origin is the scene anchor the section 1007 offset is taken
//   against: jolt_offset = terrain.origin - scene_origin (component-wise,
//   including -scene_origin.y). Default {0,0,0} = the scene uses absolute
//   terrain-data coordinates (the labelled native convention of this
//   increment). Non-finite components are rejected.
// - slot selects the source slot whose scale model scales the decoded u16
//   grid into analytic world heights (default TerrainSourceSlot::Physics,
//   the collision subsystem slot; rework M72 defaults every slot to
//   kDrawnU16). The slot travels with the field's own selector; this desc
//   only picks which slot to read.
struct JCTerrainCollisionBuildDesc {
    std::array<float, 3> scene_origin{};
    TerrainSourceSlot slot = TerrainSourceSlot::Physics;
};

// The built collision heightfield: the byte grid (the collision truth, D1),
// its dequantized float form (what the Jolt body consumes), the node layout
// and the section 1007 placement. Row-major everywhere: node (i, j) is at
// index j * sample_count + i, node (i, j) sits at local position
// (i * node_spacing, height, j * node_spacing) and at scene position
// jolt_offset + local.
struct JCTerrainCollisionHeightfield {
    // The byte collision grid: byte[j * sample_count + i], section 5.1 byte
    // model (decoded). This is the runtime collision/cache resolution per
    // D1; the u16 drawn overlay is a separate rendering concern.
    std::vector<std::uint8_t> bytes;
    // The dequantized world heights in metres: bytes[i] *
    // kJCTerrainCollisionByteScaleMeters. Deterministic (integer * one
    // float constant); bit-identical for identical bytes.
    std::vector<float> samples;
    // Nodes per axis (square grid) and the node spacing in metres (the
    // source cell size / 2; 32 m for the decoded 64 m grid).
    std::uint32_t sample_count = 0;
    float node_spacing = 0.0f;
    // The terrain origin from the data: {origin_x, 0, origin_z} (section
    // 5.1; never guessed — D1 resolution).
    std::array<float, 3> terrain_origin{};
    // The scene anchor the offset was taken against (echoed from the desc).
    std::array<float, 3> scene_origin{};
    // The section 1007 Jolt offset: terrain_origin - scene_origin (including
    // -scene_origin.y). JCPhysicsWorld places the heightfield body here.
    std::array<float, 3> jolt_offset{};
    // The measured maximum |analytic - quantized| error over every node, in
    // metres (the realized bound; the documented in-range bound is
    // kJCTerrainCollisionByteErrorBoundMeters). Diagnostic + gate value.
    float max_quantization_error = 0.0f;
};

// The terrain origin derived from the terrain data: {origin_x, 0, origin_z}
// (section 5.1: the decoded heightfield origin is (-16384, -16384); heights
// are absolute so the data origin's y is 0). Pure; D1: from the data, never
// guessed. Provenance: decoded.
[[nodiscard]] inline std::array<float, 3>
jc_terrain_collision_terrain_origin(const TerrainHeightfield &field) noexcept {
    return {field.origin_x, 0.0f, field.origin_z};
}

// The section 1007 terrain Jolt offset: terrain.origin - scene_origin,
// component-wise, including -scene_origin.y (terrain.origin.y is 0 — the
// heightfield data carries absolute heights). Pure.
// Provenance: decoded (section 7.7/section 1007).
[[nodiscard]] inline std::array<float, 3>
jc_terrain_collision_jolt_offset(const std::array<float, 3> &terrain_origin,
                                 const std::array<float, 3> &scene_origin) noexcept {
    return {terrain_origin[0] - scene_origin[0], terrain_origin[1] - scene_origin[1],
            terrain_origin[2] - scene_origin[2]};
}

// Quantizes one world height to the guest byte model (section 5.1, D1):
// byte = floor(height / 7.0000005) clamped to [0, 255] — the guest's
// truncating quantization chain applied directly to a world height. Pure;
// deterministic. Non-finite input yields 0 (the floor branch is unreachable
// for NaN: the height must be > 0 to quantize). Provenance: decoded.
[[nodiscard]] inline std::uint8_t jc_terrain_collision_quantize_byte(float height) noexcept {
    if (!(height > 0.0f))
        return 0; // also catches negative heights and NaN
    const float byte_f = std::floor(height / kJCTerrainCollisionByteScaleMeters);
    if (byte_f >= static_cast<float>(kJCTerrainCollisionByteMax))
        return kJCTerrainCollisionByteMax;
    return static_cast<std::uint8_t>(byte_f);
}

// Dequantizes one byte to its world height in metres: byte * 7.0000005
// (section 5.1 guest getter). Pure; bit-identical for identical bytes.
// Provenance: decoded.
[[nodiscard]] inline float jc_terrain_collision_dequantize_byte(std::uint8_t byte) noexcept {
    return static_cast<float>(byte) * kJCTerrainCollisionByteScaleMeters;
}

// The analytic world heights of a decoded field: every u16 sample scaled
// under `slot`'s scale model (jc_terrain_scale_sample), row-major
// [j * width + i], width = the perfect-square grid side (sqrt of the sample
// count). Pure.
// Inputs: field = a parsed heightfield; slot = the source slot whose model
// scales the grid.
// Outputs: JCResult with width*width heights in metres.
// Errors (malformed): samples empty or not a perfect square.
// Provenance: decoded (the grid and the scale models, section 5.1).
JCResult<std::vector<float>> jc_terrain_collision_analytic_heights(const TerrainHeightfield &field,
                                                                   TerrainSourceSlot slot);

// Resamples a square analytic height grid 2x (bilinear midpoint insertion,
// the decoded bilinear node rule of section 5.1 at half-cell positions):
// the output has (2*count-1)^2 nodes at half the source spacing, so the
// decoded 64 m analytic grid becomes 32 m collision nodes (section 7.7/
// section 1007; 4x rejected). Node (a, b) of the output maps to source
// coordinate (a/2, b/2):
// - a and b both even: the source node is copied bit-exactly (the analytic
//   surface's own nodes survive the resample unchanged);
// - exactly one odd: the average of the two neighbours on that axis;
// - both odd: the average of the four surrounding nodes, summed in the fixed
//   order ((h00 + h10) + h01) + h11, times 0.25 (deterministic float form).
// Pure; no allocation beyond the output. Determinism: identical inputs ->
// bit-identical output.
// Inputs: src = count*count source heights (row-major); count = the source
// grid side.
// Outputs: the (2*count-1)^2 resampled heights, or an empty vector for
// invalid input (count < 2 or src.size() != count*count).
// Provenance: the 2x/32 m requirement is decoded (section 7.7/section
// 1007); the bilinear midpoint insertion is native (labelled; the decoded
// bilinear four-node rule of section 5.1 governs the blend).
std::vector<float> jc_terrain_collision_resample_2x(std::span<const float> src,
                                                    std::uint32_t count);

// Builds the byte-quantized, 2x-resampled terrain collision heightfield
// (the full pipeline above: analytic heights -> 2x resample -> byte
// quantization -> section 1007 placement). Pure; deterministic; no
// allocation surprises: every output vector is sized from the validated
// inputs.
// Inputs: field = a parsed heightfield (any perfect-square grid >= 2x2; the
// decoded grid is 512x512 at 64 m cells -> 1023x1023 nodes at 32 m);
// desc = the build description (scene anchor + source slot).
// Outputs: JCResult with the byte grid, the dequantized samples, the node
// layout, the data-derived terrain origin, the section 1007 jolt offset and
// the measured max quantization error.
// Errors (invalid_argument): non-finite scene_origin, non-finite or
// non-positive cell_size, non-finite origins. (malformed): samples empty or
// not a perfect square.
// Provenance: decoded (sections 5.1/7.7/1007 + D1); see the module header
// for the per-stage labels.
JCResult<JCTerrainCollisionHeightfield>
jc_terrain_collision_build(const TerrainHeightfield &field,
                           const JCTerrainCollisionBuildDesc &desc);

} // namespace just_godot
