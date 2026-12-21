#pragma once

#include "archive/archive_reader.hpp"
#include "core/jc_error.hpp"
#include "mission/mission_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// Data-driven mission catalog (docs/next-steps.md step 13 / M14;
// docs/decoding-reference.md 8.1; docs/implementation-plan.md 6.3/9.3).
//
// Provenance (plan 1.3): NATIVE REIMPLEMENTATION seam, pure data layer. The
// mission path is already data-driven — jc_parse_mission turns any mission
// `.bl` payload into a MissionDefinition and nothing in src/mission
// special-cases a shipped mission (the reference A1M1 is just data like any
// other). This catalog wraps that: it resolves a mission id to its decoded
// MissionDefinition from registered data, with NO hardcoded mission script.
// An entry's provenance is carried by MissionDefinition::provenance (shipped
// parses are labelled decoded by the reader; synthetic in-memory definitions
// are test data); the catalog itself adds no provenance label beyond the
// caller-supplied id.
//
// Contract:
//  - Inputs: `id` is a stable mission identifier (the only stable identity
//    the decoded data carries — the reader exposes no separate mission title,
//    so "by id/name" resolves on the id in this seam); `definition` is a
//    decoded (or synthetic) MissionDefinition, moved in.
//  - Outputs: registration returns the entry index; find/resolve return the
//    entry (nullptr / structured miss otherwise); ids() lists the registered
//    ids in REGISTRATION order (deterministic: the same registration
//    sequence always produces the same order — no hash-container iteration
//    order is involved; the lookup index is a std::map).
//  - Errors: JCResult fails (invalid_argument) on an empty id or a duplicate
//    id; resolve fails (out_of_range) on a lookup miss, with the id named in
//    the reason. Nothing partial is stored on failure.
//  - Determinism: canonical_hash() covers the entries in registration order
//    (id, definition source/provenance, census and per-object class/display),
//    so identical inputs produce identical hashes; re-registering the same
//    content in a different order produces a different hash (registration
//    order is part of catalog identity). No wall clock, no hidden globals.

// --- W12.1: the shipped mission table ----------------------------------------
//
// Evidence: the reference install's SARC inventory (201 `.bl` entries) and
// jcause/remaster/gameplay/mission_catalog.{hpp,cpp} (the same 201 entries:
// 21 story missions, 123 activities, 6 employer-location areas, 22 briefings,
// 29 global tables). Display names for the 21 story chapters come from the
// shipped `missions.bl` CMission rows (0xb8fbd88e display, 0xea402acf mission
// reference); the shipped table labels the `a2m10_mission.bl` chapter
// "A1M10" verbatim and that label is kept, never corrected. Every other
// display name is the derived id (basename minus `.bl`/`_mission`, uppercase
// alphanumerics) - the same id rule the reference derives. Archive names are
// the shipped SARC basenames; the archive matches a bare basename against the
// stored full build path, so no build path is duplicated here.
//
// One table source: jc_shipped_missions(). No engine code special-cases a
// mission id; everything else is lookup over this table. World selection stays
// the W1.2 seam (mission_world_map.hpp): a resolved mission maps through
// jc_map_mission_world and the mission-scoped attach table, so the catalog
// stores no scene name and never invents one.

// Reference catalog classification (jcause/remaster/gameplay/mission_catalog
// .hpp MissionCategory, same values and order).
enum class MissionCategory : std::uint8_t {
    mission = 0,  // `*_mission.bl` story chapter
    activity = 1, // side mission / race (`*SideM*`, `rm_tr_*`)
    area = 2,     // location/employer logic (`locations/...`)
    briefing = 3, // `*_briefing.bl`
    global = 4,   // global tables (`missions.bl`, `frontend_pc.bl`, ...)
};

// Stable lowercase name: "mission", "activity", "area", "briefing", "global".
const char *jc_mission_category_name(MissionCategory category) noexcept;

// One row of the shipped table. `id` is the stable API id (A1M1, A2M10,
// BENITOSIDEMSTEAL1A, ...), `display_name` the front-end label (A1M01 for the
// first story chapter; the id elsewhere), `archive_name` the shipped SARC
// basename. Deterministic, immutable data.
struct ShippedMissionRecord {
    std::string id;
    std::string display_name;
    std::string archive_name;
    MissionCategory category = MissionCategory::global;
};

// The complete shipped table, sorted by id (ascending byte order), 201 rows.
// Deterministic: the same table every call; no archive access, no wall clock.
std::span<const ShippedMissionRecord> jc_shipped_missions() noexcept;

// One catalog entry: a stable id and the decoded mission it resolves to.
// Value type; the definition is stored by value (the catalog owns it).
struct MissionCatalogEntry {
    std::string id;
    MissionDefinition definition;
    // W12.1 shipped metadata; empty/default for add()-registered entries
    // (the caller-supplied id remains the only identity there).
    std::string display_name;
    std::string archive_name;
    MissionCategory category = MissionCategory::global;
    bool shipped = false;
};

// One unresolved shipped entry in a census: the id, its archive name and the
// labelled reason (never a silent skip).
struct MissionCatalogMiss {
    std::string id;
    std::string archive_name;
    std::string reason;
};

// Deterministic resolution census over an opened archive: total entries,
// resolved entries, unresolved entries with reasons, and the bytes resolved.
// `canonical_hash` covers the counts and the misses in catalog order.
struct MissionCatalogCensus {
    std::size_t total = 0;
    std::size_t resolved = 0;
    std::size_t unresolved = 0;
    std::uint64_t resolved_bytes = 0;
    std::vector<MissionCatalogMiss> misses;
    std::uint64_t canonical_hash = 0;
};

// The deterministic mission catalog. Built by registration only; every
// method is const except add(). Single-threaded, not reentrant (same
// contract as MissionRuntime/JCWorldCommandConsumer).
class MissionCatalog {
public:
    // Registers a mission. Inputs: `id` (non-empty, unique) and `definition`
    // (moved in; the catalog owns it). Outputs: the entry index (the entry's
    // position in registration order) on success. Errors: invalid_argument
    // when the id is empty or already registered; nothing is stored on
    // failure.
    JCResult<std::size_t> add(std::string id, MissionDefinition definition);

    // Registers one shipped metadata row (no parsed definition; the `.bl`
    // bytes resolve from the archive on demand). Same id contract as add().
    // The entry copies the record's text; the shipped flag is set.
    JCResult<std::size_t> add_shipped(const ShippedMissionRecord &record);

    // The shipped catalog: every row of jc_shipped_missions() registered in
    // table order (sorted by id). Definitions stay unparsed until a caller
    // resolves and parses the archive bytes.
    static MissionCatalog shipped();

    // Resolves one entry's `.bl` bytes from `archive` by its archive name
    // (the ArchiveReader match rules: bare basename matches the stored build
    // path, case-insensitive). Outputs: the complete entry payload on
    // success. Errors: out_of_range for an unknown id or a missing archive
    // entry (the id and archive name are named in the reason), invalid_
    // argument when the entry carries no archive name, and the archive's
    // io/malformed error forwarded unchanged. Never crashes.
    JCResult<std::vector<std::uint8_t>> resolve_mission(std::string_view id,
                                                        const ArchiveReader &archive) const;

    // Resolves every entry against `archive` (one SARC table pass, then one
    // bounded read per matched entry) and reports total/resolved/unresolved
    // with labelled reasons. Deterministic: catalog order, no hash order.
    MissionCatalogCensus census(const ArchiveReader &archive) const;

    // Exact lookup by id; nullptr when no entry carries the id. Allocation-
    // free and deterministic (std::map lookup, no hash iteration order).
    const MissionCatalogEntry *find(std::string_view id) const noexcept;

    // Resolves an id to its entry. Outputs: the entry pointer on success.
    // Errors: out_of_range when no entry carries the id, with the id named
    // in the reason; nothing is returned on failure.
    JCResult<const MissionCatalogEntry *> resolve(std::string_view id) const;

    // The registered ids in registration order (deterministic; the same
    // registration sequence always produces this same order).
    std::vector<std::string> ids() const;

    std::size_t size() const noexcept { return entries_.size(); }
    bool empty() const noexcept { return entries_.size() == 0; }

    // Canonical 64-bit FNV-1a hash over the catalog in registration order:
    // entry count, then per entry the id, definition source, provenance,
    // root/object counts, the class census, each object's root index,
    // class name and display, and the W12.1 shipped metadata (display name,
    // archive name, category, shipped flag). Strings are hashed whole
    // (length-prefixed). Two catalogs built from identical registration
    // sequences hash identically; no hash-container iteration order feeds it.
    std::uint64_t canonical_hash() const noexcept;

private:
    std::vector<MissionCatalogEntry> entries_;       // registration order
    std::map<std::string, std::size_t> index_by_id_; // id -> entry index (ordered)
};

} // namespace just_godot
