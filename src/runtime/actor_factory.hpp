#pragma once

#include "core/jc_error.hpp"
#include "runtime/entity_registry.hpp"

namespace just_godot {

// Actor factory (docs/implementation-plan.md 6.4): produces the logical actor
// record for one lifetime from an ActorDefinition. Pure value production —
// no Godot nodes, no meshes, no Skeleton3D, no Jolt bodies, no animation
// state, no engine allocation.
//
// INTEGRATION SEAM (deferred): this is where visuals and physics would
// attach. A later increment stores the Godot node/mesh, the Jolt body and the
// animation state in its own storage, keyed by ActorHandle {kind,
// spawn_index, generation}; EntityRegistry::resolve validates the handle
// before any attach, so a stale or tombstoned handle never attaches to the
// respawned/new entity (plan 6.4). The record itself carries no engine state
// and this module never touches the engine; the seam is the handle contract
// above plus the record fields an attach layer needs (stable spawn index,
// kind, prototype reference, spawn transform, source object, tick).
//
// Determinism (plan 9.3): a pure function of its inputs — no wall clock, no
// randomness, no hidden globals, no pointers in the output.

// Produces one actor record for the requested lifetime.
//
// Inputs: `definition` is the lifetime's spawn definition (stable spawn
// index, kind, prototype reference, source object, tick, transform);
// `generation` is the lifetime the registry requests — 0 for a fresh slot,
// slot.generation + 1 for a respawn (the registry owns the counter; the
// factory never guesses a lifetime). Outputs: on success one ActorRecord with
// status live, the definition's fields and the requested generation. Errors:
// invalid_argument when definition.spawn_index is kInvalidSpawnIndex or
// `generation` is kInvalidGeneration. This layer adds no other failure
// modes: kind, source, tick and transform are caller data and are never
// validated or coerced here.
JCResult<ActorRecord> jc_create_actor_record(const ActorDefinition &definition,
                                             Generation generation);

} // namespace just_godot
