#pragma once

#include "core/jc_error.hpp"
#include "extension/actor_bridge.hpp"
#include "runtime/spawn_realizer.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <string>

// ---------------------------------------------------------------------------
// Godot-side spawn realization bridge — docs/next-steps.md step 1, the
// deferred Godot wiring named in src/runtime/spawn_realizer.hpp: turning a
// JCSpawnResult into scene nodes through JCActorBridge/JCMeshBridge.
//
// Layering (same pattern as the actor/mesh/world bridges): jc_runtime stays
// pure C++ (JCSpawnRealizer produces JCSpawnResult/JCSpawnReport data) and
// this file is the only place that turns that data into scene nodes. The
// file has two halves:
//
// - A pure seam (namespace just_godot, no Godot types): the JCSpawnResult ->
//   actor placement mapping (position, yaw in degrees, node name, kind
//   string). Unit-tested without a running engine
//   (tests/cpp/test_spawn_bridge.cpp).
// - The Godot-facing JCSpawnBridge class: it owns one JCActorBridge, feeds
//   the resolved `.rbm` entry bytes + transform Dictionary to
//   JCActorBridge::spawn_actor and returns structured report Dictionaries.
//   Node creation is MAIN THREAD ONLY (plan sections 4.3/13.2): every method
//   that touches the scene tree creates/deletes nodes and MUST be called on
//   the Godot main thread. Calling them from a worker thread is a contract
//   violation. The pure seam has no such restriction.
//
// Conventions:
// - Transform (docs/decoding-reference.md section 2.8): the placement comes
//   from the JCSpawnResult verbatim — position = result.position, yaw =
//   result.yaw converted radians -> degrees around +Y (the actor bridge
//   takes degrees). A non-authored point (transform_authored false) keeps
//   zero values; nothing is ever guessed. Source-local Y-up positions and
//   metre units are preserved (the actor/mesh bridge convention).
// - Kind mapping: JCSpawnResult::kind maps through jc_actor_kind_name
//   ("agent"/"vehicle"; object spawns never reach a result). The string is
//   caller data stored on the node, exactly as JCActorBridge documents.
// - Actor name: the `.epe` basename without extension plus the stable spawn
//   index ("HERO.epe", spawn 3 -> "HERO_3"); an empty epe_name falls back
//   to "actor_<spawn_index>". The scene tree may append a suffix when a
//   sibling already owns the name (JCActorBridge contract).
// - No fabrication: a skipped outcome stays skipped — the report carries
//   its labelled reason (jc_spawn_skip_reason_name) and the structured
//   error of the failing step, with no node and no placeholder mesh. A
//   spawned outcome whose mesh bytes are missing or whose node build fails
//   is a reported error, never a silent substitute.
// - Determinism (plan 9.3): no wall clock, no randomness, no hidden
//   globals; report entries are in root order (the report's own order).
//
// DEFERRED (remaining seams, documented — not here): the full realizer
// setup (MissionDefinition from `.bl` bytes + EntityRegistry + a
// JCAssetResolver — JCArchiveAssetResolver over ArchiveReader or
// JCInMemoryAssetResolver — driving JCSpawnRealizer) and the game-scene
// orchestration that calls this bridge at level load / trigger events;
// animation/mount playback, MultiMesh batching, despawn-on-checkpoint,
// physics bodies and AI behaviour. This increment is the JCSpawnResult ->
// node mapping + the bridge itself; the setup is the remaining seam.
// ---------------------------------------------------------------------------

namespace just_godot {

// Actor placement of one JCSpawnResult (pure, deterministic): the position
// and yaw the actor bridge places the node with (yaw in DEGREES around +Y —
// MissionTransform.yaw is radians; the actor bridge takes degrees), the
// actor node name and the kind string.
struct JcSpawnPlacement {
    std::array<double, 3> position{};
    double yaw_degrees = 0.0;
    std::string actor_name; // "<epe basename>_<spawn_index>", see the header
    std::string kind;       // jc_actor_kind_name(result.kind)
};

// Maps one JCSpawnResult to its actor placement. Pure: no Godot, no scene
// tree, no allocation beyond the two strings. The position/yaw come from
// the result verbatim (a non-authored point keeps zero values, never
// guessed); the yaw conversion is radians -> degrees (yaw * 180/pi).
// Inputs: result = a spawned JCSpawnResult (skip reasons never reach here).
JcSpawnPlacement jc_spawn_placement(const JCSpawnResult &result);

class JCGameContent;

} // namespace just_godot

namespace godot {

class Node;
class Skeleton3D;
class JCCharacterBridge;

// Godot-facing spawn realization bridge: turns JCSpawnResult/JCSpawnReport
// data (jc_runtime) into actor scene nodes through the owned JCActorBridge
// (which delegates the mesh build to JCMeshBridge). Stateful across calls:
// the owned actor bridge keeps the handle -> node map, so despawn_actor
// works on handles returned by earlier realize_spawn/realize_report calls.
// Every method returns structured results instead of crashing or printing.
//
// The realize_* methods take pure C++ types (JCSpawnResult/JCSpawnReport),
// which are not Variants: they are a C++ API for the in-dylib game-scene
// orchestration, not script-bindable. The script-facing surface is the
// despawn_actor/actor_count passthrough to the owned actor bridge.
//
// W3.4 agent visuals (additive): when a content service is attached
// (set_content), an AGENT-kind spawn whose template's `.skl` resolves
// (AgentPrototype::skeleton_skl, a name lookup) AND whose resolved `.rbm`
// carries *Skinned* materials builds a JCCharacterBridge character
// (Skeleton3D + AnimationPlayer + skinned MeshInstance3D + Skin) instead of
// the static mesh. Unresolved `.skl` (or a non-skinned `.rbm`) falls back to
// the existing static path with a labelled skip in the outcome Dictionary
// ("visual" = "static_mesh", "visual_skip" = reason); the character path
// reports ("visual" = "character", "visual_label" = the provenance label —
// the `.as` animation-set decode is deferred, decoding-reference section
// 3.4, so characters carry NO clips yet). The C++ spawn-report contract
// (JCSpawnSinkReport) is untouched: this is Godot-side only.
//
// Handles: one unified handle space for both paths. Static-mesh handles are
// the actor bridge's handles translated through a bridge-local map
// (character spawns do not advance the actor bridge's table, so the spaces
// would collide); character handles are allocated from the bridge's own
// monotonic table. Handles still start at 1 and are never reused.
//
// MAIN THREAD ONLY: realize_spawn/realize_report/despawn_actor create and
// delete scene nodes (plan sections 4.3/13.2).
class JCSpawnBridge : public RefCounted {
    GDCLASS(JCSpawnBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Creates the owned actor bridge (an unparented JCActorBridge; it owns
    // its unparented nodes per its own contract) and character bridge.
    JCSpawnBridge();
    ~JCSpawnBridge() override;

    // W3.4: attaches (or detaches, nullptr) the content service the agent
    // character path resolves `.skl` names through. Borrowed; must outlive
    // the bridge. C++ API only (JCGameContent is not a Variant type); the
    // game bridge calls this after boot/content_open.
    void set_content(const just_godot::JCGameContent *content) noexcept { content_ = content; }

    // Realizes one spawn result into one actor node. Inputs: result = a
    // spawned JCSpawnResult (the mesh carries the resolved `.rbm` entry
    // bytes); parent = optional Node the actor node is added to (default
    // none — the owned actor bridge keeps the node until it is despawned or
    // the caller parents it); allow_skinned = opt-in gate passed through to
    // JCMeshBridge (default false; skinned meshes need the later animation
    // path). Outputs: Dictionary
    //   "disposition":        "ok" or "error";
    //   "spawn_index":        the stable spawn index (int64);
    //   "handle":             the owned actor bridge's int handle >= 1 on
    //                         success, 0 on error;
    //   "node":               MeshInstance3D on success, null on error;
    //   "actor_name":         the node name used;
    //   "kind":               the kind string used;
    //   "transform":          {"position": [x, y, z], "yaw": degrees};
    //   "transform_authored": the result's authored flag;
    //   "lod_reference", "rbm_reference", "epe_name": the resolved refs;
    //   "rbm_byte_count":     the `.rbm` entry byte count;
    //   "tire_lod_reference", "tire_rbm_reference", "tire_skip": the W7.1 tire
    //                         child visual references and its labelled skip
    //                         ("" / "none" when the prototype carries no tire
    //                         or it resolved);
    //   "tire_mesh":          the tire ArrayMesh (null when unresolved or the
    //                         build failed); one wheel model, unplaced (the
    //                         W7.3 wheel hardpoints own per-wheel placement);
    //   "mount_lod", "mounted_weapon": the authored mount references;
    //   "seats":              one Dictionary per decoded seat in table order
    //                         (kind, kind_name, matrix as 12 column-major
    //                         floats, translation, yaw, gun_available,
    //                         has_gun_limits, gun_min/max_pitch, gun_min/
    //                         max_yaw, gun_pitch/yaw_rate, gunner_clip,
    //                         pelvis_local);
    //   "error":              empty Dictionary on success, otherwise
    //                         {code, source, offset, reason, formatted} —
    //                         a JCActorBridge/JCMeshBridge failure passes
    //                         through unchanged.
    // Errors: invalid_argument (the result carries no `.rbm` bytes — never
    // fabricated), the actor bridge's errors (empty name, malformed
    // transform, RBMDL parse failure, no built surface). Never crashes.
    Dictionary realize_spawn(const just_godot::JCSpawnResult &result, Node *parent,
                             bool allow_skinned);

    // Realizes one batch report (a level load or one trigger event). Every
    // outcome becomes exactly one report entry, in the report's (root)
    // order: spawned outcomes go through realize_spawn; skipped outcomes
    // stay skipped — labelled reason (jc_spawn_skip_reason_name), the
    // structured error of the failing step, no node, no placeholder mesh.
    // Inputs: report = a JCSpawnReport; parent/allow_skinned = as
    // realize_spawn. Outputs: Dictionary
    //   "disposition":   "ok" (per-outcome skips/errors are reported, not
    //                    whole-call failures);
    //   "tick":          the report tick (int64);
    //   "spawned_count": spawned outcomes in the report (int64);
    //   "node_count":    actor nodes actually created (int64);
    //   "skipped_count": skipped outcomes (int64);
    //   "error_count":   spawned outcomes whose node build failed (int64);
    //   "outcomes":      one Dictionary per outcome:
    //                    "status" ("spawned"/"skipped"/"error"),
    //                    "spawn_index", "kind", "skip_reason" (the label or
    //                    ""), "handle", "node", "error" (the actor bridge
    //                    error on "error", the step error on "skipped",
    //                    empty on "spawned") plus the realize_spawn fields
    //                    on "spawned"/"error";
    //   "error":         empty Dictionary (this method never fails as a
    //                    whole).
    Dictionary realize_report(const just_godot::JCSpawnReport &report, Node *parent,
                              bool allow_skinned);

    // Removes one actor node through the owned actor bridge. Inputs:
    // handle: an int handle from realize_spawn/realize_report. Outputs: the
    // JCActorBridge::despawn_actor Dictionary ({disposition, error}).
    Dictionary despawn_actor(int64_t handle);

    // Number of live actor nodes the owned actor bridge holds.
    int64_t actor_count() const;

private:
    // The owned actor bridge: handle -> node map + node lifecycle. Created
    // with the bridge, deleted with it; never shared.
    JCActorBridge *actor_bridge_ = nullptr;
    // The owned character bridge (W3.4): the agent-visuals builder. Same
    // ownership as the actor bridge.
    JCCharacterBridge *character_bridge_ = nullptr;
    // The borrowed content service (nullptr = the agent path stays static).
    const just_godot::JCGameContent *content_ = nullptr;

    // One realized character node per unified handle (the character path's
    // parallel to JCActorBridge's map). name/kind mirror the actor bridge's
    // entry data for despawn reporting symmetry.
    struct CharacterEntry {
        Skeleton3D *node = nullptr;
        String name;
        String kind;
    };
    std::map<int64_t, CharacterEntry> characters_;

    // Unified handle space: static-mesh handles translated (unified ->
    // actor bridge handle), character handles owned. Monotonic, never
    // reused, starting at 1.
    just_godot::JcActorHandleTable unified_handles_;
    std::map<int64_t, int64_t> actor_handle_by_unified_;
};

} // namespace godot
