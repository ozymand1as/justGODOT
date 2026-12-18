#pragma once

#include "assets/rbm_model_reader.hpp"
#include "extension/material_plan.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// C++ -> Godot mesh bridge — M3/PR4.
//
// Converts one parsed RBMDL entry (jc_parse_rbm -> RbmModel, pure C++) into
// Godot resources: one ArrayMesh surface per material plus one material
// descriptor per material. Design: docs/implementation-plan.md section 5.1
// and docs/decoding-reference.md sections 2.1/2.4.
//
// Layering (plan section 5.1): the parser stays pure and the bridge is the
// only place that creates Godot resources. The file has two halves:
//
// - A pure planning seam (namespace just_godot, no Godot types): winding
//   normalization decisions, skip dispositions and per-surface counts. It is
//   unit-tested without a running engine (tests/cpp/test_mesh_bridge.cpp).
// - The Godot-facing JCMeshBridge class: it consumes the plan, fills the
//   vertex arrays and builds the ArrayMesh, the basic StandardMaterial3D and
//   the descriptor dictionaries.
//
// Conventions:
// - Source-local Y-up positions and metre units are PRESERVED: no axis
//   conversion, no unit rescale, indices preserved except where winding
//   normalization requires a per-triangle swap.
// - Winding: closed non-skinned meshes normalize to outward CCW (positive
//   signed volume, jc_rbm_signed_volume); a negative-volume mesh gets each
//   triangle's last two indices swapped. Open sheets, terrain and degenerate
//   cards (numerically zero volume) are skipped with a reported reason.
//   Skinned bind-pose materials pass through untouched: they need the
//   opposite convention and normalization is a world-loader concern
//   (docs/decoding-reference.md section 2.4, milestone M5). A negative
//   instance determinant reverses apparent winding; that too is a loader
//   concern. There is never a global flip.
// - Materials map to a basic StandardMaterial3D with "native" provenance;
//   texture images are NOT loaded here — texture assignment lives in
//   JCTextureBridge + JCWorldAssembler (the texture bridge seam). W2.1 adds
//   the family -> shader material plan (jc_material_plan_for_name, section
//   5.7 evidence) to every surface plan and material descriptor; the
//   ShaderMaterial itself is built by JCMaterialBuilder on the world
//   assembler's texture path (unmapped families keep the StandardMaterial3D
//   fallback).
// ---------------------------------------------------------------------------

namespace just_godot {

// Per-material winding outcome of the mesh bridge.
enum class RbmSurfaceWinding : std::uint8_t {
    Preserved, // Non-negative signed volume, or skinned: indices kept as stored.
    Reversed,  // Closed non-skinned mesh with negative volume: each triangle's
               // last two indices are swapped (per-triangle, never global).
    Skipped,   // Open sheet, terrain or degenerate card: no surface is built.
};

// Returns the stable lowercase name of a winding outcome
// ("preserved", "reversed", "skipped").
const char *jc_rbm_surface_winding_name(RbmSurfaceWinding winding) noexcept;

// One planned ArrayMesh surface, parallel to RbmModel::materials.
struct RbmSurfacePlan {
    std::uint32_t material_index = 0;
    std::string material_name;
    std::uint32_t vertex_count = 0;
    std::uint32_t source_index_count = 0; // index_count as stored
    std::uint32_t index_count = 0;        // indices the surface will carry (0 when skipped)
    double signed_volume = 0.0;           // jc_rbm_signed_volume of the source material
    bool skinned = false;                 // Skinned family (bind pose)
    bool skipped = false;                 // no surface will be built
    std::string skip_reason;              // empty unless skipped
    RbmSurfaceWinding winding = RbmSurfaceWinding::Preserved;
    // W2.1 family -> shader material plan (jc_material_plan_for_name of the
    // material name): shader path ("" = StandardMaterial3D fallback), blend
    // policy, vertex-colour flags, env-cube want and the provenance labels.
    just_godot::JcMaterialShaderPlan material;
};

// The full per-material plan of one model.
struct RbmMeshPlan {
    std::vector<RbmSurfacePlan> surfaces; // parallel to model.materials
    std::uint32_t built_count = 0;        // surfaces the mesh will carry
    std::uint32_t skipped_count = 0;      // surfaces dropped as open/degenerate
};

// Plans one ArrayMesh surface per material. Pure: inspects the decoded model
// only, creates nothing. A material is skipped when it is not skinned and its
// signed volume is numerically zero (open sheet, terrain or degenerate card);
// a negative-volume non-skinned material is wound-reversed to outward CCW;
// skinned materials always pass through with their stored winding.
RbmMeshPlan jc_rbm_plan_mesh(const RbmModel &model);

// Returns the indices one built surface carries: the stored indices when the
// plan preserves them, each triangle's last two swapped when the plan
// reverses them, and an empty vector when the plan skips the material.
std::vector<std::uint16_t> jc_rbm_surface_indices(const RbmMaterial &material,
                                                  const RbmSurfacePlan &plan);

} // namespace just_godot

namespace godot {

// Godot-facing mesh bridge: turns raw RBMDL bytes into an ArrayMesh plus
// material descriptors. Stateless; every method is static and returns
// structured results instead of crashing or printing.
class JCMeshBridge : public RefCounted {
    GDCLASS(JCMeshBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Builds one ArrayMesh (one surface per material) from one complete RBMDL
    // entry. bytes: the full entry as jc_parse_rbm accepts it;
    // allow_skinned: opt-in gate for *Skinned* bind poses (default false).
    // Returns a Dictionary:
    //   "mesh":          ArrayMesh, or null when no surface could be built;
    //   "materials":     one descriptor Dictionary per parsed material
    //                    (name, family, four preserved texture slots,
    //                    constants[16], opacity, primitive, provenance
    //                    "native", vertex/index counts, surface_index, built,
    //                    winding, skip_reason, skinned, material, plus the
    //                    W2.1 material plan keys: material_family, shader,
    //                    blend_policy, blend_provenance,
    //                    vertex_color_flags, env_cube, normal_slot,
    //                    plan_provenance, plan_note);
    //   "skinned":       true when at least one material decoded a bind pose;
    //   "surface_count": surfaces carried by the mesh;
    //   "disposition":   "ok" (all built), "partial" (some skipped),
    //                    "skipped" (parse succeeded, nothing built) or
    //                    "error" (parse failed);
    //   "provenance":    "decoded" when the entry parsed, else "";
    //   "error":         empty Dictionary on success, otherwise
    //                    {code, source, offset, reason, formatted}.
    // On parse failure the mesh is null and the error Dictionary explains the
    // failure; the call never crashes and never writes engine state.
    static Dictionary build_from_rbm_bytes(const PackedByteArray &bytes, bool allow_skinned);
};

} // namespace godot
