// Terrain render plan seam tests (docs/playability-plan.md W2.2): the pure
// terrain family -> shader mapping table (docs/decoding-reference.md sections
// 5.1/5.2/5.3/5.6/5.7 evidence), the texture-slot/UV/COLOR3/COLOR4 pins, the
// decoded sun + native sky constants (sections 5.2/5.10 — the W2.3 seam), the
// canonical table hash and the terrain detail (t1) level-0 resolver (DDS
// container or raw A4R4G4B4). Fixtures are synthetic bytes only (CI-safe, no
// original assets); the corpus census lives in test_streaming_wiring.cpp.
//
// terrain_material_plan.cpp is the pure planning half (no Godot types), so
// these tests link no engine; the Godot-side builders (JCMaterialBuilder::
// build_terrain_ps11_material / build_terrain_overlay_material /
// terrain_render_report) are covered by the extension smoke test and
// godot/tests/test_terrain_render.gd.

#include "extension/terrain_material_plan.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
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
// (the test_texture_decoder.cpp fixture rule). A4R4G4B4 pixel format:
// RGB flag + 16-bit masks r 0x0f00 / g 0x00f0 / b 0x000f / a 0xf000.
Bytes make_a4r4g4b4_dds(std::uint32_t width, std::uint32_t height, const Bytes &payload) {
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
        put_u32(out, 0);       // reserved1[11]
    put_u32(out, 32);          // pixel format size
    put_u32(out, 0x00000040u); // DDPCAPS_RGB
    put_u32(out, 0);           // fourcc (mask-driven)
    put_u32(out, 16);          // bits
    put_u32(out, 0x00000f00u); // rmask
    put_u32(out, 0x000000f0u); // gmask
    put_u32(out, 0x0000000fu); // bmask
    put_u32(out, 0x0000f000u); // amask
    put_u32(out, 0x00001000u); // dwCaps (DDSCAPS_TEXTURE)
    put_u32(out, 0);           // caps2
    put_u32(out, 0);           // caps3
    put_u32(out, 0);           // caps4
    put_u32(out, 0);           // reserved2
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// The section 4.1 4:4:4:4 expansion: every nibble scales by 17
// (jc_expand_4444: r = (w>>8)&0xf, g = (w>>4)&0xf, b = w&0xf, a = w>>12).
std::uint8_t nibble(int value) {
    return static_cast<std::uint8_t>(value * 17);
}

} // namespace

TEST_CASE("terrain plan table covers both terrain families", "[terrain][plan]") {
    // docs/decoding-reference.md section 5.2 (Terrain, ps_1.1) and section
    // 5.6 (TerrainDetailHighEnd overlay): the two terrain material families
    // the W2.2 render consumes, each mapped to its translated shader.
    const auto table = jc_terrain_plan_table();
    REQUIRE(table.size() == 2);
    REQUIRE(table[0].family == "Terrain");
    REQUIRE(table[0].shader == "res://shaders/jc_terrain_ps11.gdshader");
    REQUIRE(table[1].family == "TerrainDetailHighEnd");
    REQUIRE(table[1].shader == "res://shaders/jc_terrain_detail_overlay.gdshader");
    // No gaps: every row maps a shader and carries a decoded label + note.
    for (const JcTerrainShaderPlan &row : table) {
        INFO("row " << row.family);
        REQUIRE_FALSE(row.shader.empty());
        REQUIRE(row.mapping_provenance == JCProvenance::decoded);
        REQUIRE_FALSE(row.note.empty());
        REQUIRE_FALSE(row.slots.empty());
    }
    // The overlay row is flagged; the ps_1.1 row is not.
    REQUIRE_FALSE(table[0].detail_overlay);
    REQUIRE(table[1].detail_overlay);
}

TEST_CASE("terrain plan texture slots follow sections 5.2/5.6", "[terrain][plan]") {
    const auto table = jc_terrain_plan_table();
    // Terrain (§5.2): t0 per-chunk DXT1 base, t1 record 3939513569 wrapped
    // 8x per chunk, t3 per-chunk DXT5 weights. t2 is bound but never read —
    // not a slot (the row note says so).
    const JcTerrainShaderPlan &terrain = table[0];
    REQUIRE(terrain.slots.size() == 3);
    REQUIRE(terrain.slots[0].slot == "base");
    REQUIRE(terrain.slots[0].source == "chunk_base");
    REQUIRE(terrain.slots[0].record_id == 0u);
    REQUIRE(terrain.slots[0].uv_scale == Approx(1.0f));
    REQUIRE(terrain.slots[0].provenance == JCProvenance::decoded);
    REQUIRE(terrain.slots[1].slot == "detail");
    REQUIRE(terrain.slots[1].source == "record");
    REQUIRE(terrain.slots[1].record_id == 3939513569u);
    REQUIRE(terrain.slots[1].uv_scale == Approx(8.0f)); // oT1 = oT0*8 (§5.2)
    REQUIRE(terrain.slots[1].provenance == JCProvenance::decoded);
    REQUIRE(terrain.slots[2].slot == "weight");
    REQUIRE(terrain.slots[2].source == "chunk_weight");
    REQUIRE(terrain.slots[2].record_id == 0u);
    REQUIRE(terrain.slots[2].uv_scale == Approx(1.0f));
    REQUIRE(terrain.slots[2].provenance == JCProvenance::decoded);
    REQUIRE(std::string(terrain.note).find("never read") != std::string::npos);
    // Overlay (§5.6): stage0 record 1263544629 at v0*4 + the white-clear
    // shadow mask (native fallback wiring).
    const JcTerrainShaderPlan &overlay = table[1];
    REQUIRE(overlay.slots.size() == 2);
    REQUIRE(overlay.slots[0].slot == "overlay");
    REQUIRE(overlay.slots[0].source == "record");
    REQUIRE(overlay.slots[0].record_id == 1263544629u);
    REQUIRE(overlay.slots[0].uv_scale == Approx(4.0f)); // t0 = v0*4 (§5.6)
    REQUIRE(overlay.slots[0].provenance == JCProvenance::decoded);
    REQUIRE(overlay.slots[1].slot == "shadow_mask");
    REQUIRE(overlay.slots[1].source == "white_clear");
    REQUIRE(overlay.slots[1].provenance == JCProvenance::native);
    // The record-id constants match the decoded evidence.
    REQUIRE(kJcTerrainDetailRecordId == 3939513569u);
    REQUIRE(kJcTerrainOverlayRecordId == 1263544629u);
    REQUIRE(kJcTerrainAtlasRecordId == 3944103529u);
}

TEST_CASE("terrain UV and vertex colour flags follow sections 5.1/5.2/5.3/5.6", "[terrain][plan]") {
    const auto table = jc_terrain_plan_table();
    // Section 5.1: per-chunk UV (world - chunk_origin) / 512.
    REQUIRE(table[0].per_chunk_textures);
    REQUIRE(table[0].chunk_uv_denominator == Approx(512.0f));
    // Section 5.2: the ps_1.1 program reads no COLOR streams; the detail
    // wrap is 8x per chunk.
    REQUIRE_FALSE(table[0].uses_color3);
    REQUIRE_FALSE(table[0].uses_color4);
    REQUIRE(table[0].detail_uv_scale == Approx(8.0f));
    // Section 5.2 decoded immediates (c4 rgb / c6.a / c7.a).
    REQUIRE(table[0].road_color_c4[0] == Approx(0.3f));
    REQUIRE(table[0].road_color_c4[1] == Approx(0.26f));
    REQUIRE(table[0].road_color_c4[2] == Approx(0.22f));
    REQUIRE(table[0].mask_bias_c6_a == Approx(0.25f));
    REQUIRE(table[0].mask_scale_c7_a == Approx(1.666666f));
    // Section 5.6: the overlay streams carry COLOR3.x (stream1) and COLOR4
    // (stream2); the decoded constants c20 / mask term / fade / grid.
    REQUIRE(table[1].uses_color3);
    REQUIRE(table[1].uses_color4);
    REQUIRE(table[1].detail_uv_scale == Approx(4.0f));
    REQUIRE(table[1].overlay_c20[0] == Approx(0.207081f));
    REQUIRE(table[1].overlay_c20[1] == Approx(0.22173f));
    REQUIRE(table[1].overlay_c20[2] == Approx(0.204151f));
    REQUIRE(table[1].mask_term_base == Approx(0.6f));
    REQUIRE(table[1].mask_term_scale == Approx(0.4f));
    REQUIRE(table[1].fade_start_m == Approx(32.0f));
    REQUIRE(table[1].overlay_tiles[0] == Approx(2.0f));
    REQUIRE(table[1].overlay_tiles[1] == Approx(3.0f));
    REQUIRE(table[1].overlay_extent_m[0] == Approx(128.0f));
    REQUIRE(table[1].overlay_extent_m[1] == Approx(192.0f));
    REQUIRE(table[1].overlay_tile_m == Approx(64.0f));
    REQUIRE(table[1].overlay_grid_verts[0] == Approx(17.0f));
    REQUIRE(table[1].overlay_grid_verts[1] == Approx(17.0f));
    REQUIRE(table[1].overlay_grid_spacing_m == Approx(4.0f));
    REQUIRE(table[1].overlay_texture_mip == 2);
    // Section 5.3: the Layer -> BGRA channel offsets.
    const std::int32_t expected[8] = {2, 1, 0, 3, 6, 5, 4, 7};
    for (std::uint8_t layer = 0; layer < 8; ++layer) {
        INFO("layer " << static_cast<int>(layer));
        REQUIRE(jc_terrain_layer_channel_offset(layer) == expected[layer]);
    }
    REQUIRE(jc_terrain_layer_channel_offset(8) == -1);
    REQUIRE(jc_terrain_layer_channel_offset(255) == -1);
}

TEST_CASE("terrain blend policy follows sections 5.2/5.6", "[terrain][plan]") {
    const auto table = jc_terrain_plan_table();
    // Section 5.2: the ps_1.1 draw is opaque (no ALPHA blend; r0.a is the
    // road mask, the draw is opaque).
    REQUIRE(table[0].blend == JcMaterialBlendPolicy::Opaque);
    REQUIRE(table[0].blend_provenance == JCProvenance::decoded);
    // Section 5.6: the overlay blends SRCALPHA/INVSRCALPHA/ADD.
    REQUIRE(table[1].blend == JcMaterialBlendPolicy::AlphaBlend);
    REQUIRE(table[1].blend_provenance == JCProvenance::decoded);
}

TEST_CASE("terrain plan lookup matches case-insensitively and falls back safely",
          "[terrain][plan]") {
    // Exact and other-cased names resolve to their rows.
    REQUIRE(jc_terrain_plan_for_name("Terrain").shader == "res://shaders/jc_terrain_ps11.gdshader");
    REQUIRE(jc_terrain_plan_for_name("terrain").shader == "res://shaders/jc_terrain_ps11.gdshader");
    REQUIRE(jc_terrain_plan_for_name("TERRAIN").shader == "res://shaders/jc_terrain_ps11.gdshader");
    REQUIRE(jc_terrain_plan_for_name("TerrainDetailHighEnd").shader ==
            "res://shaders/jc_terrain_detail_overlay.gdshader");
    REQUIRE(jc_terrain_plan_for_name("terraindetailhighend").detail_overlay);
    // Unrecognised names: the generic fallback row — empty shader, native
    // provenance, non-empty note. Never a crash, never a fabrication.
    const JcTerrainShaderPlan &unknown = jc_terrain_plan_for_name("NotATerrainFamily");
    REQUIRE(unknown.shader.empty());
    REQUIRE(unknown.mapping_provenance == JCProvenance::native);
    REQUIRE_FALSE(unknown.note.empty());
    const JcTerrainShaderPlan &empty = jc_terrain_plan_for_name("");
    REQUIRE(empty.shader.empty());
    REQUIRE(empty.mapping_provenance == JCProvenance::native);
}

TEST_CASE("terrain plan hash is deterministic", "[terrain][plan]") {
    // The canonical hash pins every row field, slot and the sun/atmosphere
    // seam: two calls agree; the value is reported as the change detector.
    const std::uint64_t first = jc_terrain_plan_table_hash();
    const std::uint64_t second = jc_terrain_plan_table_hash();
    REQUIRE(first == second);
    INFO("jc_terrain_plan_table_hash = 0x" << std::hex << first << std::dec);
}

TEST_CASE("decoded sun constants are pinned (section 5.2)", "[terrain][sun]") {
    // docs/decoding-reference.md section 5.2 decoded sun (terrain.hpp
    // kTerrainSunLight4230): travel, to-sun (the negated travel), diffuse,
    // ambient. Exact values; decoded provenance.
    const JcTerrainSunConstants &sun = jc_terrain_sun_constants();
    REQUIRE(sun.travel[0] == Approx(-0.293697f));
    REQUIRE(sun.travel[1] == Approx(-0.813998f));
    REQUIRE(sun.travel[2] == Approx(-0.501149f));
    REQUIRE(sun.to_sun[0] == Approx(0.293697f));
    REQUIRE(sun.to_sun[1] == Approx(0.813998f));
    REQUIRE(sun.to_sun[2] == Approx(0.501149f));
    REQUIRE(sun.diffuse[0] == Approx(0.386907f));
    REQUIRE(sun.diffuse[1] == Approx(0.360614f));
    REQUIRE(sun.diffuse[2] == Approx(0.350512f));
    REQUIRE(sun.ambient[0] == Approx(0.276105f));
    REQUIRE(sun.ambient[1] == Approx(0.295636f));
    REQUIRE(sun.ambient[2] == Approx(0.272198f));
    REQUIRE(sun.provenance == JCProvenance::decoded);
    // to_sun is the negated travel (section 5.2).
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(sun.to_sun[axis] == Approx(-sun.travel[axis]));
    }
    // ambient + diffuse = c3 = (0.663019, 0.65625, 0.622719) up to the 7e-6
    // source rounding the shader keeps verbatim (section 5.2).
    const float c3[3] = {0.663019f, 0.65625f, 0.622719f};
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(sun.ambient[axis] + sun.diffuse[axis] == Approx(c3[axis]).margin(1e-4f));
    }
}

TEST_CASE("native sky constants are pinned (section 5.10)", "[terrain][sun]") {
    // docs/decoding-reference.md section 5.10: NATIVE procedural constants
    // (no shipped day/weather/time-of-day table exists). Never promoted to
    // decoded.
    const JcSkyAtmosphereConstants &sky = jc_sky_atmosphere_constants();
    REQUIRE(sky.provenance == JCProvenance::native);
    REQUIRE(sky.sun_direction[0] == Approx(-0.45f));
    REQUIRE(sky.sun_direction[1] == Approx(0.85f));
    REQUIRE(sky.sun_direction[2] == Approx(0.55f));
    REQUIRE(sky.sun_intensity == Approx(0.85f));
    REQUIRE(sky.zenith[0] == Approx(0.16f));
    REQUIRE(sky.zenith[1] == Approx(0.34f));
    REQUIRE(sky.zenith[2] == Approx(0.64f));
    REQUIRE(sky.horizon_fog[0] == Approx(0.64f));
    REQUIRE(sky.horizon_fog[1] == Approx(0.71f));
    REQUIRE(sky.horizon_fog[2] == Approx(0.77f));
    REQUIRE(sky.ground_ambient[0] == Approx(0.20f));
    REQUIRE(sky.ground_ambient[1] == Approx(0.19f));
    REQUIRE(sky.ground_ambient[2] == Approx(0.17f));
    REQUIRE(sky.sky_ambient[0] == Approx(0.38f));
    REQUIRE(sky.sky_ambient[1] == Approx(0.44f));
    REQUIRE(sky.sky_ambient[2] == Approx(0.52f));
    REQUIRE(sky.mesh_sun_color[0] == Approx(1.00f));
    REQUIRE(sky.mesh_sun_color[1] == Approx(0.96f));
    REQUIRE(sky.mesh_sun_color[2] == Approx(0.88f));
    // The unit direction of the raw section 5.10 vector (deterministic).
    const std::array<float, 3> unit = jc_sky_sun_direction();
    const double length =
        std::sqrt(static_cast<double>(unit[0]) * unit[0] + static_cast<double>(unit[1]) * unit[1] +
                  static_cast<double>(unit[2]) * unit[2]);
    REQUIRE(length == Approx(1.0).margin(1e-5));
    const double raw_length = std::sqrt(0.45 * 0.45 + 0.85 * 0.85 + 0.55 * 0.55);
    REQUIRE(unit[0] == Approx(static_cast<float>(-0.45 / raw_length)).margin(1e-5f));
    REQUIRE(unit[1] == Approx(static_cast<float>(0.85 / raw_length)).margin(1e-5f));
    REQUIRE(unit[2] == Approx(static_cast<float>(0.55 / raw_length)).margin(1e-5f));
}

TEST_CASE("directional light setup is deterministic and native", "[terrain][sun]") {
    // The W2.3 seam: DirectionalLight3D setup data from the section 5.10
    // native sun — direction (unit, to-sun), energy, colour. Deterministic;
    // native provenance (the section 5.10 constants are native).
    const JcDirectionalLightSetup first = jc_directional_light_setup();
    const JcDirectionalLightSetup second = jc_directional_light_setup();
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(first.direction[axis] == second.direction[axis]);
        REQUIRE(first.color[axis] == second.color[axis]);
    }
    REQUIRE(first.energy == second.energy);
    REQUIRE(std::string(first.provenance) == "native");
    REQUIRE_FALSE(std::string(first.note).empty());
    // The setup carries the section 5.10 values.
    REQUIRE(first.energy == Approx(0.85f));
    REQUIRE(first.color[0] == Approx(1.00f));
    REQUIRE(first.color[1] == Approx(0.96f));
    REQUIRE(first.color[2] == Approx(0.88f));
    const std::array<float, 3> unit = jc_sky_sun_direction();
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(first.direction[axis] == unit[axis]);
    }
}

TEST_CASE("sky fog mapping follows the section 5.10 law", "[terrain][sun]") {
    // W2.3: fog_end = min(0.9*far, 1.25*terrain_horizontal_radius) clamped
    // [8, far]; fog_start = 0.45*fog_end. The pinned native inputs: the
    // Godot 4.4 Camera3D default far (4000 m) and the island half extent
    // (16384 m; §5.1's 32768 m island). The values stay native.
    const JcSkyFogMapping fog =
        jc_sky_fog_mapping(kJcSkyDefaultCameraFarM, kJcSkyTerrainHorizontalRadiusM);
    REQUIRE(fog.provenance == JCProvenance::native);
    // min(0.9*4000, 1.25*16384) = min(3600, 20480) = 3600; clamp [8, 4000] -> 3600.
    REQUIRE(fog.fog_end_m == Approx(3600.0f));
    REQUIRE(fog.fog_start_m == Approx(1620.0f));    // 0.45 * 3600
    REQUIRE(fog.godot_depth_curve == Approx(1.0f)); // linear: the law states start/end only
    REQUIRE(std::string(fog.law).find("fog_end") != std::string::npos);
    REQUIRE(std::string(fog.godot_note).find("FOG_MODE_DEPTH") != std::string::npos);
    // A smaller camera far moves the whole ramp (the documented coupling).
    const JcSkyFogMapping small = jc_sky_fog_mapping(1000.0f, kJcSkyTerrainHorizontalRadiusM);
    REQUIRE(small.fog_end_m == Approx(900.0f));
    REQUIRE(small.fog_start_m == Approx(405.0f));
    // A tiny radius collapses the ramp to the law's own floor.
    const JcSkyFogMapping tiny = jc_sky_fog_mapping(4000.0f, 0.0f);
    REQUIRE(tiny.fog_end_m == Approx(8.0f));
    REQUIRE(tiny.fog_start_m == Approx(3.6f));
    // Defensive totals: a far below the floor clamps up to 8; never a NaN.
    const JcSkyFogMapping zero = jc_sky_fog_mapping(0.0f, 16384.0f);
    REQUIRE(zero.fog_end_m == Approx(8.0f));
    REQUIRE(std::isfinite(zero.fog_start_m));
    REQUIRE(std::isfinite(zero.fog_end_m));
    // Determinism: two evaluations agree.
    const JcSkyFogMapping again =
        jc_sky_fog_mapping(kJcSkyDefaultCameraFarM, kJcSkyTerrainHorizontalRadiusM);
    REQUIRE(again.fog_start_m == fog.fog_start_m);
    REQUIRE(again.fog_end_m == fog.fog_end_m);
}

TEST_CASE("sky light basis emits along -Z from the sun direction", "[terrain][sun]") {
    // The W2.2 caveat: Godot's DirectionalLight3D emits along the node's -Z
    // axis. The basis puts +Z along the §5.10 unit to-sun direction, so the
    // emission (-Z) is -to_sun: the light travels from the sun down to the
    // scene. Right-handed + orthonormal; deterministic; native.
    const std::array<float, 3> direction = jc_sky_sun_direction();
    const JcSkyLightBasis basis = jc_sky_light_basis(direction);
    REQUIRE(basis.provenance == JCProvenance::native);
    REQUIRE_FALSE(std::string(basis.note).empty());
    const auto dot = [](const std::array<float, 3> &a, const std::array<float, 3> &b) {
        return static_cast<double>(a[0]) * b[0] + static_cast<double>(a[1]) * b[1] +
               static_cast<double>(a[2]) * b[2];
    };
    const auto cross = [](const std::array<float, 3> &a, const std::array<float, 3> &b) {
        return std::array<float, 3>{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
                                    a[0] * b[1] - a[1] * b[0]};
    };
    // +Z == the unit to-sun direction (jc_sky_sun_direction).
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(basis.z_axis[axis] == Approx(direction[axis]).margin(1e-5f));
    }
    // Orthonormal axes.
    REQUIRE(dot(basis.x_axis, basis.y_axis) == Approx(0.0).margin(1e-5));
    REQUIRE(dot(basis.x_axis, basis.z_axis) == Approx(0.0).margin(1e-5));
    REQUIRE(dot(basis.y_axis, basis.z_axis) == Approx(0.0).margin(1e-5));
    REQUIRE(dot(basis.x_axis, basis.x_axis) == Approx(1.0).margin(1e-5));
    REQUIRE(dot(basis.y_axis, basis.y_axis) == Approx(1.0).margin(1e-5));
    REQUIRE(dot(basis.z_axis, basis.z_axis) == Approx(1.0).margin(1e-5));
    // Right-handed: x cross y == z.
    const std::array<float, 3> x_cross_y = cross(basis.x_axis, basis.y_axis);
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(x_cross_y[axis] == Approx(basis.z_axis[axis]).margin(1e-5f));
    }
    // The emission (-Z) is -to_sun (sun -> scene).
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(-basis.z_axis[axis] == Approx(-direction[axis]).margin(1e-5f));
    }
    // Degenerate totals (never a NaN, never a crash).
    const JcSkyLightBasis zero = jc_sky_light_basis({0.0f, 0.0f, 0.0f});
    REQUIRE(zero.x_axis[0] == Approx(1.0f)); // identity (defensive)
    REQUIRE(zero.y_axis[1] == Approx(1.0f));
    REQUIRE(zero.z_axis[2] == Approx(1.0f));
    // A direction parallel to the world up falls back to the +X reference
    // axis: still orthonormal, +Z along the input.
    const JcSkyLightBasis up = jc_sky_light_basis({0.0f, 1.0f, 0.0f});
    REQUIRE(up.z_axis[1] == Approx(1.0f).margin(1e-5f));
    REQUIRE(dot(up.x_axis, up.z_axis) == Approx(0.0).margin(1e-5));
    REQUIRE(dot(up.y_axis, up.z_axis) == Approx(0.0).margin(1e-5));
    REQUIRE(std::isfinite(up.x_axis[0]));
    REQUIRE(std::isfinite(up.y_axis[1]));
    // Determinism: two evaluations agree.
    const JcSkyLightBasis again = jc_sky_light_basis(direction);
    for (int axis = 0; axis < 3; ++axis) {
        REQUIRE(again.x_axis[axis] == basis.x_axis[axis]);
        REQUIRE(again.y_axis[axis] == basis.y_axis[axis]);
        REQUIRE(again.z_axis[axis] == basis.z_axis[axis]);
    }
}

TEST_CASE("terrain detail level 0 decodes a DDS container", "[terrain][detail]") {
    // Section 5.2 t1: record 3939513569, 512^2 A4R4G4B4 — the DDS-container
    // path ("only such DDS"). Synthetic 4x4 fixture: word 0x1234 expands to
    // r = 2*17, g = 3*17, b = 4*17, a = 1*17 (the section 4.1 nibble rule);
    // every other texel is zero.
    Bytes payload;
    payload.push_back(0x34);
    payload.push_back(0x12); // word 0x1234 LE
    for (int i = 0; i < 15; ++i) {
        payload.push_back(0x00);
        payload.push_back(0x00);
    }
    const Bytes dds = make_a4r4g4b4_dds(4, 4, payload);
    auto result = jc_terrain_detail_level0(dds);
    REQUIRE(result.has_value());
    REQUIRE(result.value().container == "dds");
    REQUIRE(result.value().width == 4);
    REQUIRE(result.value().height == 4);
    REQUIRE(result.value().rgba.size() == 4 * 4 * 4);
    REQUIRE(result.value().rgba[0] == nibble(2));
    REQUIRE(result.value().rgba[1] == nibble(3));
    REQUIRE(result.value().rgba[2] == nibble(4));
    REQUIRE(result.value().rgba[3] == nibble(1));
    REQUIRE(result.value().rgba[4] == 0); // the second texel is zero
}

TEST_CASE("terrain detail level 0 decodes raw A4R4G4B4", "[terrain][detail]") {
    // The raw path: 512^2 A4R4G4B4 (the section 4.1 nibble rule over the
    // documented level). Word 0x5678 at texel 0 expands to r = 6*17,
    // g = 7*17, b = 8*17, a = 5*17; every other texel is zero.
    Bytes raw;
    raw.reserve(512 * 512 * 2);
    raw.push_back(0x78);
    raw.push_back(0x56); // word 0x5678 LE
    raw.insert(raw.end(), 512 * 512 * 2 - 2, 0x00);
    auto result = jc_terrain_detail_level0(raw);
    REQUIRE(result.has_value());
    REQUIRE(result.value().container == "raw_a4r4g4b4");
    REQUIRE(result.value().width == 512);
    REQUIRE(result.value().height == 512);
    REQUIRE(result.value().rgba.size() == 512 * 512 * 4);
    REQUIRE(result.value().rgba[0] == nibble(6));
    REQUIRE(result.value().rgba[1] == nibble(7));
    REQUIRE(result.value().rgba[2] == nibble(8));
    REQUIRE(result.value().rgba[3] == nibble(5));
    REQUIRE(result.value().rgba[4] == 0);
    // A texel past the first word stays zero (the level is exactly 512^2).
    REQUIRE(result.value().rgba[(511 * 512 + 511) * 4] == 0);
}

TEST_CASE("terrain detail level 0 reports structured errors", "[terrain][detail]") {
    // Neither a DDS container nor enough raw bytes: a structured malformed
    // error (the caller stands the diagnostic checker in — never a crash).
    const Bytes garbage = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    auto result = jc_terrain_detail_level0(garbage);
    REQUIRE_FALSE(result.has_value());
    REQUIRE(result.error().code == JCErrorCode::malformed);
    // Empty input: the same structured error.
    auto empty = jc_terrain_detail_level0({});
    REQUIRE_FALSE(empty.has_value());
    REQUIRE(empty.error().code == JCErrorCode::malformed);
    // A DDS-magic record that fails to decode is a forwarded error, never
    // silently retried as raw (the magic is decisive).
    Bytes bad_dds = make_a4r4g4b4_dds(4, 4, {});
    bad_dds.resize(64); // truncate the payload
    auto truncated = jc_terrain_detail_level0(bad_dds);
    REQUIRE_FALSE(truncated.has_value());
}
