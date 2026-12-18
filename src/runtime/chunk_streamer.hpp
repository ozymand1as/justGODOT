#pragma once

#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace just_godot {

// World/chunk streaming orchestration (docs/next-steps.md step 7, WORLD/CHUNK
// STREAMING M4; docs/decoding-reference.md terrain/blo sections).
//
// Provenance: NATIVE REIMPLEMENTATION. This module is the pure C++ streaming
// seam: it decides WHEN a chunk is read, decoded and attached, and when it is
// evicted. The decoded chunk payload itself carries JCProvenance::decoded (the
// bytes come from shipped formats via the loader); the scheduling, budgets and
// the attach step are native reimplementation of the engine's streaming and
// are labelled native — no decoded streaming schedule is claimed. Chunk data
// attached to a Live chunk is "decoded"; any Godot-side interpretation
// (MultiMeshInstance3D, node trees, call_deferred) is native and deferred to
// the integration seam (see the observer below).
//
// Guarantees:
//  - Deterministic single-threaded model (plan 9.3): no real threads, no wall
//    clock, no hidden globals, no hash-container iteration order. Every
//    advance() is one fixed tick; identical (view, focus) sequences produce
//    identical chunk states, live sets and state_hash().
//  - Chunk state machine (step 7): Unloaded -> Queued -> Reading -> Decoding
//    -> ReadyToAttach -> Live -> Retiring -> Unloaded. Reading/Decoding are
//    background stages with no side effects; ReadyToAttach -> Live is the
//    main-thread attach step (the observer models the future call_deferred
//    attach; no Node/Resource is created here).
//  - Bounded work per tick (step 7 budgets): the config caps enqueues, loader
//    reads, decode ops, attaches and evictions per advance(). A whole-island
//    decode can never happen in one tick; the state machine makes progress
//    tick-by-tick within the caps.
//  - Hysteresis (step 7): a Live chunk is kept while it stays within
//    load_radius + live_margin of the player cell, so crossing a cell boundary
//    does not thrash load/evict.
//  - Eviction (step 7): least-recently-used non-pinned Live chunks, ordered by
//    the fixed tick counter of last use (never wall clock). Pinned (mission)
//    chunks are never evicted.
//
// Deferred to later increments (documented, not faked here):
//  - The real terrain/blo loader adapter over terrain_chunk_reader /
//    blo_reader (the synthetic JcChunkLoader below is the seam; a production
//    adapter wraps the readers without touching this file).
//  - Godot node / MultiMeshInstance3D / Resource creation and the
//    call_deferred attach of ReadyToAttach chunks.
//  - Real worker threads for Reading/Decoding (this model is single-threaded).
//  - Rendering / texture upload, and the M0 beach identity check (needs the
//    archive).
//
// Single-threaded and not reentrant: one public call at a time.

// One cell of the chunk grid. Cells are signed integer grid coordinates; the
// mapping from world metres to cells is the caller's (a production adapter
// uses the terrain reader's 64 m cell grid; this seam is grid-agnostic).
struct JcChunkCell {
    std::int32_t x = 0;
    std::int32_t z = 0;
};

// True when both cells name the same grid coordinates (W1.5: the streaming
// adapters compare focus/player/record cells; the same value-comparison rule
// as JcChunkKey below).
bool operator==(const JcChunkCell &a, const JcChunkCell &b) noexcept;
// Negation of operator==.
bool operator!=(const JcChunkCell &a, const JcChunkCell &b) noexcept;

// What a chunk at a cell carries (step 7: terrain chunks from GlobalTerrainData
// and .blo instance chunks are streamed together per cell).
enum class JcChunkKind : std::uint8_t {
    Terrain,
    Instances,
};

// Stable identity of a streamed chunk: cell + kind. Never a pointer, Node
// path or wall-clock value (plan 3.4/13.2).
struct JcChunkKey {
    std::int32_t x = 0;
    std::int32_t z = 0;
    JcChunkKind kind = JcChunkKind::Terrain;
};

// True when both keys name the same chunk.
bool operator==(const JcChunkKey &a, const JcChunkKey &b) noexcept;
bool operator!=(const JcChunkKey &a, const JcChunkKey &b) noexcept;
// Canonical strict weak order (same rule as JcChunkKeyLess below), so keys
// work with std::less/std::map/std::set without container-order surprises.
bool operator<(const JcChunkKey &a, const JcChunkKey &b) noexcept;

// Canonical chunk order used everywhere the streamer iterates (queueing,
// attaching, hashing): cell-major — z ascending, then x, then kind. No
// hash-container iteration order ever feeds a decision (plan 9.3).
struct JcChunkKeyLess {
    bool operator()(const JcChunkKey &a, const JcChunkKey &b) const noexcept;
};

// The chunk state machine (step 7). Unloaded: not resident. Queued: selected
// for loading, waiting for read budget. Reading: loader call in flight (model:
// the loader runs to completion within this tick's read budget; background
// stage, no side effects). Decoding: bounded decode work on the loaded bytes
// (background stage). ReadyToAttach: decoded, waiting for the main-thread
// attach budget. Live: attached and resident. Retiring: detached on the
// main thread, becomes Unloaded on a later tick.
enum class JcChunkState : std::uint8_t {
    Unloaded,
    Queued,
    Reading,
    Decoding,
    ReadyToAttach,
    Live,
    Retiring,
};

// Returns the stable lowercase name of a state ("queued", ...).
const char *jc_chunk_state_name(JcChunkState state) noexcept;

// Chebyshev distance between two cells (grid steps, diagonal = 1). Used for
// load/keep radii; an integer rule, so selection is exact and deterministic.
std::int32_t jc_chunk_cell_distance(const JcChunkCell &a, const JcChunkCell &b) noexcept;

// Pluggable chunk-loader interface (like the spawn asset resolver): the
// production adapter later wraps terrain_chunk_reader / blo_reader over the
// archive; tests inject synthetic bytes. load() models the Reading stage: it
// returns the chunk's bytes or a structured JCError. Decoding is a bounded
// stage of the state machine (the payload is already decoded bytes; provenance
// JCProvenance::decoded is asserted on the ready record, not re-derived here).
class JcChunkLoader {
public:
    virtual ~JcChunkLoader() = default;

    // Inputs: the chunk key. Outputs: JCResult with the chunk's raw bytes on
    // success, or a JCError on failure (the streamer requeues up to
    // max_load_retries times, then abandons the chunk). Errors never carry
    // wall-clock or pointer identity.
    virtual JCResult<std::vector<std::uint8_t>> load(const JcChunkKey &key) = 0;
};

// Optional observer for the integration seam (deferred Godot attach). Called
// in canonical key order within the tick that performs the transition; the
// observer must not call back into the streamer. on_chunk_attached models the
// future main-thread call_deferred attach (native); on_chunk_detached models
// the retire step. A production adapter implements these to create/mutate
// nodes and resources.
class JcChunkStreamObserver {
public:
    virtual ~JcChunkStreamObserver() = default;

    // Inputs: the chunk that just became Live and the fixed tick. Outputs:
    // none (side effects belong to the integration layer, labelled native).
    virtual void on_chunk_attached(const JcChunkKey &key, std::uint64_t tick) = 0;

    // Inputs: the chunk that began retiring and the fixed tick.
    virtual void on_chunk_detached(const JcChunkKey &key, std::uint64_t tick) = 0;
};

// Per-tick work caps (step 7 budgets). Every cap is honoured by advance();
// work beyond a cap waits for a later tick. Defaults are small on purpose so a
// test can prove bounded progress.
struct JcChunkStreamerBudget {
    std::uint32_t enqueues_per_tick = 4;   // selection -> Queued transitions
    std::uint32_t reads_per_tick = 2;      // loader calls (Reading stage)
    std::uint32_t decode_ops_per_tick = 2; // Reading -> ... -> ReadyToAttach work
    std::uint32_t attaches_per_tick = 1;   // ReadyToAttach -> Live (main thread)
    std::uint32_t evictions_per_tick = 1;  // Live -> Retiring marks
};

// Streaming configuration. Radii are Chebyshev cell counts.
struct JcChunkStreamerConfig {
    // Maximum resident (Live) chunks; exceeding it triggers LRU eviction of
    // non-pinned chunks (never pinned/mission chunks).
    std::uint32_t max_live_chunks = 8;
    // Cells within this Chebyshev distance of the player cell (and all focus
    // cells) are selected for streaming, both chunk kinds.
    std::uint32_t load_radius = 1;
    // Extra keep margin on top of load_radius: a Live chunk within
    // load_radius + live_margin is never an eviction candidate while the
    // player stands still (hysteresis; no boundary thrash).
    std::uint32_t live_margin = 1;
    // Loader failures tolerated before a chunk is abandoned (state Unloaded,
    // marked abandoned; it is only retried via an explicit request()).
    std::uint32_t max_load_retries = 3;
    // Anti-thrash guard: after a chunk retires to Unloaded, selection skips
    // it for this many ticks (0 disables). Explicit request() ignores the
    // guard. Never a wall-clock value — counted in fixed ticks.
    std::uint32_t rearm_ticks = 0;
    JcChunkStreamerBudget budget;
};

// What the caller sees per tick: the player/camera cell plus optional focus
// cells (current mission objective, deliberately visible chunks). Focus cells
// always stream (both kinds) regardless of radius and outrank speculative
// neighbours in queue order.
struct JcChunkStreamerView {
    // When false, no speculative selection happens (only focus and explicit
    // requests queue work); useful for cutscene/fixed-camera moments.
    bool has_player = false;
    JcChunkCell player{};
    std::vector<JcChunkCell> focus;
};

// Counters of one advance(): how much work the tick actually did, always
// within JcChunkStreamerBudget. Used by tests to prove bounded progress.
struct JcChunkStreamerTickStats {
    std::uint32_t enqueued = 0;
    std::uint32_t reads = 0;
    std::uint32_t decode_ops = 0;
    std::uint32_t attaches = 0;
    std::uint32_t evictions = 0;
    std::uint32_t retires = 0; // Retiring -> Unloaded completions
    std::uint32_t load_failures = 0;
};

// The deterministic chunk streaming orchestrator. Owns no Godot state, spawns
// no threads, reads no clock. Chunks enter the map only when queued (via
// selection or request()); evicted chunks stay as Unloaded entries carrying
// their last-used tick and pin state.
class JcChunkStreamer {
public:
    // Inputs: the loader (borrowed; must outlive the streamer) and config.
    JcChunkStreamer(JcChunkLoader &loader, JcChunkStreamerConfig config);

    // Sets (or clears, nullptr) the integration observer. Borrowed pointer.
    void set_observer(JcChunkStreamObserver *observer) noexcept { observer_ = observer; }

    // Marks a chunk pinned (mission) or unpinned. Pinned chunks are selected
    // like any other but are NEVER evicted (step 7 pinned-mission state).
    // Pinning an unknown key creates a Queued entry so the pin survives until
    // the chunk loads.
    void set_pinned(const JcChunkKey &key, bool pinned);

    // Explicitly queues a chunk (bypasses selection; still budgeted by
    // enqueues_per_tick on the next advance). Used for cutscene preloads and
    // to retry an abandoned chunk.
    void request(const JcChunkKey &key);

    // Advances the simulation by exactly one fixed tick. Deterministic order
    // within the tick: retire completions, eviction marks, attaches, decode
    // ops, loader reads, then selection/enqueue. Returns the tick's counters.
    // Inputs: the view (player cell + focus cells). Outputs: tick stats; the
    // chunk states mutate in place. Errors: none (loader errors are recorded
    // as load_failures and requeues, never thrown).
    JcChunkStreamerTickStats advance(const JcChunkStreamerView &view);

    // Current fixed tick counter (0 before the first advance). Never a
    // wall-clock value.
    std::uint64_t tick() const noexcept { return tick_; }

    // Number of Live chunks.
    std::size_t live_count() const noexcept;

    // State of a known chunk; nullopt when the chunk was never queued.
    std::optional<JcChunkState> state_of(const JcChunkKey &key) const;

    // Tick at which a Live/Resident chunk was last used (selection touch or
    // attach); nullopt for unknown keys. Eviction orders by this value.
    std::optional<std::uint64_t> last_used_tick_of(const JcChunkKey &key) const;

    // True when the chunk is pinned (mission state).
    bool is_pinned(const JcChunkKey &key) const;

    // Canonical FNV-1a hash over the full ordered entry table: tick, live
    // count, and per entry (key, state, pinned, last-used tick, load
    // failures, payload byte hash). Identical position+focus sequences
    // produce identical hashes; any perturbation changes them (plan 9.3).
    std::uint64_t state_hash() const noexcept;

private:
    struct Entry {
        JcChunkState state = JcChunkState::Unloaded;
        bool pinned = false;
        bool abandoned = false;
        bool retired_once = false; // has completed a Retiring -> Unloaded cycle
        std::uint64_t last_used_tick = 0;
        std::uint64_t unloaded_at = 0; // tick the retire completed (rearm guard)
        std::uint32_t load_failures = 0;
        std::uint64_t payload_hash = 0; // FNV-1a of the loaded bytes, 0 when none
        std::vector<std::uint8_t> raw;  // bytes between Reading success and retire
    };

    // Queues a chunk if eligible; returns true when this call queued it.
    bool try_enqueue(const JcChunkKey &key, JcChunkStreamerTickStats &stats);

    // Selection pass: computes the desired cell list (focus first, then
    // player-radius cells by distance) and enqueues within budget.
    void select(const JcChunkStreamerView &view, JcChunkStreamerTickStats &stats);

    JcChunkLoader &loader_;
    JcChunkStreamerConfig config_;
    JcChunkStreamObserver *observer_ = nullptr;
    std::uint64_t tick_ = 0;
    std::map<JcChunkKey, Entry, JcChunkKeyLess> entries_;
};

// Convenience: both chunk kinds of a cell, in canonical order. Fills out.
void jc_chunk_cell_keys(const JcChunkCell &cell, std::vector<JcChunkKey> &out);

} // namespace just_godot
