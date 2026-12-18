#include "extension/material_plan.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>

// ---------------------------------------------------------------------------
// W2.1 material plan — pure implementation. Evidence: docs/decoding-
// reference.md sections 5.7 (family -> shader table, env cube, alpha/blend
// policy), 2.1 (layout families and colour/basis words), 4.3 (texture slots).
// The shader <-> family pairings match godot/shaders/README.md; the gdshader
// files are the decoded composition and are never touched here.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

constexpr std::string_view kDiffuse = "res://shaders/jc_diffuse.gdshader";
constexpr std::string_view kDiffuseBump = "res://shaders/jc_diffuse_bump.gdshader";
constexpr std::string_view kFacade = "res://shaders/jc_facade.gdshader";
constexpr std::string_view kFacadeBump = "res://shaders/jc_facade_bump.gdshader";
constexpr std::string_view kWindow = "res://shaders/jc_window.gdshader";
constexpr std::string_view kChrome = "res://shaders/jc_chrome.gdshader";
constexpr std::string_view kCarPaint = "res://shaders/jc_carpaint.gdshader";
constexpr std::string_view kSpecular = "res://shaders/jc_specular.gdshader";
constexpr std::string_view kVegetationBump = "res://shaders/jc_vegetation_bump.gdshader";
constexpr std::string_view kVegetationTex1A = "res://shaders/jc_vegetation_tex1a.gdshader";
constexpr std::string_view kDecal = "res://shaders/jc_decal.gdshader";
constexpr std::string_view kSkinned = "res://shaders/jc_skinned.gdshader";
constexpr std::string_view kEmissive = "res://shaders/jc_emissive.gdshader";
constexpr std::string_view kWater = "res://shaders/jc_water.gdshader";

// Lowercases ASCII letters for the other-cased matching branches (the reader's
// family matching, docs/decoding-reference.md section 2.1: exact-name branches
// win, other-cased names keep legacy decoding but the same semantic family).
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

// Appends bytes to the FNV-1a state.
void fnv_append(std::uint64_t &hash, std::string_view bytes) noexcept {
    for (const char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(character));
        hash *= 0x100000001b3ULL;
    }
}

} // namespace

const char *jc_material_blend_policy_name(JcMaterialBlendPolicy policy) noexcept {
    switch (policy) {
    case JcMaterialBlendPolicy::Opaque:
        return "opaque";
    case JcMaterialBlendPolicy::AlphaTest:
        return "alpha_test";
    case JcMaterialBlendPolicy::AlphaBlend:
        return "alpha_blend";
    case JcMaterialBlendPolicy::Additive:
        return "additive";
    }
    return "opaque";
}

// The complete mapping table, in docs/decoding-reference.md section 5.7 table
// order. Blend provenance is decoded only where section 5.7 states the mode
// (the alpha/blend policy paragraph names DiffuseAlpha's cutoff and the
// DecalFaction/FactionDecal Opaque->AlphaBlend change); every other mode is a
// labelled native reconstruction of the generic policy paragraph. Mapping
// provenance is decoded where the section 5.7 / godot/shaders/README.md family
// map pairs the family with the shader; fallback rows are native.
const std::array<JcMaterialShaderPlan, 30> kMaterialPlanTable = {{
    // Diffuse, DiffuseAlpha — VS18/PS19 inferred; s0 diffuse, s1 shadow.
    {
        "Diffuse",
        kDiffuse,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS18/PS19: 2*d*irr*InstanceColor; alpha LightColor.w",
    },
    {
        "DiffuseAlpha",
        kDiffuse,
        JcMaterialBlendPolicy::AlphaTest,
        JCProvenance::decoded,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7: DiffuseAlpha keeps cutoff; native cutoff 0.5; jc_diffuse "
        "use_alpha_cutoff/alpha_cutoff",
    },
    // DiffuseVertexColors — VS31/PS32: texel×COLOR0 before lighting.
    {
        "DiffuseVertexColors",
        kDiffuse,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        true,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS31/PS32: texel×COLOR0 before lighting; guest alpha multiply dropped",
    },
    // DiffuseVertexColorsBump — VS33/PS34: 2*d*irr*COLOR3 (basis + raw COLOR3).
    {
        "DiffuseVertexColorsBump",
        kDiffuseBump,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        true,
        true,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS33/PS34: 2*d*irr*COLOR3; normal slot not established (§5.7 silent)",
    },
    // DiffuseBump — VS24/PS25; slot1 inferred.
    {
        "DiffuseBump",
        kDiffuseBump,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        true,
        false,
        1,
        JCProvenance::decoded,
        "§5.7 VS24/PS25; slot1 inferred; same alpha clamp as DiffuseVertexColorsBump",
    },
    // VegetationBump — VS24/PS47; slot1 inferred; cutout-vs-blend open.
    {
        "VegetationBump",
        kVegetationBump,
        JcMaterialBlendPolicy::AlphaTest,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        true,
        false,
        1,
        JCProvenance::decoded,
        "§5.7 VS24/PS47; slot1 inferred; alpha clamp(2*InstanceColor.a); "
        "cutout-vs-blend open -> native cutout",
    },
    // Facade — VS0/PS1; env cube; body=2*d*irr; mix(body,cube,d.a).
    {
        "Facade",
        kFacade,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        true,
        -1,
        JCProvenance::decoded,
        "§5.7 VS0/PS1; body=2*d*irr; mix(body,cube,d.a); env cube record 4021725589",
    },
    // FacadeBump — VS10/PS11; s2 cube, s3 normal (512² DXT1 facade bump).
    {
        "FacadeBump",
        kFacadeBump,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        true,
        true,
        3,
        JCProvenance::decoded,
        "§5.7 VS10/PS11; s2 cube, s3 normal = urban_town_facades_bump.dds level0",
    },
    // FacadeVertexColors — VS6/PS7; body=2*d*irr*COLOR0; env cube.
    {
        "FacadeVertexColors",
        kFacade,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        true,
        false,
        false,
        false,
        true,
        -1,
        JCProvenance::decoded,
        "§5.7 VS6/PS7: body=2*d*irr*COLOR0; mix(body,cube,d.a)",
    },
    // FacadeVertexColorsBump — VS14/PS15; FacadeBump + COLOR3.
    {
        "FacadeVertexColorsBump",
        kFacadeBump,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        true,
        true,
        true,
        3,
        JCProvenance::decoded,
        "§5.7 VS14/PS15: FacadeBump + COLOR3; oT4 unencoded dot",
    },
    // Specular — VS35/PS36 inferred; body+spec*d.a.
    {
        "Specular",
        kSpecular,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS35/PS36 inferred: body=2*d*irr; spec=2*diffuseScalar²*ndh^16*shadowF*LightColor",
    },
    // Window — VS58/PS59; env cube s1; fresnel + ndh^20 spec.
    {
        "Window",
        kWindow,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        true,
        -1,
        JCProvenance::decoded,
        "§5.7 VS58/PS59; env cube s1; alpha clamp(cube_a*LightColor.w); "
        "blend unstated -> opaque",
    },
    // Chrome — VS48/PS49; env cube s2; sphere-UV cube tap.
    {
        "Chrome",
        kChrome,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        true,
        -1,
        JCProvenance::decoded,
        "§5.7 VS48/PS49; env cube s2; sphereUV=(.5nx+.5,-.5ny+.5,1)",
    },
    // CarPaint — VS50/PS55; c4 native white approximation.
    {
        "CarPaint",
        kCarPaint,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS50/PS55: f*body+(1-f)*DiffuseLight+0.08*spec*shadowF; PS51 unimplemented",
    },
    // Road — §5.7: not implemented; generic path only -> labelled fallback.
    {
        "Road",
        "",
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::native,
        "§5.7: not implemented (four-tap terrain-like composition); generic path "
        "only -> StandardMaterial3D fallback",
    },
    // DecalPoster/Alpha/Overlay/Faction/FactionDecal — VS60/PS62: single
    // diffuse × VS light; no spec/shadow/vertex colour.
    {
        "DecalPoster",
        kDecal,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS60/PS62; poster blend-vs-test + polygon offset open -> native blend",
    },
    {
        "DecalAlpha",
        kDecal,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS60/PS62; alpha by name; blend mode unstated -> native",
    },
    {
        "DecalOverlay",
        kDecal,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS60/PS62; overlay by name; blend mode unstated -> native",
    },
    {
        "DecalFaction",
        kDecal,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::decoded,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7: changed Opaque->AlphaBlend to avoid black nulldecal.dds quads",
    },
    {
        "FactionDecal",
        kDecal,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::decoded,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7: changed Opaque->AlphaBlend to avoid black nulldecal.dds quads",
    },
    // VegetationTex1 — VS94/PS95 deferred pending COLOR0 capture -> fallback.
    {
        "VegetationTex1",
        "",
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::native,
        "§5.7 VS94/PS95: PS95 deferred pending COLOR0 capture -> fallback",
    },
    // VegetationTex1A — VS100/PS101: 2*d*LightColor; cutout-vs-blend open.
    {
        "VegetationTex1A",
        kVegetationTex1A,
        JcMaterialBlendPolicy::AlphaTest,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS100/PS101: 2*d*LightColor; alpha clamp(2*d.a*LightColor.a); "
        "cutout-vs-blend open -> native cutout",
    },
    // VegetationDetailVertexColors — VS97 family: reuses diffuse-VC plain.
    {
        "VegetationDetailVertexColors",
        kDiffuse,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        true,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS97 family: reuses diffuse-VC plain; second UV deferred",
    },
    // VegetationFoliageBillboard — billboard VS unknown; CPU card expansion.
    {
        "VegetationFoliageBillboard",
        "",
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::native,
        "§5.7: billboard VS unknown; CPU card expansion (native reconstruction) "
        "-> fallback (W2.6)",
    },
    // WaterSurface — VS63: raw colour pass-through. jc_water exposes no
    // vertex-colour uniform (gap, W2.4); water blends natively.
    {
        "WaterSurface",
        kWater,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::native,
        0.5f,
        true,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS63 raw colour pass-through; jc_water has no vertex-colour "
        "uniform (gap, W2.4); water blends natively",
    },
    // EmissiveAlpha, AdditiveAlpha — VS56/PS57: unlit texel*const.
    {
        "EmissiveAlpha",
        kEmissive,
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7 VS56/PS57 unlit texel*const; jc_emissive writes ALPHA (transparent "
        "pipeline = SRC_ALPHA/INVSRC_ALPHA)",
    },
    {
        "AdditiveAlpha",
        kEmissive,
        JcMaterialBlendPolicy::Additive,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7: additive uses SRC_ALPHA/ONE; material-level blend at wiring time "
        "(jc_emissive header)",
    },
    // Halo — VS61: positions pre-expanded; no PS translation among the 17.
    {
        "Halo",
        "",
        JcMaterialBlendPolicy::AlphaBlend,
        JCProvenance::native,
        0.5f,
        true,
        true,
        false,
        false,
        false,
        -1,
        JCProvenance::native,
        "§5.7 VS61: positions pre-expanded; tint loc6 unconsumed; no PS "
        "translation among the 17 -> fallback",
    },
    // Movie — no guest program; unlit corner quad.
    {
        "Movie",
        "",
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::native,
        "§5.7: no guest program; unlit corner quad -> fallback",
    },
    // 13 *Skinned* names — VS39/41/42/43/45/46/54; native CPU skinning ->
    // Godot GPU skinning (native policy change, jc_skinned header).
    {
        "*Skinned*",
        kSkinned,
        JcMaterialBlendPolicy::Opaque,
        JCProvenance::native,
        0.5f,
        false,
        false,
        false,
        false,
        false,
        -1,
        JCProvenance::decoded,
        "§5.7: 13 *Skinned* names VS39/41/42/43/45/46/54; native CPU skinning "
        "-> Godot GPU skinning (native policy change)",
    },
}};

// The generic fallback row for unrecognised names. The parser rejects unknown
// material names before this layer in practice (docs section 2.1); the row
// exists so every query answers without a crash.
const JcMaterialShaderPlan kUnmappedPlan = {
    "*",
    "",
    JcMaterialBlendPolicy::Opaque,
    JCProvenance::native,
    0.5f,
    false,
    false,
    false,
    false,
    false,
    -1,
    JCProvenance::native,
    "unrecognised material name: StandardMaterial3D fallback (the parser "
    "rejects unknown names before this layer)",
};

std::span<const JcMaterialShaderPlan> jc_material_plan_table() noexcept {
    return std::span<const JcMaterialShaderPlan>(kMaterialPlanTable);
}

const JcMaterialShaderPlan &jc_material_plan_for_name(std::string_view name) noexcept {
    // Exact-name branches win (docs section 2.1 matching order).
    for (const JcMaterialShaderPlan &row : kMaterialPlanTable) {
        if (row.family == name) {
            return row;
        }
    }
    // Other-cased names keep the same semantic family (legacy decoding only).
    const std::string lowered = ascii_lower(name);
    for (const JcMaterialShaderPlan &row : kMaterialPlanTable) {
        if (ascii_lower(row.family) == lowered) {
            return row;
        }
    }
    // "*Skinned*" is a case-insensitive substring check (the reader's rule).
    if (lowered.find("skinned") != std::string::npos) {
        return kMaterialPlanTable.back();
    }
    return kUnmappedPlan;
}

std::string_view jc_material_family_shader(RbmMaterialFamily family) noexcept {
    // Layout families with exactly one section 5.7 semantic member; ambiguous
    // (GenericInterleaved24, Soa12, Soa16*, BumpBasis32/36,
    // VegetationTex1Legacy, EmissiveAlpha20, LegacyBump32/36), deferred
    // (VegetationTex1Float32: PS95 deferred) and shader-less (Halo20,
    // VegetationFoliageBillboard40, Unknown) families answer "" — callers
    // must resolve by material name instead.
    switch (family) {
    case RbmMaterialFamily::FacadeVertexColors28:
        return kFacade;
    case RbmMaterialFamily::VegetationDetail44:
    case RbmMaterialFamily::VegetationDetail44Legacy:
        return kDiffuse;
    case RbmMaterialFamily::Skinned:
        return kSkinned;
    case RbmMaterialFamily::Unknown:
    case RbmMaterialFamily::GenericInterleaved24:
    case RbmMaterialFamily::Soa12:
    case RbmMaterialFamily::Soa16VertexColors:
    case RbmMaterialFamily::Soa16Legacy:
    case RbmMaterialFamily::BumpBasis32:
    case RbmMaterialFamily::BumpBasis36:
    case RbmMaterialFamily::VegetationTex1Float32:
    case RbmMaterialFamily::VegetationTex1Legacy:
    case RbmMaterialFamily::VegetationFoliageBillboard40:
    case RbmMaterialFamily::EmissiveAlpha20:
    case RbmMaterialFamily::Halo20:
    case RbmMaterialFamily::LegacyBump32:
    case RbmMaterialFamily::LegacyBump36:
        break;
    }
    return "";
}

const char *jc_material_family_shader_provenance(RbmMaterialFamily family) noexcept {
    // decoded where the layout family's single semantic member has a section
    // 5.7 program and the shader translation targets it (godot/shaders/
    // README.md family map); "" for every ambiguous/deferred/shader-less case.
    switch (family) {
    case RbmMaterialFamily::FacadeVertexColors28:
    case RbmMaterialFamily::VegetationDetail44:
    case RbmMaterialFamily::VegetationDetail44Legacy:
    case RbmMaterialFamily::Skinned:
        return "decoded";
    default:
        return "";
    }
}

std::array<JcMaterialTextureKey, 4> jc_material_texture_keys(const RbmMaterial &material) {
    std::array<JcMaterialTextureKey, 4> keys{};
    const JcMaterialShaderPlan &plan = jc_material_plan_for_name(material.name);

    // The first non-empty slot is the diffuse authority (docs section 4.3);
    // the plan's normal_slot carries "normal" for bump families when that
    // slot is non-empty; every other slot is preserved but unused (later
    // slots are consumed only with name/role evidence).
    int diffuse_slot = -1;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        keys[i].key = material.textures[i];
        if (diffuse_slot < 0 && !material.textures[i].empty()) {
            diffuse_slot = static_cast<int>(i);
        }
    }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (static_cast<int>(i) == diffuse_slot) {
            keys[i].role = "diffuse";
        } else if (plan.normal_slot >= 0 && static_cast<int>(i) == plan.normal_slot &&
                   !material.textures[i].empty()) {
            keys[i].role = "normal";
        } else {
            keys[i].role = "unused";
        }
    }
    return keys;
}

std::uint64_t jc_material_plan_table_hash() noexcept {
    // FNV-1a over the canonical encoding of every row field, in table order:
    // family, shader, policy byte, cutoff bits, flag byte, normal_slot+1,
    // mapping/blend provenance bytes and the note, each field separated by a
    // 0xFF byte so no two tables can collide by field-boundary shift.
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    fnv_append(hash, "jc_material_plan_table/v1");
    const std::uint32_t count = static_cast<std::uint32_t>(kMaterialPlanTable.size());
    const std::uint8_t count_bytes[4] = {
        static_cast<std::uint8_t>(count),
        static_cast<std::uint8_t>(count >> 8),
        static_cast<std::uint8_t>(count >> 16),
        static_cast<std::uint8_t>(count >> 24),
    };
    fnv_append(hash, std::string_view(reinterpret_cast<const char *>(count_bytes), 4));
    for (std::uint32_t i = 0; i < count; ++i) {
        const JcMaterialShaderPlan &row = kMaterialPlanTable[i];
        fnv_append(hash, row.family);
        fnv_append(hash, "\xff");
        fnv_append(hash, row.shader);
        fnv_append(hash, "\xff");
        const std::uint8_t policy = static_cast<std::uint8_t>(row.blend);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&policy), 1));
        std::uint32_t cutoff_bits = 0;
        std::memcpy(&cutoff_bits, &row.cutoff, sizeof(cutoff_bits));
        const std::uint8_t cutoff_bytes[4] = {
            static_cast<std::uint8_t>(cutoff_bits),
            static_cast<std::uint8_t>(cutoff_bits >> 8),
            static_cast<std::uint8_t>(cutoff_bits >> 16),
            static_cast<std::uint8_t>(cutoff_bits >> 24),
        };
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(cutoff_bytes), 4));
        const std::uint8_t flags =
            static_cast<std::uint8_t>((row.uses_color0 ? 1u : 0u) | (row.uses_color1 ? 2u : 0u) |
                                      (row.uses_color3 ? 4u : 0u) | (row.uses_basis ? 8u : 0u));
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&flags), 1));
        const std::uint8_t normal_slot = static_cast<std::uint8_t>(row.normal_slot + 1);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&normal_slot), 1));
        const std::uint8_t mapping_prov = static_cast<std::uint8_t>(row.mapping_provenance);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&mapping_prov), 1));
        const std::uint8_t blend_prov = static_cast<std::uint8_t>(row.blend_provenance);
        fnv_append(hash, std::string_view(reinterpret_cast<const char *>(&blend_prov), 1));
        fnv_append(hash, "\xff");
        fnv_append(hash, row.note);
        fnv_append(hash, "\xff");
    }
    return hash;
}

} // namespace just_godot
