#include "extension/mesh_bridge.hpp"

#include "core/provenance.hpp"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/variant/packed_color_array.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Pure planning seam (no Godot types): see mesh_bridge.hpp for the contract.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

// A numerically flat mesh (open sheet, terrain card, degenerate card) has a
// zero signed volume up to floating-point noise. Anything at or below this
// threshold in cubic metres is skipped instead of wound; shipped closed world
// meshes are orders of magnitude larger (the unit cube is 1.0).
constexpr double kFlatVolumeCubicMetres = 1e-6;

} // namespace

const char *jc_rbm_surface_winding_name(RbmSurfaceWinding winding) noexcept {
    switch (winding) {
    case RbmSurfaceWinding::Preserved:
        return "preserved";
    case RbmSurfaceWinding::Reversed:
        return "reversed";
    case RbmSurfaceWinding::Skipped:
        return "skipped";
    }
    return "preserved";
}

RbmMeshPlan jc_rbm_plan_mesh(const RbmModel &model) {
    RbmMeshPlan plan;
    plan.surfaces.reserve(model.materials.size());
    for (std::size_t i = 0; i < model.materials.size(); ++i) {
        const RbmMaterial &material = model.materials[i];
        RbmSurfacePlan surface;
        surface.material_index = static_cast<std::uint32_t>(i);
        surface.material_name = material.name;
        surface.vertex_count = material.vertex_count;
        surface.source_index_count = material.index_count;
        surface.skinned = material.layout.skinned;
        surface.signed_volume = jc_rbm_signed_volume(material);
        // W2.1: the family -> shader plan rides along with the surface plan
        // (docs/decoding-reference.md section 5.7 evidence; the shader
        // resources themselves are loaded on the Godot side only).
        surface.material = jc_material_plan_for_name(material.name);

        if (surface.skinned) {
            // Skinned bind-pose materials pass through untouched: they need
            // the opposite winding convention from ordinary world meshes and
            // normalization is a world-loader concern (docs/decoding-
            // reference.md section 2.4, milestone M5).
            surface.winding = RbmSurfaceWinding::Preserved;
            surface.index_count = material.index_count;
        } else if (std::abs(surface.signed_volume) <= kFlatVolumeCubicMetres) {
            // Open sheet, terrain or degenerate card: skip and report.
            surface.skipped = true;
            surface.winding = RbmSurfaceWinding::Skipped;
            surface.skip_reason = "open sheet, terrain or degenerate card (zero signed volume)";
        } else if (surface.signed_volume < 0.0) {
            // Closed mesh wound inward: normalize to outward CCW by swapping
            // each triangle's last two indices. Never a global flip.
            surface.winding = RbmSurfaceWinding::Reversed;
            surface.index_count = material.index_count;
        } else {
            surface.winding = RbmSurfaceWinding::Preserved;
            surface.index_count = material.index_count;
        }

        if (surface.skipped) {
            ++plan.skipped_count;
        } else {
            ++plan.built_count;
        }
        plan.surfaces.push_back(std::move(surface));
    }
    return plan;
}

std::vector<std::uint16_t> jc_rbm_surface_indices(const RbmMaterial &material,
                                                  const RbmSurfacePlan &plan) {
    if (plan.skipped)
        return {};
    if (plan.winding != RbmSurfaceWinding::Reversed)
        return material.indices;

    std::vector<std::uint16_t> reversed;
    reversed.reserve(material.indices.size());
    for (std::size_t tri = 0; tri + 2 < material.indices.size(); tri += 3) {
        reversed.push_back(material.indices[tri]);
        reversed.push_back(material.indices[tri + 2]);
        reversed.push_back(material.indices[tri + 1]);
    }
    return reversed;
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing bridge: consumes the plan, fills the vertex arrays and creates
// the ArrayMesh, the basic StandardMaterial3D and the descriptor dictionaries.
// ---------------------------------------------------------------------------

namespace godot {

// The bridge consumes the pure planning seam; keep the names unqualified in
// this translation unit only.
using just_godot::jc_error_code_name;
using just_godot::jc_material_blend_policy_name;
using just_godot::jc_material_plan_for_name;
using just_godot::jc_parse_rbm;
using just_godot::jc_provenance_name;
using just_godot::jc_rbm_material_family_name;
using just_godot::jc_rbm_plan_mesh;
using just_godot::jc_rbm_surface_indices;
using just_godot::jc_rbm_surface_winding_name;
using just_godot::JCError;
using just_godot::RbmMaterial;
using just_godot::RbmMeshPlan;
using just_godot::RbmModel;
using just_godot::RbmParseOptions;
using just_godot::RbmSkinInfluence;
using just_godot::RbmSurfacePlan;

namespace {

// Positions and decoded normals share the 3N float layout (source-local,
// Y-up, metres, no conversion).
PackedVector3Array vector3_array_from_triples(const std::vector<float> &triples) {
    const std::size_t count = triples.size() / 3;
    PackedVector3Array array;
    array.resize(static_cast<int64_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        array[static_cast<int64_t>(i)] =
            Vector3(triples[i * 3], triples[i * 3 + 1], triples[i * 3 + 2]);
    }
    return array;
}

PackedVector3Array vector3_array_from_basis(const std::vector<std::array<float, 3>> &basis) {
    PackedVector3Array array;
    array.resize(static_cast<int64_t>(basis.size()));
    for (std::size_t i = 0; i < basis.size(); ++i) {
        array[static_cast<int64_t>(i)] = Vector3(basis[i][0], basis[i][1], basis[i][2]);
    }
    return array;
}

double dot_of_cross(const std::array<float, 3> &a, const std::array<float, 3> &b,
                    const std::array<float, 3> &c) {
    const double cx = static_cast<double>(a[1]) * b[2] - static_cast<double>(a[2]) * b[1];
    const double cy = static_cast<double>(a[2]) * b[0] - static_cast<double>(a[0]) * b[2];
    const double cz = static_cast<double>(a[0]) * b[1] - static_cast<double>(a[1]) * b[0];
    return cx * c[0] + cy * c[1] + cz * c[2];
}

// Bump-basis families only (plan section 5.1: tangents for families whose
// fields are decoded): COLOR1 is the X basis (texture U direction), COLOR2
// the Y basis and COLOR0 the Z/world-normal basis. The tangent carries the
// frame handedness in w; right-handed frames get +1.
PackedFloat32Array tangent_array_from_basis(const RbmMaterial &material) {
    PackedFloat32Array tangents;
    tangents.resize(static_cast<int64_t>(material.basis1.size()) * 4);
    for (std::size_t i = 0; i < material.basis1.size(); ++i) {
        const std::array<float, 3> &x = material.basis1[i];
        const std::array<float, 3> &y = material.basis2[i];
        const std::array<float, 3> &z = material.basis0[i];
        const double hand = dot_of_cross(x, y, z) >= 0.0 ? 1.0 : -1.0;
        const int64_t base = static_cast<int64_t>(i) * 4;
        tangents[base] = x[0];
        tangents[base + 1] = x[1];
        tangents[base + 2] = x[2];
        tangents[base + 3] = static_cast<float>(hand);
    }
    return tangents;
}

PackedVector2Array uv_array(const std::vector<float> &uvs) {
    const std::size_t count = uvs.size() / 2;
    PackedVector2Array array;
    array.resize(static_cast<int64_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        array[static_cast<int64_t>(i)] = Vector2(uvs[i * 2], uvs[i * 2 + 1]);
    }
    return array;
}

// Raw vertex colour (R,G,B)/255 decoded from D3DCOLOR memory B,G,R,A. The
// alpha byte is not decoded; vertices stay opaque.
PackedColorArray color_array(const std::vector<float> &vertex_colors) {
    const std::size_t count = vertex_colors.size() / 3;
    PackedColorArray array;
    array.resize(static_cast<int64_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        array[static_cast<int64_t>(i)] =
            Color(vertex_colors[i * 3], vertex_colors[i * 3 + 1], vertex_colors[i * 3 + 2], 1.0f);
    }
    return array;
}

// Skinned bind pose: four global bone indices plus four normalized weights
// per vertex (the reader already applied the material palette and divided by
// the vertex weight total). Godot stores them as the surface skin arrays;
// Skeleton3D wiring is milestone M5.
void fill_skin_arrays(const RbmMaterial &material, PackedInt32Array &r_bones,
                      PackedFloat32Array &r_weights) {
    const std::size_t count = material.skin.size();
    r_bones.resize(static_cast<int64_t>(count) * 4);
    r_weights.resize(static_cast<int64_t>(count) * 4);
    for (std::size_t i = 0; i < count; ++i) {
        const RbmSkinInfluence &influence = material.skin[i];
        for (std::size_t slot = 0; slot < 4; ++slot) {
            const int64_t base = static_cast<int64_t>(i) * 4 + static_cast<int64_t>(slot);
            r_bones[base] = static_cast<int32_t>(influence.bone[slot]);
            r_weights[base] = influence.normalized_weight[slot];
        }
    }
}

PackedInt32Array index_array(const std::vector<std::uint16_t> &indices) {
    PackedInt32Array array;
    array.resize(static_cast<int64_t>(indices.size()));
    for (std::size_t i = 0; i < indices.size(); ++i) {
        array[static_cast<int64_t>(i)] = static_cast<int32_t>(indices[i]);
    }
    return array;
}

// Fills one surface's array bundle. Vertex layout is centralized here
// (plan section 5.1): positions, normals from the decoded stream (or the
// COLOR0 basis for bump families), tangents only for bump families, UV,
// vertex colours, skin arrays for skinned materials and the wound indices.
// UV2 stays empty: the only second UV (VegetationDetail) is deferred and
// preserved raw by the reader.
void fill_surface_arrays(const RbmMaterial &material, const std::vector<std::uint16_t> &indices,
                         Array &r_arrays) {
    r_arrays.resize(Mesh::ARRAY_MAX); // NIL everywhere; set the decoded parts
    r_arrays[Mesh::ARRAY_VERTEX] = vector3_array_from_triples(material.positions);

    const bool has_normals = !material.normals.empty();
    const bool has_basis = !material.basis0.empty();
    if (has_normals) {
        r_arrays[Mesh::ARRAY_NORMAL] = vector3_array_from_triples(material.normals);
    } else if (has_basis) {
        // Bump families: COLOR0 is the world-normal (Z) basis, decoded
        // (2c/255-1); the reader invents no i8 normal stream for them.
        r_arrays[Mesh::ARRAY_NORMAL] = vector3_array_from_basis(material.basis0);
    }
    if (!material.basis1.empty() && material.basis0.size() == material.basis1.size() &&
        material.basis2.size() == material.basis1.size()) {
        r_arrays[Mesh::ARRAY_TANGENT] = tangent_array_from_basis(material);
    }
    if (!material.uvs.empty()) {
        r_arrays[Mesh::ARRAY_TEX_UV] = uv_array(material.uvs);
    }
    if (!material.vertex_colors.empty()) {
        r_arrays[Mesh::ARRAY_COLOR] = color_array(material.vertex_colors);
    }
    if (material.layout.skinned && !material.skin.empty()) {
        PackedInt32Array bones;
        PackedFloat32Array weights;
        fill_skin_arrays(material, bones, weights);
        r_arrays[Mesh::ARRAY_BONES] = bones;
        r_arrays[Mesh::ARRAY_WEIGHTS] = weights;
    }
    r_arrays[Mesh::ARRAY_INDEX] = index_array(indices);
}

// Basic StandardMaterial3D with "native" provenance (plan section 5.1):
// white albedo, alpha from the stored opacity. The sixteen constants carry
// no established shader semantics yet, texture images are not loaded (a
// later step) and ShaderMaterial translation is plan section 5.4.
Ref<StandardMaterial3D> make_basic_material(const RbmMaterial &material) {
    Ref<StandardMaterial3D> surface_material;
    surface_material.instantiate();
    const float opacity = std::clamp(material.opacity, 0.0f, 1.0f);
    surface_material->set_albedo(Color(1.0f, 1.0f, 1.0f, opacity));
    if (opacity < 1.0f) {
        surface_material->set_transparency(BaseMaterial3D::TRANSPARENCY_ALPHA);
    }
    return surface_material;
}

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

Dictionary make_material_descriptor(const RbmMaterial &material, const RbmSurfacePlan &plan,
                                    int64_t surface_index,
                                    const Ref<StandardMaterial3D> &surface_material) {
    Dictionary descriptor;
    descriptor["name"] = String(material.name.c_str());
    descriptor["family"] = string_from_view(jc_rbm_material_family_name(material.layout.family));
    Array textures;
    for (const std::string &texture : material.textures) {
        textures.push_back(String(texture.c_str()));
    }
    descriptor["textures"] = textures; // four slots preserved, empties included
    Array constants;
    for (const float constant : material.constants) {
        constants.push_back(constant);
    }
    descriptor["constants"] = constants;
    descriptor["opacity"] = material.opacity;
    descriptor["primitive"] = static_cast<int64_t>(material.primitive);
    descriptor["provenance"] = String("native");
    descriptor["vertex_count"] = static_cast<int64_t>(material.vertex_count);
    descriptor["index_count"] = static_cast<int64_t>(plan.source_index_count);
    descriptor["surface_index"] = surface_index; // -1 when skipped
    descriptor["built"] = !plan.skipped;
    descriptor["winding"] = string_from_view(jc_rbm_surface_winding_name(plan.winding));
    descriptor["skip_reason"] = String(plan.skip_reason.c_str());
    descriptor["skinned"] = plan.skinned;
    // W2.1 material plan (jc_material_plan_for_name): the semantic family,
    // the shader path ("" = StandardMaterial3D fallback), the blend policy
    // with its provenance, the vertex-colour flags, the env-cube want and
    // the evidence note. Additive: the keys above keep their meaning.
    descriptor["material_family"] = string_from_view(plan.material.family);
    descriptor["shader"] = string_from_view(plan.material.shader);
    descriptor["blend_policy"] =
        string_from_view(jc_material_blend_policy_name(plan.material.blend));
    descriptor["blend_provenance"] =
        string_from_view(jc_provenance_name(plan.material.blend_provenance));
    Dictionary vertex_color_flags;
    vertex_color_flags["color0"] = plan.material.uses_color0;
    vertex_color_flags["color1"] = plan.material.uses_color1;
    vertex_color_flags["color3"] = plan.material.uses_color3;
    vertex_color_flags["basis"] = plan.material.uses_basis;
    descriptor["vertex_color_flags"] = vertex_color_flags;
    descriptor["env_cube"] = plan.material.env_cube;
    descriptor["normal_slot"] = static_cast<int64_t>(plan.material.normal_slot);
    descriptor["plan_provenance"] =
        string_from_view(jc_provenance_name(plan.material.mapping_provenance));
    descriptor["plan_note"] = string_from_view(plan.material.note);
    if (surface_material.is_valid()) {
        descriptor["material"] = surface_material;
    } else {
        descriptor["material"] = Variant();
    }
    return descriptor;
}

} // namespace

void JCMeshBridge::_bind_methods() {
    ClassDB::bind_static_method("JCMeshBridge",
                                D_METHOD("build_from_rbm_bytes", "bytes", "allow_skinned"),
                                &JCMeshBridge::build_from_rbm_bytes, DEFVAL(false));
}

Dictionary JCMeshBridge::build_from_rbm_bytes(const PackedByteArray &bytes, bool allow_skinned) {
    // Structured result; every failure path returns a null mesh plus a reason
    // instead of crashing or printing.
    Dictionary result;
    result["mesh"] = Variant();
    result["materials"] = Array();
    result["skinned"] = false;
    result["surface_count"] = static_cast<int64_t>(0);
    result["disposition"] = String("error");
    result["provenance"] = String();
    result["error"] = Dictionary();

    RbmParseOptions options;
    options.allow_skinned_bind_pose = allow_skinned;
    const std::span<const std::uint8_t> input =
        bytes.size() > 0
            ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
            : std::span<const std::uint8_t>{};

    auto parsed = jc_parse_rbm(input, "rbm", options);
    if (!parsed.has_value()) {
        const JCError &error = parsed.error();
        Dictionary error_info;
        error_info["code"] = string_from_view(jc_error_code_name(error.code));
        error_info["source"] = String(error.source.c_str());
        error_info["offset"] = static_cast<int64_t>(error.offset);
        error_info["reason"] = String(error.reason.c_str());
        error_info["formatted"] = String(error.format().c_str());
        result["error"] = error_info;
        return result;
    }

    RbmModel model = std::move(parsed.value());
    const RbmMeshPlan plan = jc_rbm_plan_mesh(model);

    Ref<ArrayMesh> mesh;
    if (plan.built_count > 0) {
        mesh.instantiate();
    }

    Array descriptors;
    for (std::size_t i = 0; i < model.materials.size(); ++i) {
        const RbmMaterial &material = model.materials[i];
        const RbmSurfacePlan &surface_plan = plan.surfaces[i];
        int64_t surface_index = -1;
        Ref<StandardMaterial3D> surface_material;
        if (!surface_plan.skipped && mesh.is_valid()) {
            const std::vector<std::uint16_t> indices =
                jc_rbm_surface_indices(material, surface_plan);
            Array arrays;
            fill_surface_arrays(material, indices, arrays);
            mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
            surface_index = mesh->get_surface_count() - 1;
            surface_material = make_basic_material(material);
            mesh->surface_set_material(surface_index, surface_material);
        }
        descriptors.push_back(
            make_material_descriptor(material, surface_plan, surface_index, surface_material));
    }

    result["materials"] = descriptors;
    result["skinned"] = model.skinned;
    result["surface_count"] =
        mesh.is_valid() ? static_cast<int64_t>(mesh->get_surface_count()) : static_cast<int64_t>(0);
    if (mesh.is_valid()) {
        result["mesh"] = mesh;
    }
    result["disposition"] =
        String(plan.built_count == 0 ? "skipped" : (plan.skipped_count > 0 ? "partial" : "ok"));
    result["provenance"] = string_from_view(jc_provenance_name(model.provenance));
    return result;
}

} // namespace godot
