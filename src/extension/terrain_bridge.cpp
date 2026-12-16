#include "extension/terrain_bridge.hpp"

#include "core/provenance.hpp"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector3.hpp>
#include <span>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Pure planning seam (no Godot types): see terrain_bridge.hpp for the
// contract. This is the shared drawn/collision triangle plan (plan section
// 5.3): the M8 Jolt collision layer will consume the same TerrainPatchPlan.
// ---------------------------------------------------------------------------
namespace just_godot {
namespace {
// Structured failure value for the seam; the source label matches the
// heightfield reader's ("terrain") and offsets stay 0 like the reader's.
JCError patch_error(JCErrorCode code, std::string reason) {
    return JCError{code, "terrain", 0, std::move(reason)};
}
} // namespace

JCResult<TerrainPatchPlan> jc_terrain_plan_patch(const TerrainHeightfield &field,
                                                 std::uint32_t origin_x, std::uint32_t origin_z,
                                                 std::uint32_t patch_width,
                                                 std::uint32_t patch_height,
                                                 TerrainSourceSlot slot) {
    // Validate everything before allocating (the reader's contract).
    if (field.samples.size() != kTerrainGridSampleCount) {
        return JCResult<TerrainPatchPlan>::err(patch_error(
            JCErrorCode::malformed, "heightfield grid is empty or malformed: expected " +
                                        std::to_string(kTerrainGridSampleCount) + " samples, got " +
                                        std::to_string(field.samples.size())));
    }
    if (!std::isfinite(field.origin_x) || !std::isfinite(field.origin_z) ||
        !std::isfinite(field.cell_size) || field.cell_size <= 0.0f) {
        return JCResult<TerrainPatchPlan>::err(
            patch_error(JCErrorCode::invalid_argument,
                        "heightfield frame must be finite with a positive cell size, got origin (" +
                            std::to_string(field.origin_x) + ", " + std::to_string(field.origin_z) +
                            ") cell " + std::to_string(field.cell_size)));
    }
    // The triangle list is exactly jc_terrain_patch_indices' output — the
    // same call the collision path (M8) will make — so the drawn mesh and
    // the collision shape agree by construction (plan section 5.3). That
    // call also validates the extent (>= 2x2 samples, inside the 512x512
    // grid) before allocating; reject, never wrap (the guest &511 toroidal
    // wrap is jc_terrain_guest_getter's separate behaviour).
    auto indices = jc_terrain_patch_indices(origin_x, origin_z, patch_width, patch_height);
    if (!indices.has_value()) {
        return JCResult<TerrainPatchPlan>::err(std::move(indices).error());
    }
    const std::size_t vertex_count = static_cast<std::size_t>(patch_width) * patch_height;
    const TerrainHeightModel model = field.sources.model(slot);

    TerrainPatchPlan plan;
    plan.origin_x = origin_x;
    plan.origin_z = origin_z;
    plan.patch_width = patch_width;
    plan.patch_height = patch_height;
    plan.origin_world_x = field.origin_x + static_cast<float>(origin_x) * field.cell_size;
    plan.origin_world_z = field.origin_z + static_cast<float>(origin_z) * field.cell_size;
    plan.cell_size = field.cell_size;
    plan.slot = slot;
    plan.model = model;
    plan.positions.reserve(vertex_count);
    plan.normals.resize(vertex_count); // zero-filled placeholders
    plan.uvs.reserve(vertex_count);
    plan.indices = std::move(indices.value());
    plan.vertex_count = static_cast<std::uint32_t>(vertex_count);
    plan.triangle_count = static_cast<std::uint32_t>(plan.indices.size() / 3);
    plan.index_count = static_cast<std::uint32_t>(plan.indices.size());
    plan.grid_provenance = field.provenance;
    plan.scale_provenance = jc_terrain_height_model_provenance(model);

    // Vertices: world-space metres, Y-up, no axis conversion. Vertex (x,z)
    // sits at the sample (origin_x+x, origin_z+z); the slot's scale model
    // turns the raw u16 into the height (kDrawnU16 default: sample *
    // 1785/65535; the models keep their separate documented constants).
    for (std::uint32_t z = 0; z < patch_height; ++z) {
        for (std::uint32_t x = 0; x < patch_width; ++x) {
            const std::uint32_t sample_x = origin_x + x;
            const std::uint32_t sample_z = origin_z + z;
            const std::uint16_t sample = field.samples[sample_z * kTerrainGridWidth + sample_x];
            const float height = jc_terrain_scale_sample(sample, model);
            const float world_x = field.origin_x + static_cast<float>(sample_x) * field.cell_size;
            const float world_z = field.origin_z + static_cast<float>(sample_z) * field.cell_size;
            plan.positions.push_back({world_x, height, world_z});
        }
    }

    // Normals: area-weighted face normals oriented upward. The decoded index
    // order (docs section 5.1) winds every triangle clockwise seen from above
    // in a right-handed Y-up system, so each face normal is flipped to the
    // graph's unique upward normal before accumulation. Heights are finite
    // u16-derived, so every face normal has |n.y| = cell_size^2 > 0 and each
    // accumulated normal normalizes safely. Deterministic: fixed face order.
    for (std::size_t tri = 0; tri + 2 < plan.indices.size(); tri += 3) {
        const std::array<float, 3> &p0 = plan.positions[plan.indices[tri]];
        const std::array<float, 3> &p1 = plan.positions[plan.indices[tri + 1]];
        const std::array<float, 3> &p2 = plan.positions[plan.indices[tri + 2]];
        const double e1x = static_cast<double>(p1[0]) - p0[0];
        const double e1y = static_cast<double>(p1[1]) - p0[1];
        const double e1z = static_cast<double>(p1[2]) - p0[2];
        const double e2x = static_cast<double>(p2[0]) - p0[0];
        const double e2y = static_cast<double>(p2[1]) - p0[1];
        const double e2z = static_cast<double>(p2[2]) - p0[2];
        double nx = e1y * e2z - e1z * e2y;
        double ny = e1z * e2x - e1x * e2z;
        double nz = e1x * e2y - e1y * e2x;
        if (ny < 0.0) {
            nx = -nx;
            ny = -ny;
            nz = -nz;
        }
        for (int corner = 0; corner < 3; ++corner) {
            std::array<float, 3> &normal = plan.normals[plan.indices[tri + corner]];
            normal[0] += static_cast<float>(nx);
            normal[1] += static_cast<float>(ny);
            normal[2] += static_cast<float>(nz);
        }
    }
    for (std::array<float, 3> &normal : plan.normals) {
        const double length = std::sqrt(static_cast<double>(normal[0]) * normal[0] +
                                        static_cast<double>(normal[1]) * normal[1] +
                                        static_cast<double>(normal[2]) * normal[2]);
        normal[0] = static_cast<float>(normal[0] / length);
        normal[1] = static_cast<float>(normal[1] / length);
        normal[2] = static_cast<float>(normal[2] / length);
    }

    // UVs: chunk-relative on the GlobalTerrainData 512 m chunk grid anchored
    // at the field origin (docs section 5.1: per-chunk UV
    // (world - chunk_origin)/512). A vertex exactly on a chunk edge belongs
    // to the next chunk (u/v = 0), matching the floor form of the formula.
    for (const std::array<float, 3> &position : plan.positions) {
        const double u_base =
            (static_cast<double>(position[0]) - field.origin_x) / kTerrainChunkWorldSize;
        const double v_base =
            (static_cast<double>(position[2]) - field.origin_z) / kTerrainChunkWorldSize;
        plan.uvs.push_back({static_cast<float>(u_base - std::floor(u_base)),
                            static_cast<float>(v_base - std::floor(v_base))});
    }

    return JCResult<TerrainPatchPlan>::ok(std::move(plan));
}
} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing bridge: validates the world-space patch request, consumes the
// pure plan and creates the ArrayMesh, the placeholder material and the
// result dictionaries.
// ---------------------------------------------------------------------------
namespace godot {
// The bridge consumes the pure planning seam; keep the names unqualified in
// this translation unit only.
using just_godot::jc_error_code_name;
using just_godot::jc_parse_global_heights;
using just_godot::jc_provenance_name;
using just_godot::jc_terrain_height_model_name;
using just_godot::jc_terrain_plan_patch;
using just_godot::jc_terrain_source_slot_from_name;
using just_godot::jc_terrain_source_slot_name;
using just_godot::JCError;
using just_godot::JCErrorCode;
using just_godot::kTerrainGridHeight;
using just_godot::kTerrainGridWidth;
using just_godot::kTerrainPatchDiagonal;
using just_godot::TerrainHeightfield;
using just_godot::TerrainPatchPlan;
namespace {
String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}
Dictionary make_error_dictionary(const JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(jc_error_code_name(error.code));
    error_info["source"] = String(error.source.c_str());
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = String(error.reason.c_str());
    error_info["formatted"] = String(error.format().c_str());
    return error_info;
}
Dictionary make_invalid_argument(const std::string &reason) {
    return make_error_dictionary(JCError{JCErrorCode::invalid_argument, "terrain", 0, reason});
}
// World positions, normals and UVs share the plan's per-vertex layout
// (source-local Y-up metres, no conversion).
PackedVector3Array position_array(const std::vector<std::array<float, 3>> &positions) {
    PackedVector3Array array;
    array.resize(static_cast<int64_t>(positions.size()));
    for (std::size_t i = 0; i < positions.size(); ++i) {
        array[static_cast<int64_t>(i)] = Vector3(positions[i][0], positions[i][1], positions[i][2]);
    }
    return array;
}
PackedVector2Array uv_array(const std::vector<std::array<float, 2>> &uvs) {
    PackedVector2Array array;
    array.resize(static_cast<int64_t>(uvs.size()));
    for (std::size_t i = 0; i < uvs.size(); ++i) {
        array[static_cast<int64_t>(i)] = Vector2(uvs[i][0], uvs[i][1]);
    }
    return array;
}
PackedInt32Array index_array(const std::vector<std::uint32_t> &indices) {
    PackedInt32Array array;
    array.resize(static_cast<int64_t>(indices.size()));
    for (std::size_t i = 0; i < indices.size(); ++i) {
        array[static_cast<int64_t>(i)] = static_cast<int32_t>(indices[i]);
    }
    return array;
}
Dictionary make_plan_dictionary(const TerrainPatchPlan &plan) {
    Dictionary plan_dict;
    plan_dict["vertex_count"] = static_cast<int64_t>(plan.vertex_count);
    plan_dict["normal_count"] = static_cast<int64_t>(plan.normals.size());
    plan_dict["triangle_count"] = static_cast<int64_t>(plan.triangle_count);
    plan_dict["index_count"] = static_cast<int64_t>(plan.index_count);
    plan_dict["origin_x"] = static_cast<int64_t>(plan.origin_x);
    plan_dict["origin_z"] = static_cast<int64_t>(plan.origin_z);
    plan_dict["patch_width"] = static_cast<int64_t>(plan.patch_width);
    plan_dict["patch_height"] = static_cast<int64_t>(plan.patch_height);
    plan_dict["origin_world_x"] = plan.origin_world_x;
    plan_dict["origin_world_z"] = plan.origin_world_z;
    plan_dict["cell_size"] = plan.cell_size;
    plan_dict["source_slot"] = String(jc_terrain_source_slot_name(plan.slot));
    plan_dict["height_model"] = String(jc_terrain_height_model_name(plan.model));
    plan_dict["diagonal"] = string_from_view(kTerrainPatchDiagonal);
    plan_dict["grid_provenance"] = string_from_view(jc_provenance_name(plan.grid_provenance));
    plan_dict["scale_provenance"] = string_from_view(jc_provenance_name(plan.scale_provenance));
    return plan_dict;
}
} // namespace

void JCTerrainBridge::_bind_methods() {
    ClassDB::bind_static_method("JCTerrainBridge",
                                D_METHOD("build_patch_from_heightfield_bytes", "bytes", "origin_x",
                                         "origin_z", "size", "source_slot_name"),
                                &JCTerrainBridge::build_patch_from_heightfield_bytes,
                                DEFVAL("drawn"));
}

Dictionary JCTerrainBridge::build_patch_from_heightfield_bytes(const PackedByteArray &bytes,
                                                               float origin_x, float origin_z,
                                                               int64_t size,
                                                               String source_slot_name) {
    // Structured result; every failure path returns a null mesh plus a reason
    // instead of crashing or printing.
    Dictionary result;
    result["mesh"] = Variant();
    result["plan"] = Dictionary();
    result["disposition"] = String("error");
    result["material_provenance"] = String();
    result["error"] = Dictionary();

    const std::span<const std::uint8_t> input =
        bytes.size() > 0
            ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
            : std::span<const std::uint8_t>{};
    auto parsed = jc_parse_global_heights(input, "GlobalHeights.raw");
    if (!parsed.has_value()) {
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    TerrainHeightfield field = std::move(parsed.value());

    // Origin: world metres for the patch corner. Reject, never wrap: finite,
    // exactly on the sample grid, inside the node span (jc_terrain_cache_cell
    // behaviour; the guest &511 wrap is a separate path).
    if (!std::isfinite(origin_x) || !std::isfinite(origin_z)) {
        result["error"] =
            make_invalid_argument("patch origin must be finite, got (" + std::to_string(origin_x) +
                                  ", " + std::to_string(origin_z) + ")");
        return result;
    }
    const double grid_x = (static_cast<double>(origin_x) - field.origin_x) / field.cell_size;
    const double grid_z = (static_cast<double>(origin_z) - field.origin_z) / field.cell_size;
    if (grid_x != std::floor(grid_x) || grid_z != std::floor(grid_z)) {
        result["error"] = make_invalid_argument("patch origin (" + std::to_string(origin_x) + ", " +
                                                std::to_string(origin_z) + ") is not on the " +
                                                std::to_string(field.cell_size) + " m sample grid");
        return result;
    }
    if (grid_x < 0.0 || grid_z < 0.0 || grid_x > kTerrainGridWidth - 1.0 ||
        grid_z > kTerrainGridHeight - 1.0) {
        result["error"] = make_error_dictionary(JCError{
            JCErrorCode::out_of_range, "terrain", 0,
            "patch origin (" + std::to_string(origin_x) + ", " + std::to_string(origin_z) +
                ") is outside the heightfield node span [" + std::to_string(field.origin_x) + ", " +
                std::to_string(field.origin_x + (kTerrainGridWidth - 1.0f) * field.cell_size) +
                "] x [" + std::to_string(field.origin_z) + ", " +
                std::to_string(field.origin_z + (kTerrainGridHeight - 1.0f) * field.cell_size) +
                "]"});
        return result;
    }
    const auto origin_sample_x = static_cast<std::uint32_t>(std::llround(grid_x));
    const auto origin_sample_z = static_cast<std::uint32_t>(std::llround(grid_z));
    // size: cells per side. Bounded before the +1 sample conversion.
    if (size < 1 || size > static_cast<int64_t>(kTerrainGridWidth) - 1) {
        result["error"] = make_invalid_argument("patch must span at least one cell, got size " +
                                                std::to_string(size));
        return result;
    }
    if (static_cast<int64_t>(origin_sample_x) + size + 1 > kTerrainGridWidth ||
        static_cast<int64_t>(origin_sample_z) + size + 1 > kTerrainGridHeight) {
        result["error"] = make_invalid_argument(
            "patch [" + std::to_string(origin_sample_x) + "," + std::to_string(origin_sample_z) +
            ")+[" + std::to_string(size + 1) + "x" + std::to_string(size + 1) +
            "] leaves the 512x512 grid");
        return result;
    }
    const std::string slot_text = std::string(source_slot_name.utf8().get_data());
    const auto slot = jc_terrain_source_slot_from_name(slot_text);
    if (!slot.has_value()) {
        result["error"] =
            make_invalid_argument("unknown source slot '" + slot_text +
                                  "'; expected drawn, ground, physics, planner or cache");
        return result;
    }

    auto planned = jc_terrain_plan_patch(field, origin_sample_x, origin_sample_z,
                                         static_cast<std::uint32_t>(size + 1),
                                         static_cast<std::uint32_t>(size + 1), slot.value());
    if (!planned.has_value()) {
        result["error"] = make_error_dictionary(planned.error());
        return result;
    }
    TerrainPatchPlan plan = std::move(planned.value());

    // Drawn terrain mesh: one ArrayMesh surface with the plan's explicit
    // per-cell triangles — NOT ArrayTerrain, whose automatic triangulation
    // could split cells differently and break drawn/collision agreement
    // (plan section 5.3: geometry and collision share one triangle plan).
    Ref<ArrayMesh> mesh;
    mesh.instantiate();
    Array arrays;
    arrays.resize(Mesh::ARRAY_MAX);
    arrays[Mesh::ARRAY_VERTEX] = position_array(plan.positions);
    arrays[Mesh::ARRAY_NORMAL] = position_array(plan.normals);
    arrays[Mesh::ARRAY_TEX_UV] = uv_array(plan.uvs);
    arrays[Mesh::ARRAY_INDEX] = index_array(plan.indices);
    mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);

    // Basic placeholder material, "native" provenance: white albedo with
    // back-face culling disabled. The decoded index order (docs section 5.1)
    // winds each triangle clockwise seen from above in Godot's right-handed
    // CCW-front convention, so with default culling the drawn patch would be
    // invisible from above; disabling culling keeps the decoded triangles
    // verbatim while the patch stays visible. No ground textures are invented
    // here: GlobalTerrainData chunk textures are a later step.
    Ref<StandardMaterial3D> material;
    material.instantiate();
    material->set_albedo(Color(1.0f, 1.0f, 1.0f, 1.0f));
    material->set_cull_mode(BaseMaterial3D::CULL_DISABLED);
    mesh->surface_set_material(0, material);

    result["mesh"] = mesh;
    result["plan"] = make_plan_dictionary(plan);
    result["disposition"] = String("ok");
    result["material_provenance"] = String("native");
    return result;
}
} // namespace godot
