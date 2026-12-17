#include "runtime/actor_factory.hpp"

#include "core/jc_error.hpp"

#include <utility>

namespace just_godot {

// Actor factory implementation (docs/implementation-plan.md 6.4). Pure value
// production: the integration seam for visuals/physics/animation is
// documented on jc_create_actor_record in the public header; nothing here
// touches Godot, Jolt, a wall clock or any hidden state.

// Builds a factory error with the stable source label. Offsets are always 0:
// the factory decodes no byte payloads (docs/implementation-plan.md 4.4).
JCError make_factory_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "actor_factory";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

JCResult<ActorRecord> jc_create_actor_record(const ActorDefinition &definition,
                                             Generation generation) {
    if (definition.spawn_index == kInvalidSpawnIndex) {
        return JCResult<ActorRecord>::err(
            make_factory_error(JCErrorCode::invalid_argument, "spawn index is invalid"));
    }
    if (generation == kInvalidGeneration) {
        return JCResult<ActorRecord>::err(
            make_factory_error(JCErrorCode::invalid_argument, "generation is invalid"));
    }
    ActorRecord record;
    record.spawn_index = definition.spawn_index;
    record.kind = definition.kind;
    record.generation = generation;
    record.status = ActorStatus::live;
    record.prototype_reference = definition.prototype_reference;
    record.source_object = definition.source_object;
    record.spawned_tick = definition.tick;
    record.tombstoned_tick = 0;
    record.transform = definition.transform;
    return JCResult<ActorRecord>::ok(std::move(record));
}

} // namespace just_godot
