#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace just_godot {

// Mission token coverage audit (docs/next-steps.md step 13 / M14;
// docs/decoding-reference.md 8.3; docs/implementation-plan.md 6.3/9.3).
//
// Provenance (plan 1.3): NATIVE REIMPLEMENTATION seam. The coverage map is a
// documentation-grade audit of the token/command surface the mission reader
// and MissionRuntime can encounter: every WorldCommandKind (mission_tokens.hpp)
// plus every decoded token category MissionRuntime branches on or defers
// (mission_runtime.hpp: handled_/deferred_ lists and the 8.3 defer list).
// Rows are labelled: decoded categories cite their decoded property ids;
// named dispositions are this seam's documented reasons, not decoded facts.
// It makes no claim of original-engine parity and adds no runtime behaviour:
// nothing here changes what the VM handles or drops.
//
// Contract:
//  - Inputs: `extras` is an optional list of additional token rows registered
//    by the caller (a later step naming a token this seam has not decoded
//    yet). Provenance of extras: "named by caller" — the caller, not the
//    decoded data, supplies their disposition. Pure function: no hidden
//    globals, no wall clock, no map-iteration order.
//  - Outputs: a MissionTokenCoverageAudit — the rows in deterministic order
//    (base table order, then extras sorted by token_class), a canonical FNV-1a
//    hash over the rows, and the handled / named-unhandled / unnamed-unhandled
//    counts. Identical inputs produce identical rows and identical hashes.
//  - Errors: JCResult fails (invalid_argument) when an extra carries an empty
//    token_class or duplicates a base row's or another extra's token_class;
//    nothing is returned on failure. An unhandled row with an EMPTY detail is
//    NOT an error: it is counted as an unnamed unhandled token — the audit
//    gate is `unhandled_unnamed_count == 0` for the base map, and the
//    unhandled-token ceiling only decreases as remaining tokens get named
//    (docs/next-steps.md step 13).

// How a token class is treated by the reader/VM seam.
enum class MissionTokenDisposition : std::uint8_t {
    handled,        // mapped to a WorldCommand, a VM state effect, or a queued token
    unhandled_named // deferred; carries a NAMED, documented disposition reason
};

// One coverage row: a stable token-class name plus its classification.
//
// `token_class` is a stable, unique identifier: "command.<kind>" for the
// WorldCommandKind rows (in enum order) and "token.<system>.<category>" /
// "token.class.<name>" for token categories. `system` names the VM system
// that owns the category ("objective", "trigger", "timer", "relay", "counter",
// "dialog", "music", "spawn"), the reporting system a deferred list attributes
// its tokens to, "world_command" for command rows, or "unknown" for
// class-level deferrals. `detail` is the named disposition: for handled rows
// what the token maps to (with decoded ids), for unhandled rows why it is
// deferred. Invariant: `detail` is non-empty for every named row; an unhandled
// row with an empty detail is unnamed and counted by the audit.
struct MissionTokenCoverageRow {
    std::string token_class;
    MissionTokenDisposition disposition = MissionTokenDisposition::handled;
    std::string system;
    std::string detail;
};

// The result of auditing a coverage map: rows plus counts plus canonical hash.
struct MissionTokenCoverageAudit {
    std::vector<MissionTokenCoverageRow> rows; // base order, then extras by token_class
    std::uint64_t canonical_hash = 0;          // FNV-1a over the rows, fixed field order
    std::size_t handled_count = 0;             // rows classified handled
    std::size_t unhandled_named_count = 0;     // unhandled rows with a non-empty detail
    std::size_t unhandled_unnamed_count = 0;   // unhandled rows with an EMPTY detail (gate: 0)
};

// The immutable base coverage table: every token class and command kind the
// reader/VM seam can encounter (docs sections 8.1-8.3, 2.8). Order is fixed
// (command rows in WorldCommandKind order, then token rows by system, then
// class-level deferrals, then the catch-all) and is part of the canonical
// encoding. Returns a span over a static table; callers must not mutate it.
std::span<const MissionTokenCoverageRow> jc_token_coverage_base() noexcept;

// Audits the base coverage map plus `extras` (additional caller-named token
// rows; may be empty). Inputs: `extras` provenance "named by caller"; extras
// are appended after the base rows, sorted by token_class (byte order), so
// the same set in any order produces the same rows and hash. Outputs: the
// audit (rows, canonical hash, counts). Errors: invalid_argument when an
// extra's token_class is empty or duplicates a base row's or another extra's
// token_class; nothing is returned on failure. Unnamed unhandled rows are
// counted, never rejected (the ceiling gate lives in the counts).
JCResult<MissionTokenCoverageAudit>
jc_audit_token_coverage(std::span<const MissionTokenCoverageRow> extras = {});

} // namespace just_godot
