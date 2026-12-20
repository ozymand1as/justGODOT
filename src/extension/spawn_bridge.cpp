#include "extension/spawn_bridge.hpp"

#include "core/jc_error.hpp"
#include "extension/character_bridge.hpp"
#include "extension/game_content.hpp"
#include "extension/mesh_bridge.hpp"
#include "runtime/entity_registry.hpp"

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/classes/skeleton3d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/math.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/basis.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <cmath>
#include <cstring>
#include <numbers>
#include <string>
#include <string_view>
#include <utility>

// ---------------------------------------------------------------------------
// Pure seam (no Godot types): see spawn_bridge.hpp for the contract.
// ---------------------------------------------------------------------------
namespace just_godot {

JcSpawnPlacement jc_spawn_placement(const JCSpawnResult &result) {
    JcSpawnPlacement placement;
    // Position verbatim (float -> double is exact); a non-authored point
    // keeps its zero values here, exactly as the realizer stored them.
    placement.position = {static_cast<double>(result.position.x),
                          static_cast<double>(result.position.y),
                          static_cast<double>(result.position.z)};
    // MissionTransform.yaw is radians (atan2 of the authored forward row);
    // the actor bridge places with degrees around +Y.
    placement.yaw_degrees = static_cast<double>(result.yaw) * (180.0 / std::numbers::pi_v<double>);

    // Actor name: the `.epe` basename without extension plus the stable
    // spawn index; an empty epe_name falls back to "actor_<spawn_index>".
    if (!result.epe_name.empty()) {
        const std::size_t dot = result.epe_name.find_last_of('.');
        const std::string base =
            dot == std::string::npos ? result.epe_name : result.epe_name.substr(0, dot);
        if (!base.empty()) {
            placement.actor_name = base + "_" + std::to_string(result.spawn_index);
        }
    }
    if (placement.actor_name.empty()) {
        placement.actor_name = "actor_" + std::to_string(result.spawn_index);
    }

    // Kind mapping is the registry's total label function (object spawns
    // never reach a result; the mapping stays total regardless).
    placement.kind = jc_actor_kind_name(result.kind);
    return placement;
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing half: JCSpawnResult/JCSpawnReport -> actor nodes through the
// owned JCActorBridge. Main thread only (scene node creation).
// ---------------------------------------------------------------------------
namespace godot {
namespace {

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

// The structured error Dictionary shared with the other bridges:
// {code, source, offset, reason, formatted}.
Dictionary make_error_dictionary(const just_godot::JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(just_godot::jc_error_code_name(error.code));
    error_info["source"] = string_from_view(error.source);
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = string_from_view(error.reason);
    error_info["formatted"] = string_from_view(error.format());
    return error_info;
}

// A bridge-level rejection (missing mesh bytes): invalid_argument sourced
// "spawn_bridge". The offset is always 0 — the error names its cause in the
// reason, not a byte position.
just_godot::JCError bridge_error(const std::string &reason) {
    return just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "spawn_bridge", 0,
                               reason};
}

// std::vector<uint8_t> -> PackedByteArray (same copy pattern as the texture
// bridge's packed_from_rgba).
PackedByteArray packed_from_bytes(const std::vector<std::uint8_t> &bytes) {
    PackedByteArray array;
    if (bytes.empty()) {
        return array;
    }
    array.resize(static_cast<int64_t>(bytes.size()));
    std::memcpy(array.ptrw(), bytes.data(), bytes.size());
    return array;
}

// The transform Dictionary JCActorBridge::spawn_actor parses: position is an
// Array of 3 numbers (metres, source-local Y-up), yaw a number (degrees
// around +Y). Built from the pure placement, never from anything else.
Dictionary transform_dictionary(const just_godot::JcSpawnPlacement &placement) {
    Array position;
    for (const double component : placement.position) {
        position.push_back(component);
    }
    Dictionary transform;
    transform["position"] = position;
    transform["yaw"] = placement.yaw_degrees;
    return transform;
}

// The shared mesh/identity fields of one realized entry (spawned or error).
void fill_result_fields(Dictionary &entry, const just_godot::JCSpawnResult &result,
                        const just_godot::JcSpawnPlacement &placement) {
    entry["spawn_index"] = static_cast<int64_t>(result.spawn_index);
    entry["actor_name"] = string_from_view(placement.actor_name);
    entry["kind"] = string_from_view(placement.kind);
    entry["transform"] = transform_dictionary(placement);
    entry["transform_authored"] = result.transform_authored;
    entry["lod_reference"] = string_from_view(result.mesh.lod_reference);
    entry["rbm_reference"] = string_from_view(result.mesh.rbm_reference);
    entry["epe_name"] = string_from_view(result.epe_name);
    entry["rbm_byte_count"] = static_cast<int64_t>(result.mesh.rbm_bytes.size());

    // W7.1 vehicle child visuals and seat/mount table. The tire mesh itself is
    // built on the success path (it needs the mesh bridge); here the
    // references and the labelled skip are reported, plus the fixed-order seat
    // entries the presentation turns into attachment markers.
    entry["tire_lod_reference"] =
        string_from_view(result.tires.has_value() ? result.tires->lod_reference : std::string());
    entry["tire_rbm_reference"] =
        string_from_view(result.tires.has_value() ? result.tires->rbm_reference : std::string());
    entry["tire_skip"] = string_from_view(just_godot::jc_spawn_skip_reason_name(result.tire_skip));
    entry["mount_lod"] = string_from_view(result.seats.mount_lod);
    entry["mounted_weapon"] = string_from_view(result.seats.mounted_weapon);
    Array seat_entries;
    for (const just_godot::JcVehicleSeat &seat : result.seats.seats) {
        Dictionary seat_entry;
        seat_entry["kind"] = static_cast<int64_t>(seat.kind);
        seat_entry["kind_name"] =
            string_from_view(just_godot::jc_vehicle_seat_kind_name(seat.kind));
        PackedFloat32Array matrix;
        matrix.resize(12);
        for (int i = 0; i < 12; ++i) {
            matrix[i] = seat.matrix[static_cast<std::size_t>(i)];
        }
        seat_entry["matrix"] = matrix;
        Array translation;
        for (const float value : seat.translation) {
            translation.push_back(value);
        }
        seat_entry["translation"] = translation;
        seat_entry["yaw"] = static_cast<double>(seat.yaw);
        seat_entry["gun_available"] = seat.gun_available;
        seat_entry["has_gun_limits"] = seat.has_gun_limits;
        seat_entry["gun_min_pitch"] = static_cast<double>(seat.gun_min_pitch);
        seat_entry["gun_max_pitch"] = static_cast<double>(seat.gun_max_pitch);
        seat_entry["gun_min_yaw"] = static_cast<double>(seat.gun_min_yaw);
        seat_entry["gun_max_yaw"] = static_cast<double>(seat.gun_max_yaw);
        seat_entry["gun_pitch_rate"] = static_cast<double>(seat.gun_pitch_rate);
        seat_entry["gun_yaw_rate"] = static_cast<double>(seat.gun_yaw_rate);
        seat_entry["gunner_clip"] = string_from_view(seat.gunner_clip);
        Array pelvis;
        for (const float value : seat.pelvis_local) {
            pelvis.push_back(value);
        }
        seat_entry["pelvis_local"] = pelvis;
        seat_entries.push_back(seat_entry);
    }
    entry["seats"] = seat_entries;
}

} // namespace

void JCSpawnBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("despawn_actor", "handle"), &JCSpawnBridge::despawn_actor);
    ClassDB::bind_method(D_METHOD("actor_count"), &JCSpawnBridge::actor_count);
}

JCSpawnBridge::JCSpawnBridge() {
    // The owned actor + character bridges are created with the spawn bridge
    // and never shared; the actor bridge owns its handle -> node map and its
    // unparented nodes.
    actor_bridge_ = memnew(JCActorBridge);
    character_bridge_ = memnew(JCCharacterBridge);
}

JCSpawnBridge::~JCSpawnBridge() {
    // The owned actor bridge deletes the still-unparented nodes it owns
    // (JCActorBridge's ownership contract); parented nodes belong to the
    // scene tree. The character nodes follow the same contract: unparented
    // ones are deleted here, parented ones belong to the tree.
    if (actor_bridge_ != nullptr) {
        memdelete(actor_bridge_);
        actor_bridge_ = nullptr;
    }
    if (character_bridge_ != nullptr) {
        memdelete(character_bridge_);
        character_bridge_ = nullptr;
    }
    for (auto &entry : characters_) {
        if (entry.second.node != nullptr) {
            Node *node = entry.second.node;
            if (node->get_parent() == nullptr) {
                memdelete(node);
            }
        }
    }
    characters_.clear();
    actor_handle_by_unified_.clear();
}

namespace {

// Places one character skeleton with the actor bridge's yaw-only placement
// (source-local Y-up preserved; basis a pure +Y rotation, degrees) plus the
// provenance metadata the actor bridge stamps on its nodes.
void place_character(Skeleton3D *node, const just_godot::JcSpawnPlacement &placement,
                     const String &kind) {
    const Basis basis(Vector3(0.0, 1.0, 0.0),
                      Math::deg_to_rad(static_cast<real_t>(placement.yaw_degrees)));
    node->set_transform(Transform3D(basis, Vector3(static_cast<real_t>(placement.position[0]),
                                                   static_cast<real_t>(placement.position[1]),
                                                   static_cast<real_t>(placement.position[2]))));
    node->set_meta(StringName("actor_kind"), kind);
    node->set_meta(StringName("provenance"), String("decoded"));
}

} // namespace

Dictionary JCSpawnBridge::realize_spawn(const just_godot::JCSpawnResult &result, Node *parent,
                                        bool allow_skinned) {
    // Structured result; every failure path returns a null node plus a
    // reason instead of crashing, printing or fabricating a mesh.
    Dictionary entry;
    entry["disposition"] = String("error");
    entry["handle"] = static_cast<int64_t>(0);
    entry["node"] = Variant();
    entry["error"] = Dictionary();
    // W3.4 visuals: "character" when the agent path built a skinned
    // character, "static_mesh" on the existing path (with the labelled skip
    // reason when a resolve/build attempt was made and fell back).
    entry["visual"] = String("static_mesh");
    entry["visual_label"] = String();

    const just_godot::JcSpawnPlacement placement = just_godot::jc_spawn_placement(result);
    fill_result_fields(entry, result, placement);

    // No mesh bytes, no node: a spawned result always carries the resolved
    // `.rbm` entry bytes; an empty span is a contract violation upstream,
    // reported here, never substituted with a placeholder.
    if (result.mesh.rbm_bytes.empty()) {
        entry["error"] = make_error_dictionary(
            bridge_error("the spawn result carries no `.rbm` bytes; nothing to spawn"));
        return entry;
    }

    // W3.4 agent visuals: agent-kind spawns prefer a skinned character when
    // the template's `.skl` resolves and the `.rbm` is skinned. Unresolved
    // (or a build failure) falls back to the static path with the labelled
    // skip — never a placeholder, never a crash. The C++ spawn-report
    // contract is untouched (Godot-side wiring only).
    const bool agent_kind = result.kind == just_godot::ActorKind::agent;
    if (agent_kind && content_ != nullptr && character_bridge_ != nullptr &&
        result.agent.has_value() && !result.agent->skeleton_skl.empty()) {
        const std::string &skl_name = result.agent->skeleton_skl;
        const auto skl_bytes = content_->resolve(skl_name);
        if (skl_bytes.has_value() && skl_bytes.value().has_value() && !skl_bytes.value()->empty()) {
            // No clips: the `.as` animation-set decode is deferred
            // (decoding-reference section 3.4) — the character carries the
            // AnimationPlayer shell only (labelled in visual_label).
            const Dictionary built = character_bridge_->build_character(
                packed_from_bytes(skl_bytes.value().value()), Array(),
                packed_from_bytes(result.mesh.rbm_bytes));
            if (static_cast<String>(built.get(StringName("disposition"), Variant())) ==
                String("ok")) {
                Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(
                    static_cast<Object *>(built.get(StringName("skeleton"), Variant())));
                if (skeleton != nullptr) {
                    const int64_t unified = unified_handles_.allocate();
                    CharacterEntry character;
                    character.node = skeleton;
                    character.name = string_from_view(placement.actor_name);
                    character.kind = string_from_view(placement.kind);
                    skeleton->set_name(string_from_view(placement.actor_name));
                    place_character(skeleton, placement, character.kind);
                    if (parent != nullptr) {
                        parent->add_child(skeleton);
                    }
                    characters_.emplace(unified, character);
                    entry["disposition"] = String("ok");
                    entry["handle"] = unified;
                    entry["node"] = skeleton;
                    entry["visual"] = String("character");
                    entry["visual_label"] =
                        String("agent skinned character from the template's resolved .skl + "
                               ".rbm; no clips: .as animation sets deferred (decoding-reference "
                               "3.4)");
                    return entry;
                }
            }
            entry["visual_skip"] =
                String("skl resolved but build_character failed; static mesh used");
        } else {
            entry["visual_skip"] = String("agent .skl unresolved by name; static mesh used");
        }
    }

    const PackedByteArray rbm_bytes = packed_from_bytes(result.mesh.rbm_bytes);
    const Dictionary spawned = actor_bridge_->spawn_actor(
        rbm_bytes, transform_dictionary(placement), string_from_view(placement.actor_name),
        string_from_view(placement.kind), parent, allow_skinned);

    const String disposition =
        static_cast<String>(spawned.get(StringName("disposition"), Variant()));
    if (disposition == String("error")) {
        // The actor bridge's structured error passes through unchanged.
        entry["error"] = static_cast<Dictionary>(spawned.get(StringName("error"), Variant()));
        return entry;
    }

    // The unified handle space (see the header): static-mesh handles are the
    // actor bridge's handles translated, so the two paths never collide.
    const int64_t actor_handle = static_cast<int64_t>(spawned.get(StringName("handle"), Variant()));
    const int64_t unified = unified_handles_.allocate();
    actor_handle_by_unified_.emplace(unified, actor_handle);

    entry["disposition"] = String("ok");
    entry["handle"] = unified;
    entry["node"] = spawned.get(StringName("node"), Variant());

    // W7.1 tires: build the tire `.lod`'s resolved RBMDL into an ArrayMesh the
    // presentation can parent under the actor node. The mesh is one wheel
    // model; per-wheel placement comes from the W7.3 physics wheel hardpoints,
    // so no wheel position is invented here. A tire build failure is a
    // labelled skip on the entry, never a failed vehicle spawn.
    entry["tire_mesh"] = Variant();
    if (result.tires.has_value() && !result.tires->rbm_bytes.empty()) {
        const Dictionary built = JCMeshBridge::build_from_rbm_bytes(
            packed_from_bytes(result.tires->rbm_bytes), /*allow_skinned=*/false);
        const Variant tire_mesh = built.get(StringName("mesh"), Variant());
        if (tire_mesh.get_type() != Variant::NIL) {
            entry["tire_mesh"] = tire_mesh;
        } else {
            entry["tire_skip"] = String("tire rbm built no surface");
        }
    }
    return entry;
}

Dictionary JCSpawnBridge::realize_report(const just_godot::JCSpawnReport &report, Node *parent,
                                         bool allow_skinned) {
    // Per-outcome skips/errors are reported, never whole-call failures:
    // the report itself is data, and this method never fails as a whole.
    // Every count is derived from the outcomes walked here (the single
    // source of truth), in the report's (root) order — no hash-container
    // iteration, deterministic.
    Dictionary result;
    result["disposition"] = String("ok");
    result["tick"] = static_cast<int64_t>(report.tick);
    result["error"] = Dictionary();

    int64_t spawned_count = 0;
    int64_t skipped_count = 0;
    int64_t node_count = 0;
    int64_t error_count = 0;

    Array outcomes;
    for (const just_godot::JCSpawnOutcome &outcome : report.outcomes) {
        Dictionary entry;
        entry["spawn_index"] = static_cast<int64_t>(outcome.spawn_index);
        entry["kind"] = string_from_view(just_godot::jc_actor_kind_name(outcome.kind));

        if (outcome.skip_reason != just_godot::JCSpawnSkipReason::none ||
            !outcome.result.has_value()) {
            // A labelled skip stays skipped: reason + the structured error
            // of the failing step, no node, no placeholder mesh. (A skip
            // outcome never carries a result; the second condition is the
            // defensive half of the same contract.)
            entry["status"] = String("skipped");
            entry["skip_reason"] =
                string_from_view(just_godot::jc_spawn_skip_reason_name(outcome.skip_reason));
            entry["handle"] = static_cast<int64_t>(0);
            entry["node"] = Variant();
            entry["error"] =
                outcome.error.has_value() ? make_error_dictionary(*outcome.error) : Dictionary();
            ++skipped_count;
        } else {
            const just_godot::JCSpawnResult &spawn_result = *outcome.result;
            const Dictionary spawned = realize_spawn(spawn_result, parent, allow_skinned);
            const bool ok = static_cast<String>(
                                spawned.get(StringName("disposition"), Variant())) == String("ok");
            entry["status"] = ok ? String("spawned") : String("error");
            entry["skip_reason"] = String();
            for (const StringName &key :
                 {StringName("spawn_index"), StringName("actor_name"), StringName("kind"),
                  StringName("transform"), StringName("transform_authored"),
                  StringName("lod_reference"), StringName("rbm_reference"), StringName("epe_name"),
                  StringName("rbm_byte_count")}) {
                entry[key] = spawned.get(key, Variant());
            }
            entry["handle"] = spawned.get(StringName("handle"), Variant());
            entry["node"] = spawned.get(StringName("node"), Variant());
            entry["error"] = spawned.get(StringName("error"), Variant());
            ++spawned_count;
            if (ok) {
                ++node_count;
            } else {
                ++error_count;
            }
        }
        outcomes.push_back(entry);
    }

    result["spawned_count"] = spawned_count;
    result["skipped_count"] = skipped_count;
    result["node_count"] = node_count;
    result["error_count"] = error_count;
    result["outcomes"] = outcomes;
    return result;
}

Dictionary JCSpawnBridge::despawn_actor(int64_t handle) {
    if (actor_bridge_ == nullptr) {
        return make_error_dictionary(bridge_error("the spawn bridge has no actor bridge"));
    }
    // The unified handle space: character handles first, then the static
    // path's translated actor handles.
    const auto character = characters_.find(handle);
    if (character != characters_.end()) {
        Dictionary result;
        result["disposition"] = String("ok");
        result["error"] = Dictionary();
        if (character->second.node != nullptr) {
            Node *node = character->second.node;
            Node *parent_node = node->get_parent();
            if (parent_node != nullptr) {
                parent_node->remove_child(node);
            }
            memdelete(node);
        }
        characters_.erase(character);
        unified_handles_.release(handle);
        return result;
    }
    const auto translated = actor_handle_by_unified_.find(handle);
    if (translated != actor_handle_by_unified_.end()) {
        Dictionary result = actor_bridge_->despawn_actor(translated->second);
        if (static_cast<String>(result.get(StringName("disposition"), Variant())) == String("ok")) {
            actor_handle_by_unified_.erase(translated);
            unified_handles_.release(handle);
        }
        return result;
    }
    Dictionary unknown;
    unknown["disposition"] = String("error");
    unknown["error"] =
        make_error_dictionary(bridge_error("no live actor with handle " + std::to_string(handle)));
    return unknown;
}

int64_t JCSpawnBridge::actor_count() const {
    return (actor_bridge_ != nullptr ? actor_bridge_->actor_count() : static_cast<int64_t>(0)) +
           static_cast<int64_t>(characters_.size());
}

} // namespace godot
