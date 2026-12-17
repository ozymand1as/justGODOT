// Step 4 terrain heightfield collision tests (docs/next-steps.md step 4;
// docs/handoff.md decision D1; docs/decoding-reference.md sections 5.1/7.7/
// 1007): headless bit-exact gates over the pure byte/resample/placement
// layer (jc_terrain_collision) and the Jolt heightfield body
// (JCPhysicsWorld::add_terrain_heightfield). Synthetic height data only —
// no original assets, no Godot, no wall clock; the shipped-payload gate at
// the bottom is opt-in via JC_GAME_ROOT and skips itself in CI.
//
// Gates:
// - the byte quantization (D1: runtime collision/cache is byte, section
//   5.1) truncates into the documented range/scale and its per-node error
//   stays inside the documented bound;
// - the 2x resample to 32 m nodes (section 7.7/section 1007) preserves the
//   analytic nodes bit-exactly and blends midpoints deterministically;
// - the build is bit-exact across identical inputs (recreate -> identical
//   bytes, samples, offset and measured error);
// - the section 1007 offset `terrain.origin - scene_origin` (including
//   `-scene_origin.y`) places the surface correctly, with the terrain
//   origin taken from the terrain data, never guessed;
// - a capsule resting on the byte-quantized heightfield stays grounded at
//   the expected quantized height and never passes through the terrain;
// - terrain collision is bit-exact across world recreation and creation
//   order (same stable ordinals), with a canonical FNV-1a state hash;
// - the step 4 water-proxy exclusion still holds with terrain present.

#include "archive/archive_reader.hpp"
#include "physics/jc_physics_world.hpp"
#include "physics/terrain_collision.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// Stable ordinals from docs/decoding-reference.md section 7.9: terrain is
// the single 0x100000 slot; the test capsule/props use the dynamic prop
// range (0x150000 + index) like the physics-world tests.
constexpr std::uint32_t kOrdinalTerrain = 0x100000;
constexpr std::uint32_t kOrdinalProp = 0x150000;
constexpr std::uint32_t kOrdinalProp2 = 0x150001;

// 600 ticks = 5 s at the fixed 1/120 s dt: long enough to drop, contact and
// settle on the heightfield under the documented -22 m/s^2 gravity.
constexpr int kStepCount = 600;

// Builds a synthetic TerrainHeightfield from row-major u16 samples (the
// struct is size-agnostic; the reader's 512x512 is just the decoded case).
TerrainHeightfield make_field(std::uint32_t width, float cell_size, float origin_x, float origin_z,
                              const std::vector<std::uint16_t> &samples) {
    // The synthetic grids are square; the width parameter verifies it.
    REQUIRE(samples.size() == static_cast<std::size_t>(width) * width);
    TerrainHeightfield field;
    field.samples = samples;
    field.cell_size = cell_size;
    field.origin_x = origin_x;
    field.origin_z = origin_z;
    return field;
}

// A flat field: every sample scales to exactly `world_height` metres under
// kDrawnU16 (the u16 round-trip of jc_terrain_guest_fallback_quantize is
// exact for the heights used here).
TerrainHeightfield make_flat_field(std::uint32_t width, float world_height) {
    std::vector<std::uint16_t> samples(static_cast<std::size_t>(width) * width);
    const std::uint16_t u16 = jc_terrain_guest_fallback_quantize(world_height);
    for (std::uint16_t &sample : samples)
        sample = u16;
    // 64 m cells (the decoded analytic spacing) and an origin that puts
    // node (3,3) of a 4-wide grid at world (0, 0).
    return make_field(width, 64.0f, -96.0f, -96.0f, samples);
}

// A gentle ramp field: world height 10 + 0.5*(x+z) metres per grid node.
TerrainHeightfield make_ramp_field(std::uint32_t width) {
    std::vector<std::uint16_t> samples(static_cast<std::size_t>(width) * width);
    for (std::uint32_t z = 0; z < width; ++z) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const float world = 10.0f + 0.5f * static_cast<float>(x + z);
            samples[static_cast<std::size_t>(z) * width + x] =
                jc_terrain_guest_fallback_quantize(world);
        }
    }
    return make_field(width, 64.0f, -96.0f, -96.0f, samples);
}

// One capsule description resting on the terrain (player-like proportions:
// total height 1.8 m = 2*(0.5 + 0.4)).
JCPhysicsBodyDesc make_capsule(float x, float y, float z, float radius = 0.4f,
                               float half_height = 0.5f, std::uint32_t ordinal = kOrdinalProp,
                               bool water_proxy = false) {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::capsule;
    desc.motion = JCPhysicsMotionKind::dynamic;
    desc.capsule_radius = radius;
    desc.capsule_half_height = half_height;
    desc.position = {x, y, z};
    desc.mass = 80.0f;
    desc.stable_ordinal = ordinal;
    desc.water_proxy = water_proxy;
    return desc;
}

JCResult<std::uint32_t> add_terrain(JCPhysicsWorld &world,
                                    const JCTerrainCollisionHeightfield &hf) {
    JCPhysicsTerrainDesc desc;
    desc.samples = hf.samples;
    desc.sample_count = hf.sample_count;
    desc.node_spacing = hf.node_spacing;
    desc.position = hf.jolt_offset;
    desc.stable_ordinal = kOrdinalTerrain;
    return world.add_terrain_heightfield(desc);
}

std::vector<JCPhysicsBodyTransform> snapshot(const JCPhysicsWorld &world) {
    std::vector<JCPhysicsBodyTransform> out;
    for (std::size_t i = 0; i < world.body_count(); ++i) {
        JCResult<JCPhysicsBodyTransform> result =
            world.get_transform(static_cast<std::uint32_t>(i));
        REQUIRE(result.has_value());
        out.push_back(result.value());
    }
    return out;
}

// Bit-exact comparison over the raw transform bytes (the physics-world
// tests' gate style: exact memcmp, never a tolerance).
bool transforms_bit_equal(const JCPhysicsBodyTransform &a, const JCPhysicsBodyTransform &b) {
    return std::memcmp(&a, &b, sizeof(a)) == 0;
}

// Canonical FNV-1a 64 hash over the snapshot bytes in handle order (plan
// section 9.3's diagnosable canonical state hash, stage 1 scope).
std::uint64_t hash_snapshots(const std::vector<JCPhysicsBodyTransform> &snaps) {
    std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a 64 offset basis
    for (const JCPhysicsBodyTransform &t : snaps) {
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(&t);
        for (std::size_t i = 0; i < sizeof(t); ++i) {
            hash ^= bytes[i];
            hash *= 0x100000001b3ull; // FNV-1a 64 prime
        }
    }
    return hash;
}

} // namespace

// --- The byte quantization (D1, section 5.1) --------------------------------

TEST_CASE("byte quantization truncates inside the documented range/scale") {
    // The documented range/scale: [0, 255 * 7.0000005 = 1785.0001] m at
    // 7.0000005 m per byte step (section 5.1 guest byte getter).
    REQUIRE(kJCTerrainCollisionByteScaleMeters == 7.0000005f);
    REQUIRE(kJCTerrainCollisionByteRangeMeters == 255.0f * 7.0000005f);
    REQUIRE(kJCTerrainCollisionByteErrorBoundMeters == kJCTerrainCollisionByteScaleMeters);

    // Truncation (the guest's truncating chain): floor(h / scale), clamped.
    REQUIRE(jc_terrain_collision_quantize_byte(0.0f) == 0);
    REQUIRE(jc_terrain_collision_quantize_byte(6.9999f) == 0);
    REQUIRE(jc_terrain_collision_quantize_byte(7.0000005f) == 1);
    REQUIRE(jc_terrain_collision_quantize_byte(13.9f) == 1);
    REQUIRE(jc_terrain_collision_quantize_byte(14.0f) == 1); // 14/7.0000005 < 2
    REQUIRE(jc_terrain_collision_quantize_byte(kJCTerrainCollisionByteRangeMeters) == 255);
    // Clamping outside the range: below 0 and above the range.
    REQUIRE(jc_terrain_collision_quantize_byte(-5.0f) == 0);
    REQUIRE(jc_terrain_collision_quantize_byte(2000.0f) == 255);
    REQUIRE(jc_terrain_collision_quantize_byte(std::numeric_limits<float>::infinity()) == 255);
    REQUIRE(jc_terrain_collision_quantize_byte(std::numeric_limits<float>::quiet_NaN()) == 0);

    // Dequantization is the byte * scale product (bit-identical per byte).
    REQUIRE(jc_terrain_collision_dequantize_byte(0) == 0.0f);
    REQUIRE(jc_terrain_collision_dequantize_byte(255) == 255.0f * 7.0000005f);
}

TEST_CASE("byte quantization error is bounded by one byte step in range") {
    // The documented bound (D1/section 5.1): for in-range heights the
    // collision height never exceeds the analytic height and never falls
    // more than one byte step (7.0000005 m) below it. The decoded
    // corroboration is the measured drawn-guest node delta 0-6.9727 m.
    for (float h = 0.0f; h <= kJCTerrainCollisionByteRangeMeters; h += 0.0137f) {
        const float quantized =
            jc_terrain_collision_dequantize_byte(jc_terrain_collision_quantize_byte(h));
        REQUIRE(quantized <= h + 1e-4f); // never above the analytic height
        REQUIRE(h - quantized <= kJCTerrainCollisionByteErrorBoundMeters + 1e-4f);
        REQUIRE(h - quantized >= -1e-4f);
    }
}

// --- The 2x resample to 32 m nodes (section 7.7/section 1007) --------------

TEST_CASE("resample 2x preserves analytic nodes and blends midpoints") {
    const std::vector<float> src = {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f, 9.0f};
    const std::vector<float> out = jc_terrain_collision_resample_2x(src, 3);
    REQUIRE(out.size() == 25); // (2*3-1)^2 = 5x5 nodes at 32 m

    // Original nodes survive bit-exactly (a, b both even).
    REQUIRE(out[0 * 5 + 0] == 1.0f);
    REQUIRE(out[0 * 5 + 2] == 2.0f);
    REQUIRE(out[0 * 5 + 4] == 3.0f);
    REQUIRE(out[2 * 5 + 0] == 4.0f);
    REQUIRE(out[2 * 5 + 2] == 5.0f);
    REQUIRE(out[4 * 5 + 4] == 9.0f);

    // Edge midpoints: the average of the two neighbours on that axis.
    REQUIRE(out[0 * 5 + 1] == 1.5f);
    REQUIRE(out[1 * 5 + 0] == 2.5f);
    REQUIRE(out[3 * 5 + 4] == 7.5f);

    // Cell midpoints: the average of the four surrounding nodes.
    REQUIRE(out[1 * 5 + 1] == 3.0f); // (1+2+4+5)/4
    REQUIRE(out[1 * 5 + 3] == 4.0f); // (2+3+5+6)/4
    REQUIRE(out[3 * 5 + 1] == 6.0f); // (4+5+7+8)/4
    REQUIRE(out[3 * 5 + 3] == 7.0f); // (5+6+8+9)/4

    // Invalid inputs yield the empty vector (count < 2, size mismatch).
    REQUIRE(jc_terrain_collision_resample_2x(src, 1).empty());
    REQUIRE(jc_terrain_collision_resample_2x(src, 4).empty());
    REQUIRE(jc_terrain_collision_resample_2x({}, 0).empty());
}

TEST_CASE("resample 2x is bit-exact across identical inputs") {
    const TerrainHeightfield field = make_ramp_field(8);
    std::vector<float> analytic;
    {
        auto result = jc_terrain_collision_analytic_heights(field, TerrainSourceSlot::Physics);
        REQUIRE(result.has_value());
        analytic = result.value();
    }
    const std::vector<float> a = jc_terrain_collision_resample_2x(analytic, 8);
    const std::vector<float> b = jc_terrain_collision_resample_2x(analytic, 8);
    REQUIRE(a.size() == b.size());
    REQUIRE(std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

// --- The analytic surface (section 5.1 scale models) -------------------------

TEST_CASE("analytic heights scale the decoded grid under the slot model") {
    std::vector<std::uint16_t> samples = {0, 65535, 2570, 2570};
    const TerrainHeightfield field = make_field(2, 64.0f, 0.0f, 0.0f, samples);
    auto result = jc_terrain_collision_analytic_heights(field, TerrainSourceSlot::Physics);
    REQUIRE(result.has_value());
    // kDrawnU16 (the M72 default): sample * 1785/65535.
    REQUIRE(result.value()[0] == 0.0f);
    REQUIRE(result.value()[1] == 1785.0f);
    REQUIRE(result.value()[2] == 70.0f);

    // Malformed grids are rejected, never coerced (built directly: the
    // make_field helper verifies the square-grid contract itself).
    {
        TerrainHeightfield empty_field;
        REQUIRE(!jc_terrain_collision_analytic_heights(empty_field, TerrainSourceSlot::Physics));
        TerrainHeightfield non_square;
        non_square.samples = std::vector<std::uint16_t>(5, 0);
        REQUIRE(!jc_terrain_collision_analytic_heights(non_square, TerrainSourceSlot::Physics));
    }
}

// --- The build (byte grid + placement, D1/section 1007) ----------------------

TEST_CASE("build quantizes to the byte grid and measures the bounded error") {
    const TerrainHeightfield field = make_ramp_field(8); // 8x8 @ 64 m -> 15x15 @ 32 m
    JCTerrainCollisionBuildDesc desc;
    desc.scene_origin = {10.0f, 20.0f, 30.0f};
    auto result = jc_terrain_collision_build(field, desc);
    REQUIRE(result.has_value());
    const JCTerrainCollisionHeightfield &hf = result.value();

    REQUIRE(hf.sample_count == 15); // 2*8-1 nodes per axis
    REQUIRE(hf.node_spacing == 32.0f);
    REQUIRE(hf.bytes.size() == 225);
    REQUIRE(hf.samples.size() == 225);

    // The float samples are exactly the byte dequantization products.
    for (std::size_t i = 0; i < hf.samples.size(); ++i)
        REQUIRE(hf.samples[i] == jc_terrain_collision_dequantize_byte(hf.bytes[i]));

    // The measured error stays inside the documented byte bound.
    REQUIRE(hf.max_quantization_error <= kJCTerrainCollisionByteErrorBoundMeters + 1e-3f);

    // Section 1007 placement: terrain origin from the data (never guessed),
    // offset = terrain.origin - scene_origin including -scene_origin.y.
    REQUIRE(hf.terrain_origin == std::array<float, 3>{field.origin_x, 0.0f, field.origin_z});
    REQUIRE(hf.jolt_offset ==
            std::array<float, 3>{field.origin_x - 10.0f, -20.0f, field.origin_z - 30.0f});
}

TEST_CASE("build is bit-exact across identical inputs") {
    const TerrainHeightfield field = make_ramp_field(8);
    JCTerrainCollisionBuildDesc desc;
    auto a = jc_terrain_collision_build(field, desc);
    auto b = jc_terrain_collision_build(field, desc);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    REQUIRE(std::memcmp(a.value().bytes.data(), b.value().bytes.data(), a.value().bytes.size()) ==
            0);
    REQUIRE(std::memcmp(a.value().samples.data(), b.value().samples.data(),
                        a.value().samples.size() * sizeof(float)) == 0);
    REQUIRE(std::memcmp(&a.value().jolt_offset, &b.value().jolt_offset,
                        sizeof(a.value().jolt_offset)) == 0);
    REQUIRE(a.value().max_quantization_error == b.value().max_quantization_error);
}

TEST_CASE("build rejects invalid inputs") {
    JCTerrainCollisionBuildDesc desc;

    // Non-finite scene_origin.
    desc.scene_origin = {0.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f};
    REQUIRE(!jc_terrain_collision_build(make_flat_field(4, 70.0f), desc));
    desc.scene_origin = {0.0f, 0.0f, 0.0f};

    // Non-positive / non-finite cell size.
    {
        TerrainHeightfield bad = make_flat_field(4, 70.0f);
        bad.cell_size = 0.0f;
        REQUIRE(!jc_terrain_collision_build(bad, desc));
        bad.cell_size = -64.0f;
        REQUIRE(!jc_terrain_collision_build(bad, desc));
    }

    // Non-finite origin.
    {
        TerrainHeightfield bad = make_flat_field(4, 70.0f);
        bad.origin_x = std::numeric_limits<float>::infinity();
        REQUIRE(!jc_terrain_collision_build(bad, desc));
    }

    // Grid smaller than 2x2 / non-square samples (built directly: the
    // make_field helper verifies the square-grid contract itself).
    {
        TerrainHeightfield one_sample;
        one_sample.samples = std::vector<std::uint16_t>(1, 0);
        one_sample.cell_size = 64.0f;
        REQUIRE(!jc_terrain_collision_build(one_sample, desc));
        TerrainHeightfield non_square;
        non_square.samples = std::vector<std::uint16_t>(5, 0);
        non_square.cell_size = 64.0f;
        REQUIRE(!jc_terrain_collision_build(non_square, desc));
    }
}

// --- The Jolt heightfield body (world integration) ---------------------------

TEST_CASE("capsule rests on the byte-quantized heightfield at the expected height") {
    // Flat terrain: every analytic node is exactly 70.0 m; the byte
    // quantization truncates it to floor(70/7.0000005) = 9 bytes =
    // 63.0000045 m — the documented up-to-one-step downward bias (D1).
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    auto built = jc_terrain_collision_build(field, {});
    REQUIRE(built.has_value());
    const float surface = jc_terrain_collision_dequantize_byte(built.value().bytes[0]);
    REQUIRE(surface == 9.0f * 7.0000005f); // 63.0000045 m
    REQUIRE(std::fabs(70.0f - surface) <= kJCTerrainCollisionByteErrorBoundMeters + 1e-4f);

    JCPhysicsWorld world;
    auto terrain = add_terrain(world, built.value());
    REQUIRE(terrain.has_value());
    auto capsule =
        world.add_body(make_capsule(0.0f, 80.0f, 0.0f)); // node (3,3) sits at world (0, 0)
    REQUIRE(capsule.has_value());

    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    // Resting center of mass = surface + capsule half height + radius.
    const float expected = surface + 0.5f + 0.4f;
    JCResult<JCPhysicsBodyTransform> transform = world.get_transform(capsule.value());
    REQUIRE(transform.has_value());
    // Tolerance: Jolt's labelled 16-bit substrate compression (<= ~0.03 m
    // over the decoded domain; zero on a flat field) + solver settling.
    REQUIRE(transform.value().position[1] >= expected - 0.1f);
    REQUIRE(transform.value().position[1] <= expected + 0.5f);
    // The capsule never passes through the terrain.
    REQUIRE(transform.value().position[1] > surface);
}

TEST_CASE("fast body does not pass through the terrain") {
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    auto built = jc_terrain_collision_build(field, {});
    REQUIRE(built.has_value());
    const float surface = jc_terrain_collision_dequantize_byte(built.value().bytes[0]);

    JCPhysicsWorld world;
    REQUIRE(add_terrain(world, built.value()).has_value());
    // A sphere dropped at -40 m/s (0.33 m per fixed step, sphere radius
    // 0.5 m: no tunnelling through the heightfield quads).
    JCPhysicsBodyDesc sphere;
    sphere.shape = JCPhysicsShapeKind::sphere;
    sphere.motion = JCPhysicsMotionKind::dynamic;
    sphere.sphere_radius = 0.5f;
    sphere.position = {10.0f, surface + 30.0f, 10.0f};
    sphere.linear_velocity = {0.0f, -40.0f, 0.0f};
    sphere.mass = 2.0f;
    sphere.stable_ordinal = kOrdinalProp2;
    REQUIRE(world.add_body(sphere).has_value());

    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    JCResult<JCPhysicsBodyTransform> transform = world.get_transform(1);
    REQUIRE(transform.has_value());
    // Rests on the surface (sphere center = surface + radius) and never
    // ends up below it.
    REQUIRE(transform.value().position[1] >= surface + 0.5f - 0.1f);
    REQUIRE(transform.value().position[1] <= surface + 0.5f + 0.5f);
}

TEST_CASE("terrain collision is bit-exact across recreation and creation order") {
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    auto built = jc_terrain_collision_build(field, {});
    REQUIRE(built.has_value());

    // World A: terrain first, then the capsule. World B: capsule first,
    // then the terrain — same stable ordinals (the recreation/permutation
    // property of the stable-ordering patch, section 7.9).
    JCPhysicsWorld world_a;
    REQUIRE(add_terrain(world_a, built.value()).has_value());
    REQUIRE(
        world_a.add_body(make_capsule(0.0f, 80.0f, 0.0f, 0.4f, 0.5f, kOrdinalProp)).has_value());

    JCPhysicsWorld world_b;
    REQUIRE(
        world_b.add_body(make_capsule(0.0f, 80.0f, 0.0f, 0.4f, 0.5f, kOrdinalProp)).has_value());
    REQUIRE(add_terrain(world_b, built.value()).has_value());

    for (int i = 0; i < kStepCount; ++i) {
        REQUIRE(world_a.step());
        REQUIRE(world_b.step());
    }

    // Keyed by ordinal so the creation-order swap cancels out.
    const std::vector<JCPhysicsBodyTransform> snaps_a = snapshot(world_a);
    const std::vector<JCPhysicsBodyTransform> snaps_b = snapshot(world_b);
    REQUIRE(snaps_a.size() == 2);
    REQUIRE(snaps_b.size() == 2);
    // Handles: A = [terrain, capsule], B = [capsule, terrain].
    REQUIRE(transforms_bit_equal(snaps_a[0], snaps_b[1]));
    REQUIRE(transforms_bit_equal(snaps_a[1], snaps_b[0]));

    // The canonical state hash matches across the two recreations.
    std::vector<JCPhysicsBodyTransform> ordered_a = {snaps_a[0], snaps_a[1]};
    std::vector<JCPhysicsBodyTransform> ordered_b = {snaps_b[1], snaps_b[0]};
    REQUIRE(hash_snapshots(ordered_a) == hash_snapshots(ordered_b));
}

TEST_CASE("scene_origin shifts the collision surface by the section 1007 offset") {
    // scene_origin = (0, 50, 0): the offset's y term is -scene_origin.y =
    // -50, so the whole surface sits 50 m lower in scene space.
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    JCTerrainCollisionBuildDesc desc;
    desc.scene_origin = {0.0f, 50.0f, 0.0f};
    auto built = jc_terrain_collision_build(field, desc);
    REQUIRE(built.has_value());
    REQUIRE(built.value().jolt_offset ==
            std::array<float, 3>{field.origin_x, -50.0f, field.origin_z});

    JCPhysicsWorld world;
    REQUIRE(add_terrain(world, built.value()).has_value());
    REQUIRE(world.add_body(make_capsule(0.0f, 30.0f, 0.0f)).has_value());
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    const float surface = 9.0f * 7.0000005f - 50.0f; // byte surface, shifted by -scene_origin.y
    const float expected = surface + 0.5f + 0.4f;
    JCResult<JCPhysicsBodyTransform> transform = world.get_transform(1);
    REQUIRE(transform.has_value());
    REQUIRE(transform.value().position[1] >= expected - 0.1f);
    REQUIRE(transform.value().position[1] <= expected + 0.5f);
}

TEST_CASE("water proxy stays excluded from terrain collision") {
    // Step 4 invariant (JcWaterAwarePairFilter): a water-proxy body never
    // collides with anything — including the new terrain heightfield — so
    // it keeps falling through the ground while a normal body rests on it.
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    auto built = jc_terrain_collision_build(field, {});
    REQUIRE(built.has_value());
    const float surface = jc_terrain_collision_dequantize_byte(built.value().bytes[0]);

    JCPhysicsWorld world;
    REQUIRE(add_terrain(world, built.value()).has_value());
    REQUIRE(world.add_body(make_capsule(0.0f, 80.0f, 0.0f, 0.4f, 0.5f, kOrdinalProp)).has_value());
    REQUIRE(world
                .add_body(make_capsule(20.0f, 80.0f, 20.0f, 0.4f, 0.5f, kOrdinalProp2,
                                       /*water_proxy=*/true))
                .has_value());

    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());

    // The normal capsule rests on the terrain.
    JCResult<JCPhysicsBodyTransform> normal = world.get_transform(1);
    REQUIRE(normal.has_value());
    REQUIRE(normal.value().position[1] >= surface + 0.9f - 0.1f);

    // The water-proxy capsule never touched the terrain: after 5 s of free
    // fall under -22 m/s^2 it is far below the surface (no contact force).
    JCResult<JCPhysicsBodyTransform> water = world.get_transform(2);
    REQUIRE(water.has_value());
    REQUIRE(water.value().position[1] < surface - 100.0f);
}

TEST_CASE("terrain heightfield validation rejects invalid descriptions") {
    JCPhysicsWorld world;
    const std::vector<float> samples(9, 10.0f); // 3x3

    // Count/size mismatch.
    {
        JCPhysicsTerrainDesc desc;
        desc.samples = samples;
        desc.sample_count = 2; // expects 4 samples
        desc.node_spacing = 32.0f;
        REQUIRE(!world.add_terrain_heightfield(desc));
    }
    // Count below 2 / above the cap.
    {
        JCPhysicsTerrainDesc desc;
        desc.samples = samples;
        desc.sample_count = 1;
        desc.node_spacing = 32.0f;
        REQUIRE(!world.add_terrain_heightfield(desc));
        desc.sample_count = kJCPhysicsWorldMaxTerrainHeightfieldSamples + 1;
        REQUIRE(!world.add_terrain_heightfield(desc));
    }
    // Non-finite sample / spacing / position.
    {
        JCPhysicsTerrainDesc desc;
        std::vector<float> bad = samples;
        bad[4] = std::numeric_limits<float>::quiet_NaN();
        desc.samples = bad;
        desc.sample_count = 3;
        desc.node_spacing = 32.0f;
        REQUIRE(!world.add_terrain_heightfield(desc));

        desc.samples = samples;
        desc.node_spacing = 0.0f;
        REQUIRE(!world.add_terrain_heightfield(desc));
        desc.node_spacing = 32.0f;
        desc.position = {std::numeric_limits<float>::infinity(), 0.0f, 0.0f};
        REQUIRE(!world.add_terrain_heightfield(desc));
    }
    // A valid 3x3 heightfield is accepted (handle 0).
    {
        JCPhysicsTerrainDesc desc;
        desc.samples = samples;
        desc.sample_count = 3;
        desc.node_spacing = 32.0f;
        desc.position = {0.0f, 0.0f, 0.0f};
        desc.stable_ordinal = kOrdinalTerrain;
        auto result = world.add_terrain_heightfield(desc);
        REQUIRE(result.has_value());
        REQUIRE(result.value() == 0);
        REQUIRE(world.body_count() == 1);
    }
}

// --- Optional corpus gate (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE(
    "corpus: shipped GlobalHeights builds a bit-exact byte heightfield when JC_GAME_ROOT is set",
    "[terrain][corpus]") {
    // Opt-in full-corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab"))
        dir /= "Archives";
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    const auto record = reader.value().find_record(kTerrainGlobalHeightsRecordId);
    REQUIRE(record.has_value());
    auto payload = reader.value().read_payload(*record);
    REQUIRE(payload);
    REQUIRE(payload.value().size() == kTerrainGridBytes);

    auto field = jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    REQUIRE(field);

    // The full decoded build: 512x512 @ 64 m -> 1023x1023 @ 32 m byte nodes.
    JCTerrainCollisionBuildDesc desc; // scene_origin {0,0,0}: absolute scene coordinates
    auto built_a = jc_terrain_collision_build(field.value(), desc);
    REQUIRE(built_a.has_value());
    REQUIRE(built_a.value().sample_count == 1023);
    REQUIRE(built_a.value().node_spacing == 32.0f);
    REQUIRE(built_a.value().max_quantization_error <=
            kJCTerrainCollisionByteErrorBoundMeters + 1e-3f);
    INFO("measured max byte-quantization error: "
         << built_a.value().max_quantization_error << " m (bound "
         << kJCTerrainCollisionByteErrorBoundMeters << " m)");

    // Bit-exact recreation: identical inputs -> identical bytes/samples/offset.
    auto built_b = jc_terrain_collision_build(field.value(), desc);
    REQUIRE(built_b.has_value());
    REQUIRE(std::memcmp(built_a.value().bytes.data(), built_b.value().bytes.data(),
                        built_a.value().bytes.size()) == 0);
    REQUIRE(std::memcmp(built_a.value().samples.data(), built_b.value().samples.data(),
                        built_a.value().samples.size() * sizeof(float)) == 0);
    REQUIRE(std::memcmp(&built_a.value().jolt_offset, &built_b.value().jolt_offset,
                        sizeof(built_a.value().jolt_offset)) == 0);

    // The real terrain collides: a sphere dropped above world (0, 0) never
    // ends up below the lowest byte-quantized height of the grid.
    JCPhysicsWorld world;
    REQUIRE(add_terrain(world, built_a.value()).has_value());
    const float min_height = jc_terrain_collision_dequantize_byte(
        *std::min_element(built_a.value().bytes.begin(), built_a.value().bytes.end()));
    JCPhysicsBodyDesc sphere;
    sphere.shape = JCPhysicsShapeKind::sphere;
    sphere.motion = JCPhysicsMotionKind::dynamic;
    sphere.sphere_radius = 0.5f;
    sphere.position = {0.0f, 400.0f, 0.0f};
    sphere.mass = 2.0f;
    sphere.stable_ordinal = kOrdinalProp2;
    REQUIRE(world.add_body(sphere).has_value());
    for (int i = 0; i < 1200; ++i) // 10 s: the drop from 400 m plus settling
        REQUIRE(world.step());
    JCResult<JCPhysicsBodyTransform> transform = world.get_transform(1);
    REQUIRE(transform.has_value());
    REQUIRE(transform.value().position[1] >= min_height - 0.5f);
    SUCCEED("shipped GlobalHeights builds a bit-exact byte heightfield that collides");
}
