#pragma once

#include "archive/archive_reader.hpp"
#include "assets/prototype_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include "mission/mission_reader.hpp"
#include "mission/world_command_consumer.hpp"
#include "runtime/entity_registry.hpp"
#include "runtime/vehicle_seat.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Spawn realizer — docs/next-steps.md step 1 (SPAWN REALIZATION): the
// orchestration seam that turns a spawn WorldCommand / spawn effect into an
// actual actor spawn: spawn-point resolution (docs/decoding-reference.md
// section 2.8), `.ee` -> `.epe` prototype resolution (section 2.6), body
// `.lod` -> `.rbm` mesh resolution (section 2.3) and actor registration in
// the EntityRegistry with generation tagging (implementation-plan 6.4).
//
// Provenance (docs/implementation-plan.md section 1.3): NATIVE
// REIMPLEMENTATION seam. Every upstream piece it composes is itself a native
// reimplementation; this layer adds no claim of original-engine parity. All
// resolved game data (MissionDefinition fields, prototype fields, LOD levels,
// RBMDL materials) is labeled decoded — it comes from shipped bytes via the
// existing readers. The realizer itself invents no asset content: an
// unresolvable reference is a structured error or a labelled skip, never a
// fabricated mesh.
//
// Layering:
//
//  - JCAssetResolver (below): the name -> encoded-bytes seam, so resolution
//    is testable without the archive. JCInMemoryAssetResolver is the
//    synthetic map for tests; JCArchiveAssetResolver is the opt-in
//    archive-backed implementation over ArchiveReader.
//  - JCSpawnRealizer (below): consumes the decoded MissionDefinition, the
//    EntityRegistry and an AssetResolver. Pure C++, no Godot, no file I/O of
//    its own. It lives in src/runtime because it is the runtime-side
//    orchestration of the spawn path: it owns the EntityRegistry interaction
//    and the ActorHandle contract, while jc_mission (its MissionDefinition
//    producer) must not depend on the runtime layer. Its only new dependency
//    edge is jc_runtime -> jc_assets (the prototype/LOD/RBMDL readers), the
//    same pattern jc_skinning and jc_capsule_controller use.
//  - The Godot wiring (src/extension/spawn_bridge.hpp, JCSpawnBridge): the
//    thin JCSpawnResult -> scene-node mapping through JCActorBridge/
//    JCMeshBridge now lives there; this seam produces exactly the data that
//    wiring needs (ActorHandle, transform, the resolved `.rbm` entry bytes +
//    parsed RbmModel + material texture-slot names, prototype/animation/
//    mount references). The game-scene orchestration that calls the bridge
//    (level load / trigger driving, the MissionDefinition + EntityRegistry +
//    AssetResolver setup), audio/HUD/teleport/checkpoint/movie sinks
//    (next-steps steps 2/5/6), animation/mount playback, MultiMesh batching,
//    despawn-on-checkpoint and AI behaviour remain deferred.
//
// Determinism (plan 9.3): no wall clock, no randomness, no hidden globals, no
// scene-tree access. Spawn points are walked in root order; state_hash() is a
// canonical FNV-1a hash over the realizer state in fixed field order plus the
// registry state hash. Identical inputs produce identical actor records,
// spawn results and hashes. The single-threaded, non-reentrant contract of
// EntityRegistry applies here too: one public call at a time.
//
// Spawn identity (plan 6.3): the stable spawn index of a spawn point is its
// MissionObject root index — the registry's documented assignment policy
// ("spawn-point root index"), deterministic and never renumbered. Deferred
// spawns (non-empty spawn_trigger_tokens, section 2.8) are NOT spawned at
// level load; they are recorded and spawned only when their trigger event
// fires (fire_trigger) or when a VM-driven realize_spawn arrives.
// ---------------------------------------------------------------------------

// --- asset resolver seam -----------------------------------------------------

// Name -> encoded asset bytes. `name` is any asset reference the spawn path
// produces: a `.epe` prototype name, a `.lod` descriptor name or a `.rbm`
// mesh name. Implementations must be deterministic: the same name always
// yields the same bytes or the same "not found".
//
// Contract: ok(bytes) — the asset exists; ok(nullopt) — the asset does not
// exist (a labelled miss, not a failure); err(JCError) — the lookup itself
// failed (io/malformed), which the realizer reports as a resolver_error skip.
class JCAssetResolver {
public:
    virtual ~JCAssetResolver() = default;

    virtual JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve(std::string_view name) const = 0;
};

// Synthetic in-memory resolver for tests and fixtures. Entries are keyed
// case-insensitively (ASCII fold at insertion and lookup), mirroring the
// archive layer's case-insensitive SARC matching; the stored bytes are
// returned verbatim. Adding a name twice replaces the previous bytes. No
// wall clock, no randomness; resolve() never fails.
class JCInMemoryAssetResolver final : public JCAssetResolver {
public:
    // Inserts or replaces one entry. Deterministic: the key fold is ASCII
    // lowercasing, so "Hero.EE", "hero.ee" and "HERO.EE" are one key.
    void add(std::string name, std::vector<std::uint8_t> bytes);

    // ok(bytes) when the folded key exists, ok(nullopt) otherwise; never err.
    JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve(std::string_view name) const override;

    // Number of distinct entries (after folding).
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::map<std::string, std::vector<std::uint8_t>> entries_;
};

// Archive-backed resolver over an existing ArchiveReader (opt-in; the
// realizer and its tests stay synthetic unless JC_GAME_ROOT is set).
// Resolution follows the archive layer's documented rules: find_entries
// matches '\' against '/', bare basenames against full build paths,
// case-insensitively, in (record, entry) order; the FIRST match wins and is
// read with one bounded read_entry payload read. Cost note: find_entries
// walks every SARC record's entry table per resolve (table reads only, never
// payloads); a cached/indexed wrapper is a deferred optimization.
//
// The referenced reader must outlive the resolver; the resolver never takes
// ownership and never mutates it.
class JCArchiveAssetResolver final : public JCAssetResolver {
public:
    explicit JCArchiveAssetResolver(const ArchiveReader &reader) noexcept : reader_(&reader) {}

    JCResult<std::optional<std::vector<std::uint8_t>>>
    resolve(std::string_view name) const override;

private:
    const ArchiveReader *reader_ = nullptr;
};

// --- spawn-point references --------------------------------------------------

// One spawn point of a MissionDefinition (docs/decoding-reference.md
// section 2.8): CAgentSpawnPoint -> ActorKind::agent, CVehicleSpawnPoint ->
// ActorKind::vehicle, CObjectSpawnPoint -> ActorKind::object. `spawn_index`
// is the stable identity — the root index (plan 6.3 policy: "spawn-point
// root index"; the registry never renumbers it). `template_reference` is the
// authored `.ee` reference verbatim (empty when the point carries none);
// `trigger_tokens` is the 0x6d9a2c64 event list — empty means present at
// level load, non-empty means deferred until one of those events fires.
// `transform` is the decoded Matrix4x3 when authored (position = values
// 9..11, forward = normalize(values 0..2), yaw = atan2(forward.x,
// forward.z), as MissionTransform documents); has_transform is false and the
// transform is never guessed when the point carries none.
struct JCSpawnPointRef {
    std::size_t object_index = 0; // index into MissionDefinition::objects (== root_index)
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    ActorKind kind = ActorKind::agent;
    std::string template_reference; // verbatim `.ee` reference, "" when absent
    bool deferred = false;          // !trigger_tokens.empty() (section 2.8)
    std::vector<std::string> trigger_tokens;
    bool has_transform = false;
    MissionTransform transform{};
};

// Collects every spawn point of `definition` in root order (deterministic;
// no hash-container iteration). Roots without a spawn class are skipped.
// CObjectSpawnPoint carries no decoded SPAWN fields yet (docs section 2.8),
// so its ref has an empty template and no trigger tokens; its transform is
// still the common Matrix4x3 field when authored. `deferred` is recomputed
// as !trigger_tokens.empty() (the documented section 2.8 rule).
std::vector<JCSpawnPointRef> jc_collect_spawn_points(const MissionDefinition &definition);

// --- spawn outcomes -----------------------------------------------------------

// Labelled skip reasons (never crash, never fabricate: a skipped spawn point
// registers NO actor slot). `none` means the point spawned.
enum class JCSpawnSkipReason : std::uint8_t {
    none,                       // spawned (only in a spawned outcome)
    missing_template_reference, // the spawn point carries no `.ee` reference
    template_not_found,         // the resolver has no bytes for the `.epe` name
    prototype_parse_error,      // the `.epe` payload failed to parse
    prototype_kind_mismatch,    // decoded prototype kind != spawn kind
    object_spawn_not_decoded,   // object kind: object prototypes are not decoded yet
    body_lod_missing,           // the prototype carries no body `.lod` reference
    body_lod_not_found,         // the resolver has no bytes for the `.lod` name
    lod_parse_error,            // the `.lod` payload failed to parse
    rbm_not_found,              // no listed level's `.rbm` exists in the resolver
    rbm_parse_error,            // every resolvable `.rbm` failed to parse
    resolver_error,             // the AssetResolver itself failed (io/malformed)
};

// Returns the stable lowercase name of a skip reason; any out-of-range value
// returns "unknown". Deterministic and allocation-free.
const char *jc_spawn_skip_reason_name(JCSpawnSkipReason reason) noexcept;

// One resolved mesh for a spawned actor: the body `.lod` reference as
// authored, the selected `.rbm` name (basename as listed), the raw `.rbm`
// entry bytes and the parsed RBMDL model. The Godot wiring (JCSpawnBridge ->
// JCActorBridge -> JCMeshBridge) consumes rbm_bytes directly — the mesh
// bridge parses the raw entry itself — and model.materials describes what
// the built surfaces carry: per-material names and the four texture-slot
// names live in RbmMaterial::name and RbmMaterial::textures; the actual
// ArrayMesh is built there, never here.
struct JCSpawnMeshData {
    std::string lod_reference; // body `.lod` reference as authored in the prototype
    std::string rbm_reference; // selected `.rbm` reference (as listed in the `.lod`)
    // The exact raw bytes of the selected `.rbm` entry as resolved (the
    // resolver payload verbatim; provenance: decoded). Empty only when no
    // level resolved — a skipped spawn carries no result and no bytes; the
    // realizer never fabricates or re-reads them.
    std::vector<std::uint8_t> rbm_bytes;
    RbmModel model; // parsed RBMDL (provenance: decoded)
};

// The full spawn result of one actor lifetime (docs/next-steps.md step 1):
// everything the deferred Godot wiring needs to build the scene nodes, plus
// the registry identity. `record` is the registry's stored record for
// handle.spawn_index at spawn time (status live, this generation).
struct JCSpawnResult {
    ActorHandle handle;
    ActorRecord record;
    ActorKind kind = ActorKind::agent;
    SpawnIndex spawn_index = kInvalidSpawnIndex;

    // Spawn transform (docs/decoding-reference.md section 2.8): the position
    // and yaw derived by MissionTransform, plus all 12 authored floats and
    // the authored flag. A point without an authored transform keeps
    // transform_authored false and zero values (never guessed).
    MissionVec3 position{};
    float yaw = 0.0f;
    std::array<float, 12> transform_values{};
    bool transform_authored = false;

    // Visuals: the parsed mesh (empty material list is impossible — the
    // realizer only succeeds on a parseable `.rbm`), the resolved `.epe`
    // name and the decoded prototype (exactly one of agent/vehicle is set,
    // matching `kind`; object spawns never reach a result).
    JCSpawnMeshData mesh;
    std::string epe_name;
    std::optional<AgentPrototype> agent;
    std::optional<VehiclePrototype> vehicle;

    // W7.1 vehicle child visuals: the tire `.lod` resolved to its first
    // parseable `.rbm`, exactly like the body mesh. A tire reference that
    // does not resolve never fails the spawn (the body is the primary
    // visual): `tires` stays empty and `tire_skip` labels why (the shared
    // resolution labels; body_lod_not_found covers the tire `.lod` miss too).
    // Empty with tire_skip none means the prototype carried no tire reference.
    std::optional<JCSpawnMeshData> tires;
    JCSpawnSkipReason tire_skip = JCSpawnSkipReason::none;
    std::optional<JCError> tire_error;

    // W7.1/W7.2 seat/mount table decoded from the vehicle prototype
    // (vehicle_seat.hpp). Empty for agents, objects and vehicles with no
    // authored seat fields.
    JcVehicleSeatTable seats;

    // Provenance of the spawn cue.
    std::string template_reference; // verbatim `.ee` reference, "" when absent
    std::uint64_t source_object = 0;
    std::uint64_t tick = 0;
    // Resolved game data is decoded (docs/implementation-plan.md section 1.3).
    JCProvenance provenance = JCProvenance::decoded;
};

// One spawn attempt outcome. `result` is set exactly when status spawned;
// skipped outcomes carry the labelled reason and (except the two pure
// authoring gaps) the structured error of the failing step.
struct JCSpawnOutcome {
    std::size_t object_index = 0;
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    ActorKind kind = ActorKind::agent;
    JCSpawnSkipReason skip_reason = JCSpawnSkipReason::none;
    std::optional<JCError> error;
    std::optional<JCSpawnResult> result;
};

// One batch report (a level load or one trigger event): the attempts in root
// order with their outcomes. Deferred points that did not fire are not
// attempted and do not appear here (see JCSpawnRealizer::deferred_points).
struct JCSpawnReport {
    std::uint64_t tick = 0;
    std::vector<JCSpawnOutcome> outcomes;
    std::size_t spawned = 0;
    std::size_t skipped = 0;
};

// Per-point bookkeeping of the realizer (root order). `spawned` is true once
// the point's actor slot exists (present or deferred); `generation` is the
// last handle's generation; `skip_reason` is the last failed attempt's label
// (none after success or before any attempt).
struct JCSpawnPointState {
    JCSpawnPointRef point;
    bool spawned = false;
    std::uint64_t spawned_tick = 0;
    Generation generation = kInvalidGeneration;
    JCSpawnSkipReason skip_reason = JCSpawnSkipReason::none;
};

// --- the realizer -------------------------------------------------------------

// Deterministic spawn realization seam over one MissionDefinition. Bound to
// exactly one definition for its lifetime (copied in at construction): the
// deferred bookkeeping, the root-order walk and state_hash() are all defined
// over that definition. The EntityRegistry and the AssetResolver are borrowed
// and must outlive the realizer.
//
// Error policy: per-point resolution failures are labelled skips inside the
// reports (never a whole-call failure, never a fabricated actor); registry
// failures (capacity, kind conflict, generation exhaustion) are exceptional
// and fail the whole call with the registry's structured error.
class JCSpawnRealizer {
public:
    // `definition` is copied in; `registry` and `resolver` are borrowed and
    // must outlive the realizer. `rbm_options` are passed to jc_parse_rbm
    // for every listed level (default: the N0.2 baseline, skinned bind pose
    // rejected — skinned agent bodies are a later wiring-layer decision).
    JCSpawnRealizer(MissionDefinition definition, EntityRegistry &registry,
                    const JCAssetResolver &resolver, const RbmParseOptions &rbm_options = {});

    // Level load: walks the spawn points in root order. Present points
    // (empty spawn_trigger_tokens, section 2.8) are resolved and spawned;
    // deferred points are only recorded. Idempotent: a point already spawned
    // (same definition, earlier call) is not attempted again. Returns the
    // report of the attempted points, or the registry error when a spawn
    // command was rejected.
    JCResult<JCSpawnReport> spawn_level_load(std::uint64_t tick);

    // One mission event (mission_tokens.hpp): spawns every deferred point
    // that has not spawned yet and whose trigger_tokens contain token.text
    // (exact, case-sensitive — the MissionToken matching rule). Matching is
    // by any token of the list. Idempotent per point (a spawned point never
    // fires twice, so re-trigger is safe). tick is taken from the token.
    // Returns the report of the points fired (empty when none matched).
    JCResult<JCSpawnReport> fire_trigger(const MissionToken &token);

    // VM-driven spawn (docs/next-steps.md step 1a, the WorldCommandConsumer
    // sink path): spawns the point named by `effect` now, regardless of its
    // deferred state — the VM only emits when the spawn should fire. The
    // point is located by effect.source_object (the producing MissionObject
    // root index); when that root is not a spawn point, the first spawn
    // point whose template_reference equals effect.subject wins (root
    // order); when neither matches, invalid_argument. The prototype
    // reference is effect.subject when non-empty, else the point's decoded
    // template_reference. Re-spawning an existing slot follows the registry's
    // slot-reuse rules (generation bump, no duplicate — plan 6.4).
    JCResult<JCSpawnResult> realize_spawn(const JCSpawnEffect &effect);

    // --- inspection -----------------------------------------------------------

    // All spawn-point states in root order (deterministic).
    const std::vector<JCSpawnPointState> &points() const noexcept { return points_; }

    // Deferred points (non-empty trigger tokens) that have not spawned yet,
    // in root order — the deferred list MissionRuntime/WorldCommandConsumer
    // can drive (docs/next-steps.md step 1d).
    std::vector<JCSpawnPointState> deferred_points() const;

    // Canonical 64-bit FNV-1a hash over the realizer state in fixed field
    // order (point count, then each point in root order: indices, kind,
    // spawned flag, tick, skip reason, generation, template reference
    // length-prefixed) followed by the registry state hash. Identical input
    // sequences produce identical hashes; no wall clock, no hash-container
    // iteration order.
    std::uint64_t state_hash() const noexcept;

    // The bound definition (copy held by the realizer).
    const MissionDefinition &definition() const noexcept { return definition_; }

private:
    // One attempt: resolve template -> prototype -> lod -> rbm, then
    // register/respawn through the registry seam. `template_override`
    // replaces the point's decoded template when non-empty (realize_spawn);
    // `sequence` is the VM emission sequence carried on the spawn command
    // (0 for level-load/trigger spawns). On success updates the point state
    // and returns the result; on a labelled skip returns the outcome (state
    // untouched except skip_reason). Only registry errors propagate as
    // errors — every resolution failure is a skip inside the outcome.
    JCResult<JCSpawnOutcome> attempt_spawn(std::size_t point_index, std::uint64_t tick,
                                           std::uint64_t sequence,
                                           std::string_view template_override);

    // Resolves `.ee` -> `.epe` -> prototype -> body `.lod` -> first
    // parseable `.rbm`. Total: a failure is the labelled skip plus its
    // structured error inside ResolvedVisuals, never a failed JCResult.
    struct ResolvedVisuals {
        JCSpawnSkipReason skip = JCSpawnSkipReason::none;
        std::optional<JCError> error;
        std::string epe_name;
        JCSpawnMeshData mesh;
        std::optional<AgentPrototype> agent;
        std::optional<VehiclePrototype> vehicle;
        // W7.1 vehicle child visuals and seat table (see JCSpawnResult).
        std::optional<JCSpawnMeshData> tires;
        JCSpawnSkipReason tire_skip = JCSpawnSkipReason::none;
        std::optional<JCError> tire_error;
        JcVehicleSeatTable seats;
    };
    ResolvedVisuals resolve_visuals(const JCSpawnPointRef &point,
                                    std::string_view template_reference);

    // Resolves one `.lod` reference to its first parseable `.rbm` level (the
    // body/tire shared path, docs section 2.3). On success fills `mesh` and
    // leaves `skip` none; on a labelled failure sets `skip` + `error`. Never
    // throws and never fabricates a level.
    void resolve_lod_mesh(std::string_view lod_reference, JCSpawnMeshData &mesh,
                          JCSpawnSkipReason &skip, std::optional<JCError> &error);

    // Collects the spawn points once (first public call); deterministic
    // root order.
    void build_points();

    // Asset lookup with the documented basename fallback: resolves `name`,
    // and when that misses and the name carries a path separator, retries
    // with the basename half. `basename_first` picks the retry order for
    // `.rbm` levels (jc_lod_basename is the documented archive rule).
    JCResult<std::optional<std::vector<std::uint8_t>>> resolve_asset(std::string_view name,
                                                                     bool basename_first);

    MissionDefinition definition_;
    EntityRegistry &registry_;
    const JCAssetResolver &resolver_;
    RbmParseOptions rbm_options_;
    std::vector<JCSpawnPointState> points_;
    bool points_built_ = false;
};

} // namespace just_godot
