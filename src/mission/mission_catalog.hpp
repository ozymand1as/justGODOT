#pragma once

#include "core/jc_error.hpp"
#include "mission/mission_reader.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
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

// One catalog entry: a stable id and the decoded mission it resolves to.
// Value type; the definition is stored by value (the catalog owns it).
struct MissionCatalogEntry {
    std::string id;
    MissionDefinition definition;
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
    // root/object counts, the class census and each object's root index,
    // class name and display. Strings are hashed whole (length-prefixed).
    // Two catalogs built from identical registration sequences hash
    // identically; no hash-container iteration order feeds it.
    std::uint64_t canonical_hash() const noexcept;

private:
    std::vector<MissionCatalogEntry> entries_;       // registration order
    std::map<std::string, std::size_t> index_by_id_; // id -> entry index (ordered)
};

} // namespace just_godot
