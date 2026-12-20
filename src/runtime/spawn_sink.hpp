#pragma once

#include "core/jc_error.hpp"
#include "mission/world_command_consumer.hpp"
#include "runtime/spawn_realizer.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Spawn sink — docs/next-steps.md step 2 (WORLD COMMAND CONSUMER -> REAL
// SIDE EFFECTS, the SPAWN sink): the pure-C++ wiring seam that binds a
// JCWorldCommandConsumer's on_spawn sink to a JCSpawnRealizer, so consuming
// spawn WorldCommands produces registered actors plus a collected report of
// results, labelled skips and errors.
//
// Provenance (docs/implementation-plan.md section 1.3): NATIVE
// REIMPLEMENTATION seam. The consumer side (jc_mission) and the realizer side
// (jc_runtime) are themselves native reimplementations; this layer adds no
// claim of original-engine parity. All resolved game data inside a collected
// JCSpawnResult (registry record, spawn transform, prototype fields, RBMDL
// materials) is labeled decoded — it comes from shipped bytes via the existing
// readers. This seam invents no asset content and no spawn behaviour: it only
// routes each consumed spawn effect to JCSpawnRealizer::realize_spawn and
// records the outcome. An unresolvable spawn is a labelled skip, never a
// crash and never a fabricated actor.
//
// Layering:
//
//  - JCWorldCommandConsumer (jc_mission, world_command_consumer.hpp) records
//    every consumed command in exactly one typed effect list and invokes the
//    optional on_spawn sink per spawn effect, after the record is appended
//    and before the next command is consumed.
//  - JCSpawnSink (this file) wires that sink to
//    JCSpawnRealizer::realize_spawn and collects one JCSpawnSinkEntry per
//    consumed spawn effect, in consumption order. It lives in src/runtime
//    (jc_runtime) because it composes the consumer's effect type (jc_mission)
//    with the realizer, the EntityRegistry and the AssetResolver (jc_runtime):
//    jc_runtime already depends on jc_mission, so this placement adds no
//    dependency edge, while a jc_mission placement would make jc_mission
//    depend on jc_runtime — a cycle. Same placement rationale as
//    JCSpawnRealizer (spawn_realizer.hpp).
//  - The Godot realization (DEFERRED, docs/next-steps.md step 2): turning a
//    collected JCSpawnResult into scene nodes through JCActorBridge/
//    JCMeshBridge is the thin follow-up; the report carries exactly the data
//    that wiring needs (ActorHandle, transform, parsed RbmModel + texture
//    slot names, prototype references).
//  - The other sinks are NOT realized here (docs/next-steps.md steps
//    2/5/6/10/11): audio (step 6 AudioDirector), HUD (step 5), checkpoint
//    (step 11), movie (step 10), teleport/status/enable_actor. Their effects
//    stay recorded in the consumer's typed effect lists — the consumer always
//    records every command regardless of sinks — and this seam registers no
//    sink for them, so nothing is dropped and nothing is realized early.
//
// Determinism (plan 9.3): no wall clock, no randomness, no hidden globals, no
// scene-tree access. Entries are collected in consumption order (vector
// order); JCSpawnSinkReport::state_hash() is a canonical FNV-1a hash over the
// whole report in fixed field order. Identical command sequences against
// identical realizer state produce identical reports and identical hashes; no
// hash-container iteration order feeds any output. Sink registration does not
// affect the consumer's state_hash() (consumer contract).
//
// Total: the sink callback never fails and never crashes — every outcome of
// realize_spawn (spawn, labelled skip, no-matching-point, registry error) is
// collected as a JCSpawnSinkEntry; nothing is dropped silently. Single-
// threaded and not reentrant, like the consumer, the realizer, the registry
// and the resolver: the callback runs inside consumer.consume() and must not
// call back into the consumer (the consumer's documented sink contract).
// ---------------------------------------------------------------------------

// Outcome family of one collected spawn attempt (docs/next-steps.md step 2).
enum class JCSpawnSinkStatus : std::uint8_t {
    spawned, // realize_spawn succeeded; a JCSpawnResult is carried
    skipped, // the realizer labelled a skip; reason + structured error carried
    error,   // no matching spawn point, or an exceptional registry failure
};

// Returns the stable lowercase name of a status ("spawned", "skipped",
// "error"); any out-of-range value returns "unknown". Deterministic and
// allocation-free.
const char *jc_spawn_sink_status_name(JCSpawnSinkStatus status) noexcept;

// One collected spawn attempt: the consumed spawn effect verbatim plus the
// outcome of routing it through JCSpawnRealizer::realize_spawn.
struct JCSpawnSinkEntry {
    // The consumed spawn effect, verbatim (world_command_consumer.hpp):
    // spawn kind, `.ee` subject, producing MissionObject root index, tick
    // and VM emission sequence.
    JCSpawnEffect effect;

    JCSpawnSinkStatus status = JCSpawnSinkStatus::error;

    // Set exactly when status == spawned: the resolved, registered actor
    // spawn from JCSpawnRealizer::realize_spawn (provenance: decoded).
    std::optional<JCSpawnResult> result;

    // Set exactly when status == skipped: the labelled reason (never none).
    // Source: the realizer's per-point skip state after the attempt — the
    // documented labelling of the single-spawn path (spawn_realizer.hpp:
    // realize_spawn turns a labelled skip into a structured error; the
    // per-point state keeps the reason label).
    //
    // Labelling limit (documented, bounded): a registry failure (exceptional:
    // capacity, kind conflict, generation exhaustion) leaves the per-point
    // skip state untouched, so an entry for a failed attempt on a point that
    // skipped EARLIER carries the earlier label with status skipped; on a
    // clean point a registry failure is status error.
    JCSpawnSkipReason skip_reason = JCSpawnSkipReason::none;

    // Set exactly when status == skipped (the structured error of the failing
    // resolution step, as realize_spawn reports it) or status == error (the
    // error itself: no matching spawn point, or a registry failure). Never
    // set when status == spawned.
    std::optional<JCError> error;
};

// The collected report of one spawn sink: one entry per consumed spawn
// effect, in consumption order, plus per-status counts. The counts always
// sum to entries.size().
struct JCSpawnSinkReport {
    std::vector<JCSpawnSinkEntry> entries;
    std::size_t spawned = 0;
    std::size_t skipped = 0;
    std::size_t errored = 0;

    // Canonical 64-bit FNV-1a hash over the whole report in fixed field
    // order: the three counts, then each entry in order — status, effect
    // fields (spawn kind, length-prefixed subject, source object, tick,
    // sequence), skip reason, error (code, source, offset, reason; strings
    // length-prefixed, never truncated) and result. The result section covers
    // the registry identity (handle + record), the spawn transform, the mesh
    // references and the decoded mesh content (header, per-material
    // descriptors, layout, positions/normals/uvs/vertex colours/basis
    // vectors, indices), both prototype summaries, the W7.1 tire child mesh
    // (when present, with its labelled skip) and the vehicle seat/mount table
    // hash. Excluded by design
    // (byte-preserved input copies and parse positions — deterministic given
    // the same input bytes, not spawn-path content): the raw preserved word
    // vectors and tail bytes of RbmMaterial, the opt-in skin data and the
    // parse source ranges. Two identical command sequences against identical
    // realizer state produce identical hashes.
    std::uint64_t state_hash() const noexcept;
};

// The spawn sink wiring (docs/next-steps.md step 2). Bound to exactly one
// JCSpawnRealizer for its lifetime; collects the report of every spawn effect
// routed through it. Borrowed collaborators must outlive the sink.
class JCSpawnSink {
public:
    // `realizer` is borrowed and must outlive this sink and every consumer
    // wired to sinks(). The registry and the AssetResolver are borrowed by
    // the realizer, not by this sink.
    explicit JCSpawnSink(JCSpawnRealizer &realizer) noexcept;

    // Non-copyable and non-movable: sinks() captures `this`.
    JCSpawnSink(const JCSpawnSink &) = delete;
    JCSpawnSink &operator=(const JCSpawnSink &) = delete;
    JCSpawnSink(JCSpawnSink &&) = delete;
    JCSpawnSink &operator=(JCSpawnSink &&) = delete;

    // Builds the consumer sink struct with ONLY on_spawn wired to this sink;
    // every other sink stays unregistered (empty std::function), so non-spawn
    // effects remain recorded in the consumer's typed effect lists for the
    // later realization steps (docs/next-steps.md steps 2/5/6/10/11). Pass
    // the result to the JCWorldCommandConsumer constructor. Lifetime
    // contract: this sink object and the realizer must outlive the consumer
    // that holds the returned sinks.
    JCWorldCommandSinks sinks();

    // The collected report: one entry per spawn effect consumed through this
    // sink, in consumption order. Valid from construction (empty) and
    // appended by every sink invocation; the sink never clears it, so wiring
    // one sink into one consumer for one batch is the documented usage
    // (build a fresh sink for a fresh batch).
    const JCSpawnSinkReport &report() const noexcept { return report_; }

private:
    // The wired on_spawn callback: routes one effect through
    // realize_spawn, classifies the outcome (spawned / labelled skip /
    // error) and appends the entry. Total: never fails, never crashes.
    void on_spawn(const JCSpawnEffect &effect);

    // Locates the spawn point a realize_spawn attempt would have used, by
    // the documented realize_spawn rule (spawn_realizer.hpp): the producing
    // MissionObject root index first; when that root is not a spawn point,
    // the first spawn point whose decoded template_reference equals the
    // effect subject wins (root order); nullopt when neither matches.
    // Duplicated here only to label the outcome of a failed attempt (the
    // realizer stays the single authority on spawning); if that rule ever
    // changes, update here too.
    std::optional<std::size_t> find_point(const JCSpawnEffect &effect) const;

    JCSpawnRealizer &realizer_;
    JCSpawnSinkReport report_;
};

} // namespace just_godot
