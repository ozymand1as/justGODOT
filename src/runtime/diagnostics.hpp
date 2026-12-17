#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace just_godot {

// ---------------------------------------------------------------------------
// Instrumentation / diagnostics registry — docs/next-steps.md step 14 (M15):
// the pure-C++, deterministic, engine-independent counter registry for the
// release-hardening instrumentation plan (archive bytes read / cache hits /
// jobs, meshes / instances, physics bodies / islands / steps / sleep /
// contact pairs, audio voices / underruns, movie queue drops, mission
// tick / hash, checkpoint bytes, frame p50/p99/1%-low).
//
// Contract:
//  - Inputs: caller-supplied deltas for the fixed counter set, plus
//    caller-supplied state values (the mission state hash and the frame-time
//    percentile samples).
//  - Outputs: a deterministic snapshot, a canonical text report and a
//    canonical state hash. Identical increments -> identical report + hash;
//    different increments -> different hash.
//  - Errors: add() validates the counter enumerator and returns
//    JCResult/JCError (invalid_argument) for an out-of-range cast; the
//    setters take plain values and cannot fail.
//  - Provenance (docs/implementation-plan.md section 1.3): this registry
//    MEASURES NOTHING ITSELF. Every counter is fed by a seam (archive
//    reads, packaging cache, physics, audio, movie queue, mission runtime,
//    checkpoint writer); those seams are labelled at their own source of
//    evidence. Wiring the registry into every real seam is a FOLLOW-UP
//    (docs/next-steps.md step 14); this increment is the registry + the
//    deterministic report. Frame-time fields are CALLER-FED samples: the
//    caller computes percentiles from its own samples and writes them here.
//    No wall clock is read anywhere in this seam, so the frame fields are
//    never "measured" here and are zero until a caller supplies them.
//
// Determinism: fixed field order — counters in JCDiagnosticCounter enum
// order, then mission_state_hash, then the frame samples in struct order.
// No map-iteration order, no wall clock, no randomness, no hidden globals
// (instances only; no process-wide singleton — seam wiring, when it lands,
// owns the instance and its lifetime).
// ---------------------------------------------------------------------------

// The fixed counter set. The enum order IS the canonical field order used by
// snapshot(), report() and state_hash(); jc_diagnostic_counter_name() gives
// the canonical lowercase name of each enumerator. `count` is the sentinel
// marking the end of the set and is not a storage counter.
enum class JCDiagnosticCounter : std::uint8_t {
    archive_bytes_read,    // Archive bytes read by the packaging/runtime seams.
    package_cache_hits,    // Packaging cache hits (a valid cached package reused).
    jobs,                  // Completed packaging/processing jobs.
    meshes,                // Meshes loaded/realized.
    mesh_instances,        // Mesh instances placed in the world.
    physics_bodies,        // Physics bodies created.
    physics_islands,       // Physics islands solved.
    physics_steps,         // Physics steps advanced.
    physics_sleeps,        // Bodies put to sleep.
    physics_contact_pairs, // Contact pairs evaluated.
    audio_voices,          // Voices allocated.
    audio_underruns,       // Audio underruns.
    movie_queue_drops,     // FMV queue drops.
    mission_ticks,         // Mission VM ticks.
    checkpoint_bytes,      // Checkpoint bytes written.
    count,                 // Sentinel: number of storage counters.
};

// Number of storage counters (the sentinel value as a count).
constexpr std::size_t jc_diagnostic_counter_count =
    static_cast<std::size_t>(JCDiagnosticCounter::count);

// Canonical lowercase name of a counter ("archive_bytes_read", ...);
// nullptr for an out-of-range enumerator (including the sentinel).
const char *jc_diagnostic_counter_name(JCDiagnosticCounter counter) noexcept;

// Caller-supplied frame-time samples, milliseconds. These are NOT measured
// here (no wall clock): the caller computes percentiles from its own samples
// and writes them. The p50/p99/1%-low split into sim/render/I/O/attach
// (docs/next-steps.md step 14) is modelled as caller-fed fields; splitting
// real samples across those categories is a follow-up that needs real
// samples. All fields default to 0 and are covered by the state hash.
struct JCDiagnosticsFrameSamples {
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    double p1_low_ms = 0.0; // 1st-percentile low (worst-frame) sample.
    double sim_p50_ms = 0.0;
    double sim_p99_ms = 0.0;
    double render_p50_ms = 0.0;
    double render_p99_ms = 0.0;
    double io_p50_ms = 0.0;
    double io_p99_ms = 0.0;
    double attach_p50_ms = 0.0;
    double attach_p99_ms = 0.0;

    bool operator==(const JCDiagnosticsFrameSamples &other) const = default;
};

// A complete diagnostics state in fixed field order: counters in enum order,
// then the caller-supplied state values. Value type: snapshots are stable
// copies — mutating the registry afterwards never changes an earlier
// snapshot.
struct JCDiagnosticsSnapshot {
    // Counters, in JCDiagnosticCounter enum order.
    std::uint64_t archive_bytes_read = 0;
    std::uint64_t package_cache_hits = 0;
    std::uint64_t jobs = 0;
    std::uint64_t meshes = 0;
    std::uint64_t mesh_instances = 0;
    std::uint64_t physics_bodies = 0;
    std::uint64_t physics_islands = 0;
    std::uint64_t physics_steps = 0;
    std::uint64_t physics_sleeps = 0;
    std::uint64_t physics_contact_pairs = 0;
    std::uint64_t audio_voices = 0;
    std::uint64_t audio_underruns = 0;
    std::uint64_t movie_queue_drops = 0;
    std::uint64_t mission_ticks = 0;
    std::uint64_t checkpoint_bytes = 0;
    // Caller-supplied state values (never measured here).
    std::uint64_t mission_state_hash = 0;
    JCDiagnosticsFrameSamples frame_samples;

    bool operator==(const JCDiagnosticsSnapshot &other) const = default;
};

// Formats a snapshot as the canonical text report: one "name=value" line per
// field in fixed field order (counters in enum order, then
// "mission_state_hash=0x<hex>", then the frame samples as
// "frame_p50_ms=..." etc., fixed notation, 6 decimals, classic locale), and
// a final "state_hash=0x<hex>" line. Deterministic for identical snapshots;
// the report is display-grade (frame values are rounded), while state_hash()
// is the exact determinism gate (full double bit patterns).
std::string jc_format_diagnostics_report(const JCDiagnosticsSnapshot &snapshot);

// The deterministic instrumentation registry. Instances only: no hidden
// globals, no wall clock, no map iteration.
class JCDiagnostics {
public:
    JCDiagnostics() = default;

    // Accumulates `delta` into `counter` and returns the new value. delta ==
    // 0 is a valid no-op. Errors: invalid_argument when `counter` is not a
    // storage enumerator (out-of-range cast or the sentinel). Monotonic
    // accumulation: counters never decrease except through reset().
    JCResult<std::uint64_t> add(JCDiagnosticCounter counter, std::uint64_t delta);

    // Sets the caller-supplied mission state hash (the canonical hash of the
    // mission VM state, produced by the mission seam — see
    // mission/mission_runtime.hpp). Last write wins; never measured here.
    void set_mission_state_hash(std::uint64_t hash) noexcept;

    // Sets the caller-supplied frame-time samples. Last write wins; the
    // registry never measures a clock, so these stay zero until fed.
    void set_frame_samples(const JCDiagnosticsFrameSamples &samples) noexcept;

    // Current state as a stable snapshot in fixed field order.
    JCDiagnosticsSnapshot snapshot() const noexcept;

    // Zeroes every counter and state value (frame samples back to 0.0).
    void reset() noexcept;

    // Canonical FNV-1a hash over the snapshot in fixed field order: domain
    // tag, counters in enum order, mission_state_hash, then the frame
    // samples as IEEE-754 double bit patterns (little-endian bytes, the
    // repository's float-hash convention). Identical snapshots -> identical
    // hash; any differing counter, hash or sample -> different hash.
    std::uint64_t state_hash() const noexcept;

    // Canonical text report for the current state (jc_format_diagnostics_report).
    std::string report() const;

private:
    JCDiagnosticsSnapshot state_{};
};

} // namespace just_godot
