#pragma once

#include "core/jc_error.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <set>

// ---------------------------------------------------------------------------
// C++ -> Godot actor spanwer bridge.
//
// Creates one Godot actor node (a MeshInstance3D, which is a Node3D) from one
// complete RBMDL entry plus a spawn transform, and owns the node's lifecycle
// behind a bridge-local integer handle. Mesh building is NOT duplicated here:
// spawn_actor delegates the bytes to JCMeshBridge.build_from_rbm_bytes (one
// ArrayMesh surface per material plus the basic native StandardMaterial3D per
// surface) and only places the result in the scene.
//
// Like the mesh bridge the file has two halves:
//
// - A pure seam (namespace just_godot, no Godot types): the spawn-transform
//   finiteness gate and the monotonic handle allocator. Unit-tested without a
//   running engine (tests/cpp/test_actor_bridge.cpp).
// - The Godot-facing JCActorBridge class: it parses the transform Dictionary,
//   builds the node, applies the placement and maintains the handle -> node
//   map.
//
// Conventions:
// - Source-local Y-up positions and metre units are PRESERVED (the mesh
//   bridge convention): no axis conversion, no unit rescale. An actor is
//   placed with a position plus a yaw around +Y; the full basis/quaternion
//   path belongs to the `.blo` world loader (JCWorldAssembler) and the future
//   skinned actor path (JCCharacterBridge).
// - MAIN THREAD ONLY: spawn_actor/despawn_actor create and delete scene nodes
//   (plan sections 4.3/13.2). Calling them from a worker thread is a contract
//   violation.
// - Determinism (plan 9.3): no wall clock, no randomness, no hidden globals
//   and no map-iteration order in any output; identical inputs produce an
//   identically structured node. Handles start at 1, increase by one and are
//   never reused, so a handle either names a live actor or nothing — there
//   are no stale-handle collisions within one bridge lifetime.
// - Materials: the mesh bridge's basic StandardMaterial3D with "native"
//   provenance, unchanged; this bridge adds no material logic.
//
// Node ownership: with `parent` the node is added to the parent (the scene
// tree owns it from then on); without `parent` the node is unparented and the
// bridge owns it until it is despawned or parented by the caller.
// despawn_actor removes the node from any parent and deletes it synchronously,
// so callers must not keep using a node after despawning it, and must not
// free a spawned node directly — despawn_actor is the only deletion path. The
// bridge destructor deletes the still-unparented nodes it owns; parented
// nodes belong to the scene tree.
//
// DEFERRED (later increments): skinning/animation (JCCharacterBridge is the
// actor path for skinned meshes), physics bodies, entity-registry/actor-
// factory wiring (stable spawn indices and generation tagging come with the
// WorldCommand consumers; the handle here is bridge-local), `.blo`
// integration, MultiMesh batching and despawn-on-checkpoint. `kind` is
// caller data stored on the node; validating it against the runtime ActorKind
// enum is registry wiring, not this bridge.
// ---------------------------------------------------------------------------

namespace just_godot {

// Actor spawn placement: position in metres and yaw in degrees around +Y
// (right-handed, Godot convention). Pure data; the Godot side turns it into
// a Transform3D.
struct JcActorSpawnTransform {
    std::array<double, 3> position{};
    double yaw_degrees = 0.0;
};

// True when every component is finite (no NaN or infinity). Pure.
bool jc_actor_spawn_transform_is_finite(const JcActorSpawnTransform &transform) noexcept;

// Monotonic handle allocator for the actor bridge. Handles start at 1 and
// increase by one per allocation; a released handle is never reused. Pure:
// this table allocates and counts, the Godot side (JCActorBridge) owns
// liveness and the node data.
class JcActorHandleTable {
public:
    // Reserves and returns the next handle (1, 2, 3, ...).
    int64_t allocate() noexcept;
    // Marks a handle released; a handle that was never allocated is ignored.
    void release(int64_t handle) noexcept;
    // True when the handle was allocated and not yet released.
    bool contains(int64_t handle) const noexcept;
    // Number of currently unreleased handles.
    int64_t count() const noexcept;

private:
    int64_t next_handle_ = 1;
    std::set<int64_t> live_handles_;
};

} // namespace just_godot

namespace godot {

class MeshInstance3D;
class Node;
class String;

// Godot-facing actor spanwer bridge: creates MeshInstance3D actor nodes from
// RBMDL mesh bytes plus a transform and owns them behind integer handles.
// Stateless across instances (each bridge owns only its own actors); every
// method returns structured results instead of crashing or printing.
class JCActorBridge : public RefCounted {
    GDCLASS(JCActorBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    ~JCActorBridge() override;

    // Creates one actor node. Inputs: rbm_bytes: one complete RBMDL entry as
    // JCMeshBridge accepts it; transform: Dictionary {"position": [x, y, z]
    // (required, Array of 3 numbers, metres, source-local Y-up), "yaw":
    // number (optional, default 0, degrees around +Y)}; unknown transform
    // keys are ignored; actor_name: the node name (must not be empty; the
    // scene tree may append a suffix when a sibling already owns the name);
    // kind: caller data stored on the node, never validated here; parent:
    // optional Node the node is added to (default none — the bridge keeps the
    // node until it is despawned or the caller parents it); allow_skinned:
    // opt-in gate passed through to JCMeshBridge (default false; skinned
    // meshes need the later animation path). Outputs: Dictionary
    //   "disposition": "ok" or "error";
    //   "node":        MeshInstance3D on success, null on error;
    //   "handle":      bridge-local int handle >= 1 on success, 0 on error;
    //   "error":       empty Dictionary on success, otherwise
    //                  {code, source, offset, reason, formatted} — an RBMDL
    //                  parse failure passes JCMeshBridge's error through
    //                  unchanged.
    // Errors: invalid_argument (empty actor_name, malformed transform,
    // non-finite position/yaw), the RBMDL parse error (passed through),
    // unsupported (the entry parsed but built no surface — an actor needs at
    // least one built surface). Never crashes; never writes engine state
    // beyond the node it creates.
    Dictionary spawn_actor(const PackedByteArray &rbm_bytes, const Dictionary &transform,
                           const String &actor_name, const String &kind, Node *parent,
                           bool allow_skinned);

    // Removes the actor node and drops the handle. Inputs: handle: an int
    // handle from spawn_actor. Outputs: Dictionary
    //   "disposition": "ok" or "error";
    //   "error":       empty Dictionary on success, otherwise
    //                  {code, source, offset, reason, formatted}.
    // Errors: invalid_argument (handle <= 0 or no live actor with that
    // handle — despawning the same handle twice is a structured error, never
    // a crash).
    Dictionary despawn_actor(int64_t handle);

    // Reports one live actor from the stored record without touching its
    // node. Inputs: handle: an int handle from spawn_actor. Outputs:
    // Dictionary
    //   "disposition": "ok" or "error";
    //   "name":        the actor name, empty on error;
    //   "kind":        the actor kind, empty on error;
    //   "transform":   {"position": [x, y, z], "yaw": degrees}, empty on
    //                  error;
    //   "error":       empty Dictionary on success, otherwise
    //                  {code, source, offset, reason, formatted}.
    // Errors: invalid_argument (handle <= 0 or unknown handle).
    Dictionary get_actor(int64_t handle);

    // Number of live actors this bridge owns.
    int64_t actor_count() const;

private:
    struct ActorEntry {
        MeshInstance3D *node = nullptr; // owned per the ownership contract above
        String name;
        String kind;
        just_godot::JcActorSpawnTransform transform;
    };

    std::map<int64_t, ActorEntry> entries_;
    just_godot::JcActorHandleTable handles_;
};

} // namespace godot
