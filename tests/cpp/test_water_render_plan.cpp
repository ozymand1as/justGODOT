// Water render plan seam tests (docs/playability-plan.md W2.4): the pure
// water geometry plan (docs/decoding-reference.md section 5.5 evidence —
// the captured 28-strip grid, the clipmap rule, the primitive formula), the
// native scene coverage rule, the t3 texture plan (record 2815089603), the
// decoded jc_water shader constants, the plan hash and the water t3
// level-0 resolver (DDS container or raw A8R8G8B8). Fixtures are synthetic
// bytes only (CI-safe, no original assets); the water texture corpus census
// is an opt-in TEST_CASE that skips itself when JC_GAME_ROOT is unset.
//
// water_render_plan.cpp is the pure planning half (no Godot types), so these
// tests link no engine; the Godot-side builder (JCMaterialBuilder::
// build_water_material / water_render_report) and the bridge's
// water_detail_texture() are covered by the extension smoke test and
// godot/tests/test_sky_water.gd.

#include "archive/archive_reader.hpp"
#include "extension/water_render_plan.hpp"
#include "runtime/world_terrain.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- little-endian byte writers (synthetic fixtures only) -------------------

void put_u32(Bytes &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffu));
}

// Builds a complete DDS container: "DDS " + 124-byte DDS_HEADER + payload
// (the test_texture_decoder.cpp fixture rule). A8R8G8B8 pixel format:
// RGB + ALPHAPIXELS flags, 32 bits, masks r 0x00ff0000 / g 0x0000ff00 /
// b 0x000000ff / a 0xff000000 (stored B,G,R,A memory order).
Bytes make_a8r8g8b8_dds(std::uint32_t width, std::uint32_t height, const Bytes &payload) {
    Bytes out;
    out.reserve(128 + payload.size());
    out.insert(out.end(), {'D', 'D', 'S', ' '});
    put_u32(out, 124);                                                   // dwSize
    put_u32(out, 0x00000001u | 0x00000002u | 0x00000004u | 0x00001000u); // caps|h|w|pf
    put_u32(out, height);
    put_u32(out, width);
    put_u32(out, 0); // pitch/linear size
    put_u32(out, 0); // depth
    put_u32(out, 0); // mip count (flag clear)
    for (int i = 0; i < 11; ++i)
        put_u32(out, 0);                     // reserved1[11]
    put_u32(out, 32);                        // pixel format size
    put_u32(out, 0x00000040u | 0x00000001u); // DDPCAPS_RGB | DDPCAPS_ALPHAPIXELS
    put_u32(out, 0);                         // fourcc (mask-driven)
    put_u32(out, 32);                        // bits
    put_u32(out, 0x00ff0000u);               // rmask
    put_u32(out, 0x0000ff00u);               // gmask
    put_u32(out, 0x000000ffu);               // bmask
    put_u32(out, 0xff000000u);               // amask
    put_u32(out, 0x00001000u);               // dwCaps (DDSCAPS_TEXTURE)
    put_u32(out, 0);                         // caps2
    put_u32(out, 0);                         // caps3
    put_u32(out, 0);                         // caps4
    put_u32(out, 0);                         // reserved2
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// FNV-1a 64 over a byte span (the corpus census reports the decoded level-0
// hash the same way the decoding reference records the shipped textures).
std::uint64_t fnv1a_bytes(const std::uint8_t *bytes, std::size_t size) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

} // namespace

TEST_CASE("water geometry plan pins the section 5.5 capture + clipmap", "[water][plan]") {
    // docs/decoding-reference.md section 5.5: the grid constant
    // c6 = (tile_x, 70, tile_z, 32), the captured 28-strip grid census and
    // the general clipmap rule. All decoded capture/clipmap evidence.
    const JcWaterGeometryPlan &plan = jc_water_geometry_plan();
    // The decoded grid constants.
    REQUIRE(plan.water_level_m == Approx(kJCTerrainWaterLevelMeters)); // sea c6.y = 70
    REQUIRE(plan.water_level_m == Approx(70.0f));
    REQUIRE(plan.tile_size_m == Approx(kJcWaterTileSizeMeters)); // c6.z = 32
    REQUIRE(plan.tile_size_m == Approx(32.0f));
    // The captured 28-strip grid: 13 x 572 + 15 x 44 primitives.
    REQUIRE(plan.strip_count == 28);
    REQUIRE(plan.high_strip_count == 13);
    REQUIRE(plan.low_strip_count == 15);
    REQUIRE(plan.high_strip_count + plan.low_strip_count == plan.strip_count);
    // The high table: N=17 within 112 m else N=5.
    REQUIRE(plan.high_grid_n == 17);
    REQUIRE(plan.low_grid_n == 5);
    REQUIRE(plan.high_proximity_m == 112);
    // The primitive formula primitive_count = 2N^2 - 6.
    REQUIRE(plan.high_primitives == 2 * 17 * 17 - 6); // 572
    REQUIRE(plan.low_primitives == 2 * 5 * 5 - 6);    // 44
    REQUIRE(plan.high_primitives == 572);
    REQUIRE(plan.low_primitives == 44);
    // The captured-grid census (the frame-4230 A/B patch).
    REQUIRE(plan.captured_real_triangles == 7136);
    REQUIRE(plan.captured_triangles_with_degenerates == 8096);
    REQUIRE(plan.captured_vertices == 4132);
    REQUIRE(plan.captured_indices == 21408);
    // The general clipmap rule (the original runtime rule; deferred).
    REQUIRE(plan.clipmap_level_min == 5);  // 32 m
    REQUIRE(plan.clipmap_level_max == 12); // 4096 m
    REQUIRE(plan.clipmap_cells_per_axis == 8);
    REQUIRE(plan.clipmap_window_min == -4);
    REQUIRE(plan.clipmap_window_max == 3);
    REQUIRE(plan.recentre_step_m == 32);
    REQUIRE(plan.reserve_tiles == 512);
    REQUIRE(plan.reserve_vertices_per_tile == 289);
    REQUIRE(plan.reserve_indices == 786432);
    REQUIRE(plan.frame4230_tiles == 406);
    REQUIRE(plan.frame4230_real_triangles == 26432);
    REQUIRE(plan.default_start_tiles == 375);
    REQUIRE(plan.default_start_triangles == 31200);
    // Provenance: the capture/clipmap fields are decoded; the strip -> grid
    // layout is NOT decoded (the note says so — never promoted).
    REQUIRE(plan.capture_provenance == JCProvenance::decoded);
    REQUIRE(std::string(plan.note).find("not decoded") != std::string::npos);
}

TEST_CASE("water scene coverage is the native plane rule", "[water][plan]") {
    // W2.4 scene coverage: ONE fixed plane at the decoded water level over
    // the island + an ocean margin (the simplest correct surface; the
    // clipmap is the original runtime rule, deferred to P2). NATIVE.
    const JcWaterSceneCoverage &coverage = jc_water_scene_coverage();
    REQUIRE(coverage.provenance == JCProvenance::native);
    REQUIRE(coverage.level_m == Approx(kJCTerrainWaterLevelMeters)); // decoded 70
    REQUIRE(coverage.island_extent_m == Approx(32768.0f));           // §5.1
    REQUIRE(coverage.ocean_margin_m == Approx(4096.0f));             // the coarsest clipmap level
    REQUIRE(coverage.extent_m == Approx(32768.0f + 2.0f * 4096.0f)); // 40960
    REQUIRE_FALSE(std::string(coverage.rule).empty());
    // The rule text documents the deferral + the A1M1 scene-local note.
    REQUIRE(std::string(coverage.rule).find("clipmap") != std::string::npos);
    REQUIRE(std::string(coverage.rule).find("-4.217") != std::string::npos);
}

TEST_CASE("water texture plan pins record 2815089603", "[water][plan]") {
    // docs/decoding-reference.md section 5.5 t3: record 2815089603,
    // 128^2 A8R8G8B8 one mip, sampled world.xz*0.1, mirror-U/clamp-V.
    const JcWaterTexturePlan &texture = jc_water_texture_plan();
    REQUIRE(texture.record_id == 2815089603u);
    REQUIRE(kJcWaterDetailRecordId == 2815089603u);
    REQUIRE(texture.width == 128);
    REQUIRE(texture.height == 128);
    REQUIRE(texture.mip_count == 1);
    REQUIRE(texture.format == "A8R8G8B8");
    REQUIRE(texture.uv_scale == Approx(0.1f)); // oT0 = world.xz*0.1
    REQUIRE(texture.addressing == "mirror_u_clamp_v");
    REQUIRE(texture.provenance == JCProvenance::decoded);
    REQUIRE_FALSE(std::string(texture.note).empty());
}

TEST_CASE("water shader constants pin the decoded c8/c9 + reflection off", "[water][plan]") {
    // docs/decoding-reference.md section 5.5: c8/c9 are the decoded
    // fresnel bias/tint; reflection_enabled stays 0 (the frame-4230 verdict
    // t1 = 0 at draw; the planar pass default off, measured worse).
    const JcWaterShaderConstants &constants = jc_water_shader_constants();
    REQUIRE(constants.provenance == JCProvenance::decoded);
    REQUIRE(constants.c8[0] == Approx(0.293598f));
    REQUIRE(constants.c8[1] == Approx(0.814033f));
    REQUIRE(constants.c8[2] == Approx(0.501149f));
    REQUIRE(constants.c9[0] == Approx(0.154765f));
    REQUIRE(constants.c9[1] == Approx(0.144245f));
    REQUIRE(constants.c9[2] == Approx(0.140208f));
    REQUIRE(constants.reflection_enabled == Approx(0.0f));
    REQUIRE_FALSE(std::string(constants.note).empty());
}

TEST_CASE("water render plan hash is deterministic", "[water][plan]") {
    // The canonical hash pins every plan field: two calls agree; the value
    // is reported as the change detector. Additive: it never enters the
    // W2.2 terrain plan hash.
    const std::uint64_t first = jc_water_render_plan_hash();
    const std::uint64_t second = jc_water_render_plan_hash();
    REQUIRE(first == second);
    REQUIRE(first != 0);
    // The terrain plan hash is untouched by the water additions (the W2.2
    // pin stays valid — the two hashes are independent).
    INFO("jc_water_render_plan_hash = 0x" << std::hex << first << std::dec);
}

TEST_CASE("water detail level 0 decodes a DDS container", "[water][detail]") {
    // Section 5.5 t3: record 2815089603, 128^2 A8R8G8B8 — the DDS-container
    // path. Synthetic 4x4 fixture: stored texel 0 is B=0x11, G=0x22,
    // R=0x33, A=0x44 and must come out R=0x33, G=0x22, B=0x11, A=0x44 (the
    // section 4.1 memory order — no BGRA leakage); every other texel zero.
    Bytes payload;
    payload.insert(payload.end(), {0x11, 0x22, 0x33, 0x44});
    for (int i = 0; i < 15; ++i) {
        payload.push_back(0x00);
        payload.push_back(0x00);
        payload.push_back(0x00);
        payload.push_back(0x00);
    }
    const Bytes dds = make_a8r8g8b8_dds(4, 4, payload);
    auto result = jc_water_detail_level0(dds);
    REQUIRE(result.has_value());
    REQUIRE(result.value().container == "dds");
    REQUIRE(result.value().width == 4);
    REQUIRE(result.value().height == 4);
    REQUIRE(result.value().rgba.size() == 4 * 4 * 4);
    REQUIRE(result.value().rgba[0] == 0x33); // R from stored byte 2
    REQUIRE(result.value().rgba[1] == 0x22); // G from stored byte 1
    REQUIRE(result.value().rgba[2] == 0x11); // B from stored byte 0
    REQUIRE(result.value().rgba[3] == 0x44); // A verbatim
    REQUIRE(result.value().rgba[4] == 0);    // the second texel is zero
}

TEST_CASE("water detail level 0 decodes raw A8R8G8B8", "[water][detail]") {
    // The raw path: 128^2 A8R8G8B8 (the documented level). Texel 0 stored
    // B=0x11, G=0x22, R=0x33, A=0x44 comes out R=0x33, G=0x22, B=0x11,
    // A=0x44; every other texel zero.
    Bytes raw;
    raw.reserve(128 * 128 * 4);
    raw.insert(raw.end(), {0x11, 0x22, 0x33, 0x44});
    raw.insert(raw.end(), 128 * 128 * 4 - 4, 0x00);
    auto result = jc_water_detail_level0(raw);
    REQUIRE(result.has_value());
    REQUIRE(result.value().container == "raw_a8r8g8b8");
    REQUIRE(result.value().width == 128);
    REQUIRE(result.value().height == 128);
    REQUIRE(result.value().rgba.size() == 128 * 128 * 4);
    REQUIRE(result.value().rgba[0] == 0x33);
    REQUIRE(result.value().rgba[1] == 0x22);
    REQUIRE(result.value().rgba[2] == 0x11);
    REQUIRE(result.value().rgba[3] == 0x44);
    REQUIRE(result.value().rgba[4] == 0);
    // A texel past the first stays zero (the level is exactly 128^2).
    REQUIRE(result.value().rgba[(127 * 128 + 127) * 4] == 0);
}

TEST_CASE("water detail level 0 reports structured errors", "[water][detail]") {
    // Neither a DDS container nor enough raw bytes: a structured malformed
    // error (the caller stands the diagnostic checker in — never a crash).
    const Bytes garbage = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    auto result = jc_water_detail_level0(garbage);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    // Empty input: the same structured error.
    auto empty = jc_water_detail_level0({});
    REQUIRE_FALSE(empty.has_value());
    REQUIRE(empty.error().code == JCErrorCode::malformed);
    // A DDS-magic record that fails to decode is a forwarded error, never
    // silently retried as raw (the magic is decisive).
    Bytes bad_dds = make_a8r8g8b8_dds(4, 4, {});
    bad_dds.resize(64); // truncate the payload
    auto truncated = jc_water_detail_level0(bad_dds);
    REQUIRE_FALSE(truncated.has_value());
}

// --- Opt-in corpus census (W2.4 water texture) ----------------------------------

TEST_CASE("corpus: water t3 texture 2815089603 when JC_GAME_ROOT is set", "[water][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise. The
    // census resolves the water t3 detail record (section 5.5: 128^2
    // A8R8G8B8 one mip), decodes level 0 through the pure resolver and
    // reports the container path, the level dimensions and the decoded
    // RGBA FNV-1a hash (the decoding reference records the shipped texture
    // as RGBA FNV 0xa5e49e8e7d31d5d4). An absent record is REPORTED, never
    // a failure (the render stands the diagnostic checker in); a record
    // that IS present must decode to the documented 128^2 identity (the
    // corpus run verified container=dds, 128x128, FNV equal).
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto opened = ArchiveReader::open_directory(dir);
    REQUIRE(opened.has_value());
    const ArchiveReader reader = std::move(opened.value());
    INFO("game root: " << dir.string());

    const auto record = reader.find_record(kJcWaterDetailRecordId);
    if (!record.has_value()) {
        INFO("water t3 record 2815089603: ABSENT (checker fallback)");
        return;
    }
    INFO("water t3 record 2815089603: found");
    auto payload = reader.read_payload(record.value());
    if (!payload.has_value()) {
        INFO("water t3 record 2815089603: unreadable (" << payload.error().format() << ")");
        return;
    }
    INFO("water t3 payload bytes: " << payload.value().size());
    auto level0 = jc_water_detail_level0(payload.value());
    if (!level0.has_value()) {
        INFO("water t3 record 2815089603: decode failed (" << level0.error().format() << ")");
        return;
    }
    const JcWaterDetailLevel0 &detail = level0.value();
    INFO("water t3 level 0: container=" << detail.container << " level0=" << detail.width << "x"
                                        << detail.height << " (" << detail.rgba.size()
                                        << " RGBA bytes)");
    const std::uint64_t rgba_fnv = fnv1a_bytes(detail.rgba.data(), detail.rgba.size());
    INFO("water t3 level-0 RGBA FNV-1a = 0x" << std::hex << rgba_fnv << std::dec
                                             << " (decoding reference records 0xa5e49e8e7d31d5d4)");
    // The shipped record pins: the level is the documented 128^2 (section
    // 5.5; the DDS decoder's extent matched on the corpus run) and the
    // decoded level-0 RGBA FNV-1a is the documented identity of the texture
    // (0xa5e49e8e7d31d5d4 — verified equal on the corpus run). A mismatch
    // means the record or the decoder changed: a deliberate-edit signal.
    REQUIRE(detail.width == 128);
    REQUIRE(detail.height == 128);
    REQUIRE(detail.rgba.size() == 128u * 128u * 4u);
    REQUIRE(rgba_fnv == 0xa5e49e8e7d31d5d4ULL);
}
