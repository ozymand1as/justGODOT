#pragma once

#include "assets/blo_reader.hpp"
#include "assets/lod_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "core/jc_error.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Godot-side world scene assembly — M3 beach frame (plan sections 5.1/5.2).
//
// Turns decoded world data into an actual Godot scene graph: `.blo` scene
// records (jc_parse_blo) are resolved through their `.lod` references
// (jc_parse_lod) to the first placeable `.rbm` level (jc_parse_rbm + the
// mesh bridge planning seam), every placed record becomes one MeshInstance3D
// at the record transform, and the scene carries the effective frame-4230
// camera of docs/decoding-reference.md section 5.11 plus an optional terrain
// patch built by JCTerrainBridge.
//
// Layering (plan section 5.1, same as the mesh/terrain bridges): the parsers
// stay pure and this file's Godot-facing half is the only place that creates
// scene nodes. The file has two halves:
//
// - A pure planning seam (namespace just_godot, no Godot types): the `.blo`
//   transform transpose, the per-record placement decisions (placed /
//   skipped / nested-reported, with reasons) and a deterministic scene hash.
//   It is unit-tested without a running engine
//   (tests/cpp/test_world_assembler.cpp).
// - The Godot-facing JCWorldAssembler class: it consumes the plan, creates
//   the root Node3D, the MeshInstance3D instances, the optional terrain patch
//   node and the frame camera node, and returns the scene plus a report.
//
// Conventions (docs/decoding-reference.md sections 2.4/2.5/5.11, plan
// sections 5.1/5.2):
// - `.blo` transforms are row-major basis[9] + translation[3]
//   (world = basis * local + translation). The seam transposes the 3x3 into
//   the column-major Godot basis: the Godot basis columns are the images of
//   the local axes, i.e. the columns of the row-major stored matrix. The
//   basis determinant is preserved; a negative determinant reverses apparent
//   winding and is reported, never corrected with a global flip.
// - Nested records are reported with their own transform but never composed
//   with their parent (composition is undecoded, docs section 2.5).
//   Unclassified markers stay excluded (jc_parse_blo default) and are only
//   reported. `.pfx` effect attachments are separate and ignored here.
// - `.blo` references `.lod`, not `.rbm`; a record places the FIRST
//   placeable level: the first listed level whose basename resolves to
//   supplied `.rbm` bytes, parses and builds at least one mesh surface
//   (jc_rbm_plan_mesh). Placeholders ("-") and unparseable levels are
//   skipped with a reported reason trail; a record with no placeable level
//   is skipped, never fabricated.
// - Materials are the basic StandardMaterial3D placeholders of JCMeshBridge
//   ("native" provenance, plan section 1.3). When the caller supplies
//   texture_assets, the texture bridge seam (JCTextureBridge, docs section
//   4.3) assigns each placed material's FIRST non-empty texture slot: a
//   resolvable, decodable asset becomes a decoded ImageTexture albedo
//   ("decoded" provenance); an unresolvable slot, missing bytes or a decode
//   failure becomes the 8x8 magenta diagnostic checker ("fallback"
//   provenance) with a reported reason — a fallback is never presented as
//   original. Without texture_assets no albedo is assigned and no fallback is
//   invented. W2.1 (docs section 5.7): when the material's family maps to a
//   translated shader (jc_material_plan_for_name) and the slot carried a
//   texture outcome, JCMaterialBuilder upgrades the surface to a
//   ShaderMaterial (diffuse/normal samplers, vertex-colour switches, blend
//   policy); unmapped families, NoSlot materials and shader load failures
//   keep the StandardMaterial3D fallback, and the entry reports the kind.
//   Skinned bind poses are not placed (world instances are static; the
//   skinned path is milestone M5).
// - Scene mutation is main-thread only (plan sections 4.3/13.2):
//   build_beach_frame_scene creates nodes and MUST be called on the Godot
//   main thread. The pure planning seam has no such restriction.
// - The scene hash is FNV-1a over the canonical plan bytes: identical input
//   bytes yield an identical hash and an identical scene structure.
// ---------------------------------------------------------------------------

namespace just_godot {

// One `.blo` record transform converted to the Godot convention: the basis
// columns are the images of the local X/Y/Z axes under the row-major stored
// matrix (the transpose of the stored layout), so a Godot Basis built from
// these columns satisfies godot_basis * local == stored_basis * local.
// The determinant is preserved exactly; a negative determinant reverses
// apparent winding and is a loader concern, never a global flip
// (docs/decoding-reference.md sections 2.4/2.5).
struct JcWorldTransform {
    std::array<float, 9> basis_columns{}; // basis_columns[col * 3 + row]
    std::array<float, 3> translation{};
    double determinant = 0.0;
};

// Converts one `.blo` transform into the Godot column-major convention.
// Pure: no allocation, no Godot, deterministic. Inputs: transform = the
// row-major stored basis/translation of a BloRecord. Outputs: the converted
// transform; the determinant is that of the stored basis.
JcWorldTransform jc_blo_transform_to_godot(const BloTransform &transform) noexcept;

// One record's placement decision (pure, deterministic). One entry per
// recognised BloFile::records entry, in file order.
struct JcWorldPlacement {
    std::size_t record_index = 0; // index into BloFile::records
    BloRecordKind kind = BloRecordKind::TopLevel;
    std::uint32_t instance_id = 0; // top-level only; 0 for nested records
    std::uint16_t flags = 0;       // preserved raw, meaning undecoded
    JCOffset marker_offset = 0;    // start of the record's 5-byte transform marker
    // The record transform, always computed (nested records are reported
    // with their own transform; composition is not applied).
    JcWorldTransform transform{};
    // Outcome. "placed": a mesh will be built for this record; "skipped":
    // no mesh (reason explains); "nested_reported": nested record, reported
    // but never composed or placed (docs section 2.5).
    bool placed = false;
    std::string disposition;
    std::string reason; // empty when placed
    // The resolved references of a placed record: the `.blo` `.lod`
    // reference used, the `.rbm` path of the chosen `.lod` level and its
    // level index. additional_references lists the record's other `.lod`
    // references in file order (e.g. a destroyed-state lod); they are
    // reported, not placed, by this increment.
    std::string lod_reference;
    std::string rbm_reference;
    std::size_t lod_level_index = 0;
    std::uint32_t surface_count = 0; // surfaces the mesh bridge will build
    std::vector<std::string> additional_references;
};

// The full placement plan of one `.blo` scene (pure, deterministic).
struct JcWorldScenePlan {
    // Mixed into scene_hash so a layout change is visible in the hash.
    static constexpr std::string_view kHashVersion = "jcworld1";
    // One entry per recognised record, in file order.
    std::vector<JcWorldPlacement> placements;
    std::size_t placed_count = 0;
    std::size_t skipped_count = 0;
    std::size_t nested_reported_count = 0;
    // Unclassified transform markers preserved by the parser (excluded from
    // records; docs section 2.5). Copied from BloFile::unclassified_count.
    std::size_t unclassified_count = 0;
    // FNV-1a over the canonical plan bytes: identical inputs yield identical
    // hashes; the hash covers transforms, references, dispositions, reasons
    // and every count.
    std::uint64_t scene_hash = 0;
};

// Asset lookup for the planning seam: called with the basename of a
// `.lod` or `.rbm` reference (jc_lod_basename of the stored path). Returns
// the entry bytes when the basename resolves, nullopt otherwise. The bytes
// must outlive the call; the seam parses them immediately.
struct JcWorldAssetLookup {
    std::function<std::optional<std::span<const std::uint8_t>>(std::string_view)> lod;
    std::function<std::optional<std::span<const std::uint8_t>>(std::string_view)> rbm;
};

// Plans the world scene of one parsed `.blo`. Pure: parses each referenced
// `.lod`/`.rbm` through the lookups (never the filesystem), decides each
// record's disposition and computes the deterministic scene hash. Every
// recognised record yields exactly one placement, in file order:
// - nested records: "nested_reported", transform reported, never composed;
// - top-level records without a `.lod` reference: "skipped";
// - top-level records: the first placeable `.lod` level wins, where
//   placeable means the level's basename resolves, its `.rbm` parses and
//   jc_rbm_plan_mesh builds at least one surface; the reason trail of a
//   skipped record lists what was tried, capped at 32 entries.
// The `.pfx` effect attachments and the damageable destruction lods are
// reported through additional_references only; they place nothing here.
// Inputs: file = a parsed BloFile; lookup = basename resolvers.
// Outputs: the plan. No Godot types, no I/O, deterministic.
JcWorldScenePlan jc_plan_world_scene(const BloFile &file, const JcWorldAssetLookup &lookup);

// --- `.cgd` placement planning (W1.4: the sibling-.cgd fallback / attach
// --- rule placements; docs/decoding-reference.md section 2.5) ----------------

// Converts one `.cgd` transform (a 4x4 row-vector matrix) into the Godot
// column-major convention, mirroring jc_blo_transform_to_godot: under the
// row-vector convention (v_world = v_local * M) column j of M is the image
// of local axis j, so the Godot basis columns are the stored matrix's
// columns 0..2; the translation is floats 12..14. The determinant is that
// of the stored upper-left 3x3; a negative determinant is preserved, never
// corrected (the same policy as `.blo` transforms). Pure: no allocation,
// no Godot, deterministic.
JcWorldTransform jc_cgd_transform_to_godot(const CgdTransform &transform) noexcept;

// One `.cgd` placement decision (pure, deterministic). One entry per
// transform of a parsed CgdFile whose lod index is in range, in transform
// order. The transform places its lod string's first placeable `.rbm` level
// exactly like a top-level `.blo` record does (the same resolution rule and
// reason-trail cap); the composition itself has no native original path in
// this assembler — the Godot-side builder labels it "native".
struct JcCgdPlacement {
    std::size_t transform_index = 0; // index into CgdFile::transforms
    std::size_t lod_index = 0;       // CgdFile::lod_indices[transform_index]
    std::string lod_reference;       // CgdFile::lod_strings[lod_index], as stored
    // The placement transform (cgd 4x4 row-vector -> Godot columns).
    JcWorldTransform transform{};
    // Outcome. "placed": a mesh will be built; "skipped": no mesh (reason
    // explains; never fabricated).
    bool placed = false;
    std::string disposition;
    std::string reason; // empty when placed
    // The resolved references of a placed placement: the `.lod` reference
    // used, the `.rbm` path of the chosen level and its level index.
    std::string rbm_reference;
    std::size_t lod_level_index = 0;
    std::uint32_t surface_count = 0;
};

// The full placement plan of one `.cgd` descriptor (pure, deterministic).
struct JcCgdPlacementPlan {
    // Mixed into cgd_hash so a layout change is visible in the hash.
    static constexpr std::string_view kHashVersion = "jccgdpl1";
    // The `.cgd` entry name the caller labels this plan with (source label).
    std::string source;
    std::uint32_t variant = 0;         // CgdFile::variant, preserved
    std::uint32_t transform_count = 0; // CgdFile::transform_count
    std::uint32_t lod_count = 0;       // CgdFile::lod_count
    // One entry per in-range-lod-index transform, in transform order.
    // Transforms whose lod index is out of range are counted, not placed
    // (never fabricated references).
    std::vector<JcCgdPlacement> placements;
    std::size_t placed_count = 0;
    std::size_t skipped_count = 0;
    std::size_t invalid_lod_index_count = 0;
    // FNV-1a over the canonical plan bytes (same hasher family as the `.blo`
    // scene hash): identical inputs yield identical hashes.
    std::uint64_t cgd_hash = 0;
};

// Plans one parsed `.cgd`: every transform with an in-range lod index places
// its lod string's first placeable `.lod` level (the same rule and reason
// trail as jc_plan_world_scene's top-level records); out-of-range lod
// indices are counted as invalid, never placed. Pure: no Godot, no I/O,
// deterministic.
JcCgdPlacementPlan jc_plan_cgd_placements(const CgdFile &file, const JcWorldAssetLookup &lookup,
                                          std::string_view source);

// The combined scene hash of a mission world scene (W1.4): FNV-1a over the
// label "jcmissionworld1", the primary `.blo` plan's scene_hash, the number
// of additional `.blo` containers and, per additional container in order,
// the length-prefixed name + the container's plan hash, then the number of
// `.cgd` plans and, per plan in order, the length-prefixed name + the
// plan's cgd_hash. Pure; identical inputs yield identical hashes (the
// determinism gate of the whole mission assembly, `.blo` and `.cgd` alike).
std::uint64_t jc_combine_scene_hashes(
    std::uint64_t primary_scene_hash,
    std::span<const std::pair<std::string, std::uint64_t>> additional_containers,
    std::span<const std::pair<std::string, std::uint64_t>> cgd_plans);

// The effective camera of frame 4230 (docs/decoding-reference.md section
// 5.11, visible pass 0x20995740): eye/target in world metres, FOV in
// degrees, forward as the unit view direction (normalize(target - eye)),
// pitch/roll in degrees, and the native Vulkan projection conventions
// (right-handed [0,1] clip depth, Y flip). Pure data copied from the
// decoded shader constants; provenance "decoded".
struct JcFrameCameraParams {
    std::uint32_t frame = 0;
    std::array<double, 3> eye{};
    std::array<double, 3> target{};
    std::array<double, 3> forward{};
    double fov_degrees = 0.0;
    double pitch_degrees = 0.0;
    double roll_degrees = 0.0;
    std::string_view clip_depth = "vulkan_right_handed_0_1";
    bool y_flip = true;
};

// Returns the frame-4230 camera parameters of docs section 5.11. Pure data;
// by value, no statics.
JcFrameCameraParams jc_frame_camera_params() noexcept;

} // namespace just_godot

namespace godot {

// Godot-facing world scene assembler: turns decoded `.blo`/`.lod`/`.rbm`
// byte spans into a scene graph (root Node3D with instance MeshInstance3D
// children, an optional terrain patch node and the frame-4230 Camera3D).
// Stateless; the method is static and returns structured results instead of
// crashing or printing.
//
// MAIN THREAD ONLY: build_beach_frame_scene creates scene nodes (plan
// sections 4.3/13.2). Calling it from a worker thread is a contract
// violation.
class JCWorldAssembler : public RefCounted {
    GDCLASS(JCWorldAssembler, RefCounted)

protected:
    static void _bind_methods();

public:
    // The frame-4230 camera as pure data (W2.9 capture mode): the documented
    // section 5.11 parameters (frame, eye, target, forward, fov_degrees,
    // pitch_degrees, roll_degrees, clip_depth, y_flip, provenance "decoded")
    // plus "transform": the Godot Transform3D composed exactly as the
    // "Frame4230Camera" scene node (local -Z view, world +Y up hint, roll
    // about forward). Creates no node and touches no engine state.
    static Dictionary frame_camera_params();

    // Builds the beach-frame world scene (plan section 5.2, docs sections
    // 2.5/5.11) from decoded byte spans. No original assets are required:
    // lod_assets/rbm_assets map asset BASENAMES (jc_lod_basename of the
    // stored reference, e.g. "crate_a.lod") to the complete entry bytes;
    // keys are matched exactly (String keys, not StringName).
    // Inputs:
    //   blo_bytes:      one complete `.blo` entry as jc_parse_blo accepts it;
    //   lod_assets:     Dictionary basename -> PackedByteArray of `.lod` entries;
    //   rbm_assets:     Dictionary basename -> PackedByteArray of `.rbm` entries;
    //   terrain_request: optional Dictionary; empty skips the terrain node.
    //     When present it carries "bytes" (PackedByteArray, one complete
    //     GlobalHeights entry), "origin_x"/"origin_z" (float, world metres on
    //     the cell grid), "size" (int64, cells per side, >= 1) and optionally
    //     "source_slot" (String, default "drawn"); it is forwarded to
    //     JCTerrainBridge.build_patch_from_heightfield_bytes unchanged.
    //   texture_assets: optional Dictionary (default empty) texture name or
    //     basename -> PackedByteArray of complete encoded images (DDS/BMP/
    //     TGA). Empty skips texture assignment entirely: materials keep the
    //     untextured "native" placeholders and the "textures" report is
    //     "absent". Non-empty: every placed material's FIRST non-empty
    //     texture slot (docs section 4.3) is resolved case-insensitively with
    //     '\' == '/' and basename matching against the keys, decoded through
    //     jc_decode_image and assigned to the surface material's albedo. The
    //     archive name->bytes lookup (JC_GAME_ROOT) is a deferred follow-up;
    //     bytes are always caller-supplied.
    // Returns a Dictionary:
    //   "root":                Node3D "WorldScene" (children: optional
    //                          "TerrainPatch" MeshInstance3D, one
    //                          "WorldInstance_<id>" MeshInstance3D per placed
    //                          record in file order, then "Frame4230Camera"
    //                          Camera3D), or null on a `.blo` parse error.
    //                          Node ownership: the root is unparented; the
    //                          caller owns it (add it to the scene tree, or
    //                          delete it). Parented children belong to the
    //                          tree;
    //   "disposition":         "ok" when the scene was built (per-record
    //                          skips are reported, not failures), "error"
    //                          when the `.blo` itself failed to parse;
    //   "provenance":          "decoded" when the `.blo` parsed, else "";
    //   "plan":                Dictionary mirroring JcWorldScenePlan:
    //                          "placements" (one Dictionary per record:
    //                          record_index, kind, instance_id, flags,
    //                          marker_offset, placed, disposition, reason,
    //                          lod_reference, rbm_reference, lod_level_index,
    //                          surface_count, additional_references,
    //                          basis_columns[9] column-major, translation[3],
    //                          determinant), "placed_count",
    //                          "skipped_count", "nested_reported_count",
    //                          "unclassified_count", "scene_hash";
    //                          empty on a `.blo` parse error;
    //   "camera":              Dictionary of the frame-4230 parameters
    //                          (frame, eye, target, forward, fov_degrees,
    //                          pitch_degrees, roll_degrees, clip_depth,
    //                          y_flip, provenance, node), empty on error;
    //   "terrain":             Dictionary {"disposition": "ok"/"error"/
    //                          "absent", "error": Dictionary, "node": the
    //                          TerrainPatch MeshInstance3D or null,
    //                          "material_provenance": "native" when built,
    //                          "plan": the terrain bridge plan when built};
    //                          a terrain failure is reported, it never fails
    //                          the whole scene;
    //   "material_provenance": "native" when at least one instance mesh was
    //                          placed (basic placeholder materials), else "";
    //   "textures":            Dictionary {"disposition": "absent" (no
    //                          texture_assets supplied) or "ok" (assignment
    //                          ran), "entries": one Dictionary per placed
    //                          material (instance_id, material_index,
    //                          material_name, surface_index, slot_index,
    //                          slot_name, matched_key, disposition
    //                          "decoded"/"missing"/"decode_failed"/"no_slot",
    //                          reason, provenance "decoded"/"fallback"/"",
    //                          width, height, mip_count, face_count, cube,
    //                          format_name, plus the W2.1 keys shader,
    //                          material_kind "shader"/"standard",
    //                          blend_policy, plan_note, normal_slot,
    //                          normal_disposition), "decoded_count",
    //                          "missing_count", "decode_failed_count",
    //                          "no_slot_count"};
    //                          empty when texture_assets is empty. The
    //                          scene_hash covers the placement plan only; the
    //                          texture entries are deterministic per material
    //                          and slot (same inputs -> same entries);
    //   "error":               empty Dictionary on success, otherwise
    //                          {code, source, offset, reason, formatted}.
    // On any failure the root is null and the error Dictionary explains the
    // failure; the call never crashes and never writes engine state beyond
    // the nodes it creates.
    static Dictionary build_beach_frame_scene(const PackedByteArray &blo_bytes,
                                              const Dictionary &lod_assets,
                                              const Dictionary &rbm_assets,
                                              const Dictionary &terrain_request,
                                              const Dictionary &texture_assets);

    // Builds the mission world scene (W1.4): the primary `.blo` container
    // plus any extra `.blo` containers (the W1.4b mission-scoped attach, in
    // attach order) and the sibling `.cgd` placement descriptors, all through
    // the same planning seam as the beach frame (per-record placed/skipped
    // decisions with reason trails, deterministic per-container hashes and
    // one combined scene hash). Terrain is NOT part of this method: the
    // mission terrain rides the W1.3 session path (JCGameBridge::
    // build_mission_world -> load_terrain_for_rect), so one bridge call
    // yields scene + terrain while this stays the pure scene-graph builder.
    //
    // Inputs:
    //   blo_containers: Array of {name: String, bytes: PackedByteArray},
    //     primary first, then extras in attach order. An entry with empty
    //     bytes is a reported skip; a container that fails jc_parse_blo is
    //     reported per container, never fatal (the mission keeps the other
    //     containers);
    //   cgd_assets:     Array of {name: String, bytes: PackedByteArray}
    //     (`.cgd` descriptors). Parse failures are reported per entry,
    //     never fatal;
    //   lod_assets / rbm_assets / texture_assets: as build_beach_frame_scene
    //     (asset BASENAME keys, exact match).
    // Returns a Dictionary (fixed field order):
    //   "root":                Node3D "MissionWorld" (children in
    //                          deterministic order: one "WorldInstance_<id>"
    //                          MeshInstance3D per placed `.blo` record in
    //                          container order — Godot appends its usual
    //                          uniqueness suffix on cross-container id
    //                          collisions — then one "CgdPlacement_<ci>_<ti>"
    //                          MeshInstance3D per placed `.cgd` placement),
    //                          or null when no container parsed (the error
    //                          Dictionary explains);
    //   "disposition":         "ok" when the scene was built (per-container
    //                          and per-record skips are reported, not
    //                          failures), "error" when NO `.blo` container
    //                          parsed;
    //   "provenance":          "decoded" when at least one container parsed,
    //                          else "";
    //   "plan":                {"containers": one Dictionary per blo
    //                          container in order (name, disposition
    //                          "ok"/"error", error, plan: the
    //                          make_plan_dictionary shape of that container),
    //                          "cgd": one Dictionary per cgd entry in order
    //                          (name, disposition "ok"/"error", error,
    //                          variant, transform_count, lod_count,
    //                          placed_count, skipped_count,
    //                          invalid_lod_index_count, cgd_hash,
    //                          placements: one Dictionary per placement:
    //                          transform_index, lod_index, lod_reference,
    //                          placed, disposition, reason, rbm_reference,
    //                          lod_level_index, surface_count,
    //                          basis_columns[9], translation[3],
    //                          determinant), "scene_hash": the combined
    //                          hash}, empty on a hard error;
    //   "scene_hash":          the combined mission scene hash (int64 bit
    //                          pattern; equality is what matters), 0 on a
    //                          hard error;
    //   "material_provenance": "native" when at least one instance mesh was
    //                          placed, else "";
    //   "textures":            the texture report shape of
    //                          build_beach_frame_scene (same texture_assets
    //                          contract);
    //   "error":               empty Dictionary on success, otherwise
    //                          {code, source, offset, reason, formatted}.
    // The `.cgd` placement nodes carry "composition_provenance" = "native"
    // (the assembler had no cgd path; the transform composition is a native
    // mirror of the `.blo` rule). On any hard failure the root is null and
    // the error Dictionary explains; the call never crashes and never
    // fabricates content. MAIN THREAD ONLY (same contract as
    // build_beach_frame_scene).
    static Dictionary build_mission_world_scene(const Array &blo_containers,
                                                const Array &cgd_assets,
                                                const Dictionary &lod_assets,
                                                const Dictionary &rbm_assets,
                                                const Dictionary &texture_assets);
};

} // namespace godot
