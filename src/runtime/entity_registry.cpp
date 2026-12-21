#include "runtime/entity_registry.hpp"

#include "runtime/actor_factory.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace just_godot {

// Entity registry and actor-factory implementation (docs/implementation-plan.md
// 6.4, 6.3 and 9.2). Pure C++: no Godot, no Jolt, no wall clock, no hidden
// globals. Provenance: native reimplementation (see entity_registry.hpp).

// --- error helper --------------------------------------------------------------

// Builds a registry error with the stable source label. Offsets are always 0:
// the registry decodes no byte payloads (docs/implementation-plan.md 4.4).
JCError make_registry_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "entity_registry";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// --- canonical hash helpers (FNV-1a, plan 9.3) ---------------------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_bool(std::uint64_t &hash, bool value) noexcept {
    mix_byte(hash, value ? 1 : 0);
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// Floats hash by IEEE-754 bit pattern (platform-independent on the supported
// targets; plan 9.3 forbids wall-clock/pointer/iteration-order dependence,
// not value hashing).
void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

// --- stable names ---------------------------------------------------------------

const char *jc_actor_kind_name(ActorKind kind) noexcept {
    switch (kind) {
    case ActorKind::agent:
        return "agent";
    case ActorKind::vehicle:
        return "vehicle";
    case ActorKind::object:
        return "object";
    }
    return "unknown";
}

const char *jc_actor_status_name(ActorStatus status) noexcept {
    switch (status) {
    case ActorStatus::live:
        return "live";
    case ActorStatus::tombstoned:
        return "tombstoned";
    }
    return "unknown";
}

const char *jc_actor_lookup_status_name(ActorLookupStatus status) noexcept {
    switch (status) {
    case ActorLookupStatus::ok:
        return "ok";
    case ActorLookupStatus::stale:
        return "stale";
    case ActorLookupStatus::tombstoned:
        return "tombstoned";
    case ActorLookupStatus::kind_mismatch:
        return "kind_mismatch";
    case ActorLookupStatus::never_existed:
        return "never_existed";
    }
    return "unknown";
}

const char *jc_tombstone_outcome_name(TombstoneOutcome outcome) noexcept {
    switch (outcome) {
    case TombstoneOutcome::tombstoned:
        return "tombstoned";
    case TombstoneOutcome::already_tombstoned:
        return "already_tombstoned";
    }
    return "unknown";
}

const char *jc_actor_enable_outcome_name(ActorEnableOutcome outcome) noexcept {
    switch (outcome) {
    case ActorEnableOutcome::enabled:
        return "enabled";
    case ActorEnableOutcome::disabled:
        return "disabled";
    case ActorEnableOutcome::already_enabled:
        return "already_enabled";
    case ActorEnableOutcome::already_disabled:
        return "already_disabled";
    }
    return "unknown";
}

const char *jc_checkpoint_reconcile_action_name(CheckpointReconcileAction action) noexcept {
    switch (action) {
    case CheckpointReconcileAction::untouched:
        return "untouched";
    case CheckpointReconcileAction::tombstoned:
        return "tombstoned";
    case CheckpointReconcileAction::already_tombstoned:
        return "already_tombstoned";
    }
    return "unknown";
}

// --- transform helpers ----------------------------------------------------------

float jc_actor_transform_yaw(const ActorTransform &transform) noexcept {
    const float x = transform.values[0];
    const float z = transform.values[2];
    if (std::abs(x) < 1e-20f && std::abs(z) < 1e-20f) {
        return 0.0f;
    }
    return std::atan2(x, z);
}

// --- spawn-command mapping (plan 6.4/6.3) ---------------------------------------

// Maps a spawn WorldCommandKind onto an ActorKind (spawn_agent -> agent,
// spawn_vehicle -> vehicle, spawn_object -> object); nullopt for any other
// kind. The mapping is explicit and total — never inferred from anything
// else.
std::optional<ActorKind> actor_kind_from_command(WorldCommandKind kind) noexcept {
    switch (kind) {
    case WorldCommandKind::spawn_agent:
        return ActorKind::agent;
    case WorldCommandKind::spawn_vehicle:
        return ActorKind::vehicle;
    case WorldCommandKind::spawn_object:
        return ActorKind::object;
    default:
        return std::nullopt;
    }
}

// Builds the factory definition for one spawn command: the command's subject
// becomes the prototype reference verbatim, its source object and tick carry
// over, and the world-layer transform rides along (WorldCommand carries no
// transform of its own).
ActorDefinition definition_from_command(const SpawnCommand &command, ActorKind kind) {
    ActorDefinition definition;
    definition.spawn_index = command.spawn_index;
    definition.kind = kind;
    definition.prototype_reference = command.command.subject;
    definition.source_object = command.command.source_object;
    definition.tick = command.command.tick;
    definition.transform = command.transform;
    return definition;
}

// --- EntityRegistry ----------------------------------------------------------------

JCResult<ActorHandle> EntityRegistry::apply_spawn_command(const SpawnCommand &command) {
    const std::optional<ActorKind> mapped_kind = actor_kind_from_command(command.command.kind);
    if (!mapped_kind.has_value()) {
        return JCResult<ActorHandle>::err(make_registry_error(
            JCErrorCode::invalid_argument, std::string("command kind ") +
                                               jc_world_command_kind_name(command.command.kind) +
                                               " is not a spawn command"));
    }
    if (command.spawn_index == kInvalidSpawnIndex) {
        return JCResult<ActorHandle>::err(
            make_registry_error(JCErrorCode::invalid_argument, "spawn index is invalid"));
    }
    const auto slot = records_.find(command.spawn_index);
    if (slot == records_.end()) {
        // New slot: register at generation 0 (capacity checked inside).
        return insert_new(definition_from_command(command, *mapped_kind));
    }
    if (slot->second.kind != *mapped_kind) {
        // A spawn index is stable identity (plan 6.3): it is never repurposed
        // for a different kind.
        return JCResult<ActorHandle>::err(make_registry_error(
            JCErrorCode::invalid_argument, std::string("spawn index is already registered as ") +
                                               jc_actor_kind_name(slot->second.kind) +
                                               "; a spawn index is never repurposed"));
    }
    // Existing slot (live or tombstoned): reuse it — one record per slot,
    // generation bumped (plan 6.4 slot reuse). Kind/spawn-index/generation
    // checks live inside bump_existing.
    return bump_existing(slot->second, definition_from_command(command, *mapped_kind));
}

JCResult<ActorHandle> EntityRegistry::register_actor(const ActorDefinition &definition) {
    if (records_.find(definition.spawn_index) != records_.end()) {
        return JCResult<ActorHandle>::err(make_registry_error(
            JCErrorCode::out_of_range,
            "spawn index is already registered; use respawn_actor to reuse the slot"));
    }
    return insert_new(definition);
}

JCResult<ActorHandle> EntityRegistry::respawn_actor(const ActorDefinition &definition) {
    const auto slot = records_.find(definition.spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorHandle>::err(make_registry_error(
            JCErrorCode::out_of_range,
            "spawn index is not registered; use register_actor for a new slot"));
    }
    return bump_existing(slot->second, definition);
}

JCResult<TombstoneOutcome> EntityRegistry::tombstone(SpawnIndex spawn_index, std::uint64_t tick) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        // A tombstone only exists for something that did exist: unknown
        // indices stay "never existed" (plan 9.2).
        return JCResult<TombstoneOutcome>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; nothing to tombstone"));
    }
    if (slot->second.status == ActorStatus::tombstoned) {
        // Idempotent re-tombstone: nothing changes (plan 9.2 determinism).
        return JCResult<TombstoneOutcome>::ok(TombstoneOutcome::already_tombstoned);
    }
    slot->second.status = ActorStatus::tombstoned;
    slot->second.tombstoned_tick = tick;
    return JCResult<TombstoneOutcome>::ok(TombstoneOutcome::tombstoned);
}

JCResult<ActorEnableOutcome> EntityRegistry::set_enabled(SpawnIndex spawn_index, bool enabled) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorEnableOutcome>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no enable state"));
    }
    ActorRecord &record = slot->second;
    if (record.enabled == enabled) {
        return JCResult<ActorEnableOutcome>::ok(enabled ? ActorEnableOutcome::already_enabled
                                                        : ActorEnableOutcome::already_disabled);
    }
    record.enabled = enabled;
    return JCResult<ActorEnableOutcome>::ok(enabled ? ActorEnableOutcome::enabled
                                                    : ActorEnableOutcome::disabled);
}

JCResult<ActorRecord> EntityRegistry::set_actor_position(SpawnIndex spawn_index, float x, float y,
                                                         float z) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::invalid_argument, "teleport position component is non-finite"));
    }
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no actor to move"));
    }
    ActorRecord &record = slot->second;
    // Translation only: the orientation values stay as spawned, and the
    // authored flag records that the position now comes from a command.
    record.transform.values[9] = x;
    record.transform.values[10] = y;
    record.transform.values[11] = z;
    record.transform.authored = true;
    return JCResult<ActorRecord>::ok(record);
}

JCResult<ActorRecord> EntityRegistry::set_actor_damageable(SpawnIndex spawn_index,
                                                           const JcDamageable &damage) {
    const JcHealth &health = damage.health;
    if (!std::isfinite(health.current) || !std::isfinite(health.max) ||
        !std::isfinite(health.armour) || !std::isfinite(health.max_armour) ||
        health.current < 0.0f || health.max < 0.0f || health.armour < 0.0f ||
        health.max_armour < 0.0f) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::invalid_argument, "damageable health values are non-finite or negative"));
    }
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no damageable"));
    }
    slot->second.damage = damage;
    return JCResult<ActorRecord>::ok(slot->second);
}

JCResult<ActorRecord> EntityRegistry::set_actor_faction(SpawnIndex spawn_index,
                                                        std::int32_t faction) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no faction"));
    }
    slot->second.faction = faction;
    return JCResult<ActorRecord>::ok(slot->second);
}

JCResult<ActorRecord> EntityRegistry::set_actor_vehicle_seats(SpawnIndex spawn_index,
                                                              const JcVehicleSeatTable &seats) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no vehicle seats"));
    }
    slot->second.vehicle_seats = seats;
    return JCResult<ActorRecord>::ok(slot->second);
}

JCResult<ActorRecord> EntityRegistry::set_vehicle_occupant(SpawnIndex spawn_index,
                                                           std::int32_t seat, SpawnIndex occupant,
                                                           bool player) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no occupant"));
    }
    if (seat < 0 || static_cast<std::size_t>(seat) >= slot->second.vehicle_seats.size()) {
        return JCResult<ActorRecord>::err(
            make_registry_error(JCErrorCode::out_of_range, "seat index outside the seat table"));
    }
    slot->second.occupant_seat = seat;
    slot->second.occupant_spawn_index = occupant;
    slot->second.occupant_player = player;
    return JCResult<ActorRecord>::ok(slot->second);
}

JCResult<ActorRecord> EntityRegistry::clear_vehicle_occupant(SpawnIndex spawn_index) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no occupant"));
    }
    slot->second.occupant_seat = -1;
    slot->second.occupant_spawn_index = kInvalidSpawnIndex;
    slot->second.occupant_player = false;
    return JCResult<ActorRecord>::ok(slot->second);
}

JCResult<ActorRecord>
EntityRegistry::set_vehicle_physics_state(SpawnIndex spawn_index,
                                          const JCVehiclePhysicsState &state) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no vehicle physics"));
    }
    if (slot->second.kind != ActorKind::vehicle) {
        return JCResult<ActorRecord>::err(
            make_registry_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    const auto finite3 = [](const std::array<float, 3> &values) {
        return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]);
    };
    const auto finite4 = [](const std::array<float, 4> &values) {
        return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]) &&
               std::isfinite(values[3]);
    };
    if (!finite3(state.position) || !finite4(state.rotation) || !finite3(state.linear_velocity) ||
        !std::isfinite(state.engine_rpm) || !std::isfinite(state.clutch_slip_rpm) ||
        !std::isfinite(state.clutch_transmitted_torque)) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::invalid_argument, "vehicle physics state is not finite"));
    }
    slot->second.vehicle_physics = state;
    return JCResult<ActorRecord>::ok(slot->second);
}

JCResult<ActorRecord>
EntityRegistry::set_floating_body_state(SpawnIndex spawn_index,
                                        const JCFloatingBodyRuntimeState &state) {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return JCResult<ActorRecord>::err(make_registry_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no floating body"));
    }
    if (slot->second.kind != ActorKind::vehicle) {
        return JCResult<ActorRecord>::err(
            make_registry_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    const auto finite3 = [](const std::array<float, 3> &values) {
        return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]);
    };
    const auto finite4 = [](const std::array<float, 4> &values) {
        return std::isfinite(values[0]) && std::isfinite(values[1]) && std::isfinite(values[2]) &&
               std::isfinite(values[3]);
    };
    if (!finite3(state.position) || !finite4(state.rotation) || !finite3(state.linear_velocity) ||
        !finite3(state.angular_velocity) || !std::isfinite(state.damp_val) ||
        !std::isfinite(state.sum_volume)) {
        return JCResult<ActorRecord>::err(make_registry_error(JCErrorCode::invalid_argument,
                                                              "floating body state is not finite"));
    }
    slot->second.floating_body = state;
    return JCResult<ActorRecord>::ok(slot->second);
}

std::vector<CheckpointReconcileEntry>
EntityRegistry::reconcile_checkpoint(const std::vector<SpawnIndex> &snapshot_indices,
                                     std::uint64_t tick) {
    // Canonicalize the snapshot first: sorted, deduplicated. The outcome and
    // the report then depend only on the SET, never the input order (plan 9.3).
    std::vector<SpawnIndex> sorted = snapshot_indices;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

    // Walk the ordered slot map in ascending spawn-index order: one report
    // row per registered slot. Slots present in the snapshot are untouched;
    // absent slots are tombstoned (or left as already-tombstoned); snapshot
    // indices that were never registered are ignored (never fabricated).
    std::vector<CheckpointReconcileEntry> entries;
    entries.reserve(records_.size());
    for (auto &slot : records_) {
        CheckpointReconcileEntry entry;
        entry.spawn_index = slot.first;
        if (std::binary_search(sorted.begin(), sorted.end(), slot.first)) {
            entry.action = CheckpointReconcileAction::untouched;
        } else if (slot.second.status == ActorStatus::tombstoned) {
            entry.action = CheckpointReconcileAction::already_tombstoned;
        } else {
            // The slot exists by construction, so this is exactly the
            // tombstone() path (which can only fail for unknown indices).
            slot.second.status = ActorStatus::tombstoned;
            slot.second.tombstoned_tick = tick;
            entry.action = CheckpointReconcileAction::tombstoned;
        }
        entries.push_back(entry);
    }
    return entries;
}

std::optional<ActorRecord> EntityRegistry::lookup(SpawnIndex spawn_index) const {
    const auto slot = records_.find(spawn_index);
    if (slot == records_.end()) {
        return std::nullopt;
    }
    return slot->second;
}

ActorResolve EntityRegistry::resolve(const ActorHandle &handle) const {
    ActorResolve result;
    result.handle = handle;
    const auto slot = records_.find(handle.spawn_index);
    if (slot == records_.end()) {
        result.status = ActorLookupStatus::never_existed;
        return result;
    }
    if (slot->second.kind != handle.kind) {
        // Identity conflict: the slot exists but is a different kind. Never
        // report the other entity as the handle's target.
        result.status = ActorLookupStatus::kind_mismatch;
        return result;
    }
    if (slot->second.generation != handle.generation) {
        // Stale reference (plan 6.4): the handle names an older — or an
        // unknown/future — lifetime. It must never resolve to the current
        // entity, so no record is carried.
        result.status = ActorLookupStatus::stale;
        return result;
    }
    if (slot->second.status == ActorStatus::tombstoned) {
        // The handle names the tombstoned lifetime itself: the record is the
        // handle's own (dead) entity, so carrying it is safe (plan 9.2).
        result.status = ActorLookupStatus::tombstoned;
        result.record = slot->second;
        return result;
    }
    result.status = ActorLookupStatus::ok;
    result.record = slot->second;
    return result;
}

std::uint64_t EntityRegistry::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, records_.size());
    // Ascending spawn-index order (std::map): canonical, no hash-iteration-
    // order dependence, insertion order irrelevant (plan 9.3).
    for (const auto &[index, record] : records_) {
        mix_u64(hash, index);
        mix_u32(hash, static_cast<std::uint32_t>(record.kind));
        mix_u64(hash, record.generation);
        mix_u32(hash, static_cast<std::uint32_t>(record.status));
        mix_text(hash, record.prototype_reference);
        mix_u64(hash, record.source_object);
        mix_u64(hash, record.spawned_tick);
        mix_u64(hash, record.tombstoned_tick);
        mix_bool(hash, record.transform.authored);
        for (const float value : record.transform.values) {
            mix_f32(hash, value);
        }
        // W5.6 enable state (tail of the record; always hashed).
        mix_bool(hash, record.enabled);
        // W6.3 damageable state (tail of the record; always hashed): the
        // damageable's own canonical hash folded as one u64 field (fixed
        // order, no container iteration).
        mix_u64(hash, jc_damageable_hash(record.damage));
        // W6.4 faction (tail of the record; always hashed after the
        // damageable). Signed id fed as its two's-complement u32.
        mix_u32(hash, static_cast<std::uint32_t>(record.faction));
        // W7.1/W7.2 vehicle seats and occupancy (tail of the record; always
        // hashed after the faction): the seat table's own canonical hash
        // folded as one u64, then the occupant seat (two's-complement i32),
        // the occupant spawn index and the occupant-player flag.
        mix_u64(hash, record.vehicle_seats.state_hash());
        mix_u32(hash, static_cast<std::uint32_t>(record.occupant_seat));
        mix_u64(hash, record.occupant_spawn_index);
        mix_bool(hash, record.occupant_player);
        // W7.3 vehicle physics state (tail; always hashed after the
        // occupancy): active flag, world handle, pose, velocity, engine state.
        mix_bool(hash, record.vehicle_physics.active);
        mix_u32(hash, record.vehicle_physics.world_handle);
        for (const float value : record.vehicle_physics.position) {
            mix_f32(hash, value);
        }
        for (const float value : record.vehicle_physics.rotation) {
            mix_f32(hash, value);
        }
        for (const float value : record.vehicle_physics.linear_velocity) {
            mix_f32(hash, value);
        }
        mix_f32(hash, record.vehicle_physics.engine_rpm);
        mix_f32(hash, record.vehicle_physics.clutch_slip_rpm);
        mix_f32(hash, record.vehicle_physics.clutch_transmitted_torque);
        mix_u32(hash, static_cast<std::uint32_t>(record.vehicle_physics.current_gear));
        // W8.1 floating-body state (tail; always hashed after the vehicle
        // physics): active flag, world handle, pose, velocities, damping and
        // the last volume sum.
        mix_bool(hash, record.floating_body.active);
        mix_u32(hash, record.floating_body.world_handle);
        for (const float value : record.floating_body.position) {
            mix_f32(hash, value);
        }
        for (const float value : record.floating_body.rotation) {
            mix_f32(hash, value);
        }
        for (const float value : record.floating_body.linear_velocity) {
            mix_f32(hash, value);
        }
        for (const float value : record.floating_body.angular_velocity) {
            mix_f32(hash, value);
        }
        mix_f32(hash, record.floating_body.damp_val);
        mix_f32(hash, record.floating_body.sum_volume);
        mix_u64(hash, record.floating_body.ticks);
    }
    return hash;
}

JCResult<ActorHandle> EntityRegistry::insert_new(const ActorDefinition &definition) {
    if (definition.spawn_index == kInvalidSpawnIndex) {
        return JCResult<ActorHandle>::err(
            make_registry_error(JCErrorCode::invalid_argument, "spawn index is invalid"));
    }
    // Bounds before allocation (docs/implementation-plan.md 13.3): the cap is
    // checked before the factory call and the insert.
    if (records_.size() >= kMaxRegistryActors) {
        return JCResult<ActorHandle>::err(
            make_registry_error(JCErrorCode::out_of_range, "registry capacity exceeded"));
    }
    JCResult<ActorRecord> created = jc_create_actor_record(definition, 0);
    if (!created.has_value()) {
        return JCResult<ActorHandle>::err(std::move(created.error()));
    }
    records_.emplace(definition.spawn_index, std::move(created.value()));
    ActorHandle handle{definition.kind, definition.spawn_index, 0};
    return JCResult<ActorHandle>::ok(handle);
}

JCResult<ActorHandle> EntityRegistry::bump_existing(ActorRecord &record,
                                                    const ActorDefinition &definition) {
    if (definition.spawn_index != record.spawn_index) {
        return JCResult<ActorHandle>::err(make_registry_error(
            JCErrorCode::invalid_argument, "definition spawn index does not match the slot"));
    }
    if (record.kind != definition.kind) {
        return JCResult<ActorHandle>::err(make_registry_error(
            JCErrorCode::invalid_argument, std::string("slot is registered as ") +
                                               jc_actor_kind_name(record.kind) +
                                               "; a spawn index is never repurposed"));
    }
    if (record.generation >= kMaxGeneration) {
        // The counter cannot advance again without wrapping into the invalid
        // generation; fail closed (plan 6.4 generation tagging).
        return JCResult<ActorHandle>::err(
            make_registry_error(JCErrorCode::invalid_argument, "generation counter exhausted"));
    }
    JCResult<ActorRecord> created = jc_create_actor_record(definition, record.generation + 1);
    if (!created.has_value()) {
        return JCResult<ActorHandle>::err(std::move(created.error()));
    }
    // Replaces the lifetime fields wholesale: the old lifetime's reference,
    // source, tick and transform are gone; status returns to live.
    record = std::move(created.value());
    ActorHandle handle{record.kind, record.spawn_index, record.generation};
    return JCResult<ActorHandle>::ok(handle);
}

} // namespace just_godot
