#include "extension/world_assembler.hpp"

#include "core/provenance.hpp"
#include "extension/material_builder.hpp"
#include "extension/material_plan.hpp"
#include "extension/mesh_bridge.hpp"
#include "extension/terrain_bridge.hpp"
#include "extension/texture_bridge.hpp"

#include <godot_cpp/classes/base_material3d.hpp>
#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/classes/texture.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/core/math.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/aabb.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <cstring>
#include <utility>

// ---------------------------------------------------------------------------
// Pure planning seam (no Godot types): see world_assembler.hpp for the
// contract. The seam parses `.lod`/`.rbm` entries through the supplied
// lookups, decides every record's disposition and hashes the plan
// deterministically; it creates no Godot resources.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

// FNV-1a (64-bit) over the canonical plan bytes: no pointers, no map
// iteration and no run-dependent state enter the hash, so identical inputs
// always produce identical hashes.
class JcSceneHasher {
public:
    void u8(std::uint8_t value) noexcept {
        hash_ ^= value;
        hash_ *= kPrime;
    }

    void u16(std::uint16_t value) noexcept {
        for (int shift = 0; shift < 16; shift += 8) {
            u8(static_cast<std::uint8_t>(value >> shift));
        }
    }

    void u32(std::uint32_t value) noexcept {
        for (int shift = 0; shift < 32; shift += 8) {
            u8(static_cast<std::uint8_t>(value >> shift));
        }
    }

    void u64(std::uint64_t value) noexcept {
        for (int shift = 0; shift < 64; shift += 8) {
            u8(static_cast<std::uint8_t>(value >> shift));
        }
    }

    // Raw little-endian bits: float comparisons in the plan are exact-equality
    // comparisons, so hashing the stored bits is the faithful canonical form.
    void f32(float value) noexcept {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        u32(bits);
    }

    void f64(double value) noexcept {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        u64(bits);
    }

    // Length-prefixed text: the prefix keeps adjacent fields unambiguous.
    void text(std::string_view value) noexcept {
        u64(value.size());
        for (const char character : value) {
            u8(static_cast<std::uint8_t>(character));
        }
    }

    std::uint64_t value() const noexcept { return hash_; }

private:
    static constexpr std::uint64_t kOffsetBasis = 0xcbf29ce484222325ULL;
    static constexpr std::uint64_t kPrime = 0x100000001b3ULL;
    std::uint64_t hash_ = kOffsetBasis;
};

std::uint64_t jc_hash_cgd_plan(const JcCgdPlacementPlan &plan) noexcept {
    JcSceneHasher hasher;
    for (const char character : JcCgdPlacementPlan::kHashVersion) {
        hasher.u8(static_cast<std::uint8_t>(character));
    }
    hasher.text(plan.source);
    hasher.u32(plan.variant);
    hasher.u32(plan.transform_count);
    hasher.u32(plan.lod_count);
    hasher.u64(plan.placed_count);
    hasher.u64(plan.skipped_count);
    hasher.u64(plan.invalid_lod_index_count);
    for (const JcCgdPlacement &placement : plan.placements) {
        hasher.u64(placement.transform_index);
        hasher.u64(placement.lod_index);
        hasher.text(placement.lod_reference);
        for (const float value : placement.transform.basis_columns) {
            hasher.f32(value);
        }
        for (const float value : placement.transform.translation) {
            hasher.f32(value);
        }
        hasher.f64(placement.transform.determinant);
        hasher.u8(placement.placed ? 1 : 0);
        hasher.text(placement.disposition);
        hasher.text(placement.reason);
        hasher.text(placement.rbm_reference);
        hasher.u64(placement.lod_level_index);
        hasher.u32(placement.surface_count);
    }
    return hasher.value();
}

std::uint64_t jc_hash_world_scene(const JcWorldScenePlan &plan) noexcept {
    JcSceneHasher hasher;
    for (const char character : JcWorldScenePlan::kHashVersion) {
        hasher.u8(static_cast<std::uint8_t>(character));
    }
    hasher.u64(plan.placed_count);
    hasher.u64(plan.skipped_count);
    hasher.u64(plan.nested_reported_count);
    hasher.u64(plan.unclassified_count);
    for (const JcWorldPlacement &placement : plan.placements) {
        hasher.u64(placement.record_index);
        hasher.u8(static_cast<std::uint8_t>(placement.kind));
        hasher.u32(placement.instance_id);
        hasher.u16(placement.flags);
        hasher.u64(placement.marker_offset);
        for (const float value : placement.transform.basis_columns) {
            hasher.f32(value);
        }
        for (const float value : placement.transform.translation) {
            hasher.f32(value);
        }
        hasher.f64(placement.transform.determinant);
        hasher.u8(placement.placed ? 1 : 0);
        hasher.text(placement.disposition);
        hasher.text(placement.reason);
        hasher.text(placement.lod_reference);
        hasher.text(placement.rbm_reference);
        hasher.u64(placement.lod_level_index);
        hasher.u32(placement.surface_count);
        hasher.u64(placement.additional_references.size());
        for (const std::string &reference : placement.additional_references) {
            hasher.text(reference);
        }
    }
    return hasher.value();
}

// Cap on one skipped record's reason trail: a long trail is never worth an
// unbounded string, and 32 entries already identify the failure.
constexpr std::size_t kMaxReasonTrail = 32;

void add_trail(std::vector<std::string> &trail, std::size_t &dropped, std::string entry) {
    if (trail.size() < kMaxReasonTrail) {
        trail.push_back(std::move(entry));
    } else {
        ++dropped;
    }
}

std::string join_trail(const std::vector<std::string> &trail, std::size_t dropped) {
    std::string joined;
    for (std::size_t i = 0; i < trail.size(); ++i) {
        if (i > 0) {
            joined += "; ";
        }
        joined += trail[i];
    }
    if (dropped > 0) {
        if (!joined.empty()) {
            joined += "; ";
        }
        joined += "+";
        joined += std::to_string(dropped);
        joined += " more";
    }
    return joined;
}

} // namespace

JcWorldTransform jc_blo_transform_to_godot(const BloTransform &transform) noexcept {
    JcWorldTransform result;
    const std::array<float, 9> &basis = transform.basis;
    // The stored basis is row-major (basis[row * 3 + col], world = basis *
    // local + translation). Column c of that matrix is the image of local
    // axis c, and the Godot basis columns are exactly those axis images, so
    // the Godot basis reproduces basis * local without any further flip.
    result.basis_columns = {basis[0], basis[3], basis[6],  // column 0: image of local X
                            basis[1], basis[4], basis[7],  // column 1: image of local Y
                            basis[2], basis[5], basis[8]}; // column 2: image of local Z
    result.translation = transform.translation;
    // Standard determinant of the stored 3x3; a negative value reverses
    // apparent winding and is preserved, never corrected (docs 2.4/2.5).
    const double a = basis[0];
    const double b = basis[1];
    const double c = basis[2];
    const double d = basis[3];
    const double e = basis[4];
    const double f = basis[5];
    const double g = basis[6];
    const double h = basis[7];
    const double i = basis[8];
    result.determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    return result;
}

JcFrameCameraParams jc_frame_camera_params() noexcept {
    // docs/decoding-reference.md section 5.11, frame 4230 visible pass
    // 0x20995740: effective per-draw shader constants (D3DTS_VIEW is not
    // necessarily the visible camera). Values are copied exactly; the native
    // Vulkan projection uses right-handed [0,1] clip depth and a Y flip.
    JcFrameCameraParams params;
    params.frame = 4230;
    params.eye = {14803.628, 123.680, -13790.794};
    params.target = {14607.6937, -103.3252, -13799.6454};
    params.forward = {-0.6531, -0.7567, -0.0295};
    params.fov_degrees = 65.0;
    params.pitch_degrees = -49.17;
    params.roll_degrees = -0.71;
    params.clip_depth = "vulkan_right_handed_0_1";
    params.y_flip = true;
    return params;
}

JcWorldScenePlan jc_plan_world_scene(const BloFile &file, const JcWorldAssetLookup &lookup) {
    JcWorldScenePlan plan;
    plan.unclassified_count = file.unclassified_count;
    plan.placements.reserve(file.records.size());
    for (std::size_t index = 0; index < file.records.size(); ++index) {
        const BloRecord &record = file.records[index];
        JcWorldPlacement placement;
        placement.record_index = index;
        placement.kind = record.kind;
        placement.instance_id = record.instance_id;
        placement.flags = record.flags;
        placement.marker_offset = record.marker_offset;
        placement.transform = jc_blo_transform_to_godot(record.transform);

        if (record.kind == BloRecordKind::Nested) {
            // Reported with its own transform; composition with the parent is
            // undecoded and never applied (docs section 2.5).
            placement.disposition = "nested_reported";
            placement.reason =
                "nested record: composition not decoded (docs 2.5); reported, not composed";
            plan.nested_reported_count += 1;
            plan.placements.push_back(std::move(placement));
            continue;
        }
        if (record.kind == BloRecordKind::Unclassified) {
            placement.disposition = "skipped";
            placement.reason = "unclassified marker: excluded by default (docs 2.5)";
            plan.skipped_count += 1;
            plan.placements.push_back(std::move(placement));
            continue;
        }

        if (record.lod_references.empty()) {
            placement.disposition = "skipped";
            placement.reason = "no .lod reference";
            plan.skipped_count += 1;
            plan.placements.push_back(std::move(placement));
            continue;
        }

        // First placeable level wins: the first listed level whose basename
        // resolves, parses and builds at least one mesh surface. Every
        // rejection is recorded in a deterministic reason trail.
        std::vector<std::string> trail;
        std::size_t dropped = 0;
        bool placed = false;
        for (const std::string &lod_reference : record.lod_references) {
            const std::string lod_basename(jc_lod_basename(lod_reference));
            const std::optional<std::span<const std::uint8_t>> lod_bytes =
                lookup.lod ? lookup.lod(lod_basename) : std::nullopt;
            if (!lod_bytes.has_value()) {
                add_trail(trail, dropped, "lod '" + lod_reference + "' not found");
                continue;
            }
            const auto lod_parsed = jc_parse_lod(*lod_bytes, lod_basename);
            if (!lod_parsed.has_value()) {
                add_trail(trail, dropped,
                          "lod '" + lod_reference + "' unparseable: " + lod_parsed.error().reason);
                continue;
            }
            const LodFile &lod = lod_parsed.value();
            if (lod.levels.empty()) {
                add_trail(trail, dropped, "lod '" + lod_reference + "' lists no levels");
                continue;
            }
            for (std::size_t level = 0; level < lod.levels.size(); ++level) {
                const LodLevel &entry = lod.levels[level];
                if (entry.placeholder) {
                    add_trail(trail, dropped,
                              "lod '" + lod_reference + "' level " + std::to_string(level) +
                                  " is a placeholder");
                    continue;
                }
                const std::string rbm_basename(jc_lod_basename(entry.reference));
                const std::optional<std::span<const std::uint8_t>> rbm_bytes =
                    lookup.rbm ? lookup.rbm(rbm_basename) : std::nullopt;
                if (!rbm_bytes.has_value()) {
                    add_trail(trail, dropped,
                              "level " + std::to_string(level) + " rbm '" + entry.reference +
                                  "' not found");
                    continue;
                }
                const auto rbm_parsed = jc_parse_rbm(*rbm_bytes, rbm_basename);
                if (!rbm_parsed.has_value()) {
                    add_trail(trail, dropped,
                              "level " + std::to_string(level) + " rbm '" + entry.reference +
                                  "' unparseable: " + rbm_parsed.error().reason);
                    continue;
                }
                const RbmMeshPlan mesh_plan = jc_rbm_plan_mesh(rbm_parsed.value());
                if (mesh_plan.built_count == 0) {
                    add_trail(trail, dropped,
                              "level " + std::to_string(level) + " rbm '" + entry.reference +
                                  "' builds no surfaces");
                    continue;
                }
                placement.placed = true;
                placement.lod_reference = lod_reference;
                placement.rbm_reference = entry.reference;
                placement.lod_level_index = level;
                placement.surface_count = mesh_plan.built_count;
                placement.disposition = "placed";
                placed = true;
                break;
            }
            if (placed) {
                break;
            }
        }
        if (placed) {
            // The record's other `.lod` references (e.g. a destroyed-state
            // lod) are reported, not placed, by this increment.
            for (const std::string &reference : record.lod_references) {
                if (reference != placement.lod_reference) {
                    placement.additional_references.push_back(reference);
                }
            }
            plan.placed_count += 1;
        } else {
            placement.disposition = "skipped";
            placement.reason = "no placeable .lod level: " + join_trail(trail, dropped);
            plan.skipped_count += 1;
        }
        plan.placements.push_back(std::move(placement));
    }
    plan.scene_hash = jc_hash_world_scene(plan);
    return plan;
}

JcWorldTransform jc_cgd_transform_to_godot(const CgdTransform &transform) noexcept {
    JcWorldTransform result;
    // Row-vector convention (v_world = v_local * M): column j of the stored
    // 4x4 is the image of local axis j, so the Godot basis columns are the
    // stored matrix's columns 0..2 (rows 0..2 of each column) — the same
    // axis-image rule the `.blo` transpose applies. Translation: floats
    // 12..14 (docs section 2.5).
    const std::array<float, 16> &m = transform.matrix;
    result.basis_columns = {m[0], m[4], m[8],   // column 0: image of local X
                            m[1], m[5], m[9],   // column 1: image of local Y
                            m[2], m[6], m[10]}; // column 2: image of local Z
    result.translation = {m[12], m[13], m[14]};
    // Standard determinant of the stored upper-left 3x3; preserved exactly
    // (a negative value reverses apparent winding; docs 2.4/2.5).
    const double a = m[0];
    const double b = m[1];
    const double c = m[2];
    const double d = m[4];
    const double e = m[5];
    const double f = m[6];
    const double g = m[8];
    const double h = m[9];
    const double i = m[10];
    result.determinant = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    return result;
}

namespace {

// Resolves one lod reference's first placeable level for the `.cgd` planner,
// mirroring jc_plan_world_scene's top-level rule: the first listed level
// whose basename resolves, parses and builds at least one mesh surface.
// Fills the placement's reference fields on success; on failure appends the
// deterministic reason-trail entries. Returns true when placed.
bool place_first_placeable_level(const std::string &lod_reference, const JcWorldAssetLookup &lookup,
                                 JcCgdPlacement &placement, std::vector<std::string> &trail,
                                 std::size_t &dropped) {
    const std::string lod_basename(jc_lod_basename(lod_reference));
    const std::optional<std::span<const std::uint8_t>> lod_bytes =
        lookup.lod ? lookup.lod(lod_basename) : std::nullopt;
    if (!lod_bytes.has_value()) {
        add_trail(trail, dropped, "lod '" + lod_reference + "' not found");
        return false;
    }
    const auto lod_parsed = jc_parse_lod(*lod_bytes, lod_basename);
    if (!lod_parsed.has_value()) {
        add_trail(trail, dropped,
                  "lod '" + lod_reference + "' unparseable: " + lod_parsed.error().reason);
        return false;
    }
    const LodFile &lod = lod_parsed.value();
    if (lod.levels.empty()) {
        add_trail(trail, dropped, "lod '" + lod_reference + "' lists no levels");
        return false;
    }
    for (std::size_t level = 0; level < lod.levels.size(); ++level) {
        const LodLevel &entry = lod.levels[level];
        if (entry.placeholder) {
            add_trail(trail, dropped,
                      "lod '" + lod_reference + "' level " + std::to_string(level) +
                          " is a placeholder");
            continue;
        }
        const std::string rbm_basename(jc_lod_basename(entry.reference));
        const std::optional<std::span<const std::uint8_t>> rbm_bytes =
            lookup.rbm ? lookup.rbm(rbm_basename) : std::nullopt;
        if (!rbm_bytes.has_value()) {
            add_trail(trail, dropped,
                      "level " + std::to_string(level) + " rbm '" + entry.reference +
                          "' not found");
            continue;
        }
        const auto rbm_parsed = jc_parse_rbm(*rbm_bytes, rbm_basename);
        if (!rbm_parsed.has_value()) {
            add_trail(trail, dropped,
                      "level " + std::to_string(level) + " rbm '" + entry.reference +
                          "' unparseable: " + rbm_parsed.error().reason);
            continue;
        }
        const RbmMeshPlan mesh_plan = jc_rbm_plan_mesh(rbm_parsed.value());
        if (mesh_plan.built_count == 0) {
            add_trail(trail, dropped,
                      "level " + std::to_string(level) + " rbm '" + entry.reference +
                          "' builds no surfaces");
            continue;
        }
        placement.rbm_reference = entry.reference;
        placement.lod_level_index = level;
        placement.surface_count = mesh_plan.built_count;
        return true;
    }
    return false;
}

} // namespace

JcCgdPlacementPlan jc_plan_cgd_placements(const CgdFile &file, const JcWorldAssetLookup &lookup,
                                          std::string_view source) {
    JcCgdPlacementPlan plan;
    plan.source = std::string(source);
    plan.variant = file.variant;
    plan.transform_count = file.transform_count;
    plan.lod_count = file.lod_count;
    plan.placements.reserve(file.transforms.size());
    for (std::size_t transform_index = 0; transform_index < file.transforms.size();
         ++transform_index) {
        JcCgdPlacement placement;
        placement.transform_index = transform_index;
        placement.transform = jc_cgd_transform_to_godot(file.transforms[transform_index]);

        // The lod index table is per transform; a transform without an index
        // (defensive: the parser keeps the tables aligned) never invents a
        // reference.
        if (transform_index >= file.lod_indices.size()) {
            placement.disposition = "skipped";
            placement.reason = "no lod index for this transform";
            plan.skipped_count += 1;
            plan.placements.push_back(std::move(placement));
            continue;
        }
        const std::size_t lod_index = file.lod_indices[transform_index];
        if (lod_index >= file.lod_strings.size()) {
            // Out-of-range index: counted, never placed (no fabricated
            // reference — docs section 2.5 keeps the strings verbatim).
            placement.lod_index = lod_index;
            placement.disposition = "skipped";
            placement.reason = "lod index " + std::to_string(lod_index) + " out of range (" +
                               std::to_string(file.lod_strings.size()) + " strings)";
            plan.invalid_lod_index_count += 1;
            plan.skipped_count += 1;
            plan.placements.push_back(std::move(placement));
            continue;
        }

        placement.lod_index = lod_index;
        placement.lod_reference = file.lod_strings[lod_index];
        std::vector<std::string> trail;
        std::size_t dropped = 0;
        if (place_first_placeable_level(placement.lod_reference, lookup, placement, trail,
                                        dropped)) {
            placement.placed = true;
            placement.disposition = "placed";
            plan.placed_count += 1;
        } else {
            placement.disposition = "skipped";
            placement.reason = "no placeable .lod level: " + join_trail(trail, dropped);
            plan.skipped_count += 1;
        }
        plan.placements.push_back(std::move(placement));
    }
    plan.cgd_hash = jc_hash_cgd_plan(plan);
    return plan;
}

std::uint64_t jc_combine_scene_hashes(
    std::uint64_t primary_scene_hash,
    std::span<const std::pair<std::string, std::uint64_t>> additional_containers,
    std::span<const std::pair<std::string, std::uint64_t>> cgd_plans) {
    JcSceneHasher hasher;
    static constexpr std::string_view kVersion = "jcmissionworld1";
    for (const char character : kVersion) {
        hasher.u8(static_cast<std::uint8_t>(character));
    }
    hasher.u64(primary_scene_hash);
    hasher.u64(additional_containers.size());
    for (const auto &[name, scene_hash] : additional_containers) {
        hasher.text(name);
        hasher.u64(scene_hash);
    }
    hasher.u64(cgd_plans.size());
    for (const auto &[name, cgd_hash] : cgd_plans) {
        hasher.text(name);
        hasher.u64(cgd_hash);
    }
    return hasher.value();
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing assembler: consumes the plan, creates the scene nodes and
// returns the scene plus a report. MAIN THREAD ONLY (plan sections 4.3/13.2).
// ---------------------------------------------------------------------------

namespace godot {

using just_godot::jc_blo_record_kind_name;
using just_godot::jc_build_texture_index;
using just_godot::jc_combine_scene_hashes;
using just_godot::jc_error_code_name;
using just_godot::jc_frame_camera_params;
using just_godot::jc_lod_basename;
using just_godot::jc_parse_blo;
using just_godot::jc_parse_cgd;
using just_godot::jc_plan_cgd_placements;
using just_godot::jc_plan_material_texture;
using just_godot::jc_plan_world_scene;
using just_godot::jc_provenance_name;
using just_godot::jc_texture_disposition_name;
using just_godot::JcCgdPlacement;
using just_godot::JcCgdPlacementPlan;
using just_godot::JcMaterialTextureAssignment;
using just_godot::JcTextureAssetIndex;
using just_godot::JcTextureDisposition;
using just_godot::JcWorldAssetLookup;
using just_godot::JcWorldPlacement;
using just_godot::JcWorldScenePlan;
using just_godot::JcWorldTransform;
using just_godot::TextureLevel;

namespace {

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

std::span<const std::uint8_t> span_from_packed(const PackedByteArray &bytes) {
    return bytes.size() > 0
               ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
               : std::span<const std::uint8_t>{};
}

// Exact-basename lookup over a Dictionary of String basename ->
// PackedByteArray. The returned span points into the Dictionary-owned bytes
// and stays valid while the Dictionary lives.
std::optional<std::span<const std::uint8_t>> find_asset_span(const Dictionary &assets,
                                                             std::string_view basename) {
    const String key(std::string(basename).c_str());
    if (!assets.has(key)) {
        return std::nullopt;
    }
    const PackedByteArray bytes = assets[key];
    if (bytes.size() <= 0) {
        return std::nullopt;
    }
    return std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()));
}

std::optional<PackedByteArray> find_asset(const Dictionary &assets, std::string_view basename) {
    const String key(std::string(basename).c_str());
    if (!assets.has(key)) {
        return std::nullopt;
    }
    return PackedByteArray(assets[key]);
}

std::string string_from_godot(const String &value) {
    // Keep the CharString buffer alive past the pointer: get_data() points
    // into the temporary returned by utf8() otherwise.
    const CharString utf8 = value.utf8();
    const char *data = utf8.get_data();
    return data != nullptr ? std::string(data) : std::string();
}

PackedByteArray packed_from_rgba(const std::vector<std::uint8_t> &rgba) {
    PackedByteArray array;
    if (rgba.empty()) {
        return array;
    }
    array.resize(static_cast<int64_t>(rgba.size()));
    std::memcpy(array.ptrw(), rgba.data(), rgba.size());
    return array;
}

// Texture assignment context of one scene build; exists only when texture
// assets were supplied. Holds the deterministic asset index, the byte
// provider and the per-material report sink with its counts. Stack-owned by
// build_beach_frame_scene; nothing here outlives the call.
struct JcWorldTextureContext {
    JcTextureAssetIndex index;
    just_godot::JcTextureBytesLookup bytes;
    Array entries;
    std::size_t decoded_count = 0;
    std::size_t missing_count = 0;
    std::size_t decode_failed_count = 0;
    std::size_t no_slot_count = 0;
};

// Applies the diagnostic 8x8 magenta checker (docs section 4.3) to one
// surface material: the `fallback` provenance marker, never presented as
// original art. Returns "fallback" when applied, "" on the defensive path
// (missing surface material or engine refusal) so the report stays honest.
String apply_missing_albedo(const Ref<Mesh> &mesh, int64_t surface_index,
                            const JcMaterialTextureAssignment &assignment) {
    Ref<Material> surface_material =
        mesh->surface_get_material(static_cast<int32_t>(surface_index));
    Ref<StandardMaterial3D> material = surface_material; // safe downcast; null when not one
    Ref<ImageTexture> missing = JCTextureBridge::make_missing_texture();
    if (material.is_valid() && missing.is_valid()) {
        material->set_texture(BaseMaterial3D::TEXTURE_ALBEDO, missing);
        material->set_meta(StringName("albedo_provenance"), String("fallback"));
        material->set_meta(StringName("albedo_texture_slot"), String(assignment.slot_name.c_str()));
        material->set_meta(StringName("albedo_missing_reason"), String(assignment.reason.c_str()));
        return String("fallback");
    }
    return String();
}

// Assigns albedo textures to one placed instance's built surface materials.
// For every built material the pure seam plans the assignment (first
// non-empty slot, docs section 4.3): Decoded -> ImageTexture from decoded
// level 0 (face 0, mip 0; cube/mip completeness deferred, reported in the
// entry "note"); Missing/DecodeFailed -> the diagnostic checker; NoSlot ->
// the material stays untextured and no fallback is invented. Every material
// yields exactly one report entry with reason and applied provenance; the
// counts follow the seam disposition. Deterministic: same bytes and assets in
// the same order -> same entries. The defensive paths (surface material
// missing, engine refusal) append to the reason instead of crashing.
//
// W2.1: when the material's family maps to a shader (jc_material_plan_for_
// name, docs section 5.7) and the slot carried a Decoded/Missing/DecodeFailed
// outcome, the surface is upgraded to a ShaderMaterial built by
// JCMaterialBuilder (diffuse sampler from the resolved texture, the plan's
// normal slot for bump families, vertex-colour switches, env-cube want and
// the blend policy). Unmapped families, NoSlot materials and shader load
// failures keep the StandardMaterial3D path above as the documented native
// fallback; the entry reports which kind ended on the surface.
void assign_instance_textures(const Ref<Mesh> &mesh, const Array &descriptors,
                              std::uint32_t instance_id, JcWorldTextureContext &context) {
    for (int64_t i = 0; i < descriptors.size(); ++i) {
        const Dictionary descriptor = descriptors[i];
        if (!descriptor.get("built", false).booleanize()) {
            continue; // skipped surfaces carry no material
        }
        const int64_t surface_index =
            static_cast<int64_t>(descriptor.get("surface_index", static_cast<int64_t>(-1)));
        if (surface_index < 0) {
            continue;
        }
        std::array<std::string, 4> slots{};
        const Array slot_names = descriptor.get("textures", Array());
        for (int64_t s = 0; s < slot_names.size() && s < 4; ++s) {
            slots[static_cast<std::size_t>(s)] = string_from_godot(String(slot_names[s]));
        }

        // W2.1: the family -> shader plan (pure lookup; the CharString
        // temporary lives to the end of the statement and the returned row is
        // static storage).
        const std::string material_name =
            string_from_godot(String(descriptor.get("name", String())));
        const just_godot::JcMaterialShaderPlan &plan =
            just_godot::jc_material_plan_for_name(material_name);

        const JcMaterialTextureAssignment assignment =
            jc_plan_material_texture(slots, context.index, context.bytes);

        // W2.1: resolve the plan's normal slot for bump families (docs 5.7:
        // FacadeBump s3 normal, DiffuseBump/VegetationBump slot1 inferred).
        // The first-non-empty-slot seam resolves a single-slot array
        // identically, so the decode path stays jc_decode_image-only.
        std::optional<JcMaterialTextureAssignment> normal_assignment;
        Ref<ImageTexture> normal_texture;
        if (!plan.shader.empty() && plan.normal_slot >= 0 && plan.normal_slot < 4) {
            if (!slots[static_cast<std::size_t>(plan.normal_slot)].empty()) {
                std::array<std::string, 4> normal_only{};
                normal_only[static_cast<std::size_t>(plan.normal_slot)] =
                    slots[static_cast<std::size_t>(plan.normal_slot)];
                JcMaterialTextureAssignment resolved_normal =
                    jc_plan_material_texture(normal_only, context.index, context.bytes);
                if (resolved_normal.disposition == JcTextureDisposition::Decoded &&
                    resolved_normal.decoded.has_value() &&
                    !resolved_normal.decoded->levels.empty()) {
                    const TextureLevel &level = resolved_normal.decoded->levels[0];
                    normal_texture = JCTextureBridge::texture_from_rgba8_level(
                        packed_from_rgba(level.rgba), static_cast<int64_t>(level.width),
                        static_cast<int64_t>(level.height));
                }
                normal_assignment = std::move(resolved_normal);
            }
        }

        // W2.1: upgrade mapped families with a texture outcome to a
        // ShaderMaterial. NoSlot keeps the untextured StandardMaterial3D (no
        // fallback invented); unmapped families and shader load failures keep
        // the StandardMaterial3D path below.
        bool upgraded = false;
        Ref<Material> built_material;
        Dictionary builder_report;
        if (!plan.shader.empty() &&
            (assignment.disposition == JcTextureDisposition::Decoded ||
             assignment.disposition == JcTextureDisposition::Missing ||
             assignment.disposition == JcTextureDisposition::DecodeFailed)) {
            Ref<Texture2D> diffuse_texture;
            if (assignment.disposition == JcTextureDisposition::Decoded &&
                assignment.decoded.has_value() && !assignment.decoded->levels.empty()) {
                const TextureLevel &level = assignment.decoded->levels[0];
                diffuse_texture = JCTextureBridge::texture_from_rgba8_level(
                    packed_from_rgba(level.rgba), static_cast<int64_t>(level.width),
                    static_cast<int64_t>(level.height));
            }
            builder_report = JCMaterialBuilder::build_shader_material(
                String(material_name.c_str()), diffuse_texture,
                assignment.disposition != JcTextureDisposition::Decoded, normal_texture,
                Ref<Texture>());
            if (builder_report.get("built", false).booleanize()) {
                built_material = builder_report.get("material", Variant());
                if (built_material.is_valid()) {
                    mesh->surface_set_material(static_cast<int32_t>(surface_index), built_material);
                    upgraded = true;
                }
            }
        }

        String applied_provenance;
        String applied_reason = String(assignment.reason.c_str());
        if (assignment.disposition == JcTextureDisposition::Decoded) {
            context.decoded_count += 1;
            if (upgraded) {
                built_material->set_meta(StringName("albedo_provenance"), String("decoded"));
                built_material->set_meta(StringName("albedo_texture_slot"),
                                         String(assignment.slot_name.c_str()));
                applied_provenance = String("decoded");
            } else {
                Ref<Material> surface_material =
                    mesh->surface_get_material(static_cast<int32_t>(surface_index));
                Ref<StandardMaterial3D> material = surface_material; // safe downcast
                Ref<ImageTexture> albedo;
                if (assignment.decoded.has_value() && !assignment.decoded->levels.empty()) {
                    // Level 0 is face 0, mip 0 (levels[face * mip_count + mip],
                    // docs section 4.1). The decoded mip chain and the other cube
                    // faces stay deferred; the entry note reports that.
                    const TextureLevel &level = assignment.decoded->levels[0];
                    albedo = JCTextureBridge::texture_from_rgba8_level(
                        packed_from_rgba(level.rgba), static_cast<int64_t>(level.width),
                        static_cast<int64_t>(level.height));
                }
                if (material.is_valid() && albedo.is_valid()) {
                    material->set_texture(BaseMaterial3D::TEXTURE_ALBEDO, albedo);
                    material->set_meta(StringName("albedo_provenance"), String("decoded"));
                    material->set_meta(StringName("albedo_texture_slot"),
                                       String(assignment.slot_name.c_str()));
                    applied_provenance = String("decoded");
                } else {
                    // Defensive: the mesh bridge always sets a StandardMaterial3D
                    // on built surfaces and the decoder bounds every level, so this
                    // path is unreachable in practice; the entry records that no
                    // albedo was applied rather than crashing or pretending.
                    if (!applied_reason.is_empty()) {
                        applied_reason += "; ";
                    }
                    applied_reason += "albedo not applied (defensive)";
                }
            }
        } else if (assignment.disposition == JcTextureDisposition::Missing) {
            context.missing_count += 1;
            if (upgraded) {
                // The builder already stands the diagnostic checker in for
                // texture_diffuse (docs section 4.3, provenance "fallback").
                built_material->set_meta(StringName("albedo_provenance"), String("fallback"));
                built_material->set_meta(StringName("albedo_texture_slot"),
                                         String(assignment.slot_name.c_str()));
                built_material->set_meta(StringName("albedo_missing_reason"),
                                         String(assignment.reason.c_str()));
                applied_provenance = String("fallback");
            } else {
                applied_provenance = apply_missing_albedo(mesh, surface_index, assignment);
            }
        } else if (assignment.disposition == JcTextureDisposition::DecodeFailed) {
            context.decode_failed_count += 1;
            if (upgraded) {
                built_material->set_meta(StringName("albedo_provenance"), String("fallback"));
                built_material->set_meta(StringName("albedo_texture_slot"),
                                         String(assignment.slot_name.c_str()));
                built_material->set_meta(StringName("albedo_missing_reason"),
                                         String(assignment.reason.c_str()));
                applied_provenance = String("fallback");
            } else {
                applied_provenance = apply_missing_albedo(mesh, surface_index, assignment);
            }
        } else {
            context.no_slot_count += 1; // untextured material: no fallback invented
        }

        String note;
        if (assignment.disposition == JcTextureDisposition::Decoded) {
            if (assignment.cube) {
                note = "cube map: only face 0 (+X) uploaded; full cube upload deferred (docs 4.1)";
            }
            if (assignment.mip_count > 1) {
                if (!note.is_empty()) {
                    note += "; ";
                }
                note += "mip chain not uploaded (level 0 only)";
            }
        }
        // W2.1: the builder's uniform gaps / env-cube status ride along.
        const Array builder_notes = builder_report.get("notes", Array());
        if (!builder_notes.is_empty()) {
            for (int64_t n = 0; n < builder_notes.size(); ++n) {
                if (!note.is_empty()) {
                    note += "; ";
                }
                note += String(builder_notes[n]);
            }
        }
        if (!plan.shader.empty() && !upgraded && !builder_report.is_empty()) {
            // Mapped family but no ShaderMaterial: report why (shader load
            // failure or defensive null) instead of pretending.
            const String builder_reason = builder_report.get("reason", String());
            if (!builder_reason.is_empty()) {
                note = note.is_empty() ? builder_reason : (note + "; " + builder_reason);
            }
        }

        Dictionary entry;
        entry["instance_id"] = static_cast<int64_t>(instance_id);
        entry["material_index"] = i;
        entry["material_name"] = descriptor.get("name", String());
        entry["surface_index"] = surface_index;
        entry["slot_index"] = static_cast<int64_t>(assignment.slot_index);
        entry["slot_name"] = String(assignment.slot_name.c_str());
        entry["matched_key"] = String(assignment.matched_key.c_str());
        entry["disposition"] = String(jc_texture_disposition_name(assignment.disposition));
        entry["reason"] = applied_reason;
        entry["provenance"] = applied_provenance;
        entry["width"] = static_cast<int64_t>(assignment.width);
        entry["height"] = static_cast<int64_t>(assignment.height);
        entry["mip_count"] = static_cast<int64_t>(assignment.mip_count);
        entry["face_count"] = static_cast<int64_t>(assignment.face_count);
        entry["cube"] = assignment.cube;
        entry["format_name"] = String(assignment.format_name.c_str());
        entry["note"] = note;
        // W2.1 additive keys: the plan row and the material kind that ended
        // on the surface.
        entry["shader"] = string_from_view(plan.shader);
        entry["material_kind"] = upgraded ? String("shader") : String("standard");
        entry["blend_policy"] =
            string_from_view(just_godot::jc_material_blend_policy_name(plan.blend));
        entry["plan_note"] = string_from_view(plan.note);
        // The plan's normal slot and its resolution outcome ("no_slot" when
        // the family wants one but the slot is empty or was never resolved).
        if (plan.normal_slot >= 0) {
            entry["normal_slot"] = static_cast<int64_t>(plan.normal_slot);
            entry["normal_disposition"] =
                normal_assignment.has_value()
                    ? string_from_view(
                          just_godot::jc_texture_disposition_name(normal_assignment->disposition))
                    : String("no_slot");
        } else {
            entry["normal_slot"] = static_cast<int64_t>(-1);
            entry["normal_disposition"] = String();
        }
        context.entries.push_back(entry);
    }
}

Dictionary make_error_dictionary(const just_godot::JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(jc_error_code_name(error.code));
    error_info["source"] = String(error.source.c_str());
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = String(error.reason.c_str());
    error_info["formatted"] = String(error.format().c_str());
    return error_info;
}

Dictionary make_placement_dictionary(const JcWorldPlacement &placement) {
    Dictionary entry;
    entry["record_index"] = static_cast<int64_t>(placement.record_index);
    entry["kind"] = string_from_view(jc_blo_record_kind_name(placement.kind));
    entry["instance_id"] = static_cast<int64_t>(placement.instance_id);
    entry["flags"] = static_cast<int64_t>(placement.flags);
    entry["marker_offset"] = static_cast<int64_t>(placement.marker_offset);
    entry["placed"] = placement.placed;
    entry["disposition"] = String(placement.disposition.c_str());
    entry["reason"] = String(placement.reason.c_str());
    entry["lod_reference"] = String(placement.lod_reference.c_str());
    entry["rbm_reference"] = String(placement.rbm_reference.c_str());
    entry["lod_level_index"] = static_cast<int64_t>(placement.lod_level_index);
    entry["surface_count"] = static_cast<int64_t>(placement.surface_count);
    Array additional;
    for (const std::string &reference : placement.additional_references) {
        additional.push_back(String(reference.c_str()));
    }
    entry["additional_references"] = additional;
    Array columns;
    for (const float value : placement.transform.basis_columns) {
        columns.push_back(value);
    }
    entry["basis_columns"] = columns;
    Array translation;
    for (const float value : placement.transform.translation) {
        translation.push_back(value);
    }
    entry["translation"] = translation;
    entry["determinant"] = placement.transform.determinant;
    return entry;
}

Dictionary make_plan_dictionary(const JcWorldScenePlan &plan) {
    Dictionary dictionary;
    Array placements;
    for (const JcWorldPlacement &placement : plan.placements) {
        placements.push_back(make_placement_dictionary(placement));
    }
    dictionary["placements"] = placements;
    dictionary["placed_count"] = static_cast<int64_t>(plan.placed_count);
    dictionary["skipped_count"] = static_cast<int64_t>(plan.skipped_count);
    dictionary["nested_reported_count"] = static_cast<int64_t>(plan.nested_reported_count);
    dictionary["unclassified_count"] = static_cast<int64_t>(plan.unclassified_count);
    dictionary["scene_hash"] = static_cast<int64_t>(plan.scene_hash);
    return dictionary;
}

// Builds one placed record's MeshInstance3D: the mesh comes from
// JCMeshBridge (basic "native" placeholder materials) and the transform is the
// plan's column-major basis plus translation. When `textures` is non-null, the
// material albedos are assigned from the supplied texture assets (see
// assign_instance_textures); when null, no albedo is assigned and no fallback
// is invented. Returns null when the asset is unexpectedly missing (the plan
// only places references that resolved, so this is a defensive guard, not a
// path). The node is unparented: the caller adds it to the scene (tree
// ownership).
MeshInstance3D *make_instance_node(const JcWorldPlacement &placement, const Dictionary &rbm_assets,
                                   JcWorldTextureContext *textures) {
    const std::optional<PackedByteArray> rbm =
        find_asset(rbm_assets, jc_lod_basename(placement.rbm_reference));
    if (!rbm.has_value()) {
        return nullptr;
    }
    const Dictionary built = JCMeshBridge::build_from_rbm_bytes(*rbm, false);
    Ref<Mesh> mesh = built["mesh"];
    if (!mesh.is_valid()) {
        return nullptr;
    }
    const JcWorldTransform &transform = placement.transform;
    MeshInstance3D *instance = memnew(MeshInstance3D);
    instance->set_name(String("WorldInstance_") + String::num_int64(placement.instance_id));
    instance->set_mesh(mesh);
    const Basis basis(
        Vector3(transform.basis_columns[0], transform.basis_columns[3], transform.basis_columns[6]),
        Vector3(transform.basis_columns[1], transform.basis_columns[4], transform.basis_columns[7]),
        Vector3(transform.basis_columns[2], transform.basis_columns[5],
                transform.basis_columns[8]));
    instance->set_transform(
        Transform3D(basis, Vector3(transform.translation[0], transform.translation[1],
                                   transform.translation[2])));
    instance->set_meta(StringName("record_index"), static_cast<int64_t>(placement.record_index));
    instance->set_meta(StringName("instance_id"), static_cast<int64_t>(placement.instance_id));
    instance->set_meta(StringName("marker_offset"), static_cast<int64_t>(placement.marker_offset));
    instance->set_meta(StringName("lod_reference"), String(placement.lod_reference.c_str()));
    instance->set_meta(StringName("rbm_reference"), String(placement.rbm_reference.c_str()));
    instance->set_meta(StringName("determinant"), placement.transform.determinant);
    instance->set_meta(StringName("surface_count"), static_cast<int64_t>(placement.surface_count));
    instance->set_meta(StringName("disposition"), String("placed"));
    instance->set_meta(StringName("material_provenance"), String("native"));
    if (textures != nullptr) {
        assign_instance_textures(mesh, built["materials"], placement.instance_id, *textures);
    }
    return instance;
}

// Composes the Godot camera transform of frame 4230 (docs/decoding-reference.md
// section 5.11). The camera looks along local -Z, so the basis Z column is
// -forward; the up hint is world +Y; the documented roll is applied as a
// right-handed rotation about the normalized forward direction, which
// preserves the view direction and rotates X/Y about it. Shared by the scene
// node and JCWorldAssembler::frame_camera_params so the capture path cannot
// drift from the assembled scene.
Transform3D compose_frame_camera_transform(const just_godot::JcFrameCameraParams &params) {
    const Vector3 eye(params.eye[0], params.eye[1], params.eye[2]);
    const Vector3 forward(params.forward[0], params.forward[1], params.forward[2]);
    const Vector3 direction = forward.normalized();
    const Vector3 z_axis = -direction;
    const Vector3 up(0.0, 1.0, 0.0);
    Vector3 x_axis = up.cross(z_axis);
    if (x_axis.length_squared() < 1e-12) {
        // Degenerate up hint (view straight up/down): fall back to world +X.
        x_axis = Vector3(1.0, 0.0, 0.0);
    } else {
        x_axis = x_axis.normalized();
    }
    const Vector3 y_axis = z_axis.cross(x_axis);
    const Basis look_at(x_axis, y_axis, z_axis);
    const Basis roll(direction, Math::deg_to_rad(params.roll_degrees));
    return Transform3D(roll * look_at, eye);
}

// The frame-4230 camera data as a Dictionary (no node): the documented
// parameters plus provenance. make_camera_report adds the node,
// JCWorldAssembler::frame_camera_params adds the composed transform.
Dictionary frame_camera_data(const just_godot::JcFrameCameraParams &params) {
    Dictionary report;
    report["frame"] = static_cast<int64_t>(params.frame);
    Array eye;
    for (const double value : params.eye) {
        eye.push_back(value);
    }
    report["eye"] = eye;
    Array target;
    for (const double value : params.target) {
        target.push_back(value);
    }
    report["target"] = target;
    Array forward;
    for (const double value : params.forward) {
        forward.push_back(value);
    }
    report["forward"] = forward;
    report["fov_degrees"] = params.fov_degrees;
    report["pitch_degrees"] = params.pitch_degrees;
    report["roll_degrees"] = params.roll_degrees;
    report["clip_depth"] = string_from_view(params.clip_depth);
    report["y_flip"] = params.y_flip;
    report["provenance"] = String("decoded");
    return report;
}

// Builds the frame-4230 camera node (docs/decoding-reference.md section
// 5.11). The node carries the exact documented parameters as metadata; the
// float32 node properties cannot represent them exactly. The node is
// unparented: the caller adds it to the scene (tree ownership).
Camera3D *make_frame_camera_node() {
    const just_godot::JcFrameCameraParams params = jc_frame_camera_params();
    Camera3D *camera = memnew(Camera3D);
    camera->set_name(String("Frame4230Camera"));
    camera->set_transform(compose_frame_camera_transform(params));
    camera->set_fov(static_cast<float>(params.fov_degrees));
    camera->set_meta(StringName("frame"), static_cast<int64_t>(params.frame));
    camera->set_meta(StringName("fov_degrees"), params.fov_degrees);
    camera->set_meta(StringName("pitch_degrees"), params.pitch_degrees);
    camera->set_meta(StringName("roll_degrees"), params.roll_degrees);
    camera->set_meta(StringName("clip_depth"), string_from_view(params.clip_depth));
    camera->set_meta(StringName("y_flip"), params.y_flip);
    camera->set_meta(StringName("provenance"), String("decoded"));
    return camera;
}

Dictionary make_camera_report(Camera3D *camera) {
    const just_godot::JcFrameCameraParams params = jc_frame_camera_params();
    Dictionary report = frame_camera_data(params);
    report["node"] = camera;
    return report;
}

// Terrain request -> JCTerrainBridge call. A missing or malformed request is
// reported as an error disposition; a terrain failure never fails the whole
// scene. Returns the report Dictionary (with the built node under "node"
// when the patch built). The terrain node is parented to `root` here (tree
// ownership); `root` itself stays unparented for the caller.
Dictionary build_terrain_node(Node3D *root, const Dictionary &terrain_request) {
    Dictionary report;
    report["disposition"] = String("absent");
    report["error"] = Dictionary();
    report["node"] = Variant();
    report["material_provenance"] = String();
    if (terrain_request.is_empty()) {
        return report;
    }
    const Variant bytes_value = terrain_request.get(String("bytes"), Variant());
    const Variant origin_x_value = terrain_request.get(String("origin_x"), Variant());
    const Variant origin_z_value = terrain_request.get(String("origin_z"), Variant());
    const Variant size_value = terrain_request.get(String("size"), Variant());
    const Variant slot_value = terrain_request.get(String("source_slot"), Variant());
    if (bytes_value.get_type() == Variant::NIL || origin_x_value.get_type() == Variant::NIL ||
        origin_z_value.get_type() == Variant::NIL || size_value.get_type() == Variant::NIL) {
        report["disposition"] = String("error");
        const just_godot::JCError error{
            .code = just_godot::JCErrorCode::invalid_argument,
            .source = "terrain_request",
            .offset = 0,
            .reason = "terrain_request must carry bytes, origin_x, origin_z and size",
        };
        report["error"] = make_error_dictionary(error);
        return report;
    }
    const String source_slot =
        slot_value.get_type() == Variant::NIL ? String("drawn") : String(slot_value);
    const Dictionary terrain = JCTerrainBridge::build_patch_from_heightfield_bytes(
        bytes_value, static_cast<float>(origin_x_value), static_cast<float>(origin_z_value),
        static_cast<int64_t>(size_value), source_slot);
    report["disposition"] = terrain["disposition"];
    report["error"] = terrain["error"];
    Ref<Mesh> terrain_mesh = terrain["mesh"];
    if (terrain_mesh.is_valid()) {
        MeshInstance3D *terrain_node = memnew(MeshInstance3D);
        terrain_node->set_name(String("TerrainPatch"));
        terrain_node->set_mesh(terrain_mesh);
        // The patch vertices are already world-space metres (the bridge
        // places them): identity transform, no node offset.
        terrain_node->set_meta(StringName("material_provenance"), String("native"));
        root->add_child(terrain_node);
        report["node"] = terrain_node;
        report["material_provenance"] = String("native");
        report["plan"] = terrain["plan"];
    }
    return report;
}

Dictionary make_cgd_placement_dictionary(const JcCgdPlacement &placement) {
    Dictionary entry;
    entry["transform_index"] = static_cast<int64_t>(placement.transform_index);
    entry["lod_index"] = static_cast<int64_t>(placement.lod_index);
    entry["lod_reference"] = String(placement.lod_reference.c_str());
    entry["placed"] = placement.placed;
    entry["disposition"] = String(placement.disposition.c_str());
    entry["reason"] = String(placement.reason.c_str());
    entry["rbm_reference"] = String(placement.rbm_reference.c_str());
    entry["lod_level_index"] = static_cast<int64_t>(placement.lod_level_index);
    entry["surface_count"] = static_cast<int64_t>(placement.surface_count);
    Array columns;
    for (const float value : placement.transform.basis_columns) {
        columns.push_back(value);
    }
    entry["basis_columns"] = columns;
    Array translation;
    for (const float value : placement.transform.translation) {
        translation.push_back(value);
    }
    entry["translation"] = translation;
    entry["determinant"] = placement.transform.determinant;
    return entry;
}

// Builds one placed `.cgd` placement's MeshInstance3D: the mesh comes from
// JCMeshBridge (basic "native" placeholder materials) and the transform is
// the plan's column-major basis plus translation (the `.cgd` row-vector
// mirror of the `.blo` rule). The node carries "composition_provenance" =
// "native": the assembler had no `.cgd` path, so the placement composition
// is a native mirror, never presented as an original-engine behavior. The
// node is unparented: the caller adds it to the scene (tree ownership).
MeshInstance3D *make_cgd_instance_node(const JcCgdPlacement &placement,
                                       const Dictionary &rbm_assets, std::size_t cgd_index,
                                       JcWorldTextureContext *textures) {
    const std::optional<PackedByteArray> rbm =
        find_asset(rbm_assets, jc_lod_basename(placement.rbm_reference));
    if (!rbm.has_value()) {
        return nullptr;
    }
    const Dictionary built = JCMeshBridge::build_from_rbm_bytes(*rbm, false);
    Ref<Mesh> mesh = built["mesh"];
    if (!mesh.is_valid()) {
        return nullptr;
    }
    const JcWorldTransform &transform = placement.transform;
    MeshInstance3D *instance = memnew(MeshInstance3D);
    instance->set_name(String("CgdPlacement_") +
                       String::num_int64(static_cast<int64_t>(cgd_index)) + String("_") +
                       String::num_int64(static_cast<int64_t>(placement.transform_index)));
    instance->set_mesh(mesh);
    const Basis basis(
        Vector3(transform.basis_columns[0], transform.basis_columns[3], transform.basis_columns[6]),
        Vector3(transform.basis_columns[1], transform.basis_columns[4], transform.basis_columns[7]),
        Vector3(transform.basis_columns[2], transform.basis_columns[5],
                transform.basis_columns[8]));
    instance->set_transform(
        Transform3D(basis, Vector3(transform.translation[0], transform.translation[1],
                                   transform.translation[2])));
    instance->set_meta(StringName("cgd_index"), static_cast<int64_t>(cgd_index));
    instance->set_meta(StringName("transform_index"),
                       static_cast<int64_t>(placement.transform_index));
    instance->set_meta(StringName("lod_index"), static_cast<int64_t>(placement.lod_index));
    instance->set_meta(StringName("lod_reference"), String(placement.lod_reference.c_str()));
    instance->set_meta(StringName("rbm_reference"), String(placement.rbm_reference.c_str()));
    instance->set_meta(StringName("determinant"), placement.transform.determinant);
    instance->set_meta(StringName("surface_count"), static_cast<int64_t>(placement.surface_count));
    instance->set_meta(StringName("disposition"), String("placed"));
    instance->set_meta(StringName("material_provenance"), String("native"));
    instance->set_meta(StringName("composition_provenance"), String("native"));
    if (textures != nullptr) {
        assign_instance_textures(mesh, built["materials"],
                                 static_cast<std::uint32_t>(placement.transform_index), *textures);
    }
    return instance;
}

// The per-container report of a container that did not parse: fixed field
// order, empty plan (the shape of a successful entry minus "plan").
Dictionary make_container_report_entry(const String &name, const Dictionary &error) {
    Dictionary report;
    report["name"] = name;
    report["disposition"] = String("error");
    report["error"] = error;
    report["plan"] = Dictionary();
    return report;
}

// Reads one {name, bytes} container/cgd Array entry. Defensive: a non-
// Dictionary entry reads as an empty name + empty bytes (the caller reports
// it as a skip, never a crash).
bool read_container_entry(const Variant &value, String &name, PackedByteArray &bytes) {
    if (value.get_type() != Variant::DICTIONARY) {
        return false;
    }
    const Dictionary entry = value;
    const Variant name_value = entry.get(String("name"), Variant());
    if (name_value.get_type() != Variant::NIL) {
        name = String(name_value);
    }
    const Variant bytes_value = entry.get(String("bytes"), Variant());
    if (bytes_value.get_type() == Variant::PACKED_BYTE_ARRAY) {
        bytes = PackedByteArray(bytes_value);
    }
    return true;
}

} // namespace

void JCWorldAssembler::_bind_methods() {
    ClassDB::bind_static_method("JCWorldAssembler", D_METHOD("frame_camera_params"),
                                &JCWorldAssembler::frame_camera_params);
    ClassDB::bind_static_method("JCWorldAssembler",
                                D_METHOD("build_beach_frame_scene", "blo_bytes", "lod_assets",
                                         "rbm_assets", "terrain_request", "texture_assets"),
                                &JCWorldAssembler::build_beach_frame_scene, DEFVAL(Dictionary()));
    ClassDB::bind_static_method("JCWorldAssembler",
                                D_METHOD("build_mission_world_scene", "blo_containers",
                                         "cgd_assets", "lod_assets", "rbm_assets",
                                         "texture_assets"),
                                &JCWorldAssembler::build_mission_world_scene);
}

Dictionary JCWorldAssembler::frame_camera_params() {
    const just_godot::JcFrameCameraParams params = just_godot::jc_frame_camera_params();
    Dictionary report = frame_camera_data(params);
    // The W2.9 capture mode sets the live Camera3D from this exact transform:
    // the same composition the "Frame4230Camera" scene node gets.
    report["transform"] = compose_frame_camera_transform(params);
    return report;
}

Dictionary JCWorldAssembler::build_beach_frame_scene(const PackedByteArray &blo_bytes,
                                                     const Dictionary &lod_assets,
                                                     const Dictionary &rbm_assets,
                                                     const Dictionary &terrain_request,
                                                     const Dictionary &texture_assets) {
    // Structured result; every failure path returns a null root plus a
    // reason instead of crashing or printing. Node creation is main-thread
    // only (plan sections 4.3/13.2).
    Dictionary result;
    result["root"] = Variant();
    result["disposition"] = String("error");
    result["provenance"] = String();
    result["plan"] = Dictionary();
    result["camera"] = Dictionary();
    result["terrain"] = Dictionary();
    result["material_provenance"] = String();
    result["textures"] = Dictionary();
    result["error"] = Dictionary();

    const std::span<const std::uint8_t> input = span_from_packed(blo_bytes);
    auto parsed = jc_parse_blo(input, "blo");
    if (!parsed.has_value()) {
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    const just_godot::BloFile blo = std::move(parsed.value());

    // Asset lookups over the supplied Dictionaries: exact basenames, no
    // filesystem, no archive (the optional JC_GAME_ROOT path is deferred).
    JcWorldAssetLookup lookup;
    lookup.lod = [&lod_assets](std::string_view basename) {
        return find_asset_span(lod_assets, basename);
    };
    lookup.rbm = [&rbm_assets](std::string_view basename) {
        return find_asset_span(rbm_assets, basename);
    };
    const JcWorldScenePlan plan = jc_plan_world_scene(blo, lookup);

    // Nodes are created unparented; the caller takes ownership by adding the
    // root to the scene tree (Godot tree ownership is destructive for the
    // whole subtree). A root that is never parented must be deleted by the
    // caller.
    Node3D *root = memnew(Node3D);
    root->set_name(String("WorldScene"));
    root->set_meta(StringName("scene_hash"), static_cast<int64_t>(plan.scene_hash));
    root->set_meta(StringName("provenance"),
                   string_from_view(just_godot::jc_provenance_name(blo.provenance)));

    // Texture assignment context: only when the caller supplied texture
    // assets. The index normalizes the asset keys in insertion order (first
    // wins on duplicates); the byte provider resolves matched keys back to the
    // Dictionary entries. Empty assets -> no context: materials keep the
    // untextured "native" placeholders and no fallback is invented.
    JcWorldTextureContext texture_context;
    JcWorldTextureContext *textures = nullptr;
    if (!texture_assets.is_empty()) {
        std::vector<std::string> asset_keys;
        const Array keys = texture_assets.keys();
        asset_keys.reserve(static_cast<std::size_t>(keys.size()));
        for (int64_t i = 0; i < keys.size(); ++i) {
            asset_keys.push_back(string_from_godot(String(keys[i])));
        }
        texture_context.index = jc_build_texture_index(asset_keys);
        texture_context.bytes = [&texture_assets](std::string_view key) {
            return find_asset_span(texture_assets, key);
        };
        textures = &texture_context;
    }

    // Terrain first, then the world instances in record order, then the
    // camera: a deterministic child order for a deterministic scene.
    Dictionary terrain_report = build_terrain_node(root, terrain_request);

    bool any_mesh = false;
    for (const JcWorldPlacement &placement : plan.placements) {
        if (!placement.placed) {
            continue;
        }
        MeshInstance3D *instance = make_instance_node(placement, rbm_assets, textures);
        if (instance == nullptr) {
            continue; // defensive: the plan only places resolved references
        }
        root->add_child(instance);
        any_mesh = true;
    }

    Camera3D *camera = make_frame_camera_node();
    root->add_child(camera);

    Dictionary texture_report;
    if (textures == nullptr) {
        texture_report["disposition"] = String("absent");
    } else {
        texture_report["disposition"] = String("ok");
        texture_report["entries"] = texture_context.entries;
        texture_report["decoded_count"] = static_cast<int64_t>(texture_context.decoded_count);
        texture_report["missing_count"] = static_cast<int64_t>(texture_context.missing_count);
        texture_report["decode_failed_count"] =
            static_cast<int64_t>(texture_context.decode_failed_count);
        texture_report["no_slot_count"] = static_cast<int64_t>(texture_context.no_slot_count);
    }

    result["root"] = root;
    result["disposition"] = String("ok");
    result["provenance"] = string_from_view(just_godot::jc_provenance_name(blo.provenance));
    result["plan"] = make_plan_dictionary(plan);
    result["camera"] = make_camera_report(camera);
    result["terrain"] = terrain_report;
    result["material_provenance"] = any_mesh ? String("native") : String();
    result["textures"] = texture_report;
    return result;
}

Dictionary JCWorldAssembler::build_mission_world_scene(const Array &blo_containers,
                                                       const Array &cgd_assets,
                                                       const Dictionary &lod_assets,
                                                       const Dictionary &rbm_assets,
                                                       const Dictionary &texture_assets) {
    // Structured result; every failure path returns a null root plus a
    // reason instead of crashing or printing. Node creation is main-thread
    // only (plan sections 4.3/13.2), like the beach frame.
    Dictionary result;
    result["root"] = Variant();
    result["disposition"] = String("error");
    result["provenance"] = String();
    result["plan"] = Dictionary();
    result["scene_hash"] = static_cast<int64_t>(0);
    result["material_provenance"] = String();
    result["textures"] = Dictionary();
    // The mission world's source origin: the centre of the placed instances'
    // union AABB (the reference viewer's scene recentre rule). Native
    // derivation over decoded placements; the global sea level is the
    // fallback when no instance is placed.
    result["scene_origin"] = Vector3();
    result["scene_bounds"] = AABB();
    result["error"] = Dictionary();

    // Asset lookups over the supplied Dictionaries: exact basenames, no
    // filesystem, no archive (the same contract as the beach frame).
    JcWorldAssetLookup lookup;
    lookup.lod = [&lod_assets](std::string_view basename) {
        return find_asset_span(lod_assets, basename);
    };
    lookup.rbm = [&rbm_assets](std::string_view basename) {
        return find_asset_span(rbm_assets, basename);
    };

    // Parse every `.blo` container and plan it once (the plan feeds the
    // report, the nodes and the combined hash). A container that fails
    // jc_parse_blo is reported per container, never fatal (the mission keeps
    // the other containers); empty bytes are a reported skip, never a crash.
    struct ParsedContainer {
        String name;
        just_godot::BloFile blo;
        JcWorldScenePlan plan;
        bool parsed = false;
    };
    std::vector<ParsedContainer> containers;
    containers.reserve(static_cast<std::size_t>(blo_containers.size()));
    Array container_reports;
    for (int64_t i = 0; i < blo_containers.size(); ++i) {
        ParsedContainer container;
        const Variant entry = blo_containers[i];
        String name;
        PackedByteArray bytes;
        if (!read_container_entry(entry, name, bytes)) {
            container_reports.push_back(make_container_report_entry(
                name, make_error_dictionary(just_godot::JCError{
                          just_godot::JCErrorCode::invalid_argument, "build_mission_world_scene",
                          static_cast<just_godot::JCOffset>(i),
                          "container entry is not a {name, bytes} Dictionary"})));
            continue;
        }
        container.name = name;
        const std::span<const std::uint8_t> input = span_from_packed(bytes);
        auto parsed = jc_parse_blo(input, name.is_empty() ? "blo" : string_from_godot(name));
        if (!parsed.has_value()) {
            container_reports.push_back(
                make_container_report_entry(name, make_error_dictionary(parsed.error())));
            continue;
        }
        container.blo = std::move(parsed.value());
        container.plan = jc_plan_world_scene(container.blo, lookup);
        container.parsed = true;
        Dictionary report;
        report["name"] = container.name;
        report["disposition"] = String("ok");
        report["error"] = Dictionary();
        report["plan"] = make_plan_dictionary(container.plan);
        container_reports.push_back(report);
        containers.push_back(std::move(container));
    }

    if (containers.empty()) {
        // Hard error: no container parsed, nothing to build (the per-
        // container errors above explain why).
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "build_mission_world_scene", 0,
            "no .blo container parsed (see plan.containers for the per- "
            "container errors)"});
        return result;
    }

    // Nodes are created unparented; the caller takes ownership by adding the
    // root to the scene tree (Godot tree ownership is destructive for the
    // whole subtree). A root that is never parented must be deleted by the
    // caller.
    Node3D *root = memnew(Node3D);
    root->set_name(String("MissionWorld"));

    // Texture assignment context (same contract as the beach frame): only
    // when the caller supplied texture assets. Empty assets -> no context:
    // materials keep the untextured "native" placeholders and no fallback is
    // invented.
    JcWorldTextureContext texture_context;
    JcWorldTextureContext *textures = nullptr;
    if (!texture_assets.is_empty()) {
        std::vector<std::string> asset_keys;
        const Array keys = texture_assets.keys();
        asset_keys.reserve(static_cast<std::size_t>(keys.size()));
        for (int64_t i = 0; i < keys.size(); ++i) {
            asset_keys.push_back(string_from_godot(String(keys[i])));
        }
        texture_context.index = jc_build_texture_index(asset_keys);
        texture_context.bytes = [&texture_assets](std::string_view key) {
            return find_asset_span(texture_assets, key);
        };
        textures = &texture_context;
    }

    // The world instances in container order (primary first, extras in
    // attach order), then the `.cgd` placements in entry order: a
    // deterministic child order for a deterministic scene.
    bool any_mesh = false;
    for (std::size_t ci = 0; ci < containers.size(); ++ci) {
        const JcWorldScenePlan &plan = containers[ci].plan;
        for (const JcWorldPlacement &placement : plan.placements) {
            if (!placement.placed) {
                continue;
            }
            MeshInstance3D *instance = make_instance_node(placement, rbm_assets, textures);
            if (instance == nullptr) {
                continue; // defensive: the plan only places resolved references
            }
            instance->set_meta(StringName("container_index"), static_cast<int64_t>(ci));
            root->add_child(instance);
            any_mesh = true;
        }
    }

    // The `.cgd` placement descriptors: parsed per entry (a parse failure is
    // reported per entry, never fatal), planned through the same first-
    // placeable-level rule as `.blo` records.
    std::vector<std::pair<std::string, std::uint64_t>> cgd_hash_inputs;
    Array cgd_reports;
    for (int64_t ci = 0; ci < cgd_assets.size(); ++ci) {
        Dictionary report;
        String name;
        PackedByteArray bytes;
        if (!read_container_entry(cgd_assets[ci], name, bytes)) {
            report["name"] = name;
            report["disposition"] = String("error");
            report["error"] = make_error_dictionary(just_godot::JCError{
                just_godot::JCErrorCode::invalid_argument, "build_mission_world_scene",
                static_cast<just_godot::JCOffset>(ci),
                "cgd entry is not a {name, bytes} Dictionary"});
            cgd_reports.push_back(report);
            continue;
        }
        report["name"] = name;
        const std::span<const std::uint8_t> input = span_from_packed(bytes);
        const std::string source = name.is_empty() ? "cgd" : string_from_godot(name);
        auto parsed = jc_parse_cgd(input, source);
        if (!parsed.has_value()) {
            report["disposition"] = String("error");
            report["error"] = make_error_dictionary(parsed.error());
            cgd_reports.push_back(report);
            continue;
        }
        const JcCgdPlacementPlan cgd_plan = jc_plan_cgd_placements(parsed.value(), lookup, source);
        Array placements;
        for (const JcCgdPlacement &placement : cgd_plan.placements) {
            placements.push_back(make_cgd_placement_dictionary(placement));
            if (!placement.placed) {
                continue;
            }
            MeshInstance3D *instance = make_cgd_instance_node(
                placement, rbm_assets, static_cast<std::size_t>(ci), textures);
            if (instance == nullptr) {
                continue; // defensive: the plan only places resolved references
            }
            instance->set_meta(StringName("cgd_name"), name);
            root->add_child(instance);
            any_mesh = true;
        }
        report["disposition"] = String("ok");
        report["error"] = Dictionary();
        report["variant"] = static_cast<int64_t>(cgd_plan.variant);
        report["transform_count"] = static_cast<int64_t>(cgd_plan.transform_count);
        report["lod_count"] = static_cast<int64_t>(cgd_plan.lod_count);
        report["placed_count"] = static_cast<int64_t>(cgd_plan.placed_count);
        report["skipped_count"] = static_cast<int64_t>(cgd_plan.skipped_count);
        report["invalid_lod_index_count"] = static_cast<int64_t>(cgd_plan.invalid_lod_index_count);
        report["cgd_hash"] = static_cast<int64_t>(cgd_plan.cgd_hash);
        report["placements"] = placements;
        cgd_reports.push_back(report);
        cgd_hash_inputs.emplace_back(source, cgd_plan.cgd_hash);
    }

    // The source origin: the centre of the placed instances' union AABB (the
    // reference viewer's scene recentre rule, native derivation over decoded
    // placements). Computed in root space before the root is parented, so the
    // value is independent of where the caller attaches it.
    {
        AABB union_bounds;
        bool have_bounds = false;
        for (int child = 0; child < root->get_child_count(); ++child) {
            MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(root->get_child(child));
            if (instance == nullptr || instance->get_mesh().is_null()) {
                continue;
            }
            const AABB placed = instance->get_transform().xform(instance->get_aabb());
            union_bounds = have_bounds ? union_bounds.merge(placed) : placed;
            have_bounds = true;
        }
        if (have_bounds) {
            result["scene_origin"] = union_bounds.get_center();
            result["scene_bounds"] = union_bounds;
        }
    }

    // The combined scene hash: the primary (first parsed) container's scene
    // hash, the additional containers in order, then the `.cgd` plans in
    // order — deterministic over the whole mission assembly.
    std::vector<std::pair<std::string, std::uint64_t>> additional_hashes;
    additional_hashes.reserve(containers.size() > 0 ? containers.size() - 1 : 0);
    std::uint64_t primary_hash = 0;
    for (std::size_t ci = 0; ci < containers.size(); ++ci) {
        if (ci == 0) {
            primary_hash = containers[ci].plan.scene_hash;
        } else {
            additional_hashes.emplace_back(string_from_godot(containers[ci].name),
                                           containers[ci].plan.scene_hash);
        }
    }
    const std::uint64_t combined =
        jc_combine_scene_hashes(primary_hash, additional_hashes, cgd_hash_inputs);
    root->set_meta(StringName("scene_hash"), static_cast<int64_t>(combined));
    root->set_meta(StringName("provenance"), String("decoded"));

    Dictionary plan_report;
    plan_report["containers"] = container_reports;
    plan_report["cgd"] = cgd_reports;
    plan_report["scene_hash"] = static_cast<int64_t>(combined);

    Dictionary texture_report;
    if (textures == nullptr) {
        texture_report["disposition"] = String("absent");
    } else {
        texture_report["disposition"] = String("ok");
        texture_report["entries"] = texture_context.entries;
        texture_report["decoded_count"] = static_cast<int64_t>(texture_context.decoded_count);
        texture_report["missing_count"] = static_cast<int64_t>(texture_context.missing_count);
        texture_report["decode_failed_count"] =
            static_cast<int64_t>(texture_context.decode_failed_count);
        texture_report["no_slot_count"] = static_cast<int64_t>(texture_context.no_slot_count);
    }

    result["root"] = root;
    result["disposition"] = String("ok");
    result["provenance"] = String("decoded");
    result["plan"] = plan_report;
    result["scene_hash"] = static_cast<int64_t>(combined);
    result["material_provenance"] = any_mesh ? String("native") : String();
    result["textures"] = texture_report;
    return result;
}

} // namespace godot
