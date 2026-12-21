#pragma once

#include "core/jc_error.hpp"
#include "mission/mission_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// Mission -> world mapping: the derived "cover-blo-instances" rule (plan
// docs/playability-plan.md W1.2 + W1.4b, section 7 decision 1).
//
// Provenance: NATIVE derivation over decoded inputs. The guest `.blo` loader
// is unexecuted — there is no original-loader execution evidence anywhere in
// this repository — so this seam ports the remaster's evidence-backed derived
// rule (jcause/remaster/gameplay/mission_catalog.{hpp,cpp}: build_scene_index /
// nearest_scene / terrain_rect, and the viewer_main.cpp mission-scoped attach
// table) over justGODOT's own decoded MissionDefinition and `.blo` data. Every
// report string produced here carries the same labels the remaster prints; no
// scene name is ever invented: an unresolved mapping stays unresolved and is
// reported through the labelled deterministic fallback.
//
// Contract:
//  - Inputs: the caller supplies everything. `mission` is a decoded (or
//    synthetic) MissionDefinition; `payloads` are complete `.blo` payloads
//    (entry name or basename + bytes). This seam does no I/O, no wall clock
//    and no guest code: parsing goes through jc_parse_blo and the mission
//    fields through MissionDefinition only.
//  - Outputs: mission world positions in the fixed reference order
//    (objective markers, trigger volume centres, vehicle spawns, agent
//    spawns, weapon objects), the cover-scored scene match, the terrain rect,
//    the mission-scoped attach plan (W1.4b) and a deterministic report with a
//    canonical hash.
//  - Errors: only jc_map_mission_world returns JCResult, and it fails
//    (invalid_argument) on an empty mission id — the same rule the mission
//    catalog applies (a mission must carry an id). An unresolved mapping is
//    NOT an error: it is the normal labelled outcome (fallback), exactly like
//    the reference. Malformed or non-`.blo` payloads are skipped and counted,
//    never fatal (the reference's build_scene_index parity).
//  - Determinism: no wall clock, no hash-container iteration order feeds any
//    output (std::map/std::set with explicit ordering; scoring iterates bases
//    in ascending name order). canonical_hash() covers the whole report in a
//    fixed field order, so identical inputs produce identical hashes; payload
//    order is observable only where the reference makes it observable (a
//    duplicated basename keeps the FIRST payload, reference parity).

// The labelled deterministic fallback scene and note (exact reference strings
// from viewer_main.cpp: the fallback scene name and the note text the report
// quotes).
inline constexpr std::string_view kMissionFallbackScene = "st_sea_puertoprimobeach.blo";
inline constexpr std::string_view kMissionFallbackNote =
    "scene mapping unknown; this is not presented as the mission area";

// One `.blo` payload offered to the scene index (caller-supplied bytes; this
// seam never reads files). `name` is the SARC entry name or a bare basename;
// the base name is extracted internally (last '\' or '/').
struct MissionBloPayload {
    std::string name;
    std::span<const std::uint8_t> bytes;
};

// --- step 1: mission world positions ---------------------------------------

// Collects the mission's world positions in the reference's fixed order:
// objective markers (CObjective `marker`, only when the root carries a
// non-empty string key - the reference `continue`s on an unkeyed objective
// before reading the marker), trigger volume centres (CTrigger transform
// translation - the reference's volume centre IS the Matrix4x3 values 9..11),
// vehicle spawns (CVehicleSpawnPoint transform), agent spawns
// (CAgentSpawnPoint transform) and weapon objects (CSimpleRigidObject /
// CDamageableObject whose 0xea402acf `.lod` reference contains "weapon" or
// "weap_", transform translation). Only usable positions are kept: finite
// with |x|,|z| < 1e7 and |x| > 1 m or |z| > 1 m (the reference drops the
// shipped (0,0,0) placeholder so it cannot drag a lookup to the map origin).
// Pure: no I/O, deterministic in the object order of `mission`.
std::vector<MissionVec3> jc_collect_mission_positions(const MissionDefinition &mission);

// --- step 6: terrain rect ---------------------------------------------------

// Inclusive terrain-sample rectangle and the world rectangle it covers, from
// the reference's terrain_rect: origin -16384, cell 64, first = floor - 1,
// last = ceil + 1, clamped to 0..511 inclusive (swapped when inverted). Input
// is the collected (usable) position list; an empty list yields an invalid
// rect. Pure and deterministic (min/max are order-independent).
struct MissionTerrainRect {
    bool valid = false;
    int first_sample_x = 0;
    int first_sample_z = 0;
    int last_sample_x = 0;
    int last_sample_z = 0;
    float min_world_x = 0.0f;
    float min_world_z = 0.0f;
    float max_world_x = 0.0f;
    float max_world_z = 0.0f;
    std::size_t position_count = 0;
};

MissionTerrainRect jc_mission_terrain_rect(const std::vector<MissionVec3> &positions);

// --- steps 2-3: scene index and cover scoring --------------------------------

// One indexed top-level `.blo` instance translation (XZ only; the reference
// stores the same pair). `base` keeps the first-seen casing of the basename.
struct MissionScenePoint {
    std::string base;
    std::uint32_t instance_id = 0;
    float x = 0.0f;
    float z = 0.0f;
};

// The cover index over the supplied `.blo` payloads. Points keep input order
// (payload order, then record order); duplicate basenames (case-insensitive)
// keep the FIRST payload only (reference parity). Payloads whose name is not
// `.blo`, whose bytes are empty or that fail jc_parse_blo are skipped and
// counted (`skipped_containers`); only top-level records contribute points
// (the reference parses with include_nested=false, include_unclassified=false;
// in justGODOT a top-level record is exactly one carrying an instance id).
struct MissionSceneIndex {
    std::vector<MissionScenePoint> points;
    std::size_t indexed_containers = 0;
    std::size_t skipped_containers = 0;
};

// Builds the index. Never fails: malformed payloads are skipped (reference
// parity). Pure: parses the supplied bytes with jc_parse_blo, no I/O.
MissionSceneIndex jc_build_mission_scene_index(std::span<const MissionBloPayload> payloads);

// The cover-scored scene match (reference nearest_scene). Every `.blo` base
// (world containers `ws_*`, `smt_province*`, `test_*` excluded, case rules
// exactly as the reference) is scored by how much of the query it covers:
// covered = query positions within 100 m of ANY instance point (descending),
// nearest = minimum distance from any query position to any instance point
// (ascending), base name (ascending). min_cover = 2 when the query has >= 2
// positions, else 1; below that (or no usable query, or an empty index) the
// match stays unresolved with source "unresolved". A resolved match carries
// source "cover-blo-instances". `fallback_start` is optional (the reference
// queries the mission start when no position survived; justGODOT's reader
// decodes no start position, so callers normally pass nullptr). Pure.
struct MissionSceneMatch {
    bool resolved = false;
    std::string entry;                 // `.blo` base name, e.g. st_sea_puertoprimobeach.blo
    float distance = 0.0f;             // minimum horizontal metres to a query position
    std::size_t matched_positions = 0; // query positions within 100 m
    std::string source;                // "cover-blo-instances" / "unresolved"
    std::size_t instance_count = 0;    // indexed points of the winning base
};

MissionSceneMatch jc_nearest_scene(const MissionSceneIndex &index,
                                   const std::vector<MissionVec3> &positions,
                                   const MissionVec3 *fallback_start = nullptr);

// --- step 5: mission-scoped attach table (W1.4b) ------------------------------

// One mission's scene attach plan (viewer_main.cpp attach table): extra
// `.blo` containers in attach order and whether sibling `.cgd` placements are
// decoded for every loaded container.
struct MissionWorldAttach {
    std::vector<std::string> extra_world_specs;
    bool include_cgd_placements = false;
};

// The attach plan for a mission id (exact, case-sensitive ids as the
// reference compares them). nullopt when the mission has no mission-scoped
// attach (no extras, no `.cgd` request — the unchanged default load):
//   A1M2  si_prisonfortress.blo + si_prisonfortressentrance.blo, cgd=true
//   A3M15 no extras, cgd=true
//   A3M20 na_key_montalbanairport.blo, cgd=true
//   A2M16 se_lab_section.blo + se_fuel_tanks.blo, cgd=true
//   A2M09 se_key_cocafield01..06.blo, cgd=false (the plants are `.blo`
//         records; sibling placements are not part of the authored chain)
// Pure table lookup; deterministic.
std::optional<MissionWorldAttach> jc_mission_attach_plan(std::string_view mission_id);

// Sibling `.cgd` names for loaded containers, in the same order (reference
// append_sibling_cgd spelling rule: a `.blo` suffix — case-insensitive —
// becomes `.cgd`; any other name is kept verbatim). Pure.
std::vector<std::string> jc_sibling_cgd_specs(std::span<const std::string> loaded_containers);

// --- top-level mapping and report --------------------------------------------

// The deterministic mission -> world mapping report. `match` is the pre-
// fallback cover result; `scene`/`fallback`/`note` are the final selection
// (the fallback scene when unresolved). The terrain rect and the position
// count describe the same query the cover rule scored. The attach fields
// carry the W1.4b plan; `cgd_fallback`/`cgd_specs` carry the sibling-`.cgd`
// fallback decision (triggered only when sibling `.cgd` placement was NOT
// explicitly requested, the primary scene payload is inspectable and no
// loaded container — primary + resolved extras — carries any `.lod`
// reference; the A3M19 rule. An absent primary is never claimed to lack
// `.lod` references: the reference treats a missing primary as fatal).
struct MissionWorldMapReport {
    std::string mission_id;
    MissionSceneMatch match; // source: "cover-blo-instances" / "unresolved"
    std::string scene;       // resolved entry or kMissionFallbackScene
    bool fallback = false;
    std::string note; // fallback note text; empty when resolved
    MissionTerrainRect terrain;
    std::size_t query_positions = 0; // usable positions collected
    std::size_t indexed_points = 0;
    std::size_t indexed_containers = 0;
    bool attach_scoped = false;
    std::vector<std::string> extra_world_specs;
    bool include_cgd_placements = false;
    bool cgd_fallback = false;
    std::vector<std::string> cgd_specs; // sibling `.cgd` names when triggered
    std::uint64_t canonical_hash = 0;
};

// The reference-style report lines (mission.scene / mission.terrain /
// mission.scene.attach / scene.cgd.fallback), one per line, trailing newline;
// deterministic for the report contents (fixed 3-decimal floats, classic
// locale). The scene line quotes the fallback note exactly as the reference
// prints it.
std::string jc_mission_world_map_report(const MissionWorldMapReport &report);

// Maps one mission to its world. Inputs: `mission_id` (non-empty; the attach
// table and report identity), `mission` (decoded or synthetic definition) and
// `payloads` (the available `.blo` payloads — the caller decides the set;
// typically every `.blo` in the archive inventory, reference parity).
// Outputs: the report with cover match, labelled fallback, terrain rect,
// attach plan, sibling-`.cgd` fallback decision and canonical hash. Errors:
// invalid_argument on an empty mission id; an unresolved mapping is a normal
// labelled outcome, not an error. Pure: no I/O, no wall clock.
JCResult<MissionWorldMapReport> jc_map_mission_world(std::string_view mission_id,
                                                     const MissionDefinition &mission,
                                                     std::span<const MissionBloPayload> payloads);

} // namespace just_godot
