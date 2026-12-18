#pragma once

#include "assets/rbm_model_reader.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// W2.1 material system — pure plan layer + Godot-side ShaderMaterial builder.
//
// Evidence: docs/decoding-reference.md section 5.7 (the material/shader
// family table: every family with its guest programs, env-cube usage, blend
// policy and composition notes), section 2.1 (the RBMDL material layout
// families and their colour/basis words) and section 4.3 (the four texture
// slots; the first non-empty slot is the diffuse authority). The 17 shaders
// in godot/shaders/*.gdshader already encode the decoded composition
// (docs/next-steps.md step 12 part 1; godot/shaders/README.md carries the
// shader <-> family map this plan matches); this layer maps families INTO
// them and never rewrites them.
//
// Layering (same pattern as mesh_bridge/texture_bridge): this file is the
// pure plan half — C++20 only (namespace just_godot, no Godot types, no I/O,
// no wall clock) — unit-tested without a running engine (tests/cpp/
// test_material_plan.cpp). The Godot-side ShaderMaterial builder lives in
// extension/material_builder.hpp and is the only place that creates Godot
// material resources.
//
// Naming note (deviation worth knowing): RbmMaterialFamily is the LAYOUT
// family enum (docs section 2.1 table), and several layout families cover
// more than one section 5.7 semantic family (GenericInterleaved24 spans
// Diffuse/Window/Specular/Facade/DiffuseAlpha/DecalPoster, which need
// different shaders). The section 5.7 evidence is keyed by the MATERIAL
// NAME, so jc_material_plan_for_name() is the authoritative mapping and
// jc_material_family_shader() answers the layout-family query only where
// the layout family has exactly one semantic member (otherwise "").
// ---------------------------------------------------------------------------

namespace just_godot {

// Blend/alpha policy per docs/decoding-reference.md section 5.7: "opaque
// and alpha-test write depth, texture-sorted; blend keeps depth test without
// write, back-to-front SRC_ALPHA/INVSRC_ALPHA; additive uses SRC_ALPHA/ONE.
// Native cutoff 0.5; blend/additive discard below 0.004." The 0.004 discard
// is a material-level rule the translated shaders do not expose yet (W2.8
// pass/alpha policy); the policy is recorded here and reported, never
// faked at build time.
enum class JcMaterialBlendPolicy : std::uint8_t {
    Opaque,     // Depth write on, no blend (Godot: opaque pipeline default).
    AlphaTest,  // Cutoff test (native 0.5), depth write on.
    AlphaBlend, // SRC_ALPHA/INVSRC_ALPHA, depth test without write.
    Additive,   // SRC_ALPHA/ONE, depth test without write.
};

// Returns the stable lowercase name of a blend policy
// ("opaque", "alpha_test", "alpha_blend", "additive").
const char *jc_material_blend_policy_name(JcMaterialBlendPolicy policy) noexcept;

// One row of the family -> shader mapping table (one row per section 5.7
// semantic family name). shader is the res:// path of the translated shader
// or "" when the family has no shader (labelled StandardMaterial3D fallback,
// never a crash). Provenance labels per docs/implementation-plan.md 1.3:
// - mapping_provenance: decoded when the section 5.7/README family map
//   establishes the family -> shader pairing, native for fallback rows.
// - blend_provenance: decoded only where section 5.7 states the blend mode
//   (DiffuseAlpha keeps cutoff; DecalFaction/FactionDecal Opaque->AlphaBlend);
//   native elsewhere (the generic policy paragraph is quoted, the per-family
//   mode is a labelled reconstruction).
struct JcMaterialShaderPlan {
    std::string_view family = {}; // canonical section 5.7 material name
    std::string_view shader = {}; // res://shaders/<name>.gdshader or "" fallback
    JcMaterialBlendPolicy blend = JcMaterialBlendPolicy::Opaque;
    JCProvenance blend_provenance = JCProvenance::native;
    float cutoff = 0.5f;      // native cutoff (section 5.7); AlphaTest use
    bool uses_color0 = false; // COLOR0 tint/corner word (section 2.1/5.7)
    bool uses_color1 = false; // COLOR1 tint word (Halo)
    bool uses_color3 = false; // COLOR3 raw word (*VertexColorsBump)
    bool uses_basis = false;  // COLOR0/1/2 basis frame (bump families)
    bool env_cube = false;    // wants env cube record 4021725589 (section 5.7)
    int normal_slot = -1;     // texture slot carrying the normal map, -1 none
    JCProvenance mapping_provenance = JCProvenance::native;
    std::string_view note = {}; // evidence / gap note (section refs)
};

// The complete mapping table: one row per section 5.7 semantic family name,
// in section 5.7 table order, plus the "*Skinned*" substring row. Static
// storage; every string_view lives for the process lifetime.
std::span<const JcMaterialShaderPlan> jc_material_plan_table() noexcept;

// Resolves one RBMDL material name to its plan row. Match order mirrors the
// reader's family matching (docs section 2.1): exact-name branches win, then
// other-cased names (case-insensitive), then the "*Skinned*" substring.
// Unrecognised names return the generic fallback row (shader "", native
// provenance) — never a crash; the parser rejects unknown names before this
// layer in practice.
const JcMaterialShaderPlan &jc_material_plan_for_name(std::string_view name) noexcept;

// Layout-family query (the RbmMaterialFamily enum): the shader of the
// family's ONE semantic member, or "" when the layout family is ambiguous
// (more than one section 5.7 family maps to it), deferred (VegetationTex1:
// PS95 deferred, section 5.7) or has no shader (Halo, FoliageBillboard).
// Callers that have the material name must use jc_material_plan_for_name().
std::string_view jc_material_family_shader(RbmMaterialFamily family) noexcept;

// Returns "decoded" when jc_material_family_shader() pairs a uniquely
// determined layout family with its section 5.7 shader, else "".
const char *jc_material_family_shader_provenance(RbmMaterialFamily family) noexcept;

// One decoded texture slot of an RBMDL material: the slot name as stored is
// the texture KEY (the assembler resolves keys case-insensitively, docs
// section 4.3) and the role says what the material plan consumes it as.
struct JcMaterialTextureKey {
    std::string_view key = {};  // the stored slot name; "" when the slot is empty
    std::string_view role = {}; // "diffuse" | "normal" | "unused"
};

// Extracts the four texture-slot keys of one parsed material with their plan
// roles: the first non-empty slot is the diffuse authority (docs section
// 4.3), the plan's normal_slot carries "normal" for bump families when that
// slot is non-empty, every other slot is "unused" (preserved, never consumed
// without name/role evidence). Deterministic; pure.
std::array<JcMaterialTextureKey, 4> jc_material_texture_keys(const RbmMaterial &material);

// Canonical FNV-1a hash over the whole mapping table (every row field, in
// table order): deterministic for the same table bytes, changes with any
// intentional edit (the tests pin the value as a change detector).
std::uint64_t jc_material_plan_table_hash() noexcept;

} // namespace just_godot
