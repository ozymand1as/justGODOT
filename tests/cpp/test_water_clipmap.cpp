// Water clipmap geometry tests (W14.12 / C1, docs/known-gaps-plan.md C1):
// the decoded section 5.5 rule (8x8 window per level, finer-level ownership
// cut, centre/corner sea mask, 112 m 3D proximity split), the serpentine strip
// layout (primitive_count = 2N^2-6, 2(N-1)^2 real triangles), the 32 m
// recentre anchor, the canonical plan/mesh hashes and the opt-in corpus pin
// (frame-4230 camera -> 406 tiles / 26,432 triangles; A1M1 default start ->
// 375 / 31,200). The corpus case is enabled only when JC_GAME_ROOT is set.

#include "archive/archive_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "extension/water_clipmap.hpp"
#include "extension/water_render_plan.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>

using namespace just_godot;
using Catch::Approx;

namespace {

// The decoded frame-4230 camera eye (docs/decoding-reference.md section 5.11).
// Pinned here because the pure camera seam lives in world_assembler.hpp,
// which needs the Godot headers this target does not link.
constexpr JcWaterClipmapEye kFrame4230Eye = {14803.628f, 123.680f, -13790.794f};
// The A1M1 default start eye of the reference viewer: source origin
// (14652.7, 74.2169, -13815.9) + camera target (0, 7.179, 0), printed as
// eye_world=(14652.669,81.396,-13815.869) by the reference clipmap log.
constexpr JcWaterClipmapEye kA1M1DefaultEye = {14652.669f, 81.396f, -13815.869f};
// The A1M1 world-assembly source origin Y (the reference's scene recentre).
constexpr float kA1M1SceneOriginY = 74.2169f;
// The decoded sea level c6.y (runtime/world_terrain.hpp single source).
constexpr float kSeaLevelWorld = 70.0f;

JcWaterMask all_water() {
    return [](float, float) {
        return true;
    };
}

} // namespace

TEST_CASE("water clipmap constants agree with the water geometry plan", "[water][clipmap]") {
    // One decoded rule, two views: the named clipmap constants and the
    // pinned geometry plan fields must never drift apart.
    const JcWaterGeometryPlan &plan = jc_water_geometry_plan();
    REQUIRE(kJcWaterClipmapFinestLevel == plan.clipmap_level_min);
    REQUIRE(kJcWaterClipmapCoarsestLevel == plan.clipmap_level_max);
    REQUIRE(kJcWaterClipmapCellsPerAxis == plan.clipmap_cells_per_axis);
    REQUIRE(kJcWaterClipmapWindowMin == plan.clipmap_window_min);
    REQUIRE(kJcWaterClipmapWindowMax == plan.clipmap_window_max);
    REQUIRE(kJcWaterClipmapHighDetailDistanceM == Approx(112.0f));
    REQUIRE(kJcWaterClipmapHighGridN == plan.high_grid_n);
    REQUIRE(kJcWaterClipmapLowGridN == plan.low_grid_n);
    REQUIRE(kJcWaterClipmapRecentreStepM == Approx(static_cast<float>(plan.recentre_step_m)));
    REQUIRE(kJcWaterClipmapReserveTiles == plan.reserve_tiles);
    REQUIRE(kJcWaterClipmapReserveVerticesPerTile == plan.reserve_vertices_per_tile);
    REQUIRE(kJcWaterClipmapReserveIndices == plan.reserve_indices);
}

TEST_CASE("water clipmap selects the decoded 8x8 window per level", "[water][clipmap]") {
    // All-water mask: the full ring (8 levels x 8x8 window, ownership-cut) is
    // selected; level sizes span 32..4096 m and the level-5 window is
    // floor(eye/32)-4..+3 (the reference's captured-camera invariant).
    const JcWaterClipmapPlan plan =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, 0.0f, all_water());
    REQUIRE(plan.tiles.size() >= 400u);
    REQUIRE(plan.tiles.size() <= 512u);
    REQUIRE(plan.provenance == JCProvenance::decoded);
    REQUIRE(plan.high_tiles > 0);
    REQUIRE(plan.low_tiles > 0);
    REQUIRE(plan.high_tiles + plan.low_tiles == static_cast<std::int32_t>(plan.tiles.size()));
    float min_size = 1.0e30f;
    float max_size = 0.0f;
    const std::int32_t base_x = static_cast<std::int32_t>(std::floor(kFrame4230Eye.x / 32.0f));
    const std::int32_t base_z = static_cast<std::int32_t>(std::floor(kFrame4230Eye.z / 32.0f));
    for (const JcWaterClipmapTile &tile : plan.tiles) {
        min_size = std::min(min_size, tile.size);
        max_size = std::max(max_size, tile.size);
        REQUIRE(tile.grid_n == (tile.real_triangles == 512 ? 17 : 5));
        REQUIRE(tile.real_triangles == 2 * (tile.grid_n - 1) * (tile.grid_n - 1));
        REQUIRE(tile.strip_primitives == 2 * tile.grid_n * tile.grid_n - 6);
        if (tile.level == 5) {
            const std::int32_t gx = static_cast<std::int32_t>(std::lround(tile.origin_x / 32.0f));
            const std::int32_t gz = static_cast<std::int32_t>(std::lround(tile.origin_z / 32.0f));
            REQUIRE(gx >= base_x - 4);
            REQUIRE(gx <= base_x + 3);
            REQUIRE(gz >= base_z - 4);
            REQUIRE(gz <= base_z + 3);
        }
    }
    REQUIRE(min_size == Approx(32.0f));
    REQUIRE(max_size == Approx(4096.0f));

    // No coarse cell is fully inside a finer level's footprint.
    for (const JcWaterClipmapTile &tile : plan.tiles) {
        for (const JcWaterClipmapTile &other : plan.tiles) {
            if (other.level >= tile.level) {
                continue;
            }
            const std::int32_t bx =
                static_cast<std::int32_t>(std::floor(kFrame4230Eye.x / other.size));
            const std::int32_t bz =
                static_cast<std::int32_t>(std::floor(kFrame4230Eye.z / other.size));
            const float left = static_cast<float>(bx - 4) * other.size;
            const float right = static_cast<float>(bx + 4) * other.size;
            const float top = static_cast<float>(bz - 4) * other.size;
            const float bottom = static_cast<float>(bz + 4) * other.size;
            const bool inside = tile.origin_x >= left && tile.origin_x + tile.size <= right &&
                                tile.origin_z >= top && tile.origin_z + tile.size <= bottom;
            REQUIRE_FALSE(inside);
        }
    }
}

TEST_CASE("water clipmap proximity split is the decoded 112 m rule", "[water][clipmap]") {
    // The High table: N=17 within 112 m of the eye (3D, dy = sea - eye.y),
    // N=5 beyond. At the sea level itself the split is a horizontal radius.
    const JcWaterClipmapEye eye{0.0f, kSeaLevelWorld, 0.0f};
    const JcWaterClipmapPlan plan = jc_water_clipmap_plan(eye, kSeaLevelWorld, 0.0f, all_water());
    for (const JcWaterClipmapTile &tile : plan.tiles) {
        const float cx = tile.origin_x + tile.size * 0.5f;
        const float cz = tile.origin_z + tile.size * 0.5f;
        const float distance = std::sqrt(cx * cx + cz * cz);
        REQUIRE(tile.grid_n == (distance <= 112.0f ? 17 : 5));
    }
}

TEST_CASE("water clipmap plan and mesh are deterministic", "[water][clipmap]") {
    const JcWaterClipmapPlan first =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, kA1M1SceneOriginY, all_water());
    const JcWaterClipmapPlan second =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, kA1M1SceneOriginY, all_water());
    REQUIRE(first.hash == second.hash);
    REQUIRE(first.hash != 0);
    REQUIRE(first.tiles.size() == second.tiles.size());
    REQUIRE(first.real_triangles == second.real_triangles);
    const JcWaterClipmapMesh mesh_first = jc_water_clipmap_mesh(first);
    const JcWaterClipmapMesh mesh_second = jc_water_clipmap_mesh(second);
    REQUIRE(mesh_first.hash == mesh_second.hash);
    REQUIRE(mesh_first.hash != 0);
    REQUIRE(mesh_first.real_triangles == first.real_triangles);
    REQUIRE(mesh_first.strip_primitives == first.strip_primitives);
    // A different eye or scene origin is a different plan.
    const JcWaterClipmapPlan moved =
        jc_water_clipmap_plan(kA1M1DefaultEye, kSeaLevelWorld, kA1M1SceneOriginY, all_water());
    REQUIRE(moved.hash != first.hash);
    const JcWaterClipmapPlan shifted =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, 0.0f, all_water());
    REQUIRE(shifted.hash != first.hash);
}

TEST_CASE("water clipmap strip reproduces the decoded primitive formula", "[water][clipmap]") {
    // One tile alone: serpentine quad bands joined by degenerates.
    //   N=17 -> 574 indices, 572 primitives, 512 visible, 60 degenerate/collinear;
    //   N=5  -> 46 indices, 44 primitives, 32 visible, 12 degenerate/collinear.
    // The reference captured census (13x572 + 15x44 = 8,096 primitives,
    // 7,136 visible) is arithmetic over the same formula.
    for (const std::int32_t n : {17, 5}) {
        JcWaterClipmapPlan plan;
        JcWaterClipmapTile tile;
        tile.level = 5;
        tile.size = 32.0f;
        tile.grid_n = n;
        tile.real_triangles = 2 * (n - 1) * (n - 1);
        tile.strip_primitives = 2 * n * n - 6;
        plan.tiles.push_back(tile);
        plan.real_triangles = tile.real_triangles;
        plan.strip_primitives = tile.strip_primitives;
        const JcWaterClipmapMesh mesh = jc_water_clipmap_mesh(plan);
        REQUIRE(mesh.vertices.size() == static_cast<std::size_t>(n * n));
        REQUIRE(mesh.indices.size() == static_cast<std::size_t>(2 * n * n - 4));
        REQUIRE(static_cast<std::int32_t>(mesh.indices.size()) - 2 == 2 * n * n - 6);
        REQUIRE(mesh.real_triangles == 2 * (n - 1) * (n - 1));
        // Count the emitted strip's triangles directly: visible (nonzero area),
        // index-degenerate, and collinear (distinct indices, zero area). A
        // strip that emits whole rows in sequence, or a serpentine band that
        // reverses direction without alternating its row order, has the right
        // primitive count but fewer visible triangles.
        std::int32_t visible = 0;
        std::int32_t degenerate = 0;
        std::int32_t zero_area = 0;
        std::int32_t wrong_orientation = 0;
        for (std::size_t i = 0; i + 2 < mesh.indices.size(); ++i) {
            std::uint32_t a = mesh.indices[i];
            std::uint32_t b = mesh.indices[i + 1];
            const std::uint32_t c = mesh.indices[i + 2];
            // Triangle strips alternate the winding of every other primitive;
            // the rasterizer applies this, so the test must too.
            if (i % 2 == 1) {
                std::swap(a, b);
            }
            if (a == b || b == c || a == c) {
                ++degenerate;
                continue;
            }
            const JcWaterClipmapVertex &va = mesh.vertices[a];
            const JcWaterClipmapVertex &vb = mesh.vertices[b];
            const JcWaterClipmapVertex &vc = mesh.vertices[c];
            const float abx = vb.x - va.x;
            const float aby = vb.y - va.y;
            const float abz = vb.z - va.z;
            const float acx = vc.x - va.x;
            const float acy = vc.y - va.y;
            const float acz = vc.z - va.z;
            const float cx = aby * acz - abz * acy;
            const float cy = abz * acx - abx * acz;
            const float cz = abx * acy - aby * acx;
            if (cx * cx + cy * cy + cz * cz <= 0.0f) {
                ++zero_area;
                continue;
            }
            if (cy <= 0.0f) {
                ++wrong_orientation;
            }
            ++visible;
        }
        REQUIRE(visible == 2 * (n - 1) * (n - 1));
        REQUIRE(degenerate + zero_area == 4 * (n - 2));
        REQUIRE(wrong_orientation == 0);
        // The captured 28-strip census is the same formula: 13x572 + 15x44
        // primitives, of which 13x512 + 15x32 = 7,136 are real.
        if (n == 17) {
            REQUIRE(13 * (2 * n * n - 6) + 15 * 44 == 8096);
            REQUIRE(13 * 2 * (n - 1) * (n - 1) + 15 * 32 == 7136);
        }
    }
}

TEST_CASE("water clipmap recentres on the 32 m anchor", "[water][clipmap]") {
    const JcWaterClipmapEye eye{14803.628f, 123.680f, -13790.794f};
    const std::array<std::int32_t, 2> anchor = jc_water_clipmap_anchor(eye);
    REQUIRE(anchor[0] == static_cast<std::int32_t>(std::floor(eye.x / 32.0f)));
    REQUIRE(anchor[1] == static_cast<std::int32_t>(std::floor(eye.z / 32.0f)));
    REQUIRE_FALSE(jc_water_clipmap_needs_recentre(eye, anchor));
    // Inside the same 32 m cell: no recentre.
    REQUIRE_FALSE(jc_water_clipmap_needs_recentre(
        JcWaterClipmapEye{eye.x + 1.0f, eye.y, eye.z - 1.0f}, anchor));
    // Crossing the cell boundary on either axis: recentre.
    const float next_x = (static_cast<float>(anchor[0]) + 1.0f) * 32.0f + 0.5f;
    REQUIRE(jc_water_clipmap_needs_recentre(JcWaterClipmapEye{next_x, eye.y, eye.z}, anchor));
    const float next_z = (static_cast<float>(anchor[1]) + 1.0f) * 32.0f + 0.5f;
    REQUIRE(jc_water_clipmap_needs_recentre(JcWaterClipmapEye{eye.x, eye.y, next_z}, anchor));
    // Non-finite: anchor zero, no crash.
    REQUIRE(jc_water_clipmap_anchor(JcWaterClipmapEye{std::nanf(""), 0.0f, 0.0f})[0] == 0);
}

TEST_CASE("water clipmap sea mask keeps only cells over water", "[water][clipmap]") {
    // A mask that accepts nothing selects no tile; a mask that accepts the
    // centre of every cell is the all-water case. The ownership cut still
    // keeps the ring complete.
    const JcWaterClipmapPlan dry = jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, 0.0f,
                                                         [](float, float) { return false; });
    REQUIRE(dry.tiles.empty());
    REQUIRE(dry.real_triangles == 0);
    REQUIRE(dry.hash != 0); // deterministic empty plan
    const JcWaterClipmapPlan wet =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, 0.0f, all_water());
    REQUIRE(wet.tiles.size() > dry.tiles.size());
    // Non-finite eye -> empty plan, never a crash.
    const JcWaterClipmapPlan bad = jc_water_clipmap_plan(
        JcWaterClipmapEye{0.0f, std::nanf(""), 0.0f}, kSeaLevelWorld, 0.0f, all_water());
    REQUIRE(bad.tiles.empty());
}

// --- Opt-in corpus pin (W14.12 C1 hard headless accept) ------------------------

TEST_CASE("corpus: water clipmap reproduces the captured tile counts when JC_GAME_ROOT is set",
          "[water][clipmap][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto opened = ArchiveReader::open_directory(dir);
    REQUIRE(opened.has_value());
    const ArchiveReader reader = std::move(opened.value());
    const auto record = reader.find_record(kTerrainGlobalHeightsRecordId);
    REQUIRE(record.has_value());
    auto payload = reader.read_payload(record.value());
    REQUIRE(payload.has_value());
    auto field = jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    REQUIRE(field.has_value());
    const TerrainHeightfield &terrain = field.value();

    // The reference sea-mask predicate (section 5.5 rule as the captured run
    // evaluates it): the scene-local ground height (world height minus the
    // scene origin Y) is compared with the WORLD water level. Outside the
    // heightfield is open sea. With the A1M1 scene origin 74.2169 this is the
    // captured comparison that produces the pinned counts.
    const JcWaterMask mask = [&terrain](float world_x, float world_z) {
        const auto ground =
            jc_terrain_sample_bilinear(terrain, world_x, world_z, TerrainSourceSlot::Drawn);
        if (!ground.has_value()) {
            return true;
        }
        return ground.value() - kA1M1SceneOriginY < kSeaLevelWorld - 0.2f;
    };

    const JcWaterClipmapPlan frame =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, kA1M1SceneOriginY, mask);
    INFO("frame-4230: tiles=" << frame.tiles.size() << " triangles=" << frame.real_triangles
                              << " high=" << frame.high_tiles << " low=" << frame.low_tiles
                              << " hash=0x" << std::hex << frame.hash << std::dec);
    // The card pins (docs/known-gaps-plan.md C1): never tuned to fit.
    REQUIRE(frame.tiles.size() == 406U);
    REQUIRE(frame.real_triangles == 26432);

    const JcWaterClipmapPlan start =
        jc_water_clipmap_plan(kA1M1DefaultEye, kSeaLevelWorld, kA1M1SceneOriginY, mask);
    INFO("default start: tiles=" << start.tiles.size() << " triangles=" << start.real_triangles
                                 << " high=" << start.high_tiles << " low=" << start.low_tiles
                                 << " hash=0x" << std::hex << start.hash << std::dec);
    REQUIRE(start.tiles.size() == 375U);
    REQUIRE(start.real_triangles == 31200);

    // Determinism across two runs: the same bytes and the same eye hash the
    // same, including the built mesh.
    const JcWaterClipmapPlan again =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, kA1M1SceneOriginY, mask);
    REQUIRE(again.hash == frame.hash);
    REQUIRE(jc_water_clipmap_mesh(again).hash == jc_water_clipmap_mesh(frame).hash);

    // Documented contrast, not a pin: a strictly world-space "below 70 m"
    // mask (no scene origin) is a different, smaller set. Reported so the
    // scene-origin dependence is visible, never asserted.
    const JcWaterMask world_mask = [&terrain](float world_x, float world_z) {
        const auto ground =
            jc_terrain_sample_bilinear(terrain, world_x, world_z, TerrainSourceSlot::Drawn);
        return !ground.has_value() || ground.value() < kSeaLevelWorld - 0.2f;
    };
    const JcWaterClipmapPlan world_only =
        jc_water_clipmap_plan(kFrame4230Eye, kSeaLevelWorld, 0.0f, world_mask);
    INFO("world-space mask contrast: tiles=" << world_only.tiles.size()
                                             << " triangles=" << world_only.real_triangles);
}
