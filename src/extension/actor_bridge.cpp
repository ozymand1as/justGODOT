#include "extension/actor_bridge.hpp"

#include "core/jc_error.hpp"
#include "extension/mesh_bridge.hpp"

#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/math.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/basis.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <cmath>
#include <string>
#include <string_view>
#include <utility>

// ---------------------------------------------------------------------------
// Pure seam (no Godot types): see actor_bridge.hpp for the contract.
// ---------------------------------------------------------------------------
namespace just_godot {

bool jc_actor_spawn_transform_is_finite(const JcActorSpawnTransform &transform) noexcept {
    for (const double component : transform.position) {
        if (!std::isfinite(component)) {
            return false;
        }
    }
    return std::isfinite(transform.yaw_degrees);
}

int64_t JcActorHandleTable::allocate() noexcept {
    const int64_t handle = next_handle_;
    next_handle_ += 1;
    live_handles_.insert(handle);
    return handle;
}

void JcActorHandleTable::release(int64_t handle) noexcept {
    live_handles_.erase(handle);
}

bool JcActorHandleTable::contains(int64_t handle) const noexcept {
    return live_handles_.count(handle) > 0;
}

int64_t JcActorHandleTable::count() const noexcept {
    return static_cast<int64_t>(live_handles_.size());
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing half: transform Dictionary parsing, node creation, placement
// and the handle -> node map. Main thread only (scene node creation).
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

// A bridge-level rejection (a malformed transform, an empty name, an unknown
// handle): invalid_argument sourced "actor_bridge". The offset is always 0 —
// the error names the key or handle in its reason, not a byte position.
just_godot::JCError bridge_error(const std::string &reason) {
    return just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "actor_bridge", 0,
                               reason};
}

bool is_numeric(const Variant &value) {
    const Variant::Type type = value.get_type();
    return type == Variant::FLOAT || type == Variant::INT;
}

double variant_to_double(const Variant &value) {
    // INT lanes go through int64 first (the Variant double conversion of an
    // INT is exact for the magnitudes a spawn transform carries); FLOAT lanes
    // are double in Godot and pass through unchanged.
    return value.get_type() == Variant::INT ? static_cast<double>(static_cast<int64_t>(value))
                                            : static_cast<double>(value);
}

// Reads the spawn-transform Dictionary: "position" is required (an Array of 3
// numbers, metres), "yaw" is optional (a number, degrees around +Y, default
// 0). Unknown keys are ignored. A present key with a wrong type or wrong
// Array size fails with a key-naming reason and is never coerced; the first
// failure wins, so a given Dictionary always produces the same reason
// (deterministic).
bool parse_spawn_transform(const Dictionary &transform, just_godot::JcActorSpawnTransform &out,
                           std::string &reason) {
    const Variant position_value = transform.get(StringName("position"), Variant());
    if (position_value.get_type() == Variant::NIL || position_value.get_type() != Variant::ARRAY) {
        reason = "transform.position is required and must be an Array of 3 numbers";
        return false;
    }
    const Array array = static_cast<Array>(position_value);
    if (array.size() != 3) {
        reason = "transform.position is required and must be an Array of 3 numbers";
        return false;
    }
    for (int64_t i = 0; i < 3; ++i) {
        const Variant element = array[i];
        if (!is_numeric(element)) {
            reason = "transform.position is required and must be an Array of 3 numbers";
            return false;
        }
        out.position[static_cast<std::size_t>(i)] = variant_to_double(element);
    }
    const Variant yaw_value = transform.get(StringName("yaw"), Variant());
    if (yaw_value.get_type() != Variant::NIL) {
        if (!is_numeric(yaw_value)) {
            reason = "transform.yaw must be a number (degrees around +Y)";
            return false;
        }
        out.yaw_degrees = variant_to_double(yaw_value);
    }
    return true;
}

} // namespace

void JCActorBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("spawn_actor", "rbm_bytes", "transform", "actor_name", "kind",
                                  "parent", "allow_skinned"),
                         &JCActorBridge::spawn_actor, DEFVAL(nullptr), DEFVAL(false));
    ClassDB::bind_method(D_METHOD("despawn_actor", "handle"), &JCActorBridge::despawn_actor);
    ClassDB::bind_method(D_METHOD("get_actor", "handle"), &JCActorBridge::get_actor);
    ClassDB::bind_method(D_METHOD("actor_count"), &JCActorBridge::actor_count);
}

JCActorBridge::~JCActorBridge() {
    // Nodes the scene tree owns (parented) stay with the tree; the bridge
    // deletes only the unparented nodes it still owns. Map iteration order is
    // irrelevant here: no output depends on it.
    for (auto &[handle, entry] : entries_) {
        (void)handle;
        if (entry.node != nullptr && entry.node->get_parent() == nullptr) {
            memdelete(entry.node);
        }
    }
    entries_.clear();
}

Dictionary JCActorBridge::spawn_actor(const PackedByteArray &rbm_bytes, const Dictionary &transform,
                                      const String &actor_name, const String &kind, Node *parent,
                                      bool allow_skinned) {
    // Structured result; every failure path returns a null node plus a reason
    // instead of crashing or printing.
    Dictionary result;
    result["disposition"] = String("error");
    result["node"] = Variant();
    result["handle"] = static_cast<int64_t>(0);
    result["error"] = Dictionary();

    if (actor_name.is_empty()) {
        result["error"] = make_error_dictionary(bridge_error("actor_name must not be empty"));
        return result;
    }

    just_godot::JcActorSpawnTransform placement;
    std::string reason;
    if (!parse_spawn_transform(transform, placement, reason)) {
        result["error"] = make_error_dictionary(bridge_error(reason));
        return result;
    }
    if (!just_godot::jc_actor_spawn_transform_is_finite(placement)) {
        result["error"] =
            make_error_dictionary(bridge_error("transform components must be finite"));
        return result;
    }

    // Mesh reuse: the mesh bridge owns RBMDL decoding and mesh building; this
    // bridge only places the result. A parse failure passes through unchanged.
    const Dictionary built = JCMeshBridge::build_from_rbm_bytes(rbm_bytes, allow_skinned);
    const String disposition = static_cast<String>(built.get(StringName("disposition"), Variant()));
    if (disposition == String("error")) {
        result["error"] = static_cast<Dictionary>(built.get(StringName("error"), Variant()));
        return result;
    }
    Ref<Mesh> mesh = built["mesh"];
    if (!mesh.is_valid()) {
        // The entry parsed but built no surface (open sheet / degenerate
        // card): an actor needs at least one built surface.
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::unsupported, "actor_bridge", 0,
                                "the RBMDL entry parsed but built no surface; an actor needs at "
                                "least one built surface"});
        return result;
    }

    const int64_t handle = handles_.allocate();
    MeshInstance3D *node = memnew(MeshInstance3D);
    node->set_name(actor_name);
    node->set_mesh(mesh);
    // Yaw-only placement: source-local Y-up is preserved, so the basis is a
    // pure rotation around +Y (right-handed, degrees) with no unit rescale.
    const Basis basis(Vector3(0.0, 1.0, 0.0),
                      Math::deg_to_rad(static_cast<real_t>(placement.yaw_degrees)));
    node->set_transform(Transform3D(basis, Vector3(static_cast<real_t>(placement.position[0]),
                                                   static_cast<real_t>(placement.position[1]),
                                                   static_cast<real_t>(placement.position[2]))));
    node->set_meta(StringName("actor_handle"), handle);
    node->set_meta(StringName("actor_kind"), kind);
    node->set_meta(StringName("material_provenance"), String("native"));
    node->set_meta(StringName("provenance"), String("decoded"));
    if (parent != nullptr) {
        parent->add_child(node);
    }

    ActorEntry entry;
    entry.node = node;
    entry.name = actor_name;
    entry.kind = kind;
    entry.transform = placement;
    entries_.emplace(handle, std::move(entry));

    result["disposition"] = String("ok");
    result["node"] = node;
    result["handle"] = handle;
    return result;
}

Dictionary JCActorBridge::despawn_actor(int64_t handle) {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();

    if (handle <= 0) {
        result["error"] = make_error_dictionary(
            bridge_error("handle must be a positive integer handle from spawn_actor"));
        return result;
    }
    auto entry_it = entries_.find(handle);
    if (entry_it == entries_.end()) {
        // Unknown (never allocated, already released or from another bridge):
        // a structured error, never a crash.
        result["error"] =
            make_error_dictionary(bridge_error("unknown actor handle: " + std::to_string(handle)));
        return result;
    }

    MeshInstance3D *node = entry_it->second.node;
    if (node != nullptr) {
        if (node->get_parent() != nullptr) {
            node->get_parent()->remove_child(node);
        }
        memdelete(node);
    }
    handles_.release(handle);
    entries_.erase(entry_it);

    result["disposition"] = String("ok");
    return result;
}

Dictionary JCActorBridge::get_actor(int64_t handle) {
    Dictionary result;
    result["disposition"] = String("error");
    result["name"] = String();
    result["kind"] = String();
    result["transform"] = Dictionary();
    result["error"] = Dictionary();

    if (handle <= 0) {
        result["error"] = make_error_dictionary(
            bridge_error("handle must be a positive integer handle from spawn_actor"));
        return result;
    }
    auto entry_it = entries_.find(handle);
    if (entry_it == entries_.end()) {
        result["error"] =
            make_error_dictionary(bridge_error("unknown actor handle: " + std::to_string(handle)));
        return result;
    }

    const ActorEntry &entry = entry_it->second;
    Array position;
    for (const double component : entry.transform.position) {
        position.push_back(component);
    }
    Dictionary placement;
    placement["position"] = position;
    placement["yaw"] = entry.transform.yaw_degrees;

    result["disposition"] = String("ok");
    result["name"] = entry.name;
    result["kind"] = entry.kind;
    result["transform"] = placement;
    return result;
}

int64_t JCActorBridge::actor_count() const {
    return handles_.count();
}

} // namespace godot
