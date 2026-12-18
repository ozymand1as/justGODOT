// W1.3 terrain world loader tests (docs/playability-plan.md W1.3;
// docs/decoding-reference.md sections 5.1/5.5; docs/handoff.md decision D1):
// the pure plan builder (src/runtime/world_terrain.hpp), the session's
// attach_terrain and the capsule-rest acceptance through the plan pipeline.
// Synthetic height data + synthetic archive fixtures only; the shipped-record
// gate in this file is an opt-in TEST_CASE that skips itself when
// JC_GAME_ROOT is unset (it reads GlobalHeights.raw through the archive
// reader, read-only).
//
// Coverage:
// - plan determinism: identical field + desc -> bit-identical plan and hash;
//   content/rect/scene_origin perturbations change the hash;
// - rect -> chunk enumeration: the plan's chunk list matches an independent
//   interval-intersection derivation (boundary touches count), including the
//   A1M1 reference rect pinned by the W1.2 corpus run (x443..487, z20..44);
// - water level: kJCTerrainWaterLevelMeters == 70 (section 5.5 sea c6.y);
// - collision layout: the 2x resample node count/spacing (D1 byte pipeline);
// - capsule rests on the PLAN-built terrain at the byte-quantized surface
//   (the W1.3 acceptance, through jc_build_terrain_plan + add_terrain_heightfield);
// - error paths: malformed fields (non-square/empty samples, non-finite
//   frame), missing archive record (out_of_range), malformed heights payload
//   (malformed, forwarded);
// - session wiring: attach_terrain stores the plan, adds the terrain body on
//   the terrain stable slot when a physics world is attached, rejects a
//   second attach, and stores plan-only without a world (labelled one-shot).
//
// No wall clock, no randomness feeding product behaviour, no original assets
// in the base run.

#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "physics/jc_physics_world.hpp"
#include "physics/stable_order.hpp"
#include "runtime/game_session.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// The terrain stable slot (section 7.9): the session's attach_terrain stamps
// the terrain body here; the tests assert the same slot.
constexpr std::uint32_t kOrdinalTerrain = kJCStableOrdinalTerrainBase;

// The capsule/prop test ordinals (the test_terrain_collision.cpp pattern).
constexpr std::uint32_t kOrdinalProp = 0x150000;

// The settle budget: the same 600-step budget the terrain collision tests use
// (capsule settles on the heightfield under the documented -22 m/s^2 gravity).
constexpr int kStepCount = 600;

// --- synthetic heightfield fixtures (the test_terrain_collision.cpp pattern) --

// Builds a synthetic TerrainHeightfield from row-major u16 samples (the
// struct is size-agnostic; the reader's 512x512 is just the decoded case).
TerrainHeightfield make_field(std::uint32_t width, float cell_size, float origin_x, float origin_z,
                              const std::vector<std::uint16_t> &samples) {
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
// exact for the heights used here). 64 m cells, origin that puts the grid
// centre near world (0, 0) for a 4-wide grid.
TerrainHeightfield make_flat_field(std::uint32_t width, float world_height) {
    std::vector<std::uint16_t> samples(static_cast<std::size_t>(width) * width);
    const std::uint16_t u16 = jc_terrain_guest_fallback_quantize(world_height);
    for (std::uint16_t &sample : samples)
        sample = u16;
    return make_field(width, 64.0f, -96.0f, -96.0f, samples);
}

// One capsule description (player-like proportions: total height 1.8 m).
JCPhysicsBodyDesc make_capsule(float x, float y, float z, float radius = 0.4f,
                               float half_height = 0.5f) {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::capsule;
    desc.motion = JCPhysicsMotionKind::dynamic;
    desc.capsule_radius = radius;
    desc.capsule_half_height = half_height;
    desc.position = {x, y, z};
    desc.mass = 80.0f;
    desc.stable_ordinal = kOrdinalProp;
    return desc;
}

// Adds the plan's collision heightfield to a physics world (the session's
// attach_terrain path, spelled out: section 1007 jolt offset position,
// terrain stable slot).
JCResult<std::uint32_t> add_plan_terrain(JCPhysicsWorld &world, const TerrainWorldPlan &plan) {
    JCPhysicsTerrainDesc desc;
    desc.samples = std::span<const float>(plan.collision.samples);
    desc.sample_count = plan.collision.sample_count;
    desc.node_spacing = plan.collision.node_spacing;
    desc.position = plan.collision.jolt_offset;
    desc.stable_ordinal = kOrdinalTerrain;
    return world.add_terrain_heightfield(desc);
}

// --- archive fixtures (the test_game_content.cpp fixture-builder pattern) ----

void push_le32(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFU));
}

Bytes padded(Bytes image) {
    image.resize(0x800, 0);
    return image;
}

// The parser pins the shipped shape: version 3, 0x800 pages and exactly 5
// archives (kPcTabArchiveCount), so both fixtures carry the 5-archive header.

// A pc.tab with ONE record (id 10, page 0, full page) and no terrain record:
// the missing-record fixture.
Bytes make_pc_tab_without_heights() {
    Bytes bytes;
    push_le32(bytes, 3);     // version
    push_le32(bytes, 0x800); // page size
    push_le32(bytes, 5);     // archive count (the pinned shipped shape)
    push_le32(bytes, 10);    // record id (NOT the terrain record)
    push_le32(bytes, 0);     // page index
    push_le32(bytes, 0x800); // size
    return bytes;
}

// A pc.tab with ONE record that IS the terrain record but carries a 256-byte
// (short) payload: the malformed-heights fixture.
Bytes make_pc_tab_with_short_heights() {
    Bytes bytes;
    push_le32(bytes, 3);
    push_le32(bytes, 0x800);
    push_le32(bytes, 5);
    push_le32(bytes, kTerrainGlobalHeightsRecordId);
    push_le32(bytes, 0);
    push_le32(bytes, 0x100); // 256 bytes << 524,288
    return bytes;
}

std::filesystem::path make_unique_temp_dir() {
    static std::atomic<std::uint64_t> serial{0};
    std::random_device device;
    std::mt19937_64 rng(device());
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / ("jc_world_terrain_" + std::to_string(rng()) +
                                                      "_" + std::to_string(serial.fetch_add(1)));
        std::error_code ec;
        if (std::filesystem::create_directory(path, ec)) {
            return path;
        }
    }
    FAIL("cannot create a temporary test directory");
    return std::filesystem::path();
}

void write_bytes(const std::filesystem::path &path, const Bytes &bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char *>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    REQUIRE(file.good());
}

struct TempDirGuard {
    std::filesystem::path path;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Writes the fixture directory: pc.tab + the pinned 5-archive set (pc0.arc
// carries `archive0`, pc1..pc4 are empty padded pages).
std::filesystem::path make_fixture_dir(const Bytes &pc_tab, const Bytes &archive0) {
    const std::filesystem::path dir = make_unique_temp_dir();
    write_bytes(dir / "pc.tab", pc_tab);
    write_bytes(dir / "pc0.arc", archive0);
    for (std::uint32_t index = 1; index < 5; ++index) {
        write_bytes(dir / ("pc" + std::to_string(index) + ".arc"), padded(Bytes()));
    }
    return dir;
}

// --- the independent chunk-intersection derivation -----------------------------

// The expected chunk indices for a rect, derived by closed-cell interval
// intersection over all 4096 grid cells — independent of the product's floor
// arithmetic (a boundary touch counts; the cell is [origin + k*512,
// origin + (k+1)*512] and the rect span is the closed node span).
std::vector<std::uint32_t> expected_chunk_indices(const MissionTerrainRect &rect, float origin_x,
                                                  float origin_z, float cell_size) {
    std::vector<std::uint32_t> indices;
    if (!rect.valid)
        return indices;
    const float min_x = origin_x + static_cast<float>(rect.first_sample_x) * cell_size;
    const float max_x = origin_x + static_cast<float>(rect.last_sample_x) * cell_size;
    const float min_z = origin_z + static_cast<float>(rect.first_sample_z) * cell_size;
    const float max_z = origin_z + static_cast<float>(rect.last_sample_z) * cell_size;
    for (std::uint32_t row = 0; row < kTerrainChunkGridSide; ++row) {
        for (std::uint32_t col = 0; col < kTerrainChunkGridSide; ++col) {
            const float cell_min_x =
                origin_x + static_cast<float>(col) * kTerrainChunkWorldSizeMeters;
            const float cell_max_x = cell_min_x + kTerrainChunkWorldSizeMeters;
            const float cell_min_z =
                origin_z + static_cast<float>(row) * kTerrainChunkWorldSizeMeters;
            const float cell_max_z = cell_min_z + kTerrainChunkWorldSizeMeters;
            if (cell_max_x < min_x || cell_min_x > max_x)
                continue;
            if (cell_max_z < min_z || cell_min_z > max_z)
                continue;
            indices.push_back(jc_terrain_chunk_index(col, row));
        }
    }
    return indices;
}

// The A1M1 reference rect pinned by the W1.2 corpus run (jcause/out/step16/
// a31/run.log via tests/cpp/test_mission_world_map.cpp): x443..487, z20..44.
MissionTerrainRect make_a1m1_rect() {
    MissionTerrainRect rect;
    rect.valid = true;
    rect.first_sample_x = 443;
    rect.first_sample_z = 20;
    rect.last_sample_x = 487;
    rect.last_sample_z = 44;
    return rect;
}

} // namespace

// --- plan determinism -----------------------------------------------------------

TEST_CASE("world terrain: plan is deterministic for a synthetic field") {
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    const auto first = jc_build_terrain_plan(field, {});
    REQUIRE(first.has_value());
    const auto second = jc_build_terrain_plan(field, {});
    REQUIRE(second.has_value());

    // Bit-identical plan: hash, byte grid and sample bytes all equal.
    REQUIRE(first.value().canonical_hash == second.value().canonical_hash);
    REQUIRE(first.value().heights_hash == second.value().heights_hash);
    REQUIRE(first.value().collision_byte_hash == second.value().collision_byte_hash);
    REQUIRE(first.value().collision.bytes == second.value().collision.bytes);
    REQUIRE(first.value().collision.samples == second.value().collision.samples);

    // The 2x resample of a 4x4 grid: (2*4-1)^2 = 49 nodes at 32 m (64/2).
    REQUIRE(first.value().collision.sample_count == 7u);
    REQUIRE(first.value().collision.node_spacing == Approx(32.0f));
    REQUIRE(first.value().grid_width == 4u);
    REQUIRE(first.value().grid_height == 4u);
    REQUIRE(first.value().record_id == 0u); // synthetic: no archive record

    // Water level: the decoded sea level (section 5.5: sea c6.y = 70).
    REQUIRE(kJCTerrainWaterLevelMeters == Approx(70.0f));
    REQUIRE(first.value().water_level == Approx(70.0f));

    // No rect: the whole-island patch request + no chunks.
    REQUIRE_FALSE(first.value().rect_valid);
    REQUIRE(first.value().patch_origin_x == 0u);
    REQUIRE(first.value().patch_origin_z == 0u);
    REQUIRE(first.value().patch_width == 3u);
    REQUIRE(first.value().patch_height == 3u);
    REQUIRE(first.value().chunks.empty());
}

TEST_CASE("world terrain: plan hash tracks content, rect and scene_origin") {
    const TerrainHeightfield base = make_flat_field(4, 70.0f);
    const auto base_plan = jc_build_terrain_plan(base, {});
    REQUIRE(base_plan.has_value());

    // Content perturbation: one sample up -> different heights + collision
    // byte grid + hash.
    TerrainHeightfield perturbed = base;
    perturbed.samples[0] = static_cast<std::uint16_t>(perturbed.samples[0] + 1);
    const auto perturbed_plan = jc_build_terrain_plan(perturbed, {});
    REQUIRE(perturbed_plan.has_value());
    REQUIRE(perturbed_plan.value().canonical_hash != base_plan.value().canonical_hash);
    REQUIRE(perturbed_plan.value().heights_hash != base_plan.value().heights_hash);

    // Rect scoping: the patch request covers the rect (sample-space corner +
    // cells) and the chunk list matches the independent interval-intersection
    // derivation on the synthetic frame (-96,-96) at 64 m. The enumeration is
    // frame-relative, so the A1M1 sample indices map to whatever chunk cells
    // the synthetic frame's chunk grid produces — derived, not assumed.
    JCTerrainPlanDesc rect_desc;
    rect_desc.rect = make_a1m1_rect();
    const auto rect_plan = jc_build_terrain_plan(base, rect_desc);
    REQUIRE(rect_plan.has_value());
    REQUIRE(rect_plan.value().rect_valid);
    REQUIRE(rect_plan.value().canonical_hash != base_plan.value().canonical_hash);
    REQUIRE(rect_plan.value().patch_origin_x == 443u);
    REQUIRE(rect_plan.value().patch_origin_z == 20u);
    REQUIRE(rect_plan.value().patch_width == 44u);  // 487 - 443
    REQUIRE(rect_plan.value().patch_height == 24u); // 44 - 20
    const std::vector<std::uint32_t> rect_expected =
        expected_chunk_indices(rect_desc.rect, base.origin_x, base.origin_z, base.cell_size);
    REQUIRE(rect_plan.value().chunks.size() == rect_expected.size());
    for (std::size_t i = 0; i < rect_expected.size(); ++i)
        REQUIRE(rect_plan.value().chunks[i].index == rect_expected[i]);
    REQUIRE_FALSE(rect_plan.value().chunks.empty());

    // scene_origin: the section 1007 offset shifts by -scene_origin (here a
    // +10 m Y anchor moves the body 10 m down: jolt.y = terrain_origin.y - 10).
    JCTerrainPlanDesc origin_desc;
    origin_desc.scene_origin = {0.0f, 10.0f, 0.0f};
    const auto origin_plan = jc_build_terrain_plan(base, origin_desc);
    REQUIRE(origin_plan.has_value());
    REQUIRE(origin_plan.value().collision.jolt_offset[1] ==
            Approx(base_plan.value().collision.jolt_offset[1] - 10.0f));
    REQUIRE(origin_plan.value().collision.scene_origin[1] == Approx(10.0f));
    REQUIRE(origin_plan.value().canonical_hash != base_plan.value().canonical_hash);
}

// --- rect -> chunk enumeration ----------------------------------------------------

TEST_CASE("world terrain: rect chunk enumeration matches interval intersection") {
    // The decoded island frame (section 5.1): origin (-16384,-16384), 64 m.
    constexpr float kOrigin = -16384.0f;
    constexpr float kCell = 64.0f;

    // (a) The A1M1 reference rect: x443..487, z20..44 (W1.2 corpus pin).
    const MissionTerrainRect a1m1 = make_a1m1_rect();
    const auto a1m1_chunks = jc_terrain_rect_chunks(a1m1, kOrigin, kOrigin, kCell);
    const std::vector<std::uint32_t> a1m1_expected =
        expected_chunk_indices(a1m1, kOrigin, kOrigin, kCell);
    REQUIRE(a1m1_chunks.size() == a1m1_expected.size());
    for (std::size_t i = 0; i < a1m1_expected.size(); ++i) {
        REQUIRE(a1m1_chunks[i].index == a1m1_expected[i]);
        // Derived (not hardcoded): x443..487 spans world 11968..14784 ->
        // chunk cols 55..60; z20..44 spans -15104..-13568 -> rows 2..5.
        const std::uint32_t col = a1m1_expected[i] % kTerrainChunkGridSide;
        const std::uint32_t row = a1m1_expected[i] / kTerrainChunkGridSide;
        REQUIRE(col >= 55u);
        REQUIRE(col <= 60u);
        REQUIRE(row >= 2u);
        REQUIRE(row <= 5u);
    }
    // Derived count: 6 cols x 4 rows = 24 chunks (from the rect, no magic).
    REQUIRE(a1m1_expected.size() == 24u);

    // (b) A synthetic mid-grid rect straddling chunk boundaries:
    // x100..117 -> world -9984..-8896 -> cols floor(6400/512)=12 ..
    // floor(7488/512)=14; z30..41 -> world -14464..-13760 -> rows
    // floor(1920/512)=3 .. floor(2624/512)=5 (derived: 3 cols x 3 rows).
    MissionTerrainRect mid;
    mid.valid = true;
    mid.first_sample_x = 100;
    mid.first_sample_z = 30;
    mid.last_sample_x = 117;
    mid.last_sample_z = 41;
    const auto mid_chunks = jc_terrain_rect_chunks(mid, kOrigin, kOrigin, kCell);
    const std::vector<std::uint32_t> mid_expected =
        expected_chunk_indices(mid, kOrigin, kOrigin, kCell);
    REQUIRE(mid_chunks.size() == mid_expected.size());
    for (std::size_t i = 0; i < mid_expected.size(); ++i)
        REQUIRE(mid_chunks[i].index == mid_expected[i]);
    REQUIRE_FALSE(mid_chunks.empty());

    // (c) The whole island: every chunk intersects.
    MissionTerrainRect island;
    island.valid = true;
    island.first_sample_x = 0;
    island.first_sample_z = 0;
    island.last_sample_x = 511;
    island.last_sample_z = 511;
    const auto island_chunks = jc_terrain_rect_chunks(island, kOrigin, kOrigin, kCell);
    REQUIRE(island_chunks.size() == kTerrainChunkCount);
    REQUIRE(island_chunks.front().index == 0u);
    REQUIRE(island_chunks.back().index == kTerrainChunkCount - 1u);

    // (d) A boundary-touch corner rect: sample 0..8 spans world
    // [-16384, -15872]; the closed cells of chunk cols/rows 0 AND 1 both
    // contain the endpoint -15872, so all four chunks intersect.
    MissionTerrainRect corner;
    corner.valid = true;
    corner.first_sample_x = 0;
    corner.first_sample_z = 0;
    corner.last_sample_x = 8;
    corner.last_sample_z = 8;
    const auto corner_chunks = jc_terrain_rect_chunks(corner, kOrigin, kOrigin, kCell);
    const std::vector<std::uint32_t> corner_expected =
        expected_chunk_indices(corner, kOrigin, kOrigin, kCell);
    REQUIRE(corner_chunks.size() == corner_expected.size());
    REQUIRE(corner_expected.size() == 4u); // derived: boundary touch counts
    for (std::size_t i = 0; i < corner_expected.size(); ++i)
        REQUIRE(corner_chunks[i].index == corner_expected[i]);

    // (e) An invalid rect enumerates nothing.
    MissionTerrainRect invalid;
    REQUIRE(jc_terrain_rect_chunks(invalid, kOrigin, kOrigin, kCell).empty());
}

// --- capsule rest through the plan pipeline (the W1.3 acceptance) ----------------

TEST_CASE("world terrain: capsule rests on the plan-built terrain at the byte-quantized surface") {
    // Flat terrain: every analytic node is exactly 70.0 m; the byte
    // quantization truncates it to floor(70/7.0000005) = 9 bytes =
    // 63.0000045 m — the documented up-to-one-step downward bias (D1).
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    const auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());
    const float surface = jc_terrain_collision_dequantize_byte(plan.value().collision.bytes[0]);
    REQUIRE(surface == 9.0f * 7.0000005f); // 63.0000045 m
    REQUIRE(std::fabs(70.0f - surface) <= kJCTerrainCollisionByteErrorBoundMeters + 1e-4f);

    JCPhysicsWorld world;
    auto terrain = add_plan_terrain(world, plan.value());
    REQUIRE(terrain.has_value());
    // The 2x-resampled node (3,3) sits at world (0, 0) (origin -96 + 3*32 m
    // node spacing); the flat surface is height-invariant, so the drop point
    // is any node — use world (0, 0) directly above node (3,3).
    auto capsule = world.add_body(make_capsule(0.0f, 80.0f, 0.0f));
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
    // The capsule never passes through the terrain (D1: the collision
    // surface is never higher than the analytic surface).
    REQUIRE(transform.value().position[1] > surface);
}

// --- error paths -------------------------------------------------------------------

TEST_CASE("world terrain: plan rejects malformed fields") {
    // Empty samples.
    TerrainHeightfield empty;
    auto empty_result = jc_build_terrain_plan(empty, {});
    REQUIRE_FALSE(empty_result.has_value());
    REQUIRE(empty_result.error().code == JCErrorCode::malformed);

    // Non-square samples (6 = 2x3, not a perfect square).
    TerrainHeightfield ragged;
    ragged.samples = {1, 2, 3, 4, 5, 6};
    ragged.cell_size = 64.0f;
    auto ragged_result = jc_build_terrain_plan(ragged, {});
    REQUIRE_FALSE(ragged_result.has_value());
    REQUIRE(ragged_result.error().code == JCErrorCode::malformed);

    // Non-finite frame (the collision layer's invalid_argument gate).
    TerrainHeightfield bad_cell = make_flat_field(4, 70.0f);
    bad_cell.cell_size = std::numeric_limits<float>::quiet_NaN();
    auto bad_cell_result = jc_build_terrain_plan(bad_cell, {});
    REQUIRE_FALSE(bad_cell_result.has_value());
    REQUIRE(bad_cell_result.error().code == JCErrorCode::invalid_argument);

    // Non-finite scene_origin.
    const TerrainHeightfield good = make_flat_field(4, 70.0f);
    JCTerrainPlanDesc bad_origin;
    bad_origin.scene_origin = {std::numeric_limits<float>::infinity(), 0.0f, 0.0f};
    auto bad_origin_result = jc_build_terrain_plan(good, bad_origin);
    REQUIRE_FALSE(bad_origin_result.has_value());
    REQUIRE(bad_origin_result.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("world terrain: archive path reports a missing record and malformed heights") {
    // (a) The record is absent: out_of_range naming the record id.
    {
        const std::filesystem::path dir =
            make_fixture_dir(make_pc_tab_without_heights(), padded(Bytes(0x800, 0xEE)));
        TempDirGuard guard{dir};
        auto reader = ArchiveReader::open_directory(dir);
        REQUIRE(reader.has_value());
        auto plan = jc_build_terrain_plan_from_archive(reader.value(), {});
        REQUIRE_FALSE(plan.has_value());
        REQUIRE(plan.error().code == JCErrorCode::out_of_range);
        INFO(plan.error().format());
        REQUIRE(plan.error().reason.find(std::to_string(kTerrainGlobalHeightsRecordId)) !=
                std::string::npos);
    }

    // (b) The record is present but short (256 bytes << 524,288): the parse
    // error passes through unchanged (malformed).
    {
        const std::filesystem::path dir =
            make_fixture_dir(make_pc_tab_with_short_heights(), padded(Bytes(0x100, 0x7F)));
        TempDirGuard guard{dir};
        auto reader = ArchiveReader::open_directory(dir);
        REQUIRE(reader.has_value());
        auto plan = jc_build_terrain_plan_from_archive(reader.value(), {});
        REQUIRE_FALSE(plan.has_value());
        REQUIRE(plan.error().code == JCErrorCode::malformed);
        INFO(plan.error().format());
    }
}

// --- session wiring ------------------------------------------------------------------

TEST_CASE("session: attach_terrain stores the plan and adds the terrain body") {
    const TerrainHeightfield field = make_flat_field(4, 70.0f);
    const auto plan = jc_build_terrain_plan(field, {});
    REQUIRE(plan.has_value());

    // With a physics world: the body lands in the world on the terrain slot.
    {
        auto made = JCGameSession::create();
        REQUIRE(made.has_value());
        auto session = std::move(made.value());
        JCPhysicsWorld world;
        session->attach_physics_world(&world);

        const std::size_t bodies_before = world.body_count();
        auto body = session->attach_terrain(plan.value());
        REQUIRE(body.has_value());
        REQUIRE(world.body_count() == bodies_before + 1);
        REQUIRE(session->terrain_attached());
        REQUIRE(session->terrain_body() == body.value());
        REQUIRE(body.value() < world.body_count());
        REQUIRE(session->terrain_plan() != nullptr);
        REQUIRE(session->terrain_plan()->canonical_hash == plan.value().canonical_hash);

        // One-shot: a second attach is rejected (nothing changes).
        auto second = session->attach_terrain(plan.value());
        REQUIRE_FALSE(second.has_value());
        REQUIRE(second.error().code == JCErrorCode::invalid_argument);
        REQUIRE(world.body_count() == bodies_before + 1);
    }

    // Without a physics world: the plan is stored, no body exists (labelled:
    // W4.3 attaches the world before this call when collision is needed).
    {
        auto made = JCGameSession::create();
        REQUIRE(made.has_value());
        auto session = std::move(made.value());
        auto body = session->attach_terrain(plan.value());
        REQUIRE(body.has_value());
        REQUIRE(body.value() == kJCTerrainNoBody);
        REQUIRE(session->terrain_attached());
        REQUIRE(session->terrain_body() == kJCTerrainNoBody);
        REQUIRE(session->terrain_plan() != nullptr);

        // A later physics-world attach does NOT add a pending terrain body
        // (the one-shot contract).
        JCPhysicsWorld world;
        session->attach_physics_world(&world);
        REQUIRE(session->terrain_body() == kJCTerrainNoBody);
        REQUIRE(world.body_count() == 0u);
    }

    // No terrain attached: the accessors report the empty state.
    {
        auto made = JCGameSession::create();
        REQUIRE(made.has_value());
        auto session = std::move(made.value());
        REQUIRE_FALSE(session->terrain_attached());
        REQUIRE(session->terrain_body() == kJCTerrainNoBody);
        REQUIRE(session->terrain_plan() == nullptr);
    }
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) ---------------------------------

TEST_CASE("corpus: terrain plan builds from the real GlobalHeights record "
          "when JC_GAME_ROOT is set",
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
    REQUIRE(reader.has_value());
    INFO("game root: " << dir.string());

    // The canonical selector: record 672811098 (section 5.1).
    const auto record = reader.value().find_record(kTerrainGlobalHeightsRecordId);
    REQUIRE(record.has_value());
    auto payload = reader.value().read_payload(*record);
    REQUIRE(payload.has_value());
    REQUIRE(payload.value().size() == kTerrainGridBytes);

    // Parse: 262,144 samples at the decoded origin/cell.
    auto field = jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    REQUIRE(field.has_value());
    REQUIRE(field.value().samples.size() == kTerrainGridSampleCount);
    REQUIRE(field.value().origin_x == Approx(kTerrainOriginX));
    REQUIRE(field.value().origin_z == Approx(kTerrainOriginZ));
    REQUIRE(field.value().cell_size == Approx(kTerrainCellSize));

    // The plan builds from the archive path and is deterministic.
    const auto plan_first = jc_build_terrain_plan_from_archive(reader.value(), {});
    REQUIRE(plan_first.has_value());
    const auto plan_second = jc_build_terrain_plan_from_archive(reader.value(), {});
    REQUIRE(plan_second.has_value());
    REQUIRE(plan_first.value().canonical_hash == plan_second.value().canonical_hash);
    REQUIRE(plan_first.value().record_id == kTerrainGlobalHeightsRecordId);
    REQUIRE(plan_first.value().grid_width == kTerrainGridWidth);
    REQUIRE(plan_first.value().grid_height == kTerrainGridHeight);
    INFO("terrain plan hash: 0x" << std::hex << plan_first.value().canonical_hash << std::dec);

    // Collision layout: the 2x resample of 512x512 at 64 m -> 1023x1023
    // nodes at 32 m (within the physics-world 4096-sample cap).
    REQUIRE(plan_first.value().collision.sample_count == 1023u);
    REQUIRE(plan_first.value().collision.node_spacing == Approx(32.0f));
    REQUIRE(plan_first.value().collision.terrain_origin[0] == Approx(kTerrainOriginX));
    REQUIRE(plan_first.value().collision.terrain_origin[2] == Approx(kTerrainOriginZ));
    REQUIRE(plan_first.value().collision.jolt_offset ==
            plan_first.value().collision.terrain_origin); // scene_origin {0,0,0}
    REQUIRE(plan_first.value().water_level == Approx(70.0f));

    // The collision body adds to a real JCPhysicsWorld (the W1.3 acceptance
    // on shipped data: 1023 <= kJCPhysicsWorldMaxTerrainHeightfieldSamples).
    {
        JCPhysicsWorld world;
        auto terrain = add_plan_terrain(world, plan_first.value());
        REQUIRE(terrain.has_value());
        REQUIRE(world.body_count() == 1u);
        INFO("terrain collision body added (handle " << terrain.value() << ")");
    }

    // The A1M1 terrain rect (x443..487, z20..44 — the W1.2 corpus pin) scopes
    // the patch + the chunk enumeration; the expected chunk list is derived
    // from the rect by interval intersection (no magic count).
    const MissionTerrainRect a1m1 = make_a1m1_rect();
    JCTerrainPlanDesc rect_desc;
    rect_desc.rect = a1m1;
    const auto rect_plan = jc_build_terrain_plan_from_archive(reader.value(), rect_desc);
    REQUIRE(rect_plan.has_value());
    REQUIRE(rect_plan.value().rect_valid);
    REQUIRE(rect_plan.value().patch_origin_x == 443u);
    REQUIRE(rect_plan.value().patch_origin_z == 20u);
    REQUIRE(rect_plan.value().patch_width == 44u);
    REQUIRE(rect_plan.value().patch_height == 24u);
    const std::vector<std::uint32_t> expected =
        expected_chunk_indices(a1m1, kTerrainOriginX, kTerrainOriginZ, kTerrainCellSize);
    REQUIRE(rect_plan.value().chunks.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i)
        REQUIRE(rect_plan.value().chunks[i].index == expected[i]);
    INFO("A1M1 rect chunks: " << rect_plan.value().chunks.size() << " of " << kTerrainChunkCount);

    // The rect plan's collision stays whole-island (one Jolt body): the
    // collision layout is identical to the global plan's.
    REQUIRE(rect_plan.value().collision.sample_count == plan_first.value().collision.sample_count);
    REQUIRE(rect_plan.value().collision_byte_hash == plan_first.value().collision_byte_hash);
    SUCCEED("terrain plan built from the shipped GlobalHeights record");
}
