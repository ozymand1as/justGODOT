#pragma once

#include "core/jc_error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace just_godot {

// ---------------------------------------------------------------------------
// Instrumentation / diagnostics registry — docs/next-steps.md step 14 (M15) and
// docs/playability-plan.md W13.2: the pure-C++, deterministic,
// engine-independent counter registry for the release-hardening
// instrumentation plan (archive bytes read / cache hits / jobs, meshes /
// instances / draws / triangles, physics bodies / islands / steps / sleep /
// contact pairs, audio voices / underruns, movie queue drops, mission
// tick / hash, checkpoint bytes, per-phase work ticks, frame p50/p99/1%-low).
//
// Contract:
//  - Inputs: caller-supplied deltas for the fixed counter set, the per-phase
//    work ticks, plus caller-supplied state values (the mission state hash
//    and the frame-time percentile samples).
//  - Outputs: a deterministic snapshot, a canonical text report and a
//    canonical state hash. Identical increments -> identical report + hash;
//    different increments -> different hash.
//  - Errors: add()/add_phase_ticks() validate the enumerator and return
//    JCResult/JCError (invalid_argument) for an out-of-range cast; the
//    setters take plain values and cannot fail.
//  - Provenance (docs/implementation-plan.md section 1.3): this registry
//    MEASURES NOTHING ITSELF. Every counter is fed by a seam (archive
//    reads, packaging cache, physics, audio, movie queue, mission runtime,
//    checkpoint writer); those seams are labelled at their own source of
//    evidence. Frame-time fields are CALLER-FED samples: the caller computes
//    percentiles from its own samples and writes them here. No wall clock is
//    read anywhere in this seam.
//
// Determinism: fixed field order — counters in JCDiagnosticCounter enum
// order, then the per-phase work ticks in JCDiagnosticPhase order, then
// mission_state_hash, then the frame samples in struct order. No
// map-iteration order, no wall clock, no randomness, no hidden globals
// (instances only; no process-wide singleton).
//
// W13.2 separation: the per-phase WALL timings are presentation-only. They
// live in JCDiagnosticsPresentation, are never part of snapshot()/state_hash()
// and are reported by presentation_report() with an explicit
// "presentation_only=1" marker. The simulation canonical hash must be
// identical with instrumentation on or off: only the WORK counters (phase
// ticks, not wall time) are hashed here, and the game session never feeds
// this registry into its own canonical hash.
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
    // W13.2 additions (appended: the pre-W13.2 order is unchanged).
    archive_reads,        // Archive records read (payload reads, not bytes).
    package_cache_misses, // Packaging cache misses (no valid cached package).
    package_cache_bytes,  // Bytes served from the packaging cache.
    draws,                // Draw calls / batches submitted.
    triangles,            // Triangles submitted.
    count,                // Sentinel: number of storage counters.
};

// Number of storage counters (the sentinel value as a count).
constexpr std::size_t jc_diagnostic_counter_count =
    static_cast<std::size_t>(JCDiagnosticCounter::count);

// Canonical lowercase name of a counter ("archive_bytes_read", ...);
// nullptr for an out-of-range enumerator (including the sentinel).
const char *jc_diagnostic_counter_name(JCDiagnosticCounter counter) noexcept;

// The twelve simulation phases of the plan's step order (W13.2 per-phase
// work counters). The enum order IS the canonical field order used by
// snapshot(), report() and state_hash(); jc_diagnostic_phase_name() gives the
// canonical lowercase name of each enumerator. `count` is the sentinel.
enum class JCDiagnosticPhase : std::uint8_t {
    input,       // Phase 1: input consumption + pause/mount edges.
    mission,     // Phase 2: mission VM, streaming, sequencers.
    player,      // Phase 3: player/vehicle controllers, floating bodies, combat.
    agents,      // Phase 4: agent AI, projectiles, ragdolls, water FX.
    vehicles,    // Phase 5: vehicle controllers (no-op seam at this stage).
    projectiles, // Phase 6: projectile/effect simulation (seam).
    physics,     // Phase 7: the Jolt step + readbacks.
    apply,       // Phase 8: command outcomes applied.
    animation,   // Phase 9: animation cursors.
    checkpoint,  // Phase 10: checkpoint servicing.
    diagnostics, // Phase 11: counter feeds + canonical hash.
    snapshot,    // Phase 12: the read-only snapshot.
    count,       // Sentinel: number of phases.
};

// Number of simulation phases (the sentinel value as a count).
constexpr std::size_t jc_diagnostic_phase_count =
    static_cast<std::size_t>(JCDiagnosticPhase::count);

// Canonical lowercase name of a phase ("input", "mission", ...); nullptr for
// an out-of-range enumerator (including the sentinel).
const char *jc_diagnostic_phase_name(JCDiagnosticPhase phase) noexcept;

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
// then the per-phase work ticks in phase order, then the caller-supplied
// state values. Value type: snapshots are stable copies — mutating the
// registry afterwards never changes an earlier snapshot.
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
    std::uint64_t archive_reads = 0;
    std::uint64_t package_cache_misses = 0;
    std::uint64_t package_cache_bytes = 0;
    std::uint64_t draws = 0;
    std::uint64_t triangles = 0;
    // Per-phase WORK ticks, in JCDiagnosticPhase order (wall time is never
    // stored here: it is presentation-only, see JCDiagnosticsPresentation).
    std::array<std::uint64_t, jc_diagnostic_phase_count> phase_ticks{};
    // Caller-supplied state values (never measured here).
    std::uint64_t mission_state_hash = 0;
    // Gauge (last-write-wins, not accumulated): bodies active in the last
    // physics solve, read back from JCPhysicsWorld::stats(). A gauge because
    // an active-body count is a level, not a total; summed it would be
    // meaningless.
    std::uint64_t physics_active_bodies = 0;
    JCDiagnosticsFrameSamples frame_samples;

    bool operator==(const JCDiagnosticsSnapshot &other) const = default;
};

// Presentation-only per-phase wall timings, milliseconds. NEVER part of the
// canonical state hash: the simulation must be identical with instrumentation
// on or off, and wall time is not reproducible. Fixed field order (phase
// order); reported by jc_format_diagnostics_presentation with an explicit
// presentation_only marker and no state_hash line.
struct JCDiagnosticsPresentation {
    std::array<double, jc_diagnostic_phase_count> phase_wall_ms{};

    bool operator==(const JCDiagnosticsPresentation &other) const = default;
};

// Formats a snapshot as the canonical text report: one "name=value" line per
// field in fixed field order (counters in enum order, then
// "phase_<name>_ticks=<n>" in phase order, then
// "mission_state_hash=0x<hex>", then the frame samples as
// "frame_p50_ms=..." etc., fixed notation, 6 decimals, classic locale), and
// a final "state_hash=0x<hex>" line. Deterministic for identical snapshots;
// the report is display-grade (frame values are rounded), while state_hash()
// is the exact determinism gate (full double bit patterns).
std::string jc_format_diagnostics_report(const JCDiagnosticsSnapshot &snapshot);

// Formats the presentation-only wall timings: fixed field order, one
// "phase_<name>_wall_ms=<fixed6>" line per phase, prefixed by
// "jc_diagnostics_presentation" and "presentation_only=1". There is
// deliberately NO state_hash line: nothing here is hashed.
std::string jc_format_diagnostics_presentation(const JCDiagnosticsPresentation &presentation);

// The deterministic instrumentation registry. Instances only: no hidden
// globals, no map iteration.
class JCDiagnostics {
public:
    JCDiagnostics() = default;

    // Accumulates `delta` into `counter` and returns the new value. delta ==
    // 0 is a valid no-op. Errors: invalid_argument when `counter` is not a
    // storage enumerator (out-of-range cast or the sentinel). Monotonic
    // accumulation: counters never decrease except through reset().
    JCResult<std::uint64_t> add(JCDiagnosticCounter counter, std::uint64_t delta);

    // Accumulates `delta` work ticks into `phase` and returns the new value.
    // delta == 0 is a valid no-op. Errors: invalid_argument for the sentinel
    // or an out-of-range cast. These are WORK counts (one per executed phase
    // per tick), never wall time.
    JCResult<std::uint64_t> add_phase_ticks(JCDiagnosticPhase phase, std::uint64_t delta);

    // Current work ticks of one phase; 0 for the sentinel/out-of-range.
    [[nodiscard]] std::uint64_t phase_ticks(JCDiagnosticPhase phase) const noexcept;

    // Current value of one counter; 0 for the sentinel/out-of-range. The
    // read-only census accessor (reports, overlays, tests).
    [[nodiscard]] std::uint64_t counter(JCDiagnosticCounter counter) const noexcept;

    // Sets the caller-supplied mission state hash (the canonical hash of the
    // mission VM state, produced by the mission seam — see
    // mission/mission_runtime.hpp). Last write wins; never measured here.
    void set_mission_state_hash(std::uint64_t hash) noexcept;

    // Sets the active-body gauge (last physics solve's active body count).
    // Last write wins; a gauge, never accumulated.
    void set_physics_active_bodies(std::uint64_t active) noexcept;

    // Sets the caller-supplied frame-time samples. Last write wins; the
    // registry never measures a clock, so these stay zero until fed.
    void set_frame_samples(const JCDiagnosticsFrameSamples &samples) noexcept;

    // Presentation-only wall timing of one phase (milliseconds). Excluded
    // from snapshot()/state_hash() by construction; out-of-range phases are
    // ignored. Callers label it presentation-only.
    void set_phase_wall_ms(JCDiagnosticPhase phase, double milliseconds) noexcept;

    // Current presentation-only wall timings (phase order).
    [[nodiscard]] JCDiagnosticsPresentation presentation() const noexcept;

    // Current state as a stable snapshot in fixed field order.
    JCDiagnosticsSnapshot snapshot() const noexcept;

    // Zeroes every counter, phase tick and state value (frame samples back
    // to 0.0; wall timings cleared too).
    void reset() noexcept;

    // Canonical FNV-1a hash over the snapshot in fixed field order: domain
    // tag, counters in enum order, phase work ticks in phase order, then
    // mission_state_hash, then the frame samples as IEEE-754 double bit
    // patterns (little-endian bytes, the repository's float-hash convention).
    // Identical snapshots -> identical hash; any differing counter, phase
    // tick, hash or sample -> different hash. Wall timings never enter it.
    std::uint64_t state_hash() const noexcept;

    // Canonical text report for the current state (jc_format_diagnostics_report).
    std::string report() const;

    // Presentation-only report (jc_format_diagnostics_presentation): wall
    // timings, explicitly labelled, no state hash.
    std::string presentation_report() const;

private:
    JCDiagnosticsSnapshot state_{};
    JCDiagnosticsPresentation presentation_{};
};

} // namespace just_godot
