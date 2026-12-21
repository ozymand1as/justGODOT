#pragma once

#include "archive/archive_reader.hpp"
#include "assets/terrain_chunk_reader.hpp"
#include "core/jc_error.hpp"
#include "extension/terrain_material_plan.hpp"
#include "extension/world_assembler.hpp"
#include "runtime/chunk_streamer.hpp"
#include "runtime/spawn_realizer.hpp"

#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// W1.5 chunk-streaming wiring (docs/playability-plan.md W1.5): the Godot-side
// adapter that turns the deterministic pure streaming orchestrator
// (src/runtime/chunk_streamer.hpp) into scene content — terrain chunk quads
// and .blo instance batches — on the main thread, within the streamer's
// per-tick budgets.
//
// Provenance: NATIVE REIMPLEMENTATION. The streaming schedule, the budgets,
// the attach/evict queue, the metre -> cell mapping, the LOD distance-band
// policy, the per-cell instance partition rule and the flat terrain quad
// geometry are all native (labelled below); the decoded inputs they consume
// keep their decoded provenance: the GlobalTerrainData chunk table/spans and
// the DXT1 base + DXT5 weight tiles (terrain_chunk_reader.hpp /
// texture_decoder.hpp section 4.1 block rule), the .blo/.lod/.rbm payloads
// (jc_parse_blo / jc_parse_lod / jc_parse_rbm), the DXT1/DXT5-decoded bytes
// (jc_stream_decode_dxt1_span / jc_stream_decode_dxt5_span apply the
// documented block rule to shipped bytes — decoded, never fabricated) and,
// since W2.2, the terrain material itself (extension/terrain_material_plan.hpp
// + JCMaterialBuilder::build_terrain_ps11_material: the decoded ps_1.1
// composition, section 5.2; the StandardMaterial3D placeholder stands only
// when the shader cannot build).
//
// Layering (the game bridge pattern): the file has two halves.
//
// - A pure seam (namespace just_godot, no Godot types): the cell mapping, the
//   terrain-chunk cell lookup, the DXT1 span decoder, the LOD band policy,
//   the instance-batch planning (cell partition + MultiMesh grouping) and the
//   archive-backed JcChunkLoader. Unit-tested without a running engine
//   (tests/cpp/test_streaming_wiring.cpp); the corpus case is opt-in via
//   JC_GAME_ROOT and self-skips otherwise.
// - The Godot-facing JCStreamingBridge class: it implements the streamer's
//   JcChunkStreamObserver (queueing attach/detach events — the observer never
//   calls back into the streamer), drains the queue on the main thread in one
//   bounded batch per call, builds/evicts the chunk nodes and reports stats.
//   MAIN THREAD ONLY: drain_pending/teardown create and delete scene nodes.
//
// Attach/evict flow (W1.5):
//  1. JCGameSession phase 2 advances the streamer with the player cell (+ the
//     mission focus cells) every fixed tick (game_session.cpp).
//  2. The streamer's observer callbacks fire inside that advance (main thread,
//     canonical key order): JCStreamingBridge::on_chunk_attached /
//     on_chunk_detached only PUSH an event onto the pending queue — the
//     streamer's contract forbids the observer calling back into it, so no
//     node is touched here.
//  3. drain_pending() (game_root.gd _process, once per rendered frame) pops
//     at most kJCStreamDrainBatchDefault events and materializes them: a
//     terrain attach decodes the chunk's 128^2 DXT1 base + 128^2 DXT5 weight
//     tiles (record kTerrainChunkStreamRecordId = 1335310099, via
//     JcArchiveChunkLoader), resolves the shared t1 detail texture (record
//     3939513569, once per stack) and builds the chunk quad (flat at y = 0 —
//     the W1.3 drawn patch remains the drawn terrain) with the decoded W2.2
//     terrain material (jc_terrain_ps11 via JCMaterialBuilder; the labelled
//     StandardMaterial3D placeholder stands only when the shader cannot
//     build); an instances attach parses the cell's .blo payload and places
//     the cell's records (MultiMesh batching for identical groups). A detach
//     queue_frees the chunk's nodes.
//  4. Unresolvable content is a labelled skip (counted in the stats), never
//     fabricated: production has NO per-cell .blo partition source yet (the
//     shipped .blo inventory is whole-world and W1.4 places it in full), so
//     instances chunks stay labelled skips until that source lands (owner:
//     the W2.2/W6 increment — documented, never faked).
//
// Determinism (plan 9.3): no wall clock, no threads, no hidden globals. The
// event queue is FIFO in the streamer's canonical emit order; identical
// (view, focus) sequences + identical content produce identical attach/evict
// order and node counts (the pure level pins this in the wiring tests; the
// Godot level asserts counts via the observer log/stats).
// ---------------------------------------------------------------------------

namespace just_godot {

// The streaming cell size in metres: the 64 m terrain grid the session's
// phase-2 view uses (game_session.cpp game_cell_coordinate — the same
// mapping, restated here so the adapter stays testable without the session).
// Labelled native: the metre -> cell mapping is the repository's own choice
// over the decoded 64 m sample grid.
inline constexpr float kJCStreamCellMeters = 64.0f;

// Maps world metres to a streaming cell (floor division by 64 m, the same
// rule as the session's phase-2 view). Pure; deterministic.
JcChunkCell jc_stream_cell_from_metres(float x_metres, float z_metres) noexcept;

// Maps a streaming cell to the GlobalTerrainData chunk that contains it
// (docs/decoding-reference.md section 5.1: 512 m chunks over the 32768 m
// island, origin -16384 m, index = row * 64 + col). The cell's world span is
// [cell * 64, (cell + 1) * 64) metres, so the chunk column is
// floor((cell.x * 64 + 16384) / 512); cells outside the 64x64 chunk grid
// (off-island) yield nullopt — the caller reports a labelled skip, never a
// fabricated chunk. Pure; deterministic.
// Provenance: the chunk grid/origin/size are decoded (section 5.1); the cell
// -> chunk arithmetic is native.
std::optional<std::pair<std::uint32_t, std::uint32_t>>
jc_stream_cell_to_terrain_chunk(const JcChunkCell &cell) noexcept;

// Decodes one raw DXT1 span (the terrain chunk base tile layout: width/4 *
// height/4 blocks of 8 bytes, docs/decoding-reference.md section 4.1 — the
// same rule texture_decoder.cpp applies inside a DDS container; the palette
// helper jc_dxt_color_palette is the decoded endpoint rule, shared). Outputs
// tightly packed top-down RGBA8 (width * height * 4 bytes). Pure; no Godot.
// Errors: invalid_argument (zero dimensions or a side not a multiple of 4),
// malformed (fewer bytes than the block grid needs). Provenance: decoded
// (the block rule is the documented shipped format; the bytes are the
// caller's).
JCResult<std::vector<std::uint8_t>> jc_stream_decode_dxt1_span(std::span<const std::uint8_t> bytes,
                                                               std::uint32_t width,
                                                               std::uint32_t height);

// Decodes one raw DXT5 span (the terrain chunk material-weight tile layout:
// width/4 * height/4 blocks of 16 bytes — alpha0/alpha1, 48 bits of 3-bit
// selectors, c0/c1 5:6:5 endpoints, 32-bit colour indices; docs/decoding-
// reference.md section 4.1 — the same rule texture_decoder.cpp applies inside
// a DDS container, via the shared jc_dxt_color_palette / jc_dxt5_alpha_texel
// helpers). Outputs tightly packed top-down RGBA8 (width * height * 4 bytes).
// Pure; no Godot. Errors: invalid_argument (zero dimensions or a side not a
// multiple of 4), malformed (fewer bytes than the block grid needs).
// Provenance: decoded (the block rule is the documented shipped format; the
// bytes are the caller's). W2.2 (the section 5.2 t3 weight tile).
JCResult<std::vector<std::uint8_t>> jc_stream_decode_dxt5_span(std::span<const std::uint8_t> bytes,
                                                               std::uint32_t width,
                                                               std::uint32_t height);

// --- LOD distance-band policy (native; the .lod reader exposes the levels) ---

// The native LOD band boundaries in metres (labelled native: the repository
// holds no decoded LOD band policy, so this is the adapter's own constant
// set — W2.x may replace it with decoded evidence). Distance <= near ->
// level 0; <= far -> level 1; beyond -> the last level.
inline constexpr float kJCStreamLodBandNearMeters = 256.0f;
inline constexpr float kJCStreamLodBandFarMeters = 1024.0f;

// Selects the LOD level index for one distance in metres over `level_count`
// listed levels (LodFile::levels order). level_count == 0 yields 0 (the
// caller reports the record as unplaceable — never fabricated). The result is
// always within [0, max(level_count - 1, 0)]. Pure; deterministic.
std::uint32_t jc_stream_lod_level_index(std::size_t level_count, float distance_meters) noexcept;

// --- instance-batch planning (the per-cell .blo partition, native) ----------

// The cell a record's world translation falls in (floor division by 64 m on
// the transform translation — the same metre -> cell rule). Labelled native:
// the shipped .blo inventory is whole-world, so the per-cell partition of a
// streamed instances chunk is this adapter's own rule (the production
// per-cell source is a later increment; see the header).
JcChunkCell jc_stream_record_cell(const JcWorldTransform &transform) noexcept;

// One MultiMesh group of an instances batch: every placement sharing the same
// resolved (lod reference, rbm reference, lod level index) — the identical
// (lod, rbm, material) key the task's batching rule names (the mesh bridge's
// basic materials are a function of the rbm bytes, so the rbm key carries the
// material). Placement indices address the batch plan's `placements` vector.
struct JcStreamInstanceGroup {
    std::string lod_reference;
    std::string rbm_reference;
    std::size_t lod_level_index = 0;
    std::vector<std::size_t> placement_indices; // record order, first-seen group order
};

// The planned instance batch of one cell: the placed record indices of the
// scene plan whose world translation falls in `cell` (record order), plus the
// MultiMesh groups over them (first-seen order; a group of one places a plain
// MeshInstance3D, a group of two or more one MultiMeshInstance3D). Pure;
// deterministic. Skipped/nested placements never join (the scene plan already
// decided them).
struct JcStreamInstanceBatchPlan {
    std::vector<std::size_t> placements; // indices into JcWorldScenePlan::placements
    std::vector<JcStreamInstanceGroup> groups;
};

// Plans one cell's instance batch over a parsed scene plan. Pure; no Godot.
JcStreamInstanceBatchPlan jc_plan_stream_instance_batch(const JcWorldScenePlan &scene,
                                                        JcChunkCell cell) noexcept;

// --- static prop batching + LOD (W13.1) --------------------------------------

// One static prop candidate for the batching plan. `family` is the caller's
// shared-mesh key (the GDScript layer uses the node's batch_family metadata,
// then the .rbm reference, then the mesh resource path); two items of one
// family share the mesh and may join one MultiMesh. `lod_levels` is the
// length of the decoded .lod chain the asset exposes (0 is treated as 1: no
// chain -> the base level only). `distance_meters` is the player/camera
// distance that selects the level.
struct JcPropBatchItem {
    std::string family;
    std::uint32_t lod_levels = 1;
    float distance_meters = 0.0f;
    // W13.2 instrumentation input: the item's triangle count (0 when the
    // caller has no geometry census). Aggregated into the plan's triangle
    // totals only; never part of the grouping or plan hash.
    std::uint32_t triangles = 0;
};

// The documented batching budget: a MultiMesh batch never exceeds
// `max_instances_per_batch` instances (a full batch flushes and the next
// starts in item order), and `max_batches` (0 = unbounded) caps the total.
// Over-cap batches are dropped and COUNTED in the plan (never silently).
struct JcPropBatchBudget {
    std::uint32_t max_instances_per_batch = 1024;
    std::uint32_t max_batches = 0;
};

// One planned batch: the items sharing one (family, LOD level) that fit the
// budget. `batch` is the global batch index and therefore the deterministic
// attach order (ascending). `item_indices` keeps the caller's item order.
struct JcPropBatchGroup {
    std::string family;
    std::uint32_t lod_level = 0;
    std::uint32_t batch = 0;
    std::vector<std::uint32_t> item_indices;
};

// The static prop batching plan. `groups` is in attach order: first-seen
// (family, LOD level) order over the items, split by the instance budget.
// `batched_instances` counts instances in groups of two or more (the ones the
// layer turns into MultiMeshInstance3D nodes); `single_instances` counts
// groups of one (they stay individual MeshInstance3D nodes).
// `flushed_batches` counts batches closed early because the instance budget
// was full and the same key had more items; `dropped_*` count the max_batches
// cap (deterministic tail drop). `plan_hash` is the FNV-1a digest of the
// groups in attach order (family bytes, LOD level, item indices).
struct JcPropBatchPlan {
    std::vector<JcPropBatchGroup> groups;
    std::uint32_t batch_count = 0;
    std::uint32_t batched_instances = 0;
    std::uint32_t single_instances = 0;
    std::uint32_t flushed_batches = 0;
    std::uint32_t dropped_batches = 0;
    std::uint32_t dropped_instances = 0;
    // W13.2 instrumentation: summed triangles of the instances that landed in
    // a MultiMesh batch vs a single-instance group (caller-supplied per item,
    // 0 when unknown). Not part of plan_hash (the grouping digest).
    std::uint64_t batched_triangles = 0;
    std::uint64_t single_triangles = 0;
    std::uint64_t plan_hash = 0;
};

// W13.2 instrumentation view of one batching plan: the counters the
// diagnostics registry consumes (meshes = realized instances, draws =
// batches, triangles = batched + single). Pure; deterministic; no Godot
// types. `plan_hash` carries the plan's grouping digest through so an
// overlay can pair the counters with the plan they came from.
struct JcPropBatchStats {
    std::uint64_t meshes = 0;
    std::uint64_t draws = 0;
    std::uint64_t triangles = 0;
    std::uint64_t dropped_instances = 0;
    std::uint64_t plan_hash = 0;

    bool operator==(const JcPropBatchStats &other) const = default;
};

// Selects the LOD level index for one prop: the same native distance bands as
// the streaming LOD policy (kJCStreamLodBandNearMeters/FarMeters), clamped to
// the decoded chain length. `lod_levels` 0 selects 0 (the caller labels the
// record as having no decoded chain). Provenance: the band thresholds are
// NATIVE (the repository holds no decoded runtime threshold policy; the
// optional float in a .lod file has unknown semantics, docs section 2.3);
// the chain length is decoded when it comes from a parsed .lod. Pure.
std::uint32_t jc_prop_lod_level_index(std::uint32_t lod_levels, float distance_meters) noexcept;

// Plans the static prop batches over `items` with `budget`. Pure;
// deterministic; no Godot types.
JcPropBatchPlan jc_plan_prop_batches(std::span<const JcPropBatchItem> items,
                                     const JcPropBatchBudget &budget) noexcept;

// W13.2: the instrumentation counters of a plan (meshes = batched + single
// instances, draws = batch count, triangles = batched + single triangle
// totals, dropped_instances, plan_hash). Pure; deterministic.
JcPropBatchStats jc_prop_batch_stats(const JcPropBatchPlan &plan) noexcept;

// --- the production streaming configuration ----------------------------------

// The production JcChunkStreamerConfig (labelled native choices over the
// streamer's defaults):
//  - load_radius 2 (default 1): at 64 m cells the default 192 m window is too
//    small for a 32768 m island at vehicle speeds; radius 2 gives a 320 m
//    span (25 cells), still small enough for the budgeted tick.
//  - live_margin 1 (default kept): hysteresis over the cell boundary.
//  - max_live_chunks 64 (default 8): headroom over the 50-key selection
//    window (25 cells x 2 kinds) so steady state does not evict.
//  - rearm_ticks 240 (default 0): two seconds at the 120 Hz fixed rate — the
//    anti-thrash guard keeps an evicted chunk out briefly.
//  - max_load_retries 3, budget {4, 2, 2, 1, 1} (defaults kept): at 120 Hz
//    the default caps are ample (2 attaches/s, 2 evictions/s) and the small
//    caps keep every tick bounded.
JcChunkStreamerConfig jc_stream_production_config() noexcept;

// --- the archive-backed chunk loader (production JcChunkLoader) ---------------

// Loads streamed chunks from an opened archive (the production adapter the
// streamer header names). Terrain keys resolve the GlobalTerrainData record
// (kTerrainChunkStreamRecordId = 1335310099): the record payload is read ONCE
// (cached) and the chunk table parsed once; every terrain load returns the
// chunk's byte span (a bounded copy — the streamer hashes and retains it).
// Instances keys have NO production source yet (the shipped .blo inventory is
// whole-world; the per-cell partition source is a later increment — owner
// W2.2/W6): every instances load is a structured out_of_range error, so the
// streamer records labelled load failures and abandons the chunk — never
// fabricated bytes. A null reader yields a structured io error on every load.
//
// resolve_terrain_chunk(cell) is the attach-time full parse (the streamer
// keeps only the raw bytes; the Godot side re-resolves through this method):
// it parses the chunk structurally (jc_parse_terrain_chunk: descriptor +
// base/normal pair) and returns the TerrainChunk with its record-relative
// spans. The record cache makes repeated calls cheap. Loader contract: load()
// may be called repeatedly for the same key (the streamer retries; the
// adapter re-fetches at attach time) — every method is side-effect free and
// deterministic.
class JcArchiveChunkLoader final : public JcChunkLoader {
public:
    // The reader is borrowed via shared_ptr (it must outlive the loader; the
    // shared_ptr keeps it alive). A null reader is allowed: every load then
    // fails with a structured io error (never a crash, never fabricated).
    explicit JcArchiveChunkLoader(std::shared_ptr<ArchiveReader> reader)
        : reader_(std::move(reader)) {}

    // JcChunkLoader: terrain keys return the chunk's bytes (see above);
    // instances keys return the labelled "no per-cell instance source" error.
    JCResult<std::vector<std::uint8_t>> load(const JcChunkKey &key) override;

    // The attach-time full chunk parse for one cell (see above). Errors:
    // (io) no reader; (out_of_range) off-island cell or the record is absent;
    // forwarded parse errors (malformed/invalid_argument) otherwise.
    [[nodiscard]] JCResult<TerrainChunk> resolve_terrain_chunk(const JcChunkCell &cell) const;

    // The attach-time albedo for one cell: the chunk's 128^2 DXT1 base tile
    // decoded to tightly packed RGBA8 (jc_stream_decode_dxt1_span over the
    // chunk's base span — the decoded section 4.1 block rule; provenance:
    // decoded bytes, decoded block rule). Errors: the ones of
    // resolve_terrain_chunk plus a malformed base span (shorter than the
    // 8,192-byte tile) or a decode failure.
    [[nodiscard]] JCResult<std::vector<std::uint8_t>>
    resolve_terrain_base_rgba(const JcChunkCell &cell) const;

    // W2.2: the attach-time material-weight tile for one cell: the chunk's
    // 128^2 DXT5 span (the section 5.1 "normal" tile, the section 5.2 t3
    // material weights) decoded to tightly packed RGBA8
    // (jc_stream_decode_dxt5_span over the chunk's normal span — the decoded
    // section 4.1 block rule; decoded bytes, decoded block rule). Errors:
    // the ones of resolve_terrain_chunk plus a malformed normal span or a
    // decode failure. The caller stands the diagnostic checker in on error
    // (never a crash, never fabricated bytes).
    [[nodiscard]] JCResult<std::vector<std::uint8_t>>
    resolve_terrain_weight_rgba(const JcChunkCell &cell) const;

    // W2.2: the shared terrain detail (t1) texture, record 3939513569
    // (section 5.2: 512^2 A4R4G4B4, 10 mips): the record payload is read
    // once and level 0 decoded by jc_terrain_detail_level0 (DDS container or
    // raw A4R4G4B4 — the container label says which). Cached: repeated calls
    // are free. Errors: (io) no reader; (out_of_range) the record is absent;
    // forwarded decode errors otherwise. The caller stands the diagnostic
    // checker in on error (never a crash).
    [[nodiscard]] JCResult<just_godot::JcTerrainDetailLevel0> resolve_terrain_detail_rgba() const;

    // Diagnostics: how many load() calls read the record payload (1 on the
    // healthy path; the cache keeps later calls at 0).
    std::uint32_t record_load_count() const noexcept { return record_loads_; }

private:
    // Reads + parses the record and the chunk table on first use (cached).
    [[nodiscard]] JCResult<const std::vector<std::uint8_t> *> ensure_record() const;
    [[nodiscard]] JCResult<const TerrainChunkTable *> ensure_table() const;

    std::shared_ptr<ArchiveReader> reader_;
    mutable std::uint32_t record_loads_ = 0;
    mutable std::optional<std::vector<std::uint8_t>> record_;
    mutable std::optional<TerrainChunkTable> table_;
    // The W2.2 detail-texture cache (read once; the disposition is reported).
    mutable std::optional<just_godot::JcTerrainDetailLevel0> detail_;
};

} // namespace just_godot

namespace godot {

// Godot-facing streaming adapter (W1.5): implements the streamer's observer,
// queues attach/detach events and drains them on the main thread in bounded
// batches, building terrain chunk quads and .blo instance batches under the
// configured parent node. ClassDB-registered ("JCStreamingBridge") because
// game_root.gd drives it (drain per rendered frame, stats exposure).
//
// Ownership: JCGameBridge owns one bridge (Ref member) and attaches its
// streamer to the session (start_streaming) / detaches it (stop_streaming).
// The parent node is borrowed (game_root passes the mission world root or
// World3D); the bridge owns its chunk nodes until they are queue_free'd on
// detach or freed on teardown. Contract: stop_streaming() BEFORE the parent
// node is freed (the bridge queue_frees/frees its nodes; a freed parent would
// leave dangling node pointers).
//
// MAIN THREAD ONLY: drain_pending/teardown create and delete scene nodes.
// The observer base is the plain streamer interface (no Godot types): the
// multiple inheritance keeps the ClassDB registration on RefCounted.
class JCStreamingBridge : public RefCounted, public just_godot::JcChunkStreamObserver {
    GDCLASS(JCStreamingBridge, RefCounted)

    // The streaming domain types live in the pure just_godot seam; these
    // class-scoped aliases keep the Godot-facing declarations readable
    // without qualifying every use (they resolve to the same types the
    // observer base and the streamer use).
    using ChunkKey = just_godot::JcChunkKey;
    using ChunkCell = just_godot::JcChunkCell;
    using StreamerConfig = just_godot::JcChunkStreamerConfig;
    using Streamer = just_godot::JcChunkStreamer;
    using ArchiveChunkLoader = just_godot::JcArchiveChunkLoader;
    using AssetResolver = just_godot::JCAssetResolver;

protected:
    static void _bind_methods();

public:
    ~JCStreamingBridge() override;

    // --- C++ configuration seam (not bound: scripts reach the stack through
    // --- JCGameBridge::start_streaming, which passes the content handles) ---

    // Configures the stack: the archive reader + the asset resolver (both
    // borrowed via shared_ptr; may be null — loads then fail structured), the
    // parent node (borrowed; null keeps the chunk nodes unparented and owned
    // here) and the streaming config. Builds the owned JcChunkStreamer over
    // the owned JcArchiveChunkLoader and installs this bridge as its
    // observer. Calling configure again replaces the stack (the previous
    // streamer is released; the caller must have detached it from the
    // session). The resolver is used by the instances path only (lod/rbm
    // basename lookups); production leaves it unset only when no content is
    // open (instances stay labelled skips either way — no per-cell source).
    void configure(const std::shared_ptr<just_godot::ArchiveReader> &reader,
                   const std::shared_ptr<const AssetResolver> &resolver, Node *parent,
                   const StreamerConfig &config);

    // The owned streamer (nullptr before configure). JCGameBridge attaches it
    // to the session (borrowed; must outlive the session's use).
    Streamer *streamer() noexcept { return streamer_.get(); }

    // True once configure() has run.
    bool active() const noexcept { return streamer_ != nullptr; }

    // Tears the stack down: queue-free nothing (detach events already did),
    // free() every still-live chunk node (deterministic; the parent may keep
    // the tree alive), clear the pending queue and release the streamer.
    // Idempotent. The caller must have detached the streamer from the session
    // before calling (JCGameBridge::stop_streaming does).
    void teardown();

    // Sets the player's world position in metres (the LOD distance-band
    // input; game_root.gd feeds it from the phase-12 snapshot each frame).
    // The LOD band is evaluated at attach time from this cell vs the chunk
    // cell; before the first call the near band applies (documented native
    // fallback — never fabricated geometry).
    void set_player_cell(float x_metres, float z_metres);

    // --- streamer observer (JcChunkStreamObserver) ----------------------------

    // Pushes one attach event onto the pending queue. Called by the streamer
    // inside its advance (main thread, canonical key order); NEVER calls back
    // into the streamer (the observer contract).
    void on_chunk_attached(const ChunkKey &key, std::uint64_t tick) override;

    // Pushes one detach event onto the pending queue (see above).
    void on_chunk_detached(const ChunkKey &key, std::uint64_t tick) override;

    // --- bound (script-facing) surface ----------------------------------------

    // Drains at most kJCStreamDrainBatchDefault queued events (FIFO) on the
    // main thread, in the streamer's emit order: an attach materializes the
    // chunk's nodes (terrain: the decoded DXT1 base quad with the W2.2
    // decoded terrain material — jc_terrain_ps11, or the labelled placeholder
    // when the shader cannot build; instances: the cell's .blo records with
    // MultiMesh batching for identical groups — production has no per-cell
    // source yet, so instances attach events are labelled skips); a detach
    // queue_frees the chunk's nodes (terrain chunk nodes are reference-counted
    // per 512 m chunk: several cells share one node). Unresolvable content is
    // a counted labelled skip, never fabricated. Returns
    // {disposition, drained, pending, error}: "ok" always on the main thread
    // (a per-event build failure is a counted skip, never a failed drain);
    // "error" (invalid_argument) when called off the main thread is NOT
    // checked here (main-thread-only contract, like every bridge).
    Dictionary drain_pending();

    // Injects one observer event onto the pending queue (x/z cell coordinates,
    // kind terrain/instances, attached true/false, tick). DIAGNOSTICS/TEST
    // seam: the production events come from the streamer's advance; this hook
    // exercises the drain path without content (the Godot tests). It does not
    // touch the streamer (the observer contract). Returns
    // {disposition, queued, error}.
    Dictionary push_observer_event(int64_t x, int64_t z, bool terrain, bool attached, int64_t tick);

    // The streaming stats Dictionary (fixed field order):
    //   active: bool (configured); pending: queued events waiting;
    //   live: chunk keys with nodes; attached_total / detached_total: observer
    //   events received; drained: events processed by drain_pending;
    //   nodes_built / nodes_skipped / nodes_freed: materialization outcomes
    //   (skipped = labelled unresolvable content, never fabricated);
    //   terrain_shader_materials / terrain_fallback_materials: W2.2 material
    //   dispositions (shader = the decoded jc_terrain_ps11 ShaderMaterial;
    //   fallback = the labelled StandardMaterial3D placeholder that stands
    //   when the shader cannot build);
    //   terrain_detail_disposition: "not_attempted" | "resolved" | "missing"
    //   (the shared t1 detail texture, record 3939513569, section 5.2);
    //   streamer_live / streamer_tick: the owned streamer's live count/tick
    //   (0 before configure); has_player_cell: set_player_cell ran;
    //   terrain_chunk_nodes / terrain_shared_cells: the W13.1 chunk batching
    //   (one terrain quad node per 512 m chunk, shared by every live cell
    //   inside it, with the total live-cell references);
    //   instance_multimesh_groups / instance_single_groups: the instances
    //   path's MultiMesh vs individual node counts (0 in production until the
    //   per-cell .blo source exists);
    //   drain_batch_limit: the bounded events per drain_pending call;
    //   last_drain_order: Array[String] of the last drain's events in the
    //   exact order they were processed ("terrain:x:z:attach" style) — the
    //   pinned attach order (queue FIFO = the streamer's canonical order,
    //   never decode completion order);
    //   load_radius / live_margin / max_live_chunks / budget fields: the
    //   active config (the JcChunkStreamerConfig struct defaults before
    //   configure()).
    Dictionary stats() const;

private:
    struct PendingEvent {
        ChunkKey key;
        bool attached = false;
        std::uint64_t tick = 0;
    };
    struct LiveChunk {
        Node3D *node = nullptr;        // owned via the scene tree (parented) or here
        std::uint32_t chunk_index = 0; // terrain: the GlobalTerrainData chunk index
        bool terrain = false;
    };

    // Drain helpers (main thread; one event each).
    void drain_attach(const PendingEvent &event);
    void drain_detach(const PendingEvent &event);
    // Builds one terrain chunk node (decoded DXT1 base quad) or counts a
    // labelled skip. Reference-counted per 512 m chunk.
    void attach_terrain_chunk(const ChunkKey &key);
    // Builds one instances chunk batch (cell .blo records; MultiMesh groups).
    // Production: no per-cell source -> labelled skip.
    void attach_instance_chunk(const ChunkKey &key);
    // Frees one live chunk key's node (terrain: reference-counted per chunk).
    void free_live_chunk(const ChunkKey &key);
    // The LOD band distance in metres for a chunk cell (0 before the player
    // cell is set — the documented near-band fallback).
    float lod_distance_meters(const ChunkCell &cell) const noexcept;
    // W2.2: resolves the shared t1 terrain detail texture (record 3939513569,
    // section 5.2) once and caches it; null when the record is absent or the
    // decode fails (the disposition/reason members label the outcome for the
    // stats — the diagnostic checker stands in, never a crash). MAIN THREAD.
    Ref<Texture2D> ensure_terrain_detail_texture();

    // The bounded drain batch (events per drain_pending call; documented in
    // the header: the streamer's per-tick budgets bound event GENERATION,
    // this bound caps the per-frame materialization work).
    static constexpr std::uint32_t kDrainBatchDefault = 16;

    StreamerConfig config_{};
    ArchiveChunkLoader loader_{nullptr}; // declared BEFORE streamer_ (it borrows nothing external
                                         // beyond the shared_ptr reader)
    std::unique_ptr<Streamer> streamer_;
    std::shared_ptr<const AssetResolver> resolver_; // borrowed via shared_ptr (instances path)
    Node *parent_ = nullptr; // borrowed (null: nodes stay unparented, owned here)
    std::deque<PendingEvent> pending_;
    std::map<ChunkKey, LiveChunk> live_;
    std::map<std::uint32_t, std::uint32_t> terrain_chunk_refs_; // chunk index -> live cell count
    std::map<std::uint32_t, Node3D *> terrain_chunk_nodes_; // chunk index -> shared node (terrain)
    bool has_player_cell_ = false;
    ChunkCell player_cell_{};
    // W2.2 terrain material state (main thread; deterministic). The shared t1
    // detail texture (record 3939513569, section 5.2) resolves once on the
    // first terrain attach and is cached; the disposition labels the outcome
    // for the stats ("not_attempted" | "resolved" | "missing").
    Ref<Texture2D> terrain_detail_texture_;
    bool terrain_detail_attempted_ = false;
    String terrain_detail_disposition_ = String("not_attempted");
    String terrain_detail_reason_;
    // Stats counters (diagnostics; deterministic, no wall clock).
    std::uint64_t attached_total_ = 0;
    std::uint64_t detached_total_ = 0;
    std::uint64_t drained_ = 0;
    std::uint64_t nodes_built_ = 0;
    std::uint64_t nodes_skipped_ = 0;
    std::uint64_t nodes_freed_ = 0;
    // W13.1 batching counters: instances groups built as MultiMesh vs single
    // nodes, and the last drain's event order (the pinned attach order).
    std::uint64_t instance_multimesh_groups_ = 0;
    std::uint64_t instance_single_groups_ = 0;
    std::vector<std::string> last_drain_order_;
    // W2.2 material dispositions (nodes_built counts both).
    std::uint64_t terrain_shader_materials_ = 0;
    std::uint64_t terrain_fallback_materials_ = 0;
};

} // namespace godot
