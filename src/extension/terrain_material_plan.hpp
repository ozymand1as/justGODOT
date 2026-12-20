#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include "extension/material_plan.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// W2.2 terrain rendering plan — pure plan layer (no Godot types, no I/O, no
// wall clock). The Godot-side ShaderMaterial builder lives in
// extension/material_builder.hpp (build_terrain_ps11_material /
// build_terrain_overlay_material / terrain_render_report); this file is the
// pure half, unit-tested without a running engine
// (tests/cpp/test_terrain_material_plan.cpp).
//
// Evidence: docs/decoding-reference.md
//  - section 5.1 — per-chunk UV (world - chunk_origin) / 512; the chunk
//    layout (1,284-byte material descriptor, geometry, base 128^2 DXT1
//    immediately followed by a 128^2 DXT5 tile); the global landscape atlas
//    record 3944103529 (8192^2 DXT1) as the alternative global source.
//  - section 5.2 — the ps_1.1 composition: stage map t0 (per-chunk DXT1
//    base, clamp) / t1 (record 3939513569, 512^2 A4R4G4B4, wrapped 8x per
//    512 m chunk, oT1 = oT0*8) / t2 (bound but NEVER read — not sampled) /
//    t3 (per-chunk DXT5 material weights, clamp); the ps_1.1 def
//    immediates c3/c4/c6/c7; and the decoded sun (travel, to-sun, diffuse,
//    ambient) with the per-channel attenuation. The program reads no COLOR
//    streams.
//  - section 5.3 — the layer lookup table, the 0..7 runtime clamp, the
//    Layer -> BGRA channel offsets, and the COLOR3/COLOR4 derivations
//    (the derivation helpers live in assets/terrain_chunk_reader.hpp).
//  - section 5.6 — the TerrainDetailHighEnd overlay: stage0 record
//    1263544629 (2048^2 DXT1, runtime mip2), t0 UV = v0*4, c20, the mask
//    term 0.6 + 0.4*mask, the COLOR4.x distance fade, the blend policy and
//    the opt-in policy (at the frame-4230 eye the 32-64 m fade leaves the
//    overlay transparent).
//  - section 5.7 — the material/shader family table (the Terrain family's
//    opaque draw; the generic blend policy paragraph).
//  - section 5.10 — the native sky/atmosphere constants (sun direction +
//    intensity, zenith/horizon/ground/sky colours, mesh sun colour). These
//    are NATIVE, not decoded: no shipped day/weather/time-of-day table
//    exists. The W2.3 sky/atmosphere step consumes this same seam.
//
// Provenance discipline (docs/implementation-plan.md 1.3): every mapping,
// texture slot and constant below carries its section label; the sun travel/
// to-sun/diffuse/ambient are decoded (section 5.2); the section 5.10 sky
// constants and the DirectionalLight3D setup derived from them are native;
// fallbacks are native. A native value is never promoted to decoded.
// ---------------------------------------------------------------------------

namespace just_godot {

// Decoded record ids the terrain render consumes (section 5.2/5.6/5.1).
inline constexpr std::uint32_t kJcTerrainDetailRecordId = 3939513569u;  // t1, §5.2
inline constexpr std::uint32_t kJcTerrainOverlayRecordId = 1263544629u; // stage0, §5.6
inline constexpr std::uint32_t kJcTerrainAtlasRecordId = 3944103529u;   // global atlas, §5.1

// One texture slot of a terrain material row. source names where the bytes
// come from; record_id is 0 for the per-chunk sources (the GlobalTerrainData
// chunk spans); uv_scale is the shader's oT multiplier for the slot (the
// shader samples UV * uv_scale). Provenance: decoded where the section
// states the slot/record/wrap; native for the shadow-mask fallback wiring.
struct JcTerrainTextureSlotPlan {
    std::string_view slot = {};   // "base" | "detail" | "weight" | "overlay" | "shadow_mask"
    std::string_view source = {}; // "chunk_base" | "chunk_weight" | "record" | "white_clear"
    std::uint32_t record_id = 0;  // 0: per-chunk source (no archive record)
    float uv_scale = 1.0f;        // oT multiplier (§5.2 t1 = t0*8; §5.6 t0 = v0*4)
    JCProvenance provenance = JCProvenance::native;
    std::string_view note = {};
};

// One row of the terrain material plan (one row per terrain material family).
// The float fields are the decoded shader constants of that row (the
// immediates the builder sets as uniforms; the gdshader defaults already
// carry them — the plan pins them so a value change is a deliberate edit).
// Field applicability: road_color_c4/mask_bias_c6_a/mask_scale_c7_a belong to
// the ps_1.1 row (§5.2); overlay_c20/mask_term_*/fade_start_m/overlay_grid_*
// belong to the overlay row (§5.6). Unused fields stay zero.
struct JcTerrainShaderPlan {
    std::string_view family = {}; // canonical terrain material name (§5.2/§5.6)
    std::string_view shader = {}; // res://shaders/<name>.gdshader or "" fallback
    JcMaterialBlendPolicy blend = JcMaterialBlendPolicy::Opaque;
    JCProvenance blend_provenance = JCProvenance::native;
    std::span<const JcTerrainTextureSlotPlan> slots = {};
    // Decoded constants (§5.2 ps_1.1; §5.6 overlay).
    float detail_uv_scale = 0.0f;                 // oT1 = oT0*8 (§5.2) / t0 = v0*4 (§5.6)
    std::array<float, 3> road_color_c4 = {};      // §5.2 c4 rgb (ps_1.1 row)
    float mask_bias_c6_a = 0.0f;                  // §5.2 c6.a (ps_1.1 row)
    float mask_scale_c7_a = 0.0f;                 // §5.2 c7.a (ps_1.1 row)
    std::array<float, 3> overlay_c20 = {};        // §5.6 c20 (overlay row)
    float mask_term_base = 0.0f;                  // §5.6 c4.w = 0.6 (overlay row)
    float mask_term_scale = 0.0f;                 // §5.6 -c5.w = 0.4 (overlay row)
    float fade_start_m = 0.0f;                    // §5.6 alpha fade dist/32 (overlay row)
    std::array<float, 2> overlay_tiles = {};      // §5.6 2x3 tiles (overlay row)
    std::array<float, 2> overlay_extent_m = {};   // §5.6 128x192 m (overlay row)
    float overlay_tile_m = 0.0f;                  // §5.6 64 m per tile (overlay row)
    std::array<float, 2> overlay_grid_verts = {}; // §5.6 17x17 verts (overlay row)
    float overlay_grid_spacing_m = 0.0f;          // §5.6 4 m spacing (overlay row)
    std::int32_t overlay_texture_mip = 0;         // §5.6 runtime mip2 (overlay row)
    // Vertex-colour switches (§5.3/§5.6): COLOR3.x and COLOR4 belong to the
    // overlay streams; the ps_1.1 program reads no COLOR streams (§5.2).
    bool uses_color3 = false;
    bool uses_color4 = false;
    // UV/texture layout: per-chunk textures (the GlobalTerrainData chunk
    // spans) and the per-chunk UV denominator (512 m, §5.1).
    bool per_chunk_textures = false;
    float chunk_uv_denominator = 0.0f;
    // True for the TerrainDetailHighEnd row (§5.6 overlay).
    bool detail_overlay = false;
    JCProvenance mapping_provenance = JCProvenance::native;
    std::string_view note = {};
};

// The terrain plan table: one row per terrain material family, in section
// order (Terrain §5.2, then TerrainDetailHighEnd §5.6). Static storage; every
// string_view lives for the process lifetime.
std::span<const JcTerrainShaderPlan> jc_terrain_plan_table() noexcept;

// Resolves one terrain material name to its plan row. Exact-name match, then
// case-insensitive; unrecognised names return the generic fallback row
// (shader "", native provenance) — never a crash, never a fabrication.
const JcTerrainShaderPlan &jc_terrain_plan_for_name(std::string_view name) noexcept;

// The Layer -> BGRA channel offsets of section 5.3: "0->+2, 1->+1, 2->+0,
// 3->+3, 4->+6, 5->+5, 6->+4, 7->+7". Decoded.
inline constexpr std::array<std::uint8_t, 8> kJcTerrainLayerChannelOffsets = {
    2, 1, 0, 3, 6, 5, 4, 7,
};

// The channel offset of one runtime layer (0..7 after jc_terrain_layer_clamp);
// -1 for an out-of-range layer. Pure.
constexpr std::int32_t jc_terrain_layer_channel_offset(std::uint8_t layer) noexcept {
    return layer > 7 ? -1 : static_cast<std::int32_t>(kJcTerrainLayerChannelOffsets[layer]);
}

// --- sun / light constants (the shared seam; W2.3 consumes this) ------------

// The decoded terrain sun (section 5.2): travel, to-sun (the negated travel),
// diffuse and ambient. The per-channel attenuation
// (ambient + diffuse*max(N.L,0)) / (ambient+diffuse) is the shader's fixed-
// function directional result (jc_terrain_ps11.gdshader); c3 = ambient+diffuse
// up to the 7e-6 source rounding kept verbatim in the shader. Decoded.
struct JcTerrainSunConstants {
    std::array<float, 3> travel = {};
    std::array<float, 3> to_sun = {};
    std::array<float, 3> diffuse = {};
    std::array<float, 3> ambient = {};
    JCProvenance provenance = JCProvenance::decoded;
};

// The native sky/atmosphere constants (section 5.10). NATIVE, not decoded: no
// shipped day/weather/time-of-day table exists. sun_direction is the raw
// (unnormalized) section 5.10 vector; jc_sky_sun_direction() returns the unit
// vector. The fog rules (fog_end = min(0.9*far, 1.25*terrain_horizontal_
// radius) clamped [8, far]; fog_start = 0.45*fog_end) are W2.3's to compute
// from `far`; the constants table pins only the stated values.
struct JcSkyAtmosphereConstants {
    std::array<float, 3> sun_direction = {}; // raw §5.10 vector (unnormalized)
    float sun_intensity = 0.0f;              // §5.10 intensity 0.85
    std::array<float, 3> zenith = {};
    std::array<float, 3> horizon_fog = {};
    std::array<float, 3> ground_ambient = {};
    std::array<float, 3> sky_ambient = {};
    std::array<float, 3> mesh_sun_color = {}; // §5.10 (1.00, 0.96, 0.88)
    JCProvenance provenance = JCProvenance::native;
};

// The DirectionalLight3D setup data (W2.3 seam): the section 5.10 native sun
// as a unit direction (to-sun), energy and colour. Native provenance (the
// section 5.10 constants are native). Note: Godot's DirectionalLight3D emits
// along the node's -Z axis; W2.3 builds the basis (look-at) and verifies on
// the frontend. The decoded alternative for mesh light fidelity is the
// section 5.2 to-sun (0.293697, 0.813998, 0.501149) — the terrain shader
// carries it itself (unshaded), so it needs no engine light.
struct JcDirectionalLightSetup {
    std::array<float, 3> direction = {}; // unit vector toward the sun (§5.10)
    float energy = 0.0f;                 // §5.10 intensity
    std::array<float, 3> color = {};     // §5.10 mesh sun colour
    const char *provenance = "native";
    std::string_view note = {};
};

// The decoded terrain sun constants (section 5.2). Static; deterministic.
const JcTerrainSunConstants &jc_terrain_sun_constants() noexcept;

// The native sky/atmosphere constants (section 5.10). Static; deterministic.
const JcSkyAtmosphereConstants &jc_sky_atmosphere_constants() noexcept;

// The unit sun direction of the section 5.10 raw vector (deterministic;
// zero-length input yields the zero vector — never a NaN).
std::array<float, 3> jc_sky_sun_direction() noexcept;

// The DirectionalLight3D setup derived from the section 5.10 native sun
// (deterministic; native provenance — see JcDirectionalLightSetup).
JcDirectionalLightSetup jc_directional_light_setup() noexcept;

// --- W2.3 sky setup mapping (fog law + light basis; native) -------------------

// The two native inputs of the section 5.10 fog law
// (fog_end = min(0.9*far, 1.25*terrain_horizontal_radius) clamped
// [8, far]; fog_start = 0.45*fog_end). terrain_horizontal_radius is the
// island's half extent: section 5.1 documents the 32768 m island (64x64
// chunks of 512 m), so the radius is 16384 m (native derivation over a
// decoded extent). The camera far pins to the Godot 4.4 Camera3D default
// (4000 m — the scene camera does not override it; a frontend that changes
// the camera far re-derives the fog through jc_sky_fog_mapping). Both are
// NATIVE inputs; the fog values they produce stay native (no shipped
// day/weather/fog table exists).
inline constexpr float kJcSkyTerrainHorizontalRadiusM = 16384.0f; // §5.1 island / 2
inline constexpr float kJcSkyDefaultCameraFarM = 4000.0f;         // Godot 4.4 Camera3D default

// The fog mapping result: the section 5.10 law evaluated at the given
// inputs plus the Godot 4.4 fog law it lands on. Godot 4.4's Environment
// fog has FOG_MODE_DEPTH with fog_depth_begin/fog_depth_end (a depth ramp
// with explicit start/end) — the native [fog_start, fog_end] pair maps
// DIRECTLY onto it (linear curve = 1.0; the native law states only the
// start/end, so linear is the documented reading). Total function: a far
// below 8 m clamps up to 8 (the law's own floor); a non-positive radius
// collapses fog_end to the floor — never a NaN.
struct JcSkyFogMapping {
    float fog_start_m = 0.0f;         // 0.45 * fog_end (§5.10)
    float fog_end_m = 0.0f;           // min(0.9*far, 1.25*radius) clamped [8, far] (§5.10)
    float godot_depth_curve = 1.0f;   // linear ramp (native reading of the law)
    std::string_view law = {};        // the §5.10 law text
    std::string_view godot_note = {}; // the FOG_MODE_DEPTH mapping note
    JCProvenance provenance = JCProvenance::native;
};

// Evaluates the section 5.10 fog law at the given camera far and terrain
// horizontal radius (deterministic; native provenance). Inputs <= 0 follow
// the documented defensive clamps above; the result is always finite.
JcSkyFogMapping jc_sky_fog_mapping(float far_m, float terrain_horizontal_radius_m) noexcept;

// The DirectionalLight3D basis for a given to-sun direction. Godot's
// DirectionalLight3D emits along the node's -Z axis (the W2.2 caveat); the
// light must travel FROM the sun TO the scene, so the node's -Z points
// along -to_sun and its +Z along +to_sun. The basis is right-handed and
// orthonormal: z = normalize(to_sun), x = normalize(cross(up_ref, z)),
// y = cross(z, x) with up_ref = (0,1,0); when z is within 1e-6 of up_ref
// the reference axis falls back to (1,0,0) (deterministic; never degenerate
// for the section 5.10 vector). A zero direction yields the identity basis
// (defensive; never a NaN — jc_sky_sun_direction itself returns zero only
// for zero input, which the fixed section 5.10 table never produces).
struct JcSkyLightBasis {
    std::array<float, 3> x_axis = {1.0f, 0.0f, 0.0f};
    std::array<float, 3> y_axis = {0.0f, 1.0f, 0.0f};
    std::array<float, 3> z_axis = {0.0f, 0.0f, 1.0f};
    std::string_view note = {};
    JCProvenance provenance = JCProvenance::native;
};

// Builds the light basis for the given to-sun direction (deterministic;
// native provenance — the section 5.10 constants are native).
JcSkyLightBasis jc_sky_light_basis(std::array<float, 3> to_sun_direction) noexcept;

// --- terrain detail (t1) level-0 resolution ---------------------------------

// One decoded level-0 of the terrain detail record (section 5.2 t1):
// tightly packed top-down RGBA8 plus the container label that produced it
// ("dds" or "raw_a4r4g4b4") and the level dimensions.
struct JcTerrainDetailLevel0 {
    std::vector<std::uint8_t> rgba;
    std::string_view container = {};
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Decodes level 0 of the terrain detail record (record 3939513569, section
// 5.2) from the record bytes, trying in order:
//  (a) a DDS container ("DDS " magic; jc_decode_dds — the section 5.2
//      "only such DDS" reading; the level-0 extent is the decoder's);
//  (b) raw 512^2 A4R4G4B4 (every u16 expanded by jc_expand_4444, the
//      section 4.1 nibble rule; the level is the documented 512^2).
// The container label says which path produced the bytes (the corpus census
// reports it). Errors: malformed (no DDS magic and fewer than 512^2*2 bytes,
// or a DDS decode failure — forwarded). Pure; no I/O; no Godot.
JCResult<JcTerrainDetailLevel0>
jc_terrain_detail_level0(std::span<const std::uint8_t> record_bytes);

// Canonical FNV-1a hash over the whole terrain plan table (every row field
// and slot, in table order) plus the sun/atmosphere constants: deterministic
// for the same bytes, changes with any intentional edit (the tests pin the
// value as a change detector).
std::uint64_t jc_terrain_plan_table_hash() noexcept;

} // namespace just_godot
