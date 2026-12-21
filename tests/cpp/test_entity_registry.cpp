// Entity registry + actor factory tests (docs/implementation-plan.md 6.4,
// 6.3 and 9.2). All synthetic: in-memory spawn definitions and WorldCommands,
// no corpus, no Godot, no Jolt, no wall clock, no randomness.
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (see src/runtime/entity_registry.hpp), not original-engine
// parity. Determinism gates: identical spawn/checkpoint sequences hash
// identically; perturbations change the hash.

#include "runtime/actor_factory.hpp"
#include "runtime/entity_registry.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// --- synthetic builders (in-memory; no Raw Property bytes) -------------------

ActorDefinition make_definition(SpawnIndex spawn_index, ActorKind kind,
                                std::string_view reference = {}, std::uint64_t source = 0,
                                std::uint64_t tick = 0) {
    ActorDefinition definition;
    definition.spawn_index = spawn_index;
    definition.kind = kind;
    definition.prototype_reference = std::string(reference);
    definition.source_object = source;
    definition.tick = tick;
    return definition;
}

SpawnCommand make_spawn_command(WorldCommandKind kind, SpawnIndex spawn_index,
                                std::string_view subject = {}, std::uint64_t source = 0,
                                std::uint64_t tick = 0) {
    SpawnCommand command;
    command.command.kind = kind;
    command.command.subject = std::string(subject);
    command.command.source_object = source;
    command.command.tick = tick;
    command.spawn_index = spawn_index;
    return command;
}

ActorTransform make_transform() {
    ActorTransform transform;
    for (std::size_t index = 0; index < transform.values.size(); ++index) {
        transform.values[index] = static_cast<float>(index);
    }
    transform.authored = true;
    return transform;
}

// --- deterministic scripted sequence (determinism gate) ----------------------

// One scripted spawn/checkpoint sequence: spawn three actors (one respawned),
// tombstone one, reconcile a checkpoint snapshot. `perturb` shifts one tick
// so a perturbed run must hash differently. Returns the canonical hash.
std::uint64_t run_scripted_sequence(std::uint64_t perturb) {
    EntityRegistry registry;
    const std::uint64_t shift = perturb;

    SpawnCommand first =
        make_spawn_command(WorldCommandKind::spawn_agent, 2, "hero.ee", 11, 100 + shift);
    SpawnCommand second = make_spawn_command(WorldCommandKind::spawn_vehicle, 5, "car.ee", 22, 200);
    SpawnCommand third =
        make_spawn_command(WorldCommandKind::spawn_object, 9, "crate.ee", 33, 300 + shift);
    SpawnCommand respawn =
        make_spawn_command(WorldCommandKind::spawn_agent, 2, "hero_v2.ee", 11, 400 + shift);
    REQUIRE(registry.apply_spawn_command(first).has_value());
    REQUIRE(registry.apply_spawn_command(second).has_value());
    REQUIRE(registry.apply_spawn_command(third).has_value());
    REQUIRE(registry.apply_spawn_command(respawn).has_value());

    const JCResult<TombstoneOutcome> tombstoned = registry.tombstone(5, 500 + shift);
    REQUIRE(tombstoned.has_value());
    REQUIRE(tombstoned.value() == TombstoneOutcome::tombstoned);

    // Checkpoint restore: only spawn index 2 survives the snapshot.
    const std::vector<SpawnIndex> snapshot = {2};
    registry.reconcile_checkpoint(snapshot, 600 + shift);

    // A later legitimate spawn cue reuses the tombstoned slot.
    SpawnCommand reuse =
        make_spawn_command(WorldCommandKind::spawn_vehicle, 5, "car_v2.ee", 22, 700 + shift);
    REQUIRE(registry.apply_spawn_command(reuse).has_value());

    return registry.state_hash();
}

} // namespace

TEST_CASE("actor kind and status names are stable", "[runtime][entity_registry]") {
    CHECK(std::string_view(jc_actor_kind_name(ActorKind::agent)) == "agent");
    CHECK(std::string_view(jc_actor_kind_name(ActorKind::vehicle)) == "vehicle");
    CHECK(std::string_view(jc_actor_kind_name(ActorKind::object)) == "object");
    CHECK(std::string_view(jc_actor_kind_name(static_cast<ActorKind>(99))) == "unknown");

    CHECK(std::string_view(jc_actor_status_name(ActorStatus::live)) == "live");
    CHECK(std::string_view(jc_actor_status_name(ActorStatus::tombstoned)) == "tombstoned");
    CHECK(std::string_view(jc_actor_status_name(static_cast<ActorStatus>(99))) == "unknown");

    CHECK(std::string_view(jc_actor_lookup_status_name(ActorLookupStatus::ok)) == "ok");
    CHECK(std::string_view(jc_actor_lookup_status_name(ActorLookupStatus::stale)) == "stale");
    CHECK(std::string_view(jc_actor_lookup_status_name(ActorLookupStatus::tombstoned)) ==
          "tombstoned");
    CHECK(std::string_view(jc_actor_lookup_status_name(ActorLookupStatus::kind_mismatch)) ==
          "kind_mismatch");
    CHECK(std::string_view(jc_actor_lookup_status_name(ActorLookupStatus::never_existed)) ==
          "never_existed");
    CHECK(std::string_view(jc_actor_lookup_status_name(static_cast<ActorLookupStatus>(99))) ==
          "unknown");

    CHECK(std::string_view(jc_tombstone_outcome_name(TombstoneOutcome::tombstoned)) ==
          "tombstoned");
    CHECK(std::string_view(jc_tombstone_outcome_name(TombstoneOutcome::already_tombstoned)) ==
          "already_tombstoned");
    CHECK(std::string_view(jc_tombstone_outcome_name(static_cast<TombstoneOutcome>(99))) ==
          "unknown");

    CHECK(std::string_view(jc_checkpoint_reconcile_action_name(
              CheckpointReconcileAction::untouched)) == "untouched");
    CHECK(std::string_view(jc_checkpoint_reconcile_action_name(
              CheckpointReconcileAction::tombstoned)) == "tombstoned");
    CHECK(std::string_view(jc_checkpoint_reconcile_action_name(
              CheckpointReconcileAction::already_tombstoned)) == "already_tombstoned");
    CHECK(std::string_view(jc_checkpoint_reconcile_action_name(
              static_cast<CheckpointReconcileAction>(99))) == "unknown");
}

TEST_CASE("register and lookup by stable spawn index", "[runtime][entity_registry]") {
    EntityRegistry registry;
    ActorDefinition definition = make_definition(7, ActorKind::agent, "hero.ee", 3, 100);
    definition.transform = make_transform();

    JCResult<ActorHandle> result = registry.register_actor(definition);
    REQUIRE(result.has_value());
    const ActorHandle handle = result.value();
    CHECK(handle.kind == ActorKind::agent);
    CHECK(handle.spawn_index == 7);
    CHECK(handle.generation == 0);
    CHECK(registry.size() == 1);
    REQUIRE_FALSE(registry.empty());

    // Lookup by stable spawn index: the full record.
    const std::optional<ActorRecord> record = registry.lookup(7);
    REQUIRE(record.has_value());
    CHECK(record->spawn_index == 7);
    CHECK(record->kind == ActorKind::agent);
    CHECK(record->generation == 0);
    CHECK(record->status == ActorStatus::live);
    CHECK(record->prototype_reference == "hero.ee");
    CHECK(record->source_object == 3);
    CHECK(record->spawned_tick == 100);
    CHECK(record->tombstoned_tick == 0);
    CHECK(record->transform.authored);
    CHECK(record->transform.values[11] == 11.0f);

    // Lookup by handle: ok, record carried, handle echoed.
    const ActorResolve resolved = registry.resolve(handle);
    CHECK(resolved.status == ActorLookupStatus::ok);
    CHECK(resolved.handle == handle);
    REQUIRE(resolved.record.has_value());
    CHECK(resolved.record->prototype_reference == "hero.ee");

    // A duplicate register of the same index is rejected (respawn reuses).
    JCResult<ActorHandle> duplicate = registry.register_actor(definition);
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().code == JCErrorCode::out_of_range);
    CHECK(registry.size() == 1);

    // Respawning an unregistered index is rejected (register creates).
    JCResult<ActorHandle> missing_respawn =
        registry.respawn_actor(make_definition(8, ActorKind::agent));
    REQUIRE_FALSE(missing_respawn.has_value());
    CHECK(missing_respawn.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("unknown spawn index lookups report never existed", "[runtime][entity_registry]") {
    EntityRegistry registry;
    CHECK(registry.empty());
    CHECK_FALSE(registry.lookup(42).has_value());

    const ActorResolve resolved = registry.resolve(ActorHandle{ActorKind::agent, 42, 0});
    CHECK(resolved.status == ActorLookupStatus::never_existed);
    CHECK_FALSE(resolved.record.has_value());
    CHECK(resolved.handle.spawn_index == 42);

    // A default-constructed handle is invalid and never resolves.
    const ActorResolve invalid = registry.resolve(ActorHandle{});
    CHECK(invalid.status == ActorLookupStatus::never_existed);
    CHECK_FALSE(invalid.record.has_value());
}

TEST_CASE("actor factory produces a record for the requested lifetime",
          "[runtime][actor_factory]") {
    ActorDefinition definition = make_definition(3, ActorKind::vehicle, "car.ee", 22, 200);
    definition.transform = make_transform();

    const JCResult<ActorRecord> record = jc_create_actor_record(definition, 3);
    REQUIRE(record.has_value());
    CHECK(record.value().spawn_index == 3);
    CHECK(record.value().kind == ActorKind::vehicle);
    CHECK(record.value().generation == 3); // the requested lifetime, stamped verbatim
    CHECK(record.value().status == ActorStatus::live);
    CHECK(record.value().prototype_reference == "car.ee");
    CHECK(record.value().source_object == 22);
    CHECK(record.value().spawned_tick == 200);
    CHECK(record.value().tombstoned_tick == 0);
    CHECK(record.value().transform.authored);

    // Invalid spawn index and invalid generation are rejected.
    const JCResult<ActorRecord> bad_index =
        jc_create_actor_record(make_definition(kInvalidSpawnIndex, ActorKind::agent), 0);
    REQUIRE_FALSE(bad_index.has_value());
    CHECK(bad_index.error().code == JCErrorCode::invalid_argument);
    CHECK(bad_index.error().source == "actor_factory");

    const JCResult<ActorRecord> bad_generation =
        jc_create_actor_record(make_definition(1, ActorKind::agent), kInvalidGeneration);
    REQUIRE_FALSE(bad_generation.has_value());
    CHECK(bad_generation.error().code == JCErrorCode::invalid_argument);

    // Invalid registration through the registry is rejected too.
    EntityRegistry registry;
    const JCResult<ActorHandle> registry_bad =
        registry.register_actor(make_definition(kInvalidSpawnIndex, ActorKind::agent));
    REQUIRE_FALSE(registry_bad.has_value());
    CHECK(registry_bad.error().code == JCErrorCode::invalid_argument);
    CHECK(registry.empty());
}

TEST_CASE("stale handle after respawn is rejected and never targets the new entity",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(7, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());

    ActorDefinition respawned = make_definition(7, ActorKind::agent, "hero_v2.ee", 3, 200);
    const JCResult<ActorHandle> second = registry.respawn_actor(respawned);
    REQUIRE(second.has_value());
    CHECK(second.value().generation == 1);
    CHECK(registry.size() == 1); // one actor record, never a duplicate

    // The old-generation handle is stale: it fails and carries no record —
    // it can never silently target the respawned entity (plan 6.4).
    const ActorResolve stale = registry.resolve(ActorHandle{ActorKind::agent, 7, 0});
    CHECK(stale.status == ActorLookupStatus::stale);
    CHECK_FALSE(stale.record.has_value());

    // The current-generation handle resolves ok.
    const ActorResolve current = registry.resolve(second.value());
    CHECK(current.status == ActorLookupStatus::ok);
    REQUIRE(current.record.has_value());
    CHECK(current.record->prototype_reference == "hero_v2.ee");
    CHECK(current.record->spawned_tick == 200);

    // A future/unknown generation is stale too (never the current entity).
    const ActorResolve future = registry.resolve(ActorHandle{ActorKind::agent, 7, 2});
    CHECK(future.status == ActorLookupStatus::stale);
    CHECK_FALSE(future.record.has_value());
}

TEST_CASE("tombstone keeps the slot and reports tombstoned", "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(4, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());
    const ActorHandle handle{ActorKind::agent, 4, 0};

    SECTION("tombstoning a live slot") {
        const JCResult<TombstoneOutcome> outcome = registry.tombstone(4, 500);
        REQUIRE(outcome.has_value());
        CHECK(outcome.value() == TombstoneOutcome::tombstoned);

        // The slot is kept: lookup still returns the record, now tombstoned.
        const std::optional<ActorRecord> record = registry.lookup(4);
        REQUIRE(record.has_value());
        CHECK(record->status == ActorStatus::tombstoned);
        CHECK(record->tombstoned_tick == 500);
        CHECK(record->prototype_reference == "hero.ee");
        CHECK(registry.size() == 1);

        // Resolving the handle reports tombstoned (not never_existed), and
        // carries the handle's own dead record (plan 9.2).
        const ActorResolve resolved = registry.resolve(handle);
        CHECK(resolved.status == ActorLookupStatus::tombstoned);
        REQUIRE(resolved.record.has_value());
        CHECK(resolved.record->status == ActorStatus::tombstoned);
    }

    SECTION("respawn after tombstone reuses the slot with a generation bump") {
        REQUIRE(registry.tombstone(4, 500).has_value());

        const JCResult<ActorHandle> reused =
            registry.respawn_actor(make_definition(4, ActorKind::agent, "hero_v2.ee", 3, 700));
        REQUIRE(reused.has_value());
        CHECK(reused.value().generation == 1);
        CHECK(registry.size() == 1); // slot reused, no duplication

        const std::optional<ActorRecord> record = registry.lookup(4);
        REQUIRE(record.has_value());
        CHECK(record->status == ActorStatus::live);
        CHECK(record->generation == 1);
        CHECK(record->prototype_reference == "hero_v2.ee");
        CHECK(record->spawned_tick == 700);
        CHECK(record->tombstoned_tick == 0); // the new lifetime is clean

        // The pre-tombstone handle is stale; the reused handle resolves ok.
        CHECK(registry.resolve(handle).status == ActorLookupStatus::stale);
        CHECK(registry.resolve(reused.value()).status == ActorLookupStatus::ok);
    }

    SECTION("tombstone after respawn: old handle stale, current handle tombstoned") {
        REQUIRE(registry.respawn_actor(make_definition(4, ActorKind::agent, "hero_v2.ee", 3, 200))
                    .has_value());
        REQUIRE(registry.tombstone(4, 500).has_value());

        CHECK(registry.resolve(ActorHandle{ActorKind::agent, 4, 0}).status ==
              ActorLookupStatus::stale);
        const ActorResolve current = registry.resolve(ActorHandle{ActorKind::agent, 4, 1});
        CHECK(current.status == ActorLookupStatus::tombstoned);
        REQUIRE(current.record.has_value());
        CHECK(current.record->generation == 1);
    }
}

TEST_CASE("double tombstone is idempotent", "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(4, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());
    REQUIRE(registry.tombstone(4, 500).has_value());

    const std::uint64_t hash_before = registry.state_hash();
    const std::optional<ActorRecord> before = registry.lookup(4);

    const JCResult<TombstoneOutcome> again = registry.tombstone(4, 999);
    REQUIRE(again.has_value());
    CHECK(again.value() == TombstoneOutcome::already_tombstoned);

    // Nothing changed: same state, same tick stamp, same hash.
    CHECK(registry.state_hash() == hash_before);
    const std::optional<ActorRecord> after = registry.lookup(4);
    REQUIRE(after.has_value());
    REQUIRE(before.has_value());
    CHECK(after->tombstoned_tick == before->tombstoned_tick);
    CHECK(after->status == ActorStatus::tombstoned);
}

TEST_CASE("tombstone of a never-registered spawn index fails without creating a slot",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    const JCResult<TombstoneOutcome> outcome = registry.tombstone(42, 500);
    REQUIRE_FALSE(outcome.has_value());
    CHECK(outcome.error().code == JCErrorCode::out_of_range);

    // No slot was fabricated: the index still answers "never existed".
    CHECK(registry.empty());
    CHECK_FALSE(registry.lookup(42).has_value());
    CHECK(registry.resolve(ActorHandle{ActorKind::agent, 42, 0}).status ==
          ActorLookupStatus::never_existed);
}

TEST_CASE("slot reuse without duplication: two spawn cues yield one record",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    const SpawnCommand first = make_spawn_command(WorldCommandKind::spawn_agent, 5, "a.ee", 1, 10);
    const SpawnCommand second = make_spawn_command(WorldCommandKind::spawn_agent, 5, "b.ee", 1, 90);

    const JCResult<ActorHandle> first_handle = registry.apply_spawn_command(first);
    REQUIRE(first_handle.has_value());
    CHECK(first_handle.value().generation == 0);

    const JCResult<ActorHandle> second_handle = registry.apply_spawn_command(second);
    REQUIRE(second_handle.has_value());
    CHECK(second_handle.value().generation == 1);

    // One actor record for the slot, carrying the second cue's lifetime.
    CHECK(registry.size() == 1);
    CHECK(registry.records().size() == 1);
    const std::optional<ActorRecord> record = registry.lookup(5);
    REQUIRE(record.has_value());
    CHECK(record->generation == 1);
    CHECK(record->prototype_reference == "b.ee");
    CHECK(record->spawned_tick == 90);
    CHECK(record->status == ActorStatus::live);

    // The first cue's handle is stale; the second resolves.
    CHECK(registry.resolve(first_handle.value()).status == ActorLookupStatus::stale);
    CHECK(registry.resolve(second_handle.value()).status == ActorLookupStatus::ok);
}

TEST_CASE("spawn cue after tombstone reuses the slot with a generation bump",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(4, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());
    REQUIRE(registry.tombstone(4, 500).has_value());

    const SpawnCommand reuse =
        make_spawn_command(WorldCommandKind::spawn_agent, 4, "hero_v2.ee", 3, 700);
    const JCResult<ActorHandle> reused = registry.apply_spawn_command(reuse);
    REQUIRE(reused.has_value());
    CHECK(reused.value().generation == 1);
    CHECK(reused.value().kind == ActorKind::agent);

    CHECK(registry.size() == 1); // slot reused, no duplication
    const std::optional<ActorRecord> record = registry.lookup(4);
    REQUIRE(record.has_value());
    CHECK(record->status == ActorStatus::live);
    CHECK(record->generation == 1);
    CHECK(record->prototype_reference == "hero_v2.ee");
    CHECK(record->tombstoned_tick == 0);
}

TEST_CASE("spawn command processing maps kind, subject, source and tick deterministically",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    const SpawnCommand agent =
        make_spawn_command(WorldCommandKind::spawn_agent, 1, "agent.ee", 11, 100);
    const SpawnCommand vehicle =
        make_spawn_command(WorldCommandKind::spawn_vehicle, 2, "car.ee", 22, 200);
    const SpawnCommand object =
        make_spawn_command(WorldCommandKind::spawn_object, 3, "crate.ee", 33, 300);

    const JCResult<ActorHandle> agent_handle = registry.apply_spawn_command(agent);
    REQUIRE(agent_handle.has_value());
    CHECK(agent_handle.value().kind == ActorKind::agent);
    CHECK(agent_handle.value().spawn_index == 1);
    CHECK(agent_handle.value().generation == 0);

    const JCResult<ActorHandle> vehicle_handle = registry.apply_spawn_command(vehicle);
    REQUIRE(vehicle_handle.has_value());
    CHECK(vehicle_handle.value().kind == ActorKind::vehicle);

    const JCResult<ActorHandle> object_handle = registry.apply_spawn_command(object);
    REQUIRE(object_handle.has_value());
    CHECK(object_handle.value().kind == ActorKind::object);

    REQUIRE(registry.size() == 3);
    const std::optional<ActorRecord> agent_record = registry.lookup(1);
    REQUIRE(agent_record.has_value());
    CHECK(agent_record->kind == ActorKind::agent);
    CHECK(agent_record->prototype_reference == "agent.ee");
    CHECK(agent_record->source_object == 11);
    CHECK(agent_record->spawned_tick == 100);
    CHECK(agent_record->status == ActorStatus::live);

    const std::optional<ActorRecord> vehicle_record = registry.lookup(2);
    REQUIRE(vehicle_record.has_value());
    CHECK(vehicle_record->kind == ActorKind::vehicle);
    CHECK(vehicle_record->prototype_reference == "car.ee");
    CHECK(vehicle_record->source_object == 22);
    CHECK(vehicle_record->spawned_tick == 200);

    const std::optional<ActorRecord> object_record = registry.lookup(3);
    REQUIRE(object_record.has_value());
    CHECK(object_record->kind == ActorKind::object);
    CHECK(object_record->prototype_reference == "crate.ee");
    CHECK(object_record->source_object == 33);
    CHECK(object_record->spawned_tick == 300);

    // An empty subject (spawn point without a `.ee` template) stays empty.
    const SpawnCommand bare = make_spawn_command(WorldCommandKind::spawn_agent, 4, {}, 44, 400);
    REQUIRE(registry.apply_spawn_command(bare).has_value());
    const std::optional<ActorRecord> bare_record = registry.lookup(4);
    REQUIRE(bare_record.has_value());
    CHECK(bare_record->prototype_reference.empty());
}

TEST_CASE("non-spawn command kinds and invalid spawn indices are rejected",
          "[runtime][entity_registry]") {
    EntityRegistry registry;

    // play_audio is not a spawn command.
    SpawnCommand audio = make_spawn_command(WorldCommandKind::play_audio, 1, "shot.sob", 0, 100);
    const JCResult<ActorHandle> rejected_audio = registry.apply_spawn_command(audio);
    REQUIRE_FALSE(rejected_audio.has_value());
    CHECK(rejected_audio.error().code == JCErrorCode::invalid_argument);
    CHECK(rejected_audio.error().source == "entity_registry");

    // kInvalidSpawnIndex is rejected even for a spawn kind.
    SpawnCommand invalid =
        make_spawn_command(WorldCommandKind::spawn_agent, kInvalidSpawnIndex, "a.ee", 0, 100);
    const JCResult<ActorHandle> rejected_invalid = registry.apply_spawn_command(invalid);
    REQUIRE_FALSE(rejected_invalid.has_value());
    CHECK(rejected_invalid.error().code == JCErrorCode::invalid_argument);

    // Nothing was registered.
    CHECK(registry.empty());
}

TEST_CASE("spawn cue kind conflict is rejected without mutating the slot",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(5, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());

    // A vehicle cue for an agent slot: the spawn index is stable identity
    // (plan 6.3) and is never repurposed.
    const SpawnCommand conflict =
        make_spawn_command(WorldCommandKind::spawn_vehicle, 5, "car.ee", 9, 200);
    const JCResult<ActorHandle> rejected = registry.apply_spawn_command(conflict);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code == JCErrorCode::invalid_argument);

    // The slot is untouched.
    const std::optional<ActorRecord> record = registry.lookup(5);
    REQUIRE(record.has_value());
    CHECK(record->kind == ActorKind::agent);
    CHECK(record->generation == 0);
    CHECK(record->prototype_reference == "hero.ee");
    CHECK(record->spawned_tick == 100);
    CHECK(registry.size() == 1);

    // The same conflict through respawn_actor is rejected too.
    const JCResult<ActorHandle> respawn_conflict =
        registry.respawn_actor(make_definition(5, ActorKind::vehicle));
    REQUIRE_FALSE(respawn_conflict.has_value());
    CHECK(respawn_conflict.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("checkpoint reconcile tombstones absent slots, order-independent and idempotent",
          "[runtime][entity_registry]") {
    // Register out of order; the reconcile walk is by spawn index, not
    // insertion order.
    EntityRegistry registry;
    REQUIRE(registry
                .apply_spawn_command(
                    make_spawn_command(WorldCommandKind::spawn_agent, 5, "b.ee", 1, 10))
                .has_value());
    REQUIRE(registry
                .apply_spawn_command(
                    make_spawn_command(WorldCommandKind::spawn_agent, 2, "a.ee", 1, 20))
                .has_value());
    REQUIRE(registry
                .apply_spawn_command(
                    make_spawn_command(WorldCommandKind::spawn_object, 9, "c.ee", 1, 30))
                .has_value());

    SECTION("absent slots are tombstoned, present slots untouched") {
        const std::vector<CheckpointReconcileEntry> entries =
            registry.reconcile_checkpoint({5}, 600);
        REQUIRE(entries.size() == 3);
        // One row per registered slot, ascending spawn-index order.
        REQUIRE(entries[0].spawn_index == 2);
        CHECK(entries[0].action == CheckpointReconcileAction::tombstoned);
        REQUIRE(entries[1].spawn_index == 5);
        CHECK(entries[1].action == CheckpointReconcileAction::untouched);
        REQUIRE(entries[2].spawn_index == 9);
        CHECK(entries[2].action == CheckpointReconcileAction::tombstoned);

        const std::optional<ActorRecord> two = registry.lookup(2);
        const std::optional<ActorRecord> five = registry.lookup(5);
        const std::optional<ActorRecord> nine = registry.lookup(9);
        REQUIRE(two.has_value());
        REQUIRE(five.has_value());
        REQUIRE(nine.has_value());
        CHECK(two->status == ActorStatus::tombstoned);
        CHECK(two->tombstoned_tick == 600);
        CHECK(five->status == ActorStatus::live);
        CHECK(nine->status == ActorStatus::tombstoned);
    }

    SECTION("snapshot input order does not change the outcome") {
        const std::vector<CheckpointReconcileEntry> forward =
            registry.reconcile_checkpoint({2, 9}, 600);
        EntityRegistry mirrored;
        REQUIRE(mirrored
                    .apply_spawn_command(
                        make_spawn_command(WorldCommandKind::spawn_agent, 5, "b.ee", 1, 10))
                    .has_value());
        REQUIRE(mirrored
                    .apply_spawn_command(
                        make_spawn_command(WorldCommandKind::spawn_agent, 2, "a.ee", 1, 20))
                    .has_value());
        REQUIRE(mirrored
                    .apply_spawn_command(
                        make_spawn_command(WorldCommandKind::spawn_object, 9, "c.ee", 1, 30))
                    .has_value());
        const std::vector<CheckpointReconcileEntry> backward =
            mirrored.reconcile_checkpoint({9, 2}, 600);

        REQUIRE(forward.size() == backward.size());
        for (std::size_t index = 0; index < forward.size(); ++index) {
            CHECK(forward[index].spawn_index == backward[index].spawn_index);
            CHECK(forward[index].action == backward[index].action);
        }
        CHECK(registry.state_hash() == mirrored.state_hash());
    }

    SECTION("re-reconcile is idempotent") {
        REQUIRE(registry.reconcile_checkpoint({5}, 600).size() == 3);
        const std::uint64_t hash_after = registry.state_hash();

        const std::vector<CheckpointReconcileEntry> again = registry.reconcile_checkpoint({5}, 999);
        REQUIRE(again.size() == 3);
        CHECK(again[0].action == CheckpointReconcileAction::already_tombstoned);
        CHECK(again[1].action == CheckpointReconcileAction::untouched);
        CHECK(again[2].action == CheckpointReconcileAction::already_tombstoned);

        // Nothing changed: same state, same hash, same tick stamps.
        CHECK(registry.state_hash() == hash_after);
        const std::optional<ActorRecord> two = registry.lookup(2);
        REQUIRE(two.has_value());
        CHECK(two->tombstoned_tick == 600);
    }
}

TEST_CASE("checkpoint reconcile ignores snapshot indices that were never registered",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry
                .apply_spawn_command(
                    make_spawn_command(WorldCommandKind::spawn_agent, 1, "a.ee", 1, 10))
                .has_value());

    // 42 was never registered: it is ignored, never fabricated as a slot.
    const std::vector<CheckpointReconcileEntry> entries =
        registry.reconcile_checkpoint({1, 42}, 600);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].spawn_index == 1);
    CHECK(entries[0].action == CheckpointReconcileAction::untouched);

    CHECK(registry.size() == 1);
    CHECK_FALSE(registry.lookup(42).has_value());
    CHECK(registry.resolve(ActorHandle{ActorKind::agent, 42, 0}).status ==
          ActorLookupStatus::never_existed);
}

TEST_CASE("determinism: identical sequences hash identically, perturbation changes the hash",
          "[runtime][entity_registry]") {
    // Two fresh registries running the identical scripted sequence produce
    // identical canonical hashes (plan 9.3).
    const std::uint64_t first = run_scripted_sequence(0);
    const std::uint64_t second = run_scripted_sequence(0);
    CHECK(first == second);

    // A perturbed tick in the same sequence produces a different hash.
    const std::uint64_t perturbed = run_scripted_sequence(1);
    CHECK(perturbed != first);

    // Insertion order does not feed the hash: the same slots registered in a
    // different order hash identically.
    EntityRegistry forward;
    REQUIRE(
        forward.register_actor(make_definition(1, ActorKind::agent, "a.ee", 1, 10)).has_value());
    REQUIRE(
        forward.register_actor(make_definition(2, ActorKind::vehicle, "b.ee", 2, 20)).has_value());

    EntityRegistry backward;
    REQUIRE(
        backward.register_actor(make_definition(2, ActorKind::vehicle, "b.ee", 2, 20)).has_value());
    REQUIRE(
        backward.register_actor(make_definition(1, ActorKind::agent, "a.ee", 1, 10)).has_value());

    CHECK(forward.state_hash() == backward.state_hash());

    // An empty registry hashes deterministically.
    EntityRegistry empty_registry;
    EntityRegistry other_empty;
    CHECK(empty_registry.state_hash() == other_empty.state_hash());
}

TEST_CASE("handle from a different kind reports kind mismatch", "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(7, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());

    // Same index and generation, wrong kind: identity conflict, no record.
    const ActorResolve mismatch = registry.resolve(ActorHandle{ActorKind::vehicle, 7, 0});
    CHECK(mismatch.status == ActorLookupStatus::kind_mismatch);
    CHECK_FALSE(mismatch.record.has_value());

    // Kind is checked before generation: a wrong-kind handle stays a mismatch
    // even when the generation is also stale.
    const ActorResolve both = registry.resolve(ActorHandle{ActorKind::object, 7, 5});
    CHECK(both.status == ActorLookupStatus::kind_mismatch);
    CHECK_FALSE(both.record.has_value());

    // The slot itself is untouched.
    CHECK(registry.size() == 1);
    const std::optional<ActorRecord> record = registry.lookup(7);
    REQUIRE(record.has_value());
    CHECK(record->kind == ActorKind::agent);
}

TEST_CASE("registry capacity is enforced before allocation", "[runtime][entity_registry]") {
    EntityRegistry registry;
    for (SpawnIndex index = 0; index < kMaxRegistryActors; ++index) {
        const JCResult<ActorHandle> result =
            registry.register_actor(make_definition(index, ActorKind::object));
        REQUIRE(result.has_value());
    }
    CHECK(registry.size() == kMaxRegistryActors);

    // One slot past the cap fails closed with out_of_range.
    const JCResult<ActorHandle> overflow =
        registry.register_actor(make_definition(kMaxRegistryActors, ActorKind::object));
    REQUIRE_FALSE(overflow.has_value());
    CHECK(overflow.error().code == JCErrorCode::out_of_range);
    CHECK(registry.size() == kMaxRegistryActors);
    CHECK_FALSE(registry.lookup(kMaxRegistryActors).has_value());
}

// --- W5.6 enable state ------------------------------------------------------------

TEST_CASE("enable state toggles idempotently and joins the canonical hash",
          "[runtime][entity_registry][enable]") {
    CHECK(std::string_view(jc_actor_enable_outcome_name(ActorEnableOutcome::enabled)) == "enabled");
    CHECK(std::string_view(jc_actor_enable_outcome_name(ActorEnableOutcome::disabled)) ==
          "disabled");
    CHECK(std::string_view(jc_actor_enable_outcome_name(ActorEnableOutcome::already_enabled)) ==
          "already_enabled");
    CHECK(std::string_view(jc_actor_enable_outcome_name(ActorEnableOutcome::already_disabled)) ==
          "already_disabled");
    CHECK(std::string_view(jc_actor_enable_outcome_name(static_cast<ActorEnableOutcome>(99))) ==
          "unknown");

    EntityRegistry registry;
    REQUIRE(registry.register_actor(make_definition(7, ActorKind::agent, "hero.ee", 3, 100))
                .has_value());
    REQUIRE(registry.lookup(7).has_value());
    CHECK(registry.lookup(7)->enabled); // a new lifetime starts enabled
    const std::uint64_t spawned_hash = registry.state_hash();

    const JCResult<ActorEnableOutcome> disabled = registry.set_enabled(7, false);
    REQUIRE(disabled.has_value());
    CHECK(disabled.value() == ActorEnableOutcome::disabled);
    CHECK_FALSE(registry.lookup(7)->enabled);
    const std::uint64_t disabled_hash = registry.state_hash();
    CHECK(disabled_hash != spawned_hash);

    // Idempotent repeat: outcome names the no-op, hash unchanged.
    const JCResult<ActorEnableOutcome> again = registry.set_enabled(7, false);
    REQUIRE(again.has_value());
    CHECK(again.value() == ActorEnableOutcome::already_disabled);
    CHECK(registry.state_hash() == disabled_hash);

    // Re-enable returns the exact spawn-time hash: the flag is the only
    // difference and it hashes symmetrically.
    const JCResult<ActorEnableOutcome> enabled = registry.set_enabled(7, true);
    REQUIRE(enabled.has_value());
    CHECK(enabled.value() == ActorEnableOutcome::enabled);
    CHECK(registry.state_hash() == spawned_hash);

    // Deterministic twin: the same sequence hashes identically.
    EntityRegistry twin;
    REQUIRE(
        twin.register_actor(make_definition(7, ActorKind::agent, "hero.ee", 3, 100)).has_value());
    REQUIRE(twin.set_enabled(7, false).has_value());
    REQUIRE(twin.set_enabled(7, true).has_value());
    CHECK(twin.state_hash() == registry.state_hash());

    // Unknown spawn index: structured error, nothing created.
    const JCResult<ActorEnableOutcome> unknown = registry.set_enabled(99, false);
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == JCErrorCode::out_of_range);
    CHECK(registry.size() == 1);

    // Slot reuse is a new lifetime: disabled -> respawn -> enabled again.
    REQUIRE(registry.set_enabled(7, false).has_value());
    const JCResult<ActorHandle> respawned =
        registry.respawn_actor(make_definition(7, ActorKind::agent, "hero_v2.ee", 3, 200));
    REQUIRE(respawned.has_value());
    CHECK(registry.lookup(7)->enabled);
}

TEST_CASE("actor position writes the teleport translation only", "[runtime][entity_registry]") {
    EntityRegistry registry;
    ActorDefinition definition = make_definition(4, ActorKind::vehicle, "jeep.ee", 2, 50);
    definition.transform = make_transform();
    REQUIRE(registry.register_actor(definition).has_value());
    const std::uint64_t spawn_hash = registry.state_hash();

    const JCResult<ActorRecord> moved = registry.set_actor_position(4, 100.0f, 20.0f, -30.0f);
    REQUIRE(moved.has_value());
    // Translation written.
    CHECK(moved.value().transform.values[9] == 100.0f);
    CHECK(moved.value().transform.values[10] == 20.0f);
    CHECK(moved.value().transform.values[11] == -30.0f);
    // Orientation preserved verbatim (never invented).
    for (std::size_t index = 0; index < 9; ++index) {
        CHECK(moved.value().transform.values[index] == static_cast<float>(index));
    }
    CHECK(moved.value().transform.authored);
    CHECK(registry.state_hash() != spawn_hash);

    // Non-finite component: rejected, record untouched.
    const ActorRecord before = *registry.lookup(4);
    const JCResult<ActorRecord> bad =
        registry.set_actor_position(4, std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == JCErrorCode::invalid_argument);
    CHECK(registry.lookup(4)->transform.values[9] == before.transform.values[9]);

    // Unknown spawn index: structured miss.
    const JCResult<ActorRecord> unknown = registry.set_actor_position(9, 1.0f, 2.0f, 3.0f);
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("vehicle physics state writes only vehicle records and joins the hash",
          "[runtime][entity_registry]") {
    EntityRegistry registry;
    REQUIRE(registry.apply_spawn_command(make_spawn_command(WorldCommandKind::spawn_vehicle, 5))
                .has_value());
    REQUIRE(registry.apply_spawn_command(make_spawn_command(WorldCommandKind::spawn_agent, 2))
                .has_value());
    const std::uint64_t before = registry.state_hash();

    JCVehiclePhysicsState state;
    state.active = true;
    state.world_handle = 3;
    state.position = {1.0f, 2.0f, 3.0f};
    state.rotation = {0.0f, 0.3826834f, 0.0f, 0.9238795f};
    state.linear_velocity = {4.0f, 0.0f, -1.0f};
    state.engine_rpm = 2500.0f;
    state.clutch_slip_rpm = 500.0f;
    state.clutch_transmitted_torque = 120.0f;
    state.current_gear = 1;

    const JCResult<ActorRecord> updated = registry.set_vehicle_physics_state(5, state);
    REQUIRE(updated.has_value());
    CHECK(updated.value().vehicle_physics.active);
    CHECK(updated.value().vehicle_physics.world_handle == 3);
    CHECK(updated.value().vehicle_physics.position == state.position);
    CHECK(updated.value().vehicle_physics.rotation == state.rotation);
    CHECK(updated.value().vehicle_physics.engine_rpm == state.engine_rpm);
    CHECK(updated.value().vehicle_physics.current_gear == 1);
    CHECK(registry.state_hash() != before);

    // Idempotent identical write: the canonical hash is unchanged.
    const std::uint64_t written = registry.state_hash();
    REQUIRE(registry.set_vehicle_physics_state(5, state).has_value());
    CHECK(registry.state_hash() == written);

    // Non-finite: rejected, record untouched.
    JCVehiclePhysicsState broken = state;
    broken.engine_rpm = std::numeric_limits<float>::quiet_NaN();
    const JCResult<ActorRecord> bad = registry.set_vehicle_physics_state(5, broken);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == JCErrorCode::invalid_argument);
    CHECK(registry.state_hash() == written);

    // A non-vehicle record is rejected; an unknown spawn index is a miss.
    REQUIRE_FALSE(registry.set_vehicle_physics_state(2, state).has_value());
    const JCResult<ActorRecord> unknown = registry.set_vehicle_physics_state(99, state);
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == JCErrorCode::out_of_range);
}

// The Matrix4x3 facing convention (docs/decoding-reference.md 2.8): forward is
// values 0..2 and yaw is atan2(x, z). The guest minimap computes its heading
// with the same atan2 argument order (JustCause.exe 0x7521ac calls atan2l), so
// the opposite order is the documented residual, not another orientation.
TEST_CASE("actor transform yaw uses the decoded forward row convention",
          "[runtime][entity_registry]") {
    // Recovered npc-3000 minimap player basis row 0 (the reference tree's
    // M79 heap recovery, docs/m79-minimap-draw-path.md; the dump is not
    // committed). The row is orthonormal, so it is a real recovered state.
    ActorTransform npc;
    npc.authored = true;
    npc.values[0] = -0.652169f;
    npc.values[2] = -0.758074f;
    const float yaw = jc_actor_transform_yaw(npc);
    CHECK(yaw == Approx(-2.4312f).margin(1e-3f));

    // atan2(z, x) is exactly the ~9 degree residual recorded against the road
    // search fit; pin the size so a convention regression is visible.
    const float swapped = std::atan2(npc.values[2], npc.values[0]);
    constexpr float kRadToDeg = 57.29577951308232f;
    CHECK(std::abs(swapped - yaw) * kRadToDeg == Approx(8.589f).margin(0.05f));

    // A zero forward row keeps yaw 0 (never guessed).
    CHECK(jc_actor_transform_yaw(ActorTransform{}) == 0.0f);
}
