#pragma once

#include "core/jc_error.hpp"
#include "mission/mission_tokens.hpp"
#include "runtime/damageable.hpp"
#include "runtime/vehicle_seat.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace just_godot {

// Entity registry and actor-factory types (docs/implementation-plan.md 6.4,
// 6.3 and 9.2; docs section 3.4 typed representations).
//
// Provenance: NATIVE REIMPLEMENTATION. This module is the pure C++ identity/
// lifetime spine of the spawn path: stable spawn indices, generation-tagged
// ActorHandles, tombstones and the spawn-WorldCommand seam. It creates no
// Godot nodes, no Jolt bodies and no animation state — visuals and physics
// attach later through the integration seam documented on
// jc_create_actor_record (src/runtime/actor_factory.hpp).
//
// Guarantees:
//  - Stable identity (plan 6.3/13.2): a spawn index is the authoritative
//    identity of an actor. Vector order, pointers, Node paths and wall-clock
//    values are never identity (plan 3.4/13.2); the registry never invents,
//    renumbers or repurposes a spawn index.
//  - Generation-tagged lifetimes (plan 6.4): every slot carries a generation
//    counter; a handle from an older lifetime resolves stale and never
//    silently targets the respawned entity.
//  - Tombstones (plan 9.2): entities absent from a restored checkpoint
//    snapshot are tombstoned, not erased, while a route/controller may still
//    hold a reference; a later legitimate spawn cue reuses the slot without
//    duplication.
//  - Deterministic (plan 9.3): no wall clock, no randomness, no hidden
//    globals, no hash-container iteration order. state_hash() is canonical
//    over the ordered slot map; identical spawn/checkpoint sequences produce
//    identical hashes in any insertion order.
//
// The registry is single-threaded and not reentrant: one public call at a
// time, no concurrent calls, no calls from inside another call.

// Hard cap on registered actor slots (live and tombstoned), checked before
// every insertion so a runaway spawn sequence cannot grow the registry
// without bound (docs/implementation-plan.md 13.3). A shipped world is far
// below this; the cap is a safety rail, not a semantic limit.
inline constexpr std::size_t kMaxRegistryActors = 65536;

// Stable spawn identity (plan 6.3/6.4): the authoritative identity of an
// actor, assigned by the world layer (spawn-point root index, world
// allocator or decoded spawn table — the registry's seam takes it as input
// and never derives one). Never a vector position, pointer, Node path or
// wall-clock value (plan 3.4/13.2).
using SpawnIndex = std::uint64_t;
inline constexpr SpawnIndex kInvalidSpawnIndex = ~static_cast<SpawnIndex>(0);

// Generation counter of one slot lifetime (plan 6.4): 0 for the first
// lifetime, bumped by every legitimate respawn/slot reuse. kInvalidGeneration
// marks a default-constructed handle; kMaxGeneration is the last generation a
// slot can reach before the counter is exhausted (respawn then fails closed).
using Generation = std::uint64_t;
inline constexpr Generation kInvalidGeneration = ~static_cast<Generation>(0);
inline constexpr Generation kMaxGeneration = ~static_cast<Generation>(0) - 1;

// Actor kind (plan 6.4/3.4): the gameplay class of an actor record. The
// spawn_* WorldCommandKinds map 1:1 onto these (spawn_agent -> agent,
// spawn_vehicle -> vehicle, spawn_object -> object); the mapping is explicit
// on apply_spawn_command and never inferred from anything else.
enum class ActorKind : std::uint8_t {
    agent,
    vehicle,
    object,
};

// Returns the stable lowercase name of a kind ("agent", "vehicle", "object");
// any out-of-range value returns "unknown". Deterministic and
// allocation-free.
const char *jc_actor_kind_name(ActorKind kind) noexcept;

// Actor lifetime status (plan 9.2). `tombstoned` keeps the slot: a later
// reference reports tombstoned, never "never existed" (plan 9.2), and a later
// legitimate spawn cue reuses the slot without duplication (plan 6.4).
enum class ActorStatus : std::uint8_t {
    live,
    tombstoned,
};

// Returns the stable lowercase name of a status ("live", "tombstoned"); any
// out-of-range value returns "unknown".
const char *jc_actor_status_name(ActorStatus status) noexcept;

// Spawn transform of an actor record: the 12 Matrix4x3 floats in shipped
// order — the same layout MissionTransform::values carries (docs sections
// 2.8/1.3). `authored` is false when the spawn definition carried no
// transform; the values then stay zero and are never guessed. Hashed by
// IEEE-754 bit pattern (plan 9.3).
struct ActorTransform {
    std::array<float, 12> values{};
    bool authored = false;
};

// Decoded Matrix4x3 facing yaw (docs/decoding-reference.md 2.8): the forward
// row is values 0..2, so yaw = atan2(forward.x, forward.z). The guest minimap
// reads its heading with the same atan2(x, z) argument order (JustCause.exe
// 0x7521ac calls atan2l), while atan2(z, x) leaves the documented ~9 degree
// residual at the recovered npc-3000 state. A zero forward row returns 0.
float jc_actor_transform_yaw(const ActorTransform &transform) noexcept;

// ActorHandle (plan 3.4): {kind, stable_spawn_index, generation}. A value
// type — the only safe way to reference an actor across time. Resolving a
// handle validates kind and generation (EntityRegistry::resolve); a stale
// handle fails and never silently targets a respawned entity (plan 6.4).
struct ActorHandle {
    ActorKind kind = ActorKind::agent;
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    Generation generation = kInvalidGeneration;
};

// Value equality on all fields; used by tests and deterministic checks.
inline bool operator==(const ActorHandle &lhs, const ActorHandle &rhs) {
    return lhs.kind == rhs.kind && lhs.spawn_index == rhs.spawn_index &&
           lhs.generation == rhs.generation;
}

// W7.3 vehicle physics state carried by a vehicle record (plain data: no Jolt
// or physics-header types, so jc_runtime keeps its layering). `world_handle`
// is the attached physics world's vehicle handle, or kInvalidVehicleWorldHandle
// when the chassis body is not (re)attached yet (a restored save carries no
// world handle: the drive loop re-creates the Jolt vehicle on the next mount).
// position/rotation are the chassis center-of-mass pose (the JCPhysicsWorld
// readback layout); linear_velocity is m/s. The engine fields are the native
// RPM/clutch model checkpoint state (vehicle_engine.hpp).
inline constexpr std::uint32_t kInvalidVehicleWorldHandle = 0xFFFFFFFFu;
struct JCVehiclePhysicsState {
    bool active = false;
    std::uint32_t world_handle = kInvalidVehicleWorldHandle;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<float, 3> linear_velocity{};
    float engine_rpm = 0.0f;
    float clutch_slip_rpm = 0.0f;
    float clutch_transmitted_torque = 0.0f;
    std::int32_t current_gear = 0;
};

// W8.1 floating-body runtime state carried by a vehicle record (plain data:
// no Jolt or physics-header types, so jc_runtime keeps its layering). It is the
// checkpoint mirror of the pure floating-body authority
// (src/physics/buoyancy_integration.hpp): COM pose, linear/angular velocity,
// the decoded damping-tail value, the last same-step volume sum and a tick
// counter. `world_handle` is the attached sea-chassis body handle, or
// kInvalidVehicleWorldHandle when the Jolt body is not (re)attached yet (a
// restored save carries no world handle: the floating step re-creates the
// body on the next tick).
struct JCFloatingBodyRuntimeState {
    bool active = false;
    std::uint32_t world_handle = kInvalidVehicleWorldHandle;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    float damp_val = 0.0f;
    float sum_volume = 0.0f;
    std::uint64_t ticks = 0;
};

// One actor record (plan 6.4): the logical actor state the registry stores
// and hands out. No engine state — the integration seam for visuals/physics/
// animation is documented on jc_create_actor_record.
// `prototype_reference` is the `.ee` template reference verbatim as the VM
// emitted it ("" when the spawn point carries none); `.ee` -> `.epe`
// resolution belongs to the asset/archive layer (jc_resolve_epe_reference),
// not to this module.
struct ActorRecord {
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    ActorKind kind = ActorKind::agent;
    Generation generation = 0; // lifetime of the current record
    ActorStatus status = ActorStatus::live;
    std::string prototype_reference; // verbatim `.ee` reference, "" when absent
    std::uint64_t source_object =
        0; // MissionObject::root_index of the producer; 0 = external caller
    std::uint64_t spawned_tick = 0;    // tick of the current lifetime
    std::uint64_t tombstoned_tick = 0; // tick of the tombstone; 0 while live
    ActorTransform transform;          // spawn transform from the definition
    // W5.6 enable state: the actor's runtime visibility/activity flag driven by
    // the mission VM's enable_actor commands (actor show/hide, spawn destroy/
    // killed). Independent of `status`: a tombstone is a checkpoint-lifecycle
    // marker, this flag is a runtime state. A new lifetime starts enabled; the
    // flag is hashed at the tail of each record.
    bool enabled = true;
    // W6.3 damageable state (damageable.hpp): health/armour pools, the
    // invulnerability flag, the destroyed `.lod`/effect swap record and the
    // authored death tokens. A new lifetime starts at the native default
    // (100 health, no armour, alive); the spawn path or a caller configures it
    // from decoded prototype fields. Hashed at the tail of each record.
    JcDamageable damage;
    // W6.4 faction id from the agent prototype (0xe2704360; -1 = unknown, the
    // registry default). Additive tail field: the session seeds it from the
    // decoded prototype when a spawn is realized, and the AI's hostility
    // policy reads it. Hashed at the tail of each record after the
    // damageable.
    std::int32_t faction = -1;
    // W7.1 vehicle seat/mount table decoded from the vehicle prototype
    // (vehicle_seat.hpp: driver seat, gun mount, gun limits/rates, back seat
    // and the authored references). Empty for agents/objects and for
    // prototypes with no authored seat fields. Additive tail field, hashed
    // after the faction.
    JcVehicleSeatTable vehicle_seats;
    // W7.2 seat occupancy of this vehicle record: the occupied seat index
    // (-1 = none), the occupant identity (a registry spawn index, or
    // kInvalidSpawnIndex for the session player) and whether the occupant is
    // the player. The player's mount state itself lives in the game session;
    // these fields make the vehicle record report its occupancy. Additive
    // tail fields, hashed after the seat table.
    std::int32_t occupant_seat = -1;
    SpawnIndex occupant_spawn_index = kInvalidSpawnIndex;
    bool occupant_player = false;
    // W7.3 vehicle physics state (the chassis pose/velocity and the native
    // engine checkpoint state driven by the game session). Inactive for
    // agents/objects and for vehicles that never mounted. Additive tail
    // field, hashed after the occupant fields.
    JCVehiclePhysicsState vehicle_physics;
    // W8.1 floating-body state (the checkpoint mirror of the pure buoyancy
    // integration). Inactive for agents/objects and for vehicles that are not
    // floating bodies. Additive tail field, hashed after the vehicle physics.
    JCFloatingBodyRuntimeState floating_body;
};

// Actor-factory input (plan 6.4): everything one lifetime needs. The
// generation is NOT part of the definition — the registry owns the slot's
// generation counter and passes the requested lifetime to the factory.
struct ActorDefinition {
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    ActorKind kind = ActorKind::agent;
    std::string prototype_reference; // verbatim `.ee` reference, "" when absent
    std::uint64_t source_object = 0; // producing MissionObject root index; 0 = external caller
    std::uint64_t tick = 0;
    ActorTransform transform;
};

// Result of resolving an ActorHandle (plan 6.4/9.2).
enum class ActorLookupStatus : std::uint8_t {
    ok,            // live actor; handle.generation == record.generation
    stale,         // slot exists; handle.generation names an older (or unknown)
                   // lifetime — never the current entity (plan 6.4)
    tombstoned,    // slot exists and is tombstoned; handle names the
                   // tombstoned lifetime (plan 9.2)
    kind_mismatch, // slot exists; record.kind != handle.kind (identity conflict)
    never_existed, // no slot for handle.spawn_index
};

// Returns the stable lowercase name of a status ("ok", "stale",
// "tombstoned", "kind_mismatch", "never_existed"); any out-of-range value
// returns "unknown".
const char *jc_actor_lookup_status_name(ActorLookupStatus status) noexcept;

// Resolve outcome. `record` is set only for ok and tombstoned: a stale or
// mismatched resolve never carries the new/other entity's record, so a
// caller cannot accidentally target it (plan 6.4). `handle` echoes the
// queried handle verbatim.
struct ActorResolve {
    ActorLookupStatus status = ActorLookupStatus::never_existed;
    ActorHandle handle;
    std::optional<ActorRecord> record;
};

// Result of EntityRegistry::tombstone (plan 9.2).
enum class TombstoneOutcome : std::uint8_t {
    tombstoned,         // the slot was live and is now tombstoned
    already_tombstoned, // idempotent re-tombstone; nothing changed
};

// Returns the stable lowercase name of an outcome; any out-of-range value
// returns "unknown".
const char *jc_tombstone_outcome_name(TombstoneOutcome outcome) noexcept;

// Result of EntityRegistry::set_enabled (W5.6): whether the slot's enable
// state changed, or the idempotent repeat.
enum class ActorEnableOutcome : std::uint8_t {
    enabled,          // was disabled; now enabled
    disabled,         // was enabled; now disabled
    already_enabled,  // idempotent repeat; nothing changed
    already_disabled, // idempotent repeat; nothing changed
};

// Returns the stable lowercase name of an outcome ("enabled", "disabled",
// "already_enabled", "already_disabled"); any out-of-range value returns
// "unknown".
const char *jc_actor_enable_outcome_name(ActorEnableOutcome outcome) noexcept;

// Per-slot action of EntityRegistry::reconcile_checkpoint (plan 9.2).
enum class CheckpointReconcileAction : std::uint8_t {
    untouched,          // live slot present in the snapshot
    tombstoned,         // absent slot, newly tombstoned
    already_tombstoned, // absent slot, already tombstoned (idempotent)
};

// Returns the stable lowercase name of an action; any out-of-range value
// returns "unknown".
const char *jc_checkpoint_reconcile_action_name(CheckpointReconcileAction action) noexcept;

// One row of a reconcile_checkpoint report: the slot's spawn index and what
// the reconciliation did to it.
struct CheckpointReconcileEntry {
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    CheckpointReconcileAction action = CheckpointReconcileAction::untouched;
};

// One spawn-path command (plan 6.4): a spawn WorldCommand exactly as the VM
// emitted it (subject = `.ee` template reference verbatim, source_object =
// producing MissionObject root index, tick = emission tick), plus the stable
// spawn index the world layer assigned to it. The assignment policy (spawn-
// point root index, world allocator, decoded spawn table) belongs to the
// world layer; the registry never invents or renumbers a spawn index (plan
// 6.3). `transform` comes from the spawn definition when authored — a
// WorldCommand carries no transform.
struct SpawnCommand {
    WorldCommand command;
    SpawnIndex spawn_index = kInvalidSpawnIndex;
    ActorTransform transform;
};

// The entity registry (plan 6.4): stable spawn index -> actor record, with
// generation-tagged lifetimes, tombstones and the spawn-WorldCommand seam.
// Fallible operations return JCResult (invalid_argument for malformed
// inputs, out_of_range for slot-state conflicts and capacity); total
// operations (lookup, resolve, reconcile_checkpoint, queries) never fail.
class EntityRegistry {
public:
    // --- spawn-command seam (plan 6.4/6.3) -----------------------------------

    // Consumes one spawn command. The command kind must be spawn_agent,
    // spawn_vehicle or spawn_object (mapped 1:1 onto ActorKind); anything
    // else is rejected. Then:
    //  - no slot for spawn_index: registers a new record (generation 0);
    //  - live slot with the same kind: respawns it — bumps the generation,
    //    replaces the lifetime fields (reference, source, tick, transform),
    //    clears any tombstone. One record per slot, never a duplicate (plan
    //    6.4 slot reuse);
    //  - tombstoned slot with the same kind: reuses the slot — bumps the
    //    generation, status live;
    //  - slot with a different kind: rejected — a spawn index is stable
    //    identity (plan 6.3) and is never repurposed.
    // Errors: invalid_argument (non-spawn kind, kInvalidSpawnIndex, kind
    // conflict, generation exhausted); out_of_range (registry at
    // kMaxRegistryActors). Returns the new ActorHandle {kind, spawn_index,
    // generation}.
    JCResult<ActorHandle> apply_spawn_command(const SpawnCommand &command);

    // --- registration ---------------------------------------------------------

    // Registers a NEW actor for a spawn index (first lifetime, generation 0).
    // Errors: invalid_argument (kInvalidSpawnIndex, generation exhausted —
    // unreachable on a fresh slot, kept for the shared record path);
    // out_of_range (slot already exists — use respawn_actor to reuse a slot,
    // or the registry is at kMaxRegistryActors). Returns the new handle.
    JCResult<ActorHandle> register_actor(const ActorDefinition &definition);

    // Respawns an EXISTING slot (live or tombstoned): bumps the generation,
    // replaces the lifetime fields, status live. The definition's kind must
    // match the slot's kind (a spawn index is stable identity, plan 6.3) and
    // its spawn index must match the slot's. Errors: invalid_argument (kind
    // or spawn-index mismatch, generation exhausted); out_of_range (no slot —
    // use register_actor for a new slot). Returns the new handle.
    JCResult<ActorHandle> respawn_actor(const ActorDefinition &definition);

    // Tombstones one slot (plan 9.2): the slot keeps its record and its
    // generation, status becomes tombstoned and `tick` is stamped. Idempotent:
    // re-tombstoning a tombstoned slot changes nothing (already_tombstoned).
    // Errors: out_of_range when the spawn index was never registered — a
    // tombstone only exists for something that did exist, so "never existed"
    // stays a distinct answer for unknown indices.
    JCResult<TombstoneOutcome> tombstone(SpawnIndex spawn_index, std::uint64_t tick);

    // W5.6 enable state (the mission VM's enable_actor commands): sets one
    // slot's runtime enable flag. Independent of `status` (a tombstoned slot
    // keeps its tombstone; the flag is runtime state, not lifetime identity).
    // Idempotent: repeating the current state reports already_enabled /
    // already_disabled and changes nothing. Errors: out_of_range when the
    // spawn index was never registered. Otherwise total.
    JCResult<ActorEnableOutcome> set_enabled(SpawnIndex spawn_index, bool enabled);

    // W6.3 damageable state: replaces one slot's damageable (health/armour,
    // invulnerability, the destroyed-swap record and death tokens). Works on
    // live and tombstoned slots (a checkpoint restore may reconfigure a
    // tombstoned one); the caller owns the damage rules (jc_apply_damage).
    // Errors: out_of_range (unknown spawn index) or invalid_argument
    // (non-finite health values; nothing changes). Outputs: the updated
    // record.
    JCResult<ActorRecord> set_actor_damageable(SpawnIndex spawn_index, const JcDamageable &damage);

    // W6.4 faction: writes one slot's faction id (the decoded agent prototype
    // value 0xe2704360; -1 clears it to unknown). Works on live and
    // tombstoned slots like set_actor_damageable. Errors: out_of_range
    // (unknown spawn index). Outputs: the updated record.
    JCResult<ActorRecord> set_actor_faction(SpawnIndex spawn_index, std::int32_t faction);

    // W5.6 vehicle teleport: writes one teleport translation into a registered
    // slot's spawn transform (values 9..11). The orientation (values 0..8) is
    // preserved and the authored flag becomes true: the position is authored
    // by the command, the orientation is not invented. Errors:
    // invalid_argument (a non-finite component; nothing changes) or
    // out_of_range (unknown spawn index). Outputs: the updated record.
    JCResult<ActorRecord> set_actor_position(SpawnIndex spawn_index, float x, float y, float z);

    // W7.1 vehicle seats: replaces one slot's decoded seat/mount table (the
    // spawn path writes it when a vehicle prototype is realized). Works on
    // live and tombstoned slots like the other record setters. Errors:
    // out_of_range (unknown spawn index). Outputs: the updated record.
    JCResult<ActorRecord> set_actor_vehicle_seats(SpawnIndex spawn_index,
                                                  const JcVehicleSeatTable &seats);

    // W7.2 seat occupancy: marks one seat of one vehicle record occupied by
    // `occupant` (kInvalidSpawnIndex + player=true for the session player).
    // `seat` must index the record's seat table. Errors: out_of_range
    // (unknown spawn index or seat out of range). Outputs: the updated
    // record.
    JCResult<ActorRecord> set_vehicle_occupant(SpawnIndex spawn_index, std::int32_t seat,
                                               SpawnIndex occupant, bool player);

    // W7.2 seat occupancy: clears the record's occupant fields (idempotent).
    // Errors: out_of_range (unknown spawn index). Outputs: the updated
    // record.
    JCResult<ActorRecord> clear_vehicle_occupant(SpawnIndex spawn_index);

    // W7.3 vehicle physics state: replaces the record's chassis pose/velocity
    // and native engine checkpoint fields (the drive loop writes them after
    // every physics step; a restore seeds them from a save record). Errors:
    // out_of_range (unknown spawn index); invalid_argument (the record is not
    // a vehicle, or a float is non-finite) with nothing mutated. Outputs: the
    // updated record.
    JCResult<ActorRecord> set_vehicle_physics_state(SpawnIndex spawn_index,
                                                    const JCVehiclePhysicsState &state);

    // W8.1: replaces one vehicle's floating-body state. Same contract as
    // set_vehicle_physics_state: the slot must exist and be a vehicle, and
    // every float must be finite (never coerced). The world handle may be
    // kInvalidVehicleWorldHandle (no Jolt body attached).
    JCResult<ActorRecord> set_floating_body_state(SpawnIndex spawn_index,
                                                  const JCFloatingBodyRuntimeState &state);

    // Checkpoint-restore reconciliation (plan 9.2): `snapshot_indices` is the
    // set of spawn indices the restored checkpoint carries. Every registered
    // slot whose index is NOT in the snapshot is tombstoned at `tick`; slots
    // in the snapshot are untouched; snapshot indices that were never
    // registered are ignored (never fabricated). Input order is irrelevant —
    // the snapshot is canonicalized (sorted, deduplicated) and the walk runs
    // in ascending spawn-index order, so the outcome and the returned entries
    // are deterministic. Entries: one per registered slot, ascending. Total
    // (never fails).
    std::vector<CheckpointReconcileEntry>
    reconcile_checkpoint(const std::vector<SpawnIndex> &snapshot_indices, std::uint64_t tick);

    // --- queries ---------------------------------------------------------------

    // Lookup by stable spawn index: the slot's record (live or tombstoned),
    // or nullopt when no slot exists. Does NOT validate kind/generation —
    // use resolve() for handle checks.
    std::optional<ActorRecord> lookup(SpawnIndex spawn_index) const;

    // Resolves an ActorHandle: validates slot existence, kind and generation
    // (see ActorLookupStatus). Never fails; a stale or mismatched resolve
    // carries no record, so it can never silently target another entity.
    ActorResolve resolve(const ActorHandle &handle) const;

    // Number of registered slots (live and tombstoned).
    std::size_t size() const noexcept { return records_.size(); }

    // True when no slot is registered.
    bool empty() const noexcept { return records_.empty(); }

    // All slots in ascending spawn-index order (std::map: canonical order,
    // no hash-iteration-order dependence).
    const std::map<SpawnIndex, ActorRecord> &records() const noexcept { return records_; }

    // --- determinism (plan 9.3) ------------------------------------------------

    // Canonical 64-bit FNV-1a hash over the whole registry in fixed field
    // order: slot count, then each slot in ascending spawn-index order —
    // index, kind, generation, status, prototype reference (length-prefixed,
    // never truncated), source object, spawned/tombstoned ticks, transform
    // (authored flag + 12 floats by IEEE-754 bit pattern), the W5.6 enable
    // flag and the W6.3 damageable (its canonical hash folded as one u64).
    // Two identical spawn/checkpoint sequences produce identical
    // hashes, in any insertion order; no hash-container iteration order feeds
    // it. W5.6 appended the enable flag at the tail of each record, and W6.3
    // appended the damageable hash after it, so every registry hash changed
    // (a legitimate state extension: the fields are always hashed); the
    // determinism tests compare hashes relative to each other, not to pinned
    // literals. W6.4 appends the faction id after the damageable; W7.1/W7.2
    // append the vehicle seat table hash, the occupant seat, the occupant
    // spawn index and the occupant-player flag after the faction.
    std::uint64_t state_hash() const noexcept;

private:
    // Shared record paths: insert_new builds a fresh slot (generation 0)
    // after the capacity check; bump_existing replaces an existing slot's
    // lifetime at generation+1 after the kind/spawn-index/generation checks.
    // Both delegate record production to jc_create_actor_record.
    JCResult<ActorHandle> insert_new(const ActorDefinition &definition);
    JCResult<ActorHandle> bump_existing(ActorRecord &record, const ActorDefinition &definition);

    std::map<SpawnIndex, ActorRecord> records_;
};

} // namespace just_godot
