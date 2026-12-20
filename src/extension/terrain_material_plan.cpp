#include "extension/terrain_material_plan.hpp"

#include "assets/texture_decoder.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>

// ---------------------------------------------------------------------------
// W2.2 terrain rendering plan — pure implementation. Evidence: docs/
// decoding-reference.md sections 5.1 (per-chunk UV, chunk layout, atlas),
// 5.2 (ps_1.1 composition, stage map, immediates, decoded sun), 5.3 (layer
// LUT/clamp, BGRA channel offsets, COLOR3/COLOR4), 5.6 (TerrainDetailHighEnd
// overlay), 5.7 (family table) and 5.10 (native sky constants). The
// gdshader files are the decoded composition and are never touched here.
//
// W2.3 sky setup mapping (additive; the W2.2 hash is untouched — it covers
// the plan table + sun/atmosphere constants only): the section 5.10 fog law
// evaluated at the native inputs (jc_sky_fog_mapping) and the
// DirectionalLight3D -Z emission basis (jc_sky_light_basis). Both native.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

constexpr std::string_view kTerrainPs11 = "res://shaders/jc_terrain_ps11.gdshader";
constexpr std::string_view kTerrainOverlay = "res://shaders/jc_terrain_detail_overlay.gdshader";

// Lowercases ASCII letters for the case-insensitive match branch (the same
// rule material_plan.cpp applies to RBMDL material names).
std::string ascii_lower(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char character : name) {
        out.push_back(character >= 'A' && character <= 'Z'
                          ? static_cast<char>(character - 'A' + 'a')
                          : character);
    }
    return out;
}

// Appends bytes to the FNV-1a state (the material_plan.cpp hash rule).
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

// Appends the raw bits of one float to the FNV-1a state.
void fnv_append_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    fnv_append_u32(hash, bits);
}

// The Terrain row's texture slots (§5.2): t0 per-chunk DXT1 base (clamp),
// t1 record 3939513569 (wrapped 8x per chunk, oT1 = oT0*8) and t3 per-chunk
// DXT5 material weights (clamp). t2 is bound by the guest program but never
// read (§5.2) — it is not a slot here, and the row note says so.
const std::array<JcTerrainTextureSlotPlan, 3> kTerrainPs11Slots = {{
    {
        "base",
        "chunk_base",
        0,
        1.0f,
        JCProvenance::decoded,
        "§5.2 t0: per-chunk 128^2 DXT1 base, clamp (the chunk base span, §5.1)",
    },
    {
        "detail",
        "record",
        kJcTerrainDetailRecordId,
        8.0f,
        JCProvenance::decoded,
        "§5.2 t1: record 3939513569, 512^2 A4R4G4B4 far detail, wrapped 8x per "
        "512 m chunk (oT1 = oT0*8); t2 bound but never read — not sampled",
    },
    {
        "weight",
        "chunk_weight",
        0,
        1.0f,
        JCProvenance::decoded,
        "§5.2 t3: per-chunk 128^2 DXT5 material weights, clamp (the chunk "
        "normal span, §5.1; t3.a drives the road mask)",
    },
}};

// The overlay row's texture slots (§5.6): stage0 record 1263544629 (2048^2
// DXT1, runtime mip2, t0 UV = v0*4) and the projected shadow mask (white
// clear = 1.0; the captured mask state is 99.57% white — the white 1x1 bind
// keeps the mask term at its captured state; the UV wiring is deferred).
const std::array<JcTerrainTextureSlotPlan, 2> kTerrainOverlaySlots = {{
    {
        "overlay",
        "record",
        kJcTerrainOverlayRecordId,
        4.0f,
        JCProvenance::decoded,
        "§5.6 stage0: record 1263544629, 2048^2 DXT1, 12 mips, runtime mip2; "
        "t0 UV = v0*4",
    },
    {
        "shadow_mask",
        "white_clear",
        0,
        1.0f,
        JCProvenance::native,
        "§5.6 projected shadow mask, white clear = 1.0 (captured 99.57% white); "
        "light-space UV wiring deferred — bind a white 1x1 (native fallback)",
    },
}};

// The complete terrain plan table, in section order (Terrain §5.2, then
// TerrainDetailHighEnd §5.6). Mapping provenance is decoded where the
// section pairs the family with the translated shader (godot/shaders/
// README.md family map); blend provenance is decoded where the section
// states the mode (§5.2 opaque draw; §5.6 SRCALPHA/INVSRCALPHA/ADD).
const std::array<JcTerrainShaderPlan, 2> kTerrainPlanTable = {{
    {
        "Terrain",
        kTerrainPs11,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::decoded,
        kTerrainPs11Slots,
        8.0f,                 // detail_uv_scale: oT1 = oT0*8 (§5.2)
        {0.3f, 0.26f, 0.22f}, // road_color_c4 (§5.2 c4 rgb)
        0.25f,                // mask_bias_c6_a (§5.2 c6.a)
        1.666666f,            // mask_scale_c7_a (§5.2 c7.a)
        {},                   // overlay_c20: unused
        0.0f,                 // mask_term_base: unused
        0.0f,                 // mask_term_scale: unused
        0.0f,                 // fade_start_m: unused
        {},                   // overlay_tiles: unused
        {},                   // overlay_extent_m: unused
        0.0f,                 // overlay_tile_m: unused
        {},                   // overlay_grid_verts: unused
        0.0f,                 // overlay_grid_spacing_m: unused
        0,                    // overlay_texture_mip: unused
        false,                // uses_color3: §5.2 reads no COLOR
        false,                // uses_color4: §5.2 reads no COLOR
        true,                 // per_chunk_textures (§5.1 chunk spans)
        512.0f,               // chunk_uv_denominator (§5.1)
        false,                // detail_overlay
        JCProvenance::decoded,
        "§5.2 ps_1.1 composition + decoded sun; per-chunk UV (world - "
        "chunk_origin)/512 (§5.1); t2 never read; the decoded sun rides the "
        "shader's own uniforms (unshaded)",
    },
    {
        "TerrainDetailHighEnd",
        kTerrainOverlay,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::decoded,
        kTerrainOverlaySlots,
        4.0f, // detail_uv_scale: t0 = v0*4 (§5.6)
        {},
        0.0f,
        0.0f,                             // ps_1.1 fields: unused
        {0.207081f, 0.22173f, 0.204151f}, // overlay_c20 (§5.6)
        0.6f,                             // mask_term_base (§5.6 c4.w)
        0.4f,                             // mask_term_scale (§5.6 -c5.w)
        32.0f,                            // fade_start_m (§5.6 dist/32)
        {2.0f, 3.0f},                     // overlay_tiles (§5.6)
        {128.0f, 192.0f},                 // overlay_extent_m (§5.6)
        64.0f,                            // overlay_tile_m (§5.6)
        {17.0f, 17.0f},                   // overlay_grid_verts (§5.6)
        4.0f,                             // overlay_grid_spacing_m (§5.6)
        2,                                // overlay_texture_mip (§5.6 mip2)
        true,                             // uses_color3 (§5.6 COLOR3.x -> COLOR.x)
        true,                             // uses_color4 (§5.6 COLOR4.x; uniform fallback)
        false,                            // per_chunk_textures: camera-follow grid
        0.0f,                             // chunk UV: not chunk-bound (§5.6)
        true,                             // detail_overlay
        JCProvenance::decoded,
        "§5.6 TerrainDetailHighEnd: 2x3 tiles 128x192 m, 17x17 verts at 4 m; "
        "policy opt-in (the 32-64 m fade leaves the overlay transparent at "
        "the frame-4230 eye; A/B/opt-in); the overlay mesh is deferred runtime "
        "geometry (camera-follow grid, W2.5 wiring); COLOR4 arrives as a "
        "uniform (Godot has no second COLOR stream — native fallback)",
    },
}};

// The generic fallback row for unrecognised terrain names (never a crash,
// never a fabrication; the caller keeps its StandardMaterial3D).
const JcTerrainShaderPlan kTerrainFallbackPlan = {
    "*",
    {},
    JcMaterialBlendPolicy::Opaque,
    JCProvenance::native,
    {},
    0.0f,
    {},
    0.0f,
    0.0f,
    {},
    0.0f,
    0.0f,
    0.0f,
    {},
    {},
    0.0f,
    {},
    0.0f,
    0,
    false,
    false,
    false,
    0.0f,
    false,
    JCProvenance::native,
    "unrecognised terrain material name: StandardMaterial3D fallback (native)",
};

} // namespace

std::span<const JcTerrainShaderPlan> jc_terrain_plan_table() noexcept {
    return std::span<const JcTerrainShaderPlan>(kTerrainPlanTable.data(), kTerrainPlanTable.size());
}

const JcTerrainShaderPlan &jc_terrain_plan_for_name(std::string_view name) noexcept {
    for (const JcTerrainShaderPlan &row : kTerrainPlanTable) {
        if (row.family == name) {
            return row;
        }
    }
    const std::string lowered = ascii_lower(name);
    for (const JcTerrainShaderPlan &row : kTerrainPlanTable) {
        if (ascii_lower(row.family) == lowered) {
            return row;
        }
    }
    return kTerrainFallbackPlan;
}

const JcTerrainSunConstants &jc_terrain_sun_constants() noexcept {
    // Decoded sun (§5.2; terrain.hpp kTerrainSunLight4230). to_sun is the
    // negated travel; ambient+diffuse = c3 up to the 7e-6 source rounding
    // the shader keeps verbatim.
    static const JcTerrainSunConstants kSun = {
        {-0.293697f, -0.813998f, -0.501149f}, // travel
        {0.293697f, 0.813998f, 0.501149f},    // to_sun
        {0.386907f, 0.360614f, 0.350512f},    // diffuse
        {0.276105f, 0.295636f, 0.272198f},    // ambient
        JCProvenance::decoded,
    };
    return kSun;
}

const JcSkyAtmosphereConstants &jc_sky_atmosphere_constants() noexcept {
    // Native sky/atmosphere constants (§5.10). No shipped day/weather/
    // time-of-day table exists; these are the repository's procedural
    // constants — native, never promoted to decoded.
    static const JcSkyAtmosphereConstants kSky = {
        {-0.45f, 0.85f, 0.55f}, // sun_direction (raw, unnormalized)
        0.85f,                  // sun_intensity
        {0.16f, 0.34f, 0.64f},  // zenith
        {0.64f, 0.71f, 0.77f},  // horizon/fog
        {0.20f, 0.19f, 0.17f},  // ground ambient
        {0.38f, 0.44f, 0.52f},  // sky ambient
        {1.00f, 0.96f, 0.88f},  // mesh sun colour
        JCProvenance::native,
    };
    return kSky;
}

std::array<float, 3> jc_sky_sun_direction() noexcept {
    const std::array<float, 3> raw = jc_sky_atmosphere_constants().sun_direction;
    const double length =
        std::sqrt(static_cast<double>(raw[0]) * raw[0] + static_cast<double>(raw[1]) * raw[1] +
                  static_cast<double>(raw[2]) * raw[2]);
    if (length <= 0.0) {
        return {0.0f, 0.0f, 0.0f}; // never a NaN (defensive; the table is fixed)
    }
    return {static_cast<float>(raw[0] / length), static_cast<float>(raw[1] / length),
            static_cast<float>(raw[2] / length)};
}

JcDirectionalLightSetup jc_directional_light_setup() noexcept {
    JcDirectionalLightSetup setup;
    setup.direction = jc_sky_sun_direction();
    setup.energy = jc_sky_atmosphere_constants().sun_intensity;
    setup.color = jc_sky_atmosphere_constants().mesh_sun_color;
    setup.provenance = "native";
    setup.note = "§5.10 native sun (no shipped day/weather table); Godot "
                 "DirectionalLight3D emits along the node's -Z axis (W2.3 "
                 "builds the basis; frontend-verified). Decoded mesh-light "
                 "alternative: §5.2 to-sun, carried by the terrain shader "
                 "itself (unshaded).";
    return setup;
}

JcSkyFogMapping jc_sky_fog_mapping(float far_m, float terrain_horizontal_radius_m) noexcept {
    // The section 5.10 law: fog_end = min(0.9*far, 1.25*radius) clamped
    // [8, far]; fog_start = 0.45*fog_end. Defensive totals: a far below the
    // law's own floor (8 m) clamps up to 8; a non-positive radius collapses
    // the min to the floor. Never a NaN.
    JcSkyFogMapping mapping;
    const float effective_far = std::max(far_m, 8.0f);
    const float raw_end = std::min(0.9f * effective_far, 1.25f * terrain_horizontal_radius_m);
    mapping.fog_end_m = std::clamp(raw_end, 8.0f, effective_far);
    mapping.fog_start_m = 0.45f * mapping.fog_end_m;
    mapping.godot_depth_curve = 1.0f; // linear: the law states only start/end
    mapping.law = "§5.10: fog_end=min(0.9*far,1.25*terrain_horizontal_radius) "
                  "clamped [8,far]; fog_start=0.45*fog_end";
    mapping.godot_note = "Godot 4.4 Environment FOG_MODE_DEPTH maps the native pair directly: "
                         "fog_depth_begin=fog_start, fog_depth_end=fog_end, linear curve "
                         "(fog_depth_curve=1.0); the fog tint uses the §5.10 horizon/fog "
                         "colour. Native mapping (no shipped fog table exists).";
    mapping.provenance = JCProvenance::native;
    return mapping;
}

JcSkyLightBasis jc_sky_light_basis(std::array<float, 3> to_sun_direction) noexcept {
    // Right-handed orthonormal basis with +Z along the to-sun direction
    // (the node emits along -Z, so the light travels -to_sun: from the sun
    // down to the scene). up_ref falls back to +X when the direction is
    // within 1e-6 of the world up (the section 5.10 vector is not); a zero
    // direction yields the identity (defensive; never a NaN).
    JcSkyLightBasis basis;
    basis.note = "Godot DirectionalLight3D emits along the node's -Z axis; the basis "
                 "puts +Z along the §5.10 unit to-sun direction, so the emission "
                 "(-Z) is -to_sun (sun -> scene). Right-handed: x = normalize(cross(up, "
                 "z)), y = cross(z, x); up_ref = (0,1,0), falling back to (1,0,0) "
                 "when z is within 1e-6 of up_ref.";
    basis.provenance = JCProvenance::native;

    std::array<float, 3> z = to_sun_direction;
    const double z_length =
        std::sqrt(static_cast<double>(z[0]) * z[0] + static_cast<double>(z[1]) * z[1] +
                  static_cast<double>(z[2]) * z[2]);
    if (z_length <= 0.0) {
        return basis; // identity (defensive; the fixed table never yields zero)
    }
    for (float &axis : z) {
        axis = static_cast<float>(static_cast<double>(axis) / z_length);
    }
    // x = cross(up_ref, z); up_ref = (0,1,0) unless z is near-parallel to it
    // (|cross((0,1,0), z)| = sqrt(z0^2 + z2^2)), then (1,0,0).
    std::array<float, 3> up_ref = {0.0f, 1.0f, 0.0f};
    const double cross_length =
        std::sqrt(static_cast<double>(z[0]) * z[0] + static_cast<double>(z[2]) * z[2]);
    if (cross_length < 1e-6) {
        up_ref = {1.0f, 0.0f, 0.0f};
    }
    std::array<float, 3> x = {
        up_ref[1] * z[2] - up_ref[2] * z[1],
        up_ref[2] * z[0] - up_ref[0] * z[2],
        up_ref[0] * z[1] - up_ref[1] * z[0],
    };
    const double x_length =
        std::sqrt(static_cast<double>(x[0]) * x[0] + static_cast<double>(x[1]) * x[1] +
                  static_cast<double>(x[2]) * x[2]);
    if (x_length <= 0.0) {
        return basis; // identity (unreachable for a unit z with a valid ref)
    }
    for (float &axis : x) {
        axis = static_cast<float>(static_cast<double>(axis) / x_length);
    }
    // y = cross(z, x)
    std::array<float, 3> y = {z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2],
                              z[0] * x[1] - z[1] * x[0]};
    basis.x_axis = x;
    basis.y_axis = y;
    basis.z_axis = z;
    return basis;
}

JCResult<JcTerrainDetailLevel0>
jc_terrain_detail_level0(std::span<const std::uint8_t> record_bytes) {
    using Res = JCResult<JcTerrainDetailLevel0>;
    // Path (a): a DDS container ("DDS " magic — the section 5.2 "only such
    // DDS" reading). The level-0 extent is the decoder's; the section
    // documents 512^2 with 10 mips.
    if (record_bytes.size() >= 4 && std::memcmp(record_bytes.data(), "DDS ", 4) == 0) {
        auto decoded = jc_decode_dds(record_bytes, "terrain_detail_t1");
        if (decoded.has_value()) {
            const Texture &texture = decoded.value();
            const TextureLevel &level = texture.level(0, 0);
            JcTerrainDetailLevel0 out;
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
    // Path (b): raw 512^2 A4R4G4B4 (the section 4.1 nibble rule: every u16
    // expands by jc_expand_4444; the level is the documented 512^2).
    constexpr std::uint32_t kDetailSide = 512;
    constexpr std::size_t kRawBytes = static_cast<std::size_t>(kDetailSide) * kDetailSide * 2;
    if (record_bytes.size() < kRawBytes) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "terrain_material_plan";
        error.offset = record_bytes.size();
        error.reason = "terrain detail record is neither a DDS nor " + std::to_string(kRawBytes) +
                       " raw A4R4G4B4 bytes";
        return Res::err(std::move(error));
    }
    JcTerrainDetailLevel0 out;
    out.rgba.resize(static_cast<std::size_t>(kDetailSide) * kDetailSide * 4);
    out.container = "raw_a4r4g4b4";
    out.width = kDetailSide;
    out.height = kDetailSide;
    for (std::uint32_t y = 0; y < kDetailSide; ++y) {
        for (std::uint32_t x = 0; x < kDetailSide; ++x) {
            const std::size_t source = (static_cast<std::size_t>(y) * kDetailSide + x) * 2;
            const std::uint16_t word = static_cast<std::uint16_t>(
                static_cast<std::uint16_t>(record_bytes[source]) |
                static_cast<std::uint16_t>(record_bytes[source + 1] << 8));
            const Rgba8 color = jc_expand_4444(word);
            std::uint8_t *out_pixel =
                &out.rgba[(static_cast<std::size_t>(y) * kDetailSide + x) * 4];
            out_pixel[0] = color.r;
            out_pixel[1] = color.g;
            out_pixel[2] = color.b;
            out_pixel[3] = color.a;
        }
    }
    return Res::ok(std::move(out));
}

std::uint64_t jc_terrain_plan_table_hash() noexcept {
    // FNV-1a over the canonical encoding of every row field and slot, in
    // table order (the material_plan.cpp hash rule: fields separated by a
    // 0xFF byte so no two tables collide by field-boundary shift), followed
    // by the sun/atmosphere constants (the seam W2.3 pins against).
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_terrain_plan_table/v1");
    const std::uint32_t count = static_cast<std::uint32_t>(kTerrainPlanTable.size());
    fnv_append_u32(hash, count);
    for (const JcTerrainShaderPlan &row : kTerrainPlanTable) {
        fnv_append(hash, row.family);
        fnv_append(hash, "\xff");
        fnv_append(hash, row.shader);
        fnv_append(hash, "\xff");
        const std::uint8_t policy = static_cast<std::uint8_t>(row.blend);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&policy), 1));
        const std::uint8_t blend_prov = static_cast<std::uint8_t>(row.blend_provenance);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&blend_prov), 1));
        const std::uint8_t mapping_prov = static_cast<std::uint8_t>(row.mapping_provenance);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&mapping_prov), 1));
        const std::uint8_t flags = static_cast<std::uint8_t>(
            (row.uses_color3 ? 1u : 0u) | (row.uses_color4 ? 2u : 0u) |
            (row.per_chunk_textures ? 4u : 0u) | (row.detail_overlay ? 8u : 0u));
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&flags), 1));
        fnv_append_f32(hash, row.detail_uv_scale);
        for (const float value : row.road_color_c4) {
            fnv_append_f32(hash, value);
        }
        fnv_append_f32(hash, row.mask_bias_c6_a);
        fnv_append_f32(hash, row.mask_scale_c7_a);
        for (const float value : row.overlay_c20) {
            fnv_append_f32(hash, value);
        }
        fnv_append_f32(hash, row.mask_term_base);
        fnv_append_f32(hash, row.mask_term_scale);
        fnv_append_f32(hash, row.fade_start_m);
        for (const float value : row.overlay_tiles) {
            fnv_append_f32(hash, value);
        }
        for (const float value : row.overlay_extent_m) {
            fnv_append_f32(hash, value);
        }
        fnv_append_f32(hash, row.overlay_tile_m);
        for (const float value : row.overlay_grid_verts) {
            fnv_append_f32(hash, value);
        }
        fnv_append_f32(hash, row.overlay_grid_spacing_m);
        fnv_append_u32(hash, static_cast<std::uint32_t>(row.overlay_texture_mip));
        fnv_append_f32(hash, row.chunk_uv_denominator);
        // The slots (count, then each slot's fields).
        const std::uint32_t slot_count = static_cast<std::uint32_t>(row.slots.size());
        fnv_append_u32(hash, slot_count);
        for (const JcTerrainTextureSlotPlan &slot : row.slots) {
            fnv_append(hash, slot.slot);
            fnv_append(hash, "\xff");
            fnv_append(hash, slot.source);
            fnv_append(hash, "\xff");
            fnv_append_u32(hash, slot.record_id);
            fnv_append_f32(hash, slot.uv_scale);
            const std::uint8_t slot_prov = static_cast<std::uint8_t>(slot.provenance);
            fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&slot_prov), 1));
            fnv_append(hash, "\xff");
            fnv_append(hash, slot.note);
            fnv_append(hash, "\xff");
        }
        fnv_append(hash, "\xff");
        fnv_append(hash, row.note);
        fnv_append(hash, "\xff");
    }
    // The sun/atmosphere seam (deterministic; the W2.3 pins read this).
    const JcTerrainSunConstants &sun = jc_terrain_sun_constants();
    for (const float value : sun.travel) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sun.to_sun) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sun.diffuse) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sun.ambient) {
        fnv_append_f32(hash, value);
    }
    const JcSkyAtmosphereConstants &sky = jc_sky_atmosphere_constants();
    for (const float value : sky.sun_direction) {
        fnv_append_f32(hash, value);
    }
    fnv_append_f32(hash, sky.sun_intensity);
    for (const float value : sky.zenith) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sky.horizon_fog) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sky.ground_ambient) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sky.sky_ambient) {
        fnv_append_f32(hash, value);
    }
    for (const float value : sky.mesh_sun_color) {
        fnv_append_f32(hash, value);
    }
    return hash;
}

} // namespace just_godot
