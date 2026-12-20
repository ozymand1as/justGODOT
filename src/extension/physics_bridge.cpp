#include "extension/physics_bridge.hpp"

#include <godot_cpp/variant/char_string.hpp>
#include <godot_cpp/variant/string.hpp>

#include <cmath>
#include <limits>
#include <utility>

// ---------------------------------------------------------------------------
// Pure session seam (no Godot types): see physics_bridge.hpp for the contract.
// Every method forwards to the substrate (JCPhysicsWorld,
// JCCapsuleCollisionWorld/JCCapsuleController, jc_parse_pfx_graph +
// jc_pfx_populate_world) unchanged; the session adds only ownership, the
// lazy capsule collision world and the gravity-finiteness guard.
// ---------------------------------------------------------------------------

namespace just_godot {

JCResult<std::uint32_t> JCPhysicsSession::add_body(const JCPhysicsBodyDesc &desc) {
    return world_.add_body(desc);
}

bool JCPhysicsSession::step() {
    return world_.step();
}

JCResult<JCPhysicsBodyTransform> JCPhysicsSession::get_transform(std::uint32_t handle) const {
    return world_.get_transform(handle);
}

JCResult<std::uint32_t> JCPhysicsSession::add_vehicle(const JCPhysicsVehicleDesc &desc) {
    return world_.add_vehicle(desc);
}

void JCPhysicsSession::set_vehicle_input(std::uint32_t handle, const JCPhysicsVehicleInput &input) {
    world_.set_vehicle_input(handle, input);
}

void JCPhysicsSession::set_vehicle_engine_state(std::uint32_t handle,
                                                const JCVehicleEngineState &state) {
    world_.set_vehicle_engine_state(handle, state);
}

void JCPhysicsSession::set_vehicle_engine_output(std::uint32_t handle,
                                                 const JCPhysicsVehicleEngineOutput &output) {
    world_.set_vehicle_engine_output(handle, output);
}

JCResult<JCPhysicsVehicleState> JCPhysicsSession::get_vehicle_state(std::uint32_t handle) const {
    return world_.get_vehicle_state(handle);
}

JCResult<std::uint32_t> JCPhysicsSession::add_sea_chassis(const JCPhysicsSeaChassisDesc &desc) {
    return world_.add_sea_chassis(desc);
}

JCResult<float> JCPhysicsSession::body_gravity_factor(std::uint32_t handle) const {
    return world_.body_gravity_factor(handle);
}

JCResult<float> JCPhysicsSession::body_mass(std::uint32_t handle) const {
    return world_.body_mass(handle);
}

bool JCPhysicsSession::set_gravity(const std::array<float, 3> &gravity) noexcept {
    // The world uses components verbatim (jc_physics_world.hpp contract:
    // callers must keep them finite), so the guard lives here; a rejected
    // vector mutates nothing.
    for (const float component : gravity) {
        if (!std::isfinite(component)) {
            return false;
        }
    }
    world_.set_gravity(gravity);
    return true;
}

JCResult<std::uint32_t> JCPhysicsSession::add_capsule_static_box(const JCStaticBoxDesc &desc) {
    if (capsule_world_ == nullptr) {
        capsule_world_ = std::make_unique<JCCapsuleCollisionWorld>();
    }
    return capsule_world_->add_static_box(desc);
}

std::size_t JCPhysicsSession::capsule_static_box_count() const noexcept {
    return capsule_world_ != nullptr ? capsule_world_->static_box_count() : 0;
}

JCResult<std::uint32_t> JCPhysicsSession::create_capsule(float radius, float height) {
    if (capsule_world_ == nullptr) {
        capsule_world_ = std::make_unique<JCCapsuleCollisionWorld>();
    }
    JCResult<JCCapsuleController> made =
        JCCapsuleController::create(capsule_world_.get(), radius, height);
    if (!made.has_value()) {
        return JCResult<std::uint32_t>::err(std::move(made.error()));
    }
    // unique_ptr keeps the controller address (and its id) stable: the list
    // never reallocates a moved-from controller in place.
    capsules_.push_back(std::make_unique<JCCapsuleController>(std::move(made.value())));
    return JCResult<std::uint32_t>::ok(static_cast<std::uint32_t>(capsules_.size() - 1));
}

bool JCPhysicsSession::set_capsule_state(std::uint32_t id, const JCCapsuleState &state) noexcept {
    if (id >= capsules_.size()) {
        return false;
    }
    capsules_[static_cast<std::size_t>(id)]->set_state(state);
    return true;
}

JCResult<JCCapsuleStepResult> JCPhysicsSession::capsule_step(std::uint32_t id,
                                                             const JCCapsuleInput &input) {
    if (id >= capsules_.size()) {
        return JCResult<JCCapsuleStepResult>::err(
            JCError{JCErrorCode::invalid_argument, "physics_session", 0, "unknown capsule id"});
    }
    return capsules_[static_cast<std::size_t>(id)]->step(input);
}

const JCCapsuleState *JCPhysicsSession::capsule_state(std::uint32_t id) const noexcept {
    if (id >= capsules_.size()) {
        return nullptr;
    }
    return &capsules_[static_cast<std::size_t>(id)]->state();
}

JCResult<JCPhysicsPopulateSummary>
JCPhysicsSession::populate_from_pfx(std::span<const std::uint8_t> bytes, std::string_view source) {
    JCResult<PfxGraph> graph = jc_parse_pfx_graph(bytes, source);
    if (!graph.has_value()) {
        return JCResult<JCPhysicsPopulateSummary>::err(std::move(graph.error()));
    }
    return jc_pfx_populate_world(world_, graph.value());
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing bridge: owns one session and maps its values to/from Godot
// Dictionaries. No Godot type appears above this line.
// ---------------------------------------------------------------------------

namespace godot {

namespace {

using just_godot::jc_error_code_name;

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

std::string string_from_godot(const String &value) {
    // Keep the CharString buffer alive past the pointer: get_data() points
    // into the temporary returned by utf8() otherwise.
    const CharString utf8 = value.utf8();
    const char *data = utf8.get_data();
    return data != nullptr ? std::string(data) : std::string();
}

// The structured error Dictionary shared with the other bridges:
// {code, source, offset, reason, formatted}.
Dictionary make_error_dictionary(const just_godot::JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(jc_error_code_name(error.code));
    error_info["source"] = string_from_view(error.source);
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = string_from_view(error.reason);
    error_info["formatted"] = string_from_view(error.format());
    return error_info;
}

// A bridge-level rejection (wrong-typed or mis-sized Dictionary key, a
// negative handle): invalid_argument sourced "physics_bridge". The offset is
// always 0 — the error names the key in its reason, not a byte position.
template <typename T>
just_godot::JCResult<T> bridge_error(const std::string &reason) {
    return just_godot::JCResult<T>::err(just_godot::JCError{
        just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0, reason});
}

// --- Dictionary field readers ------------------------------------------------

bool is_numeric(const Variant &value) {
    const Variant::Type type = value.get_type();
    return type == Variant::FLOAT || type == Variant::INT;
}

float variant_to_float(const Variant &value) {
    // INT lanes go through int64 first (the Variant double conversion of an
    // INT is exact for the magnitudes a body description carries); FLOAT
    // lanes are double in Godot and narrow to float once, deterministically.
    return value.get_type() == Variant::INT
               ? static_cast<float>(static_cast<double>(static_cast<int64_t>(value)))
               : static_cast<float>(static_cast<double>(value));
}

// Reads one description Dictionary field by field. Absent keys leave the
// output untouched (the substrate struct default applies); a present key with
// a wrong type or wrong Array size fails with a key-naming reason and is
// never coerced. The first failure wins, so a given Dictionary always
// produces the same reason (deterministic).
class FieldReader {
public:
    explicit FieldReader(const Dictionary &dict) : dict_(dict) {}

    bool failed() const { return !reason_.empty(); }
    const std::string &reason() const { return reason_; }

    bool read_float(const char *key, float &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (!is_numeric(value)) {
            return fail(key, "must be a number");
        }
        out = variant_to_float(value);
        return true;
    }

    bool read_bool(const char *key, bool &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::BOOL) {
            return fail(key, "must be a bool");
        }
        out = static_cast<bool>(value);
        return true;
    }

    bool read_uint32(const char *key, std::uint32_t &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::INT) {
            return fail(key, "must be an integer");
        }
        const int64_t number = static_cast<int64_t>(value);
        if (number < 0 ||
            number > static_cast<int64_t>(std::numeric_limits<std::uint32_t>::max())) {
            return fail(key, "must be an integer in 0..4294967295");
        }
        out = static_cast<std::uint32_t>(number);
        return true;
    }

    bool read_i32(const char *key, std::int32_t &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::INT) {
            return fail(key, "must be an integer");
        }
        const int64_t number = static_cast<int64_t>(value);
        if (number < std::numeric_limits<std::int32_t>::min() ||
            number > std::numeric_limits<std::int32_t>::max()) {
            return fail(key, "must be an integer in -2147483648..2147483647");
        }
        out = static_cast<std::int32_t>(number);
        return true;
    }

    // Reads an optional Array of numbers into `out` (at most `capacity`
    // entries); `count` receives the number read. A longer Array, or a
    // non-numeric element, is a structured rejection.
    bool read_float_array(const char *key, float *out, std::size_t capacity, std::uint32_t &count) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::ARRAY) {
            return fail(key, "must be an Array of numbers");
        }
        const Array array = static_cast<Array>(value);
        if (static_cast<std::size_t>(array.size()) > capacity) {
            return fail(key, "has more entries than the engine supports");
        }
        for (int64_t i = 0; i < array.size(); ++i) {
            const Variant element = array[i];
            if (!is_numeric(element)) {
                return fail(key, "must be an Array of numbers");
            }
            out[static_cast<std::size_t>(i)] = variant_to_float(element);
        }
        count = static_cast<std::uint32_t>(array.size());
        return true;
    }

    bool read_string(const char *key, std::string &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::STRING) {
            return fail(key, "must be a String");
        }
        out = string_from_godot(static_cast<String>(value));
        return true;
    }

    bool read_vector3(const char *key, std::array<float, 3> &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::ARRAY) {
            return fail(key, "must be an Array of 3 numbers");
        }
        const Array array = static_cast<Array>(value);
        if (array.size() != 3) {
            return fail(key, "must be an Array of 3 numbers");
        }
        for (int64_t i = 0; i < 3; ++i) {
            const Variant element = array[i];
            if (!is_numeric(element)) {
                return fail(key, "must be an Array of 3 numbers");
            }
            out[static_cast<std::size_t>(i)] = variant_to_float(element);
        }
        return true;
    }

    bool read_vector4(const char *key, std::array<float, 4> &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::ARRAY) {
            return fail(key, "must be an Array of 4 numbers (x, y, z, w)");
        }
        const Array array = static_cast<Array>(value);
        if (array.size() != 4) {
            return fail(key, "must be an Array of 4 numbers (x, y, z, w)");
        }
        for (int64_t i = 0; i < 4; ++i) {
            const Variant element = array[i];
            if (!is_numeric(element)) {
                return fail(key, "must be an Array of 4 numbers (x, y, z, w)");
            }
            out[static_cast<std::size_t>(i)] = variant_to_float(element);
        }
        return true;
    }

    bool read_vertex_list(const char *key, std::vector<std::array<float, 3>> &out) {
        const Variant value = dict_.get(StringName(key), Variant());
        if (value.get_type() == Variant::NIL) {
            return true;
        }
        if (value.get_type() != Variant::ARRAY) {
            return fail(key, "must be an Array of Arrays of 3 numbers");
        }
        const Array array = static_cast<Array>(value);
        std::vector<std::array<float, 3>> vertices;
        vertices.reserve(static_cast<std::size_t>(array.size()));
        for (int64_t i = 0; i < array.size(); ++i) {
            const Variant element = array[i];
            if (element.get_type() != Variant::ARRAY) {
                return fail(key, "must be an Array of Arrays of 3 numbers");
            }
            const Array vertex = static_cast<Array>(element);
            if (vertex.size() != 3) {
                return fail(key, "must be an Array of Arrays of 3 numbers");
            }
            std::array<float, 3> parsed{};
            for (int64_t lane = 0; lane < 3; ++lane) {
                const Variant component = vertex[lane];
                if (!is_numeric(component)) {
                    return fail(key, "must be an Array of Arrays of 3 numbers");
                }
                parsed[static_cast<std::size_t>(lane)] = variant_to_float(component);
            }
            vertices.push_back(parsed);
        }
        out = std::move(vertices);
        return true;
    }

private:
    bool fail(const char *key, const char *what) {
        if (reason_.empty()) {
            reason_ = std::string("body description key '") + key + "' " + what;
        }
        return false;
    }

    const Dictionary &dict_;
    std::string reason_;
};

// --- Shape/motion enum mapping (the substrate's stable lowercase names) -----

bool shape_kind_from_name(const std::string &name, just_godot::JCPhysicsShapeKind &out) {
    if (name == "box") {
        out = just_godot::JCPhysicsShapeKind::box;
        return true;
    }
    if (name == "sphere") {
        out = just_godot::JCPhysicsShapeKind::sphere;
        return true;
    }
    if (name == "capsule") {
        out = just_godot::JCPhysicsShapeKind::capsule;
        return true;
    }
    if (name == "convex_hull") {
        out = just_godot::JCPhysicsShapeKind::convex_hull;
        return true;
    }
    if (name == "compound") {
        out = just_godot::JCPhysicsShapeKind::compound;
        return true;
    }
    return false;
}

// --- Description parsers ------------------------------------------------------

// JCPhysicsBodyDesc <- Dictionary. Absent keys keep the struct defaults;
// value validation (finiteness, positivity, kind-specific dimensions) stays
// with JCPhysicsWorld, whose structured errors are surfaced verbatim. The
// "motion" value "static" maps to the enum's static_ spelling (a C++
// keyword); every other string is rejected here.
just_godot::JCResult<just_godot::JCPhysicsBodyDesc> dict_to_body_desc(const Dictionary &desc) {
    just_godot::JCPhysicsBodyDesc out;
    FieldReader reader(desc);

    // Absent keys keep the defaults below (the struct's own defaults).
    std::string shape_name = "box";
    std::string motion_name = "dynamic";

    if (!reader.read_string("shape", shape_name) || !reader.read_string("motion", motion_name) ||
        !reader.read_vector3("box_half_extents", out.box_half_extents) ||
        !reader.read_float("sphere_radius", out.sphere_radius) ||
        !reader.read_vector3("position", out.position) ||
        !reader.read_vector4("rotation", out.rotation) || !reader.read_float("mass", out.mass) ||
        !reader.read_uint32("stable_ordinal", out.stable_ordinal) ||
        !reader.read_float("capsule_radius", out.capsule_radius) ||
        !reader.read_float("capsule_half_height", out.capsule_half_height) ||
        !reader.read_vector4("capsule_axis_rotation", out.capsule_axis_rotation) ||
        !reader.read_vector3("capsule_offset", out.capsule_offset) ||
        !reader.read_float("convex_radius", out.convex_radius) ||
        !reader.read_vertex_list("convex_vertices", out.convex_vertices) ||
        !reader.read_vector3("shape_offset", out.shape_offset) ||
        !reader.read_float("friction", out.friction) ||
        !reader.read_float("restitution", out.restitution) ||
        !reader.read_float("linear_damping", out.linear_damping) ||
        !reader.read_float("angular_damping", out.angular_damping) ||
        !reader.read_vector3("linear_velocity", out.linear_velocity) ||
        !reader.read_vector3("angular_velocity", out.angular_velocity) ||
        !reader.read_bool("provided_inertia", out.provided_inertia) ||
        !reader.read_vector3("inertia_diagonal", out.inertia_diagonal)) {
        return bridge_error<just_godot::JCPhysicsBodyDesc>(reader.reason());
    }

    // Compound children: one level of primitive children, each placed by
    // offset/rotation in body space (the CompoundChild contract). The child
    // shape string goes through the same kind table; the world rejects a
    // nested compound child ("must be a primitive shape").
    const Variant children_value = desc.get(StringName("compound_children"), Variant());
    if (children_value.get_type() != Variant::NIL) {
        if (children_value.get_type() != Variant::ARRAY) {
            return bridge_error<just_godot::JCPhysicsBodyDesc>(
                "body description key 'compound_children' must be an Array of Dictionaries");
        }
        const Array children = static_cast<Array>(children_value);
        out.compound_children.reserve(static_cast<std::size_t>(children.size()));
        for (int64_t i = 0; i < children.size(); ++i) {
            const Variant child_value = children[i];
            if (child_value.get_type() != Variant::DICTIONARY) {
                return bridge_error<just_godot::JCPhysicsBodyDesc>(
                    "body description key 'compound_children' entries must be Dictionaries");
            }
            just_godot::JCPhysicsBodyDesc::CompoundChild child;
            FieldReader child_reader(static_cast<Dictionary>(child_value));
            std::string child_shape = "box";
            if (!child_reader.read_string("shape", child_shape) ||
                !child_reader.read_vector3("half_extents", child.half_extents) ||
                !child_reader.read_float("radius", child.radius) ||
                !child_reader.read_float("capsule_half_height", child.capsule_half_height) ||
                !child_reader.read_vector4("capsule_axis_rotation", child.capsule_axis_rotation) ||
                !child_reader.read_vector3("offset", child.offset) ||
                !child_reader.read_vector4("rotation", child.rotation) ||
                !child_reader.read_vertex_list("convex_vertices", child.convex_vertices) ||
                !child_reader.read_float("convex_radius", child.convex_radius)) {
                return bridge_error<just_godot::JCPhysicsBodyDesc>(
                    std::string("compound_children[") + std::to_string(i) +
                    "]: " + child_reader.reason());
            }
            if (!shape_kind_from_name(child_shape, child.shape)) {
                return bridge_error<just_godot::JCPhysicsBodyDesc>(
                    "compound child shape must be one of box/sphere/capsule/convex_hull/"
                    "compound (got '" +
                    child_shape + "')");
            }
            out.compound_children.push_back(std::move(child));
        }
    }

    if (!shape_kind_from_name(shape_name, out.shape)) {
        return bridge_error<just_godot::JCPhysicsBodyDesc>(
            "body description key 'shape' must be one of box/sphere/capsule/convex_hull/"
            "compound (got '" +
            shape_name + "')");
    }
    if (motion_name == "dynamic") {
        out.motion = just_godot::JCPhysicsMotionKind::dynamic;
    } else if (motion_name == "static") {
        out.motion = just_godot::JCPhysicsMotionKind::static_;
    } else {
        return bridge_error<just_godot::JCPhysicsBodyDesc>(
            "body description key 'motion' must be one of dynamic/static (got '" + motion_name +
            "')");
    }
    return just_godot::JCResult<just_godot::JCPhysicsBodyDesc>::ok(std::move(out));
}

// JCPhysicsSeaChassisDesc <- Dictionary (W8.1): "hull" is a JCPhysicsBodyDesc
// Dictionary (shape fields); absent scalar keys keep the decoded SEVE_008
// defaults. Value validation stays with JCPhysicsWorld.
just_godot::JCResult<just_godot::JCPhysicsSeaChassisDesc>
dict_to_sea_chassis_desc(const Dictionary &desc) {
    just_godot::JCPhysicsSeaChassisDesc out;
    const Variant hull_value = desc.get(StringName("hull"), Variant());
    if (hull_value.get_type() != Variant::DICTIONARY) {
        return bridge_error<just_godot::JCPhysicsSeaChassisDesc>(
            "sea chassis key 'hull' must be a body description Dictionary");
    }
    auto hull = dict_to_body_desc(static_cast<Dictionary>(hull_value));
    if (!hull.has_value()) {
        return just_godot::JCResult<just_godot::JCPhysicsSeaChassisDesc>::err(hull.error());
    }
    out.hull = std::move(hull.value());
    FieldReader reader(desc);
    if (!reader.read_float("mass", out.mass) ||
        !reader.read_vector3("inertia_diagonal", out.inertia_diagonal) ||
        !reader.read_vector3("shape_center_of_mass", out.shape_center_of_mass) ||
        !reader.read_vector3("position", out.position) ||
        !reader.read_vector4("rotation", out.rotation) ||
        !reader.read_float("gravity_factor", out.gravity_factor) ||
        !reader.read_float("friction", out.friction) ||
        !reader.read_float("restitution", out.restitution) ||
        !reader.read_float("linear_damping", out.linear_damping) ||
        !reader.read_float("angular_damping", out.angular_damping) ||
        !reader.read_uint32("stable_ordinal", out.stable_ordinal)) {
        return bridge_error<just_godot::JCPhysicsSeaChassisDesc>(reader.reason());
    }
    return just_godot::JCResult<just_godot::JCPhysicsSeaChassisDesc>::ok(std::move(out));
}

// --- Vehicle description parsers (W7.3) ---------------------------------------

// JCPhysicsVehicleWheelDesc <- Dictionary (absent keys keep the defaults; the
// world validates the values).
bool dict_to_vehicle_wheel(const Dictionary &dict, just_godot::JCPhysicsVehicleWheelDesc &out,
                           std::string &reason) {
    FieldReader reader(dict);
    if (!reader.read_vector3("position", out.position) ||
        !reader.read_vector3("suspension_direction", out.suspension_direction) ||
        !reader.read_vector3("suspension_force_point_offset", out.suspension_force_point_offset) ||
        !reader.read_float("radius", out.radius) || !reader.read_float("width", out.width) ||
        !reader.read_float("suspension_min_length", out.suspension_min_length) ||
        !reader.read_float("suspension_max_length", out.suspension_max_length) ||
        !reader.read_float("suspension_strength_kn_per_m", out.suspension_strength_kn_per_m) ||
        !reader.read_float("suspension_damping_kn_s_per_m", out.suspension_damping_kn_s_per_m) ||
        !reader.read_bool("steerable", out.steerable) || !reader.read_bool("driven", out.driven) ||
        !reader.read_bool("handbrake", out.handbrake) ||
        !reader.read_float("brake_torque", out.brake_torque) ||
        !reader.read_float("handbrake_torque", out.handbrake_torque) ||
        !reader.read_float("max_steer_angle", out.max_steer_angle) ||
        !reader.read_float("tire_friction", out.tire_friction) ||
        !reader.read_float("tire_max_friction", out.tire_max_friction) ||
        !reader.read_float("wheel_mass", out.wheel_mass) ||
        !reader.read_float("wheel_angular_damping", out.wheel_angular_damping)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

// JCPhysicsVehicleEngineDesc <- Dictionary. gear_ratios is an Array of at most
// kJCVehicleMaxGears numbers (gear_count is a separate field; the world
// validates the authored entries).
bool dict_to_vehicle_engine(const Dictionary &dict, just_godot::JCPhysicsVehicleEngineDesc &out,
                            std::string &reason) {
    FieldReader reader(dict);
    std::uint32_t gear_ratio_count = 0;
    if (!reader.read_float("peak_torque", out.peak_torque) ||
        !reader.read_float("torque_at_min", out.torque_at_min) ||
        !reader.read_float("torque_at_max", out.torque_at_max) ||
        !reader.read_float("resistance_at_min", out.resistance_at_min) ||
        !reader.read_float("resistance_at_opt", out.resistance_at_opt) ||
        !reader.read_float("resistance_at_max", out.resistance_at_max) ||
        !reader.read_float("rpm_min", out.rpm_min) || !reader.read_float("rpm_opt", out.rpm_opt) ||
        !reader.read_float("rpm_max", out.rpm_max) ||
        !reader.read_float("clutch_slip_rpm", out.clutch_slip_rpm) ||
        !reader.read_float("primary_ratio", out.primary_ratio) ||
        !reader.read_float("reverse_ratio", out.reverse_ratio) ||
        !reader.read_float("upshift_rpm", out.upshift_rpm) ||
        !reader.read_float("downshift_rpm", out.downshift_rpm) ||
        !reader.read_float("clutch_delay", out.clutch_delay) ||
        !reader.read_uint32("gear_count", out.gear_count) ||
        !reader.read_float_array("gear_ratios", out.gear_ratios.data(), out.gear_ratios.size(),
                                 gear_ratio_count)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

// Reads an optional Dictionary field; absent leaves `out` untouched.
bool read_dict_field(const Dictionary &dict, const char *key, Dictionary &out) {
    const Variant value = dict.get(StringName(key), Variant());
    if (value.get_type() == Variant::NIL) {
        return true;
    }
    if (value.get_type() != Variant::DICTIONARY) {
        return false;
    }
    out = static_cast<Dictionary>(value);
    return true;
}

// JCPhysicsVehicleDesc <- Dictionary. The chassis goes through the body
// parser above; wheels must be exactly four Dictionaries when present.
just_godot::JCResult<just_godot::JCPhysicsVehicleDesc>
dict_to_vehicle_desc(const Dictionary &desc) {
    using Res = just_godot::JCResult<just_godot::JCPhysicsVehicleDesc>;
    just_godot::JCPhysicsVehicleDesc out;
    FieldReader reader(desc);
    std::string drive_mode = "native";
    if (!reader.read_vector3("up", out.up) || !reader.read_vector3("forward", out.forward) ||
        !reader.read_float("max_pitch_roll_angle", out.max_pitch_roll_angle) ||
        !reader.read_string("drive_mode", drive_mode)) {
        return bridge_error<just_godot::JCPhysicsVehicleDesc>(reader.reason());
    }
    if (drive_mode == "native") {
        out.drive_mode = just_godot::JCPhysicsVehicleDriveMode::native;
    } else if (drive_mode == "jolt_engine") {
        out.drive_mode = just_godot::JCPhysicsVehicleDriveMode::jolt_engine;
    } else {
        return bridge_error<just_godot::JCPhysicsVehicleDesc>(
            "vehicle description key 'drive_mode' must be one of native/jolt_engine (got '" +
            drive_mode + "')");
    }

    Dictionary chassis;
    if (!read_dict_field(desc, "chassis", chassis)) {
        return bridge_error<just_godot::JCPhysicsVehicleDesc>(
            "vehicle description key 'chassis' must be a Dictionary");
    }
    if (!chassis.is_empty()) {
        auto parsed = dict_to_body_desc(chassis);
        if (!parsed.has_value()) {
            return Res::err(std::move(parsed.error()));
        }
        out.chassis = std::move(parsed.value());
    }

    Dictionary engine;
    if (!read_dict_field(desc, "engine", engine)) {
        return bridge_error<just_godot::JCPhysicsVehicleDesc>(
            "vehicle description key 'engine' must be a Dictionary");
    }
    if (!engine.is_empty()) {
        std::string reason;
        if (!dict_to_vehicle_engine(engine, out.engine, reason)) {
            return bridge_error<just_godot::JCPhysicsVehicleDesc>("engine: " + reason);
        }
    }

    const Variant wheels_value = desc.get(StringName("wheels"), Variant());
    if (wheels_value.get_type() != Variant::NIL) {
        if (wheels_value.get_type() != Variant::ARRAY ||
            static_cast<Array>(wheels_value).size() != 4) {
            return bridge_error<just_godot::JCPhysicsVehicleDesc>(
                "vehicle description key 'wheels' must be an Array of exactly 4 Dictionaries");
        }
        const Array wheels = static_cast<Array>(wheels_value);
        for (int64_t i = 0; i < 4; ++i) {
            const Variant wheel_value = wheels[i];
            if (wheel_value.get_type() != Variant::DICTIONARY) {
                return bridge_error<just_godot::JCPhysicsVehicleDesc>(
                    "vehicle description key 'wheels' must be an Array of exactly 4 Dictionaries");
            }
            std::string reason;
            if (!dict_to_vehicle_wheel(static_cast<Dictionary>(wheel_value),
                                       out.wheels[static_cast<std::size_t>(i)], reason)) {
                return bridge_error<just_godot::JCPhysicsVehicleDesc>(
                    "wheels[" + std::to_string(i) + "]: " + reason);
            }
        }
    }
    return Res::ok(std::move(out));
}

// JCPhysicsVehicleInput <- Dictionary (absent keys keep the zero defaults).
bool dict_to_vehicle_input(const Dictionary &input, just_godot::JCPhysicsVehicleInput &out,
                           std::string &reason) {
    FieldReader reader(input);
    if (!reader.read_float("throttle", out.throttle) ||
        !reader.read_float("steering", out.steering) || !reader.read_float("brake", out.brake) ||
        !reader.read_bool("handbrake", out.handbrake)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

// JCVehicleEngineState <- Dictionary (absent keys keep the zero defaults).
bool dict_to_engine_state(const Dictionary &state, just_godot::JCVehicleEngineState &out,
                          std::string &reason) {
    FieldReader reader(state);
    if (!reader.read_float("engine_rpm", out.engine_rpm) ||
        !reader.read_float("clutch_slip_rpm", out.clutch_slip_rpm) ||
        !reader.read_float("clutch_transmitted_torque", out.clutch_transmitted_torque) ||
        !reader.read_i32("current_gear", out.current_gear)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

// JCPhysicsVehicleEngineOutput <- Dictionary.
bool dict_to_engine_output(const Dictionary &output, just_godot::JCPhysicsVehicleEngineOutput &out,
                           std::string &reason) {
    FieldReader reader(output);
    if (!reader.read_float("axle_force", out.axle_force) ||
        !reader.read_float("engine_omega", out.engine_omega)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

Array float_array3(const std::array<float, 3> &values) {
    Array array;
    for (const float value : values) {
        array.push_back(value);
    }
    return array;
}

Array float_array4(const std::array<float, 4> &values) {
    Array array;
    for (const float value : values) {
        array.push_back(value);
    }
    return array;
}

Dictionary engine_state_to_dict(const just_godot::JCVehicleEngineState &state) {
    Dictionary dict;
    dict["engine_rpm"] = state.engine_rpm;
    dict["clutch_slip_rpm"] = state.clutch_slip_rpm;
    dict["clutch_transmitted_torque"] = state.clutch_transmitted_torque;
    dict["current_gear"] = static_cast<int64_t>(state.current_gear);
    return dict;
}

Dictionary engine_output_to_dict(const just_godot::JCPhysicsVehicleEngineOutput &output) {
    Dictionary dict;
    dict["axle_force"] = output.axle_force;
    dict["engine_omega"] = output.engine_omega;
    return dict;
}

// JCPhysicsVehicleState -> Dictionary (every field of the readback).
Dictionary vehicle_state_to_dict(const just_godot::JCPhysicsVehicleState &state) {
    Dictionary dict;
    dict["position"] = float_array3(state.transform.position);
    dict["rotation"] = float_array4(state.transform.rotation);
    dict["linear_velocity"] = float_array3(state.linear_velocity);
    Array wheels;
    for (const just_godot::JCPhysicsVehicleWheelState &wheel : state.wheels) {
        Dictionary entry;
        entry["contact"] = wheel.contact;
        entry["suspension_length"] = wheel.suspension_length;
        entry["angular_velocity"] = wheel.angular_velocity;
        entry["steer_angle"] = wheel.steer_angle;
        wheels.push_back(entry);
    }
    dict["wheels"] = wheels;
    dict["suspension_frequency_hz"] = float_array4(state.suspension_frequency_hz);
    dict["suspension_damping_ratio"] = float_array4(state.suspension_damping_ratio);
    dict["grounded_wheels"] = static_cast<int64_t>(state.grounded_wheels);
    dict["chassis_active"] = state.chassis_active;
    dict["engine_state"] = engine_state_to_dict(state.engine_state);
    dict["engine_output"] = engine_output_to_dict(state.engine_output);
    dict["drive_mode"] =
        String(state.drive_mode == just_godot::JCPhysicsVehicleDriveMode::native ? "native"
                                                                                 : "jolt_engine");
    dict["clutch_strength"] = state.clutch_strength;
    dict["clutch_strength_derived"] = state.clutch_strength_derived;
    dict["clutch_slip_rpm"] = state.clutch_slip_rpm;
    return dict;
}

// JCStaticBoxDesc <- Dictionary. All three fields default to the struct
// defaults (zero centre/extents, identity rotation), which the world's
// positivity checks then reject — a usable static box always supplies
// center, half_extents and rotation.
just_godot::JCResult<just_godot::JCStaticBoxDesc> dict_to_static_box_desc(const Dictionary &desc) {
    just_godot::JCStaticBoxDesc out;
    FieldReader reader(desc);
    if (!reader.read_vector3("center", out.center) ||
        !reader.read_vector3("half_extents", out.half_extents) ||
        !reader.read_vector4("rotation", out.rotation)) {
        return bridge_error<just_godot::JCStaticBoxDesc>(reader.reason());
    }
    return just_godot::JCResult<just_godot::JCStaticBoxDesc>::ok(std::move(out));
}

// JCCapsuleState <- Dictionary (absent keys keep the zero-state defaults).
bool dict_to_capsule_state(const Dictionary &state, just_godot::JCCapsuleState &out,
                           std::string &reason) {
    FieldReader reader(state);
    if (!reader.read_vector3("position", out.position) ||
        !reader.read_vector3("velocity", out.velocity) ||
        !reader.read_bool("grounded", out.grounded)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

// JCCapsuleInput <- Dictionary (absent keys keep the no-move defaults). The
// "direction" key maps to the controller's desired_direction field (its y
// component is ignored by the controller).
bool dict_to_capsule_input(const Dictionary &input, just_godot::JCCapsuleInput &out,
                           std::string &reason) {
    FieldReader reader(input);
    if (!reader.read_vector3("direction", out.desired_direction) ||
        !reader.read_bool("running", out.running) || !reader.read_bool("jump", out.jump)) {
        reason = reader.reason();
        return false;
    }
    return true;
}

// One JCCapsuleState as {position: Array[3], velocity: Array[3], grounded}.
Dictionary capsule_state_to_dict(const just_godot::JCCapsuleState &state) {
    Dictionary dict;
    Array position;
    for (const float value : state.position) {
        position.push_back(value);
    }
    Array velocity;
    for (const float value : state.velocity) {
        velocity.push_back(value);
    }
    dict["position"] = position;
    dict["velocity"] = velocity;
    dict["grounded"] = state.grounded;
    return dict;
}

// A transform as {position: Array[3], rotation: Array[4]} (the
// JCPhysicsBodyTransform layout: x/y/z position, x/y/z/w quaternion).
Dictionary transform_to_dict(const just_godot::JCPhysicsBodyTransform &transform) {
    Dictionary dict;
    Array position;
    for (const float value : transform.position) {
        position.push_back(value);
    }
    Array rotation;
    for (const float value : transform.rotation) {
        rotation.push_back(value);
    }
    dict["position"] = position;
    dict["rotation"] = rotation;
    return dict;
}

// A handle/id argument validated into the substrate's uint32 range. Negative
// or above-uint32 values are rejected, never wrapped.
bool handle_in_range(int64_t handle) {
    return handle >= 0 && handle <= static_cast<int64_t>(std::numeric_limits<std::uint32_t>::max());
}

std::span<const std::uint8_t> span_from_packed(const PackedByteArray &bytes) {
    return bytes.size() > 0
               ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
               : std::span<const std::uint8_t>{};
}

} // namespace

void JCPhysicsBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("add_body", "desc"), &JCPhysicsBridge::add_body);
    ClassDB::bind_method(D_METHOD("step"), &JCPhysicsBridge::step);
    ClassDB::bind_method(D_METHOD("get_transform", "handle"), &JCPhysicsBridge::get_transform);
    ClassDB::bind_method(D_METHOD("body_count"), &JCPhysicsBridge::body_count);
    ClassDB::bind_method(D_METHOD("set_gravity", "gravity"), &JCPhysicsBridge::set_gravity);
    ClassDB::bind_method(D_METHOD("gravity"), &JCPhysicsBridge::gravity);
    ClassDB::bind_method(D_METHOD("add_vehicle", "desc"), &JCPhysicsBridge::add_vehicle);
    ClassDB::bind_method(D_METHOD("add_sea_chassis", "desc"), &JCPhysicsBridge::add_sea_chassis);
    ClassDB::bind_method(D_METHOD("sea_chassis_state", "handle"),
                         &JCPhysicsBridge::sea_chassis_state);
    ClassDB::bind_method(D_METHOD("vehicle_count"), &JCPhysicsBridge::vehicle_count);
    ClassDB::bind_method(D_METHOD("set_vehicle_input", "handle", "input"),
                         &JCPhysicsBridge::set_vehicle_input);
    ClassDB::bind_method(D_METHOD("set_vehicle_engine_state", "handle", "state"),
                         &JCPhysicsBridge::set_vehicle_engine_state);
    ClassDB::bind_method(D_METHOD("set_vehicle_engine_output", "handle", "output"),
                         &JCPhysicsBridge::set_vehicle_engine_output);
    ClassDB::bind_method(D_METHOD("get_vehicle_state", "handle"),
                         &JCPhysicsBridge::get_vehicle_state);
    ClassDB::bind_method(D_METHOD("add_capsule_static_box", "desc"),
                         &JCPhysicsBridge::add_capsule_static_box);
    ClassDB::bind_method(D_METHOD("capsule_static_box_count"),
                         &JCPhysicsBridge::capsule_static_box_count);
    ClassDB::bind_method(D_METHOD("create_capsule", "radius", "height"),
                         &JCPhysicsBridge::create_capsule);
    ClassDB::bind_method(D_METHOD("capsule_count"), &JCPhysicsBridge::capsule_count);
    ClassDB::bind_method(D_METHOD("set_capsule_state", "id", "state"),
                         &JCPhysicsBridge::set_capsule_state);
    ClassDB::bind_method(D_METHOD("capsule_state", "id"), &JCPhysicsBridge::capsule_state);
    ClassDB::bind_method(D_METHOD("capsule_step", "id", "input"), &JCPhysicsBridge::capsule_step);
    ClassDB::bind_method(D_METHOD("populate_from_pfx", "bytes"),
                         &JCPhysicsBridge::populate_from_pfx);
}

Dictionary JCPhysicsBridge::add_body(const Dictionary &desc) {
    Dictionary result;
    result["handle"] = static_cast<int64_t>(-1);
    result["error"] = Dictionary();

    const auto parsed = dict_to_body_desc(desc);
    if (!parsed.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    const auto added = session_.add_body(parsed.value());
    if (!added.has_value()) {
        // The world's own structured error (invalid_argument/unsupported);
        // the world is unchanged on rejection.
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(added.error());
        return result;
    }
    result["disposition"] = String("ok");
    result["handle"] = static_cast<int64_t>(added.value());
    return result;
}

bool JCPhysicsBridge::step() {
    return session_.step();
}

Dictionary JCPhysicsBridge::get_transform(int64_t handle) {
    Dictionary result;
    result["position"] = Array();
    result["rotation"] = Array();
    result["error"] = Dictionary();
    if (!handle_in_range(handle)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "handle must be in 0..4294967295"});
        return result;
    }
    const auto transform = session_.get_transform(static_cast<std::uint32_t>(handle));
    if (!transform.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(transform.error());
        return result;
    }
    result["disposition"] = String("ok");
    const Dictionary values = transform_to_dict(transform.value());
    result["position"] = values["position"];
    result["rotation"] = values["rotation"];
    return result;
}

int64_t JCPhysicsBridge::body_count() const {
    return static_cast<int64_t>(session_.body_count());
}

Dictionary JCPhysicsBridge::set_gravity(const Array &gravity) {
    Dictionary result;
    result["error"] = Dictionary();
    std::array<float, 3> parsed{};
    if (gravity.size() != 3) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "gravity must be an Array of 3 numbers"});
        return result;
    }
    for (int64_t i = 0; i < 3; ++i) {
        const Variant element = gravity[i];
        if (!is_numeric(element)) {
            result["disposition"] = String("error");
            result["error"] = make_error_dictionary(
                just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                    "gravity must be an Array of 3 numbers"});
            return result;
        }
        parsed[static_cast<std::size_t>(i)] = variant_to_float(element);
    }
    if (!session_.set_gravity(parsed)) {
        // The session guard: a non-finite component mutates nothing.
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "gravity components must be finite"});
        return result;
    }
    result["disposition"] = String("ok");
    return result;
}

Array JCPhysicsBridge::gravity() const {
    Array array;
    for (const float value : session_.gravity()) {
        array.push_back(value);
    }
    return array;
}

Dictionary JCPhysicsBridge::add_vehicle(const Dictionary &desc) {
    Dictionary result;
    result["handle"] = static_cast<int64_t>(-1);
    result["error"] = Dictionary();
    const auto parsed = dict_to_vehicle_desc(desc);
    if (!parsed.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    const auto added = session_.add_vehicle(parsed.value());
    if (!added.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(added.error());
        return result;
    }
    result["disposition"] = String("ok");
    result["handle"] = static_cast<int64_t>(added.value());
    return result;
}

int64_t JCPhysicsBridge::vehicle_count() const {
    return static_cast<int64_t>(session_.vehicle_count());
}

Dictionary JCPhysicsBridge::set_vehicle_input(int64_t handle, const Dictionary &input) {
    Dictionary result;
    result["error"] = Dictionary();
    if (!handle_in_range(handle)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "vehicle handle must be in 0..4294967295"});
        return result;
    }
    just_godot::JCPhysicsVehicleInput parsed{};
    std::string reason;
    if (!dict_to_vehicle_input(input, parsed, reason)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0, reason});
        return result;
    }
    session_.set_vehicle_input(static_cast<std::uint32_t>(handle), parsed);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCPhysicsBridge::set_vehicle_engine_state(int64_t handle, const Dictionary &state) {
    Dictionary result;
    result["error"] = Dictionary();
    if (!handle_in_range(handle)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "vehicle handle must be in 0..4294967295"});
        return result;
    }
    just_godot::JCVehicleEngineState parsed{};
    std::string reason;
    if (!dict_to_engine_state(state, parsed, reason)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0, reason});
        return result;
    }
    session_.set_vehicle_engine_state(static_cast<std::uint32_t>(handle), parsed);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCPhysicsBridge::set_vehicle_engine_output(int64_t handle, const Dictionary &output) {
    Dictionary result;
    result["error"] = Dictionary();
    if (!handle_in_range(handle)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "vehicle handle must be in 0..4294967295"});
        return result;
    }
    just_godot::JCPhysicsVehicleEngineOutput parsed{};
    std::string reason;
    if (!dict_to_engine_output(output, parsed, reason)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0, reason});
        return result;
    }
    session_.set_vehicle_engine_output(static_cast<std::uint32_t>(handle), parsed);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCPhysicsBridge::get_vehicle_state(int64_t handle) {
    Dictionary result;
    result["position"] = Array();
    result["rotation"] = Array();
    result["wheels"] = Array();
    result["suspension_frequency_hz"] = Array();
    result["suspension_damping_ratio"] = Array();
    result["grounded_wheels"] = static_cast<int64_t>(0);
    result["chassis_active"] = false;
    result["engine_state"] = Dictionary();
    result["engine_output"] = Dictionary();
    result["drive_mode"] = String("native");
    result["clutch_strength"] = 0.0f;
    result["clutch_strength_derived"] = 0.0f;
    result["clutch_slip_rpm"] = 0.0f;
    result["error"] = Dictionary();
    if (!handle_in_range(handle)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "vehicle handle must be in 0..4294967295"});
        return result;
    }
    const auto state = session_.get_vehicle_state(static_cast<std::uint32_t>(handle));
    if (!state.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(state.error());
        return result;
    }
    result["disposition"] = String("ok");
    const Dictionary values = vehicle_state_to_dict(state.value());
    const Array keys = values.keys();
    for (int64_t i = 0; i < keys.size(); ++i) {
        const Variant key = keys[i];
        result[key] = values[key];
    }
    return result;
}

Dictionary JCPhysicsBridge::add_sea_chassis(const Dictionary &desc) {
    Dictionary result;
    result["handle"] = static_cast<int64_t>(-1);
    result["error"] = Dictionary();
    const auto parsed = dict_to_sea_chassis_desc(desc);
    if (!parsed.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    const auto added = session_.add_sea_chassis(parsed.value());
    if (!added.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(added.error());
        return result;
    }
    result["disposition"] = String("ok");
    result["handle"] = static_cast<int64_t>(added.value());
    return result;
}

Dictionary JCPhysicsBridge::sea_chassis_state(int64_t handle) {
    Dictionary result;
    result["position"] = Array();
    result["rotation"] = Array();
    result["gravity_factor"] = 0.0f;
    result["mass"] = 0.0f;
    result["error"] = Dictionary();
    if (!handle_in_range(handle)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "body handle must be in 0..4294967295"});
        return result;
    }
    const auto body = static_cast<std::uint32_t>(handle);
    const auto transform = session_.get_transform(body);
    const auto gravity_factor = session_.body_gravity_factor(body);
    const auto mass = session_.body_mass(body);
    if (!transform.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(transform.error());
        return result;
    }
    if (!gravity_factor.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(gravity_factor.error());
        return result;
    }
    if (!mass.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(mass.error());
        return result;
    }
    result["disposition"] = String("ok");
    const Dictionary values = transform_to_dict(transform.value());
    result["position"] = values["position"];
    result["rotation"] = values["rotation"];
    result["gravity_factor"] = gravity_factor.value();
    result["mass"] = mass.value();
    return result;
}

Dictionary JCPhysicsBridge::add_capsule_static_box(const Dictionary &desc) {
    Dictionary result;
    result["handle"] = static_cast<int64_t>(-1);
    result["error"] = Dictionary();
    const auto parsed = dict_to_static_box_desc(desc);
    if (!parsed.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    const auto added = session_.add_capsule_static_box(parsed.value());
    if (!added.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(added.error());
        return result;
    }
    result["disposition"] = String("ok");
    result["handle"] = static_cast<int64_t>(added.value());
    return result;
}

int64_t JCPhysicsBridge::capsule_static_box_count() const {
    return static_cast<int64_t>(session_.capsule_static_box_count());
}

Dictionary JCPhysicsBridge::create_capsule(double radius, double height) {
    Dictionary result;
    result["id"] = static_cast<int64_t>(-1);
    result["error"] = Dictionary();
    // Narrow double -> float once; the controller's create() rejects
    // non-finite or non-positive dimensions (a NaN/inf double narrows to a
    // non-finite float and is rejected, never coerced).
    const auto created =
        session_.create_capsule(static_cast<float>(radius), static_cast<float>(height));
    if (!created.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(created.error());
        return result;
    }
    result["disposition"] = String("ok");
    result["id"] = static_cast<int64_t>(created.value());
    return result;
}

int64_t JCPhysicsBridge::capsule_count() const {
    return static_cast<int64_t>(session_.capsule_count());
}

Dictionary JCPhysicsBridge::set_capsule_state(int64_t id, const Dictionary &state) {
    Dictionary result;
    result["error"] = Dictionary();
    if (!handle_in_range(id)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "capsule id must be in 0..4294967295"});
        return result;
    }
    just_godot::JCCapsuleState parsed{};
    std::string reason;
    if (!dict_to_capsule_state(state, parsed, reason)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0, reason});
        return result;
    }
    if (!session_.set_capsule_state(static_cast<std::uint32_t>(id), parsed)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "physics_session", 0, "unknown capsule id"});
        return result;
    }
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCPhysicsBridge::capsule_state(int64_t id) const {
    if (!handle_in_range(id)) {
        return Dictionary();
    }
    const just_godot::JCCapsuleState *state =
        session_.capsule_state(static_cast<std::uint32_t>(id));
    if (state == nullptr) {
        return Dictionary();
    }
    return capsule_state_to_dict(*state);
}

Dictionary JCPhysicsBridge::capsule_step(int64_t id, const Dictionary &input) {
    Dictionary result;
    result["stepped_up"] = false;
    result["snapped_down"] = false;
    result["blocked"] = false;
    result["error"] = Dictionary();
    if (!handle_in_range(id)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0,
                                "capsule id must be in 0..4294967295"});
        result["state"] = capsule_state_to_dict(just_godot::JCCapsuleState{});
        return result;
    }
    just_godot::JCCapsuleInput parsed{};
    std::string reason;
    if (!dict_to_capsule_input(input, parsed, reason)) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "physics_bridge", 0, reason});
        result["state"] = capsule_state_to_dict(just_godot::JCCapsuleState{});
        return result;
    }
    const auto stepped = session_.capsule_step(static_cast<std::uint32_t>(id), parsed);
    if (!stepped.has_value()) {
        // Unknown id or a non-finite input/state: nothing mutated; the state
        // key carries the unchanged zero state.
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(stepped.error());
        result["state"] = capsule_state_to_dict(just_godot::JCCapsuleState{});
        return result;
    }
    result["disposition"] = String("ok");
    result["state"] = capsule_state_to_dict(stepped.value().state);
    result["stepped_up"] = stepped.value().stepped_up;
    result["snapped_down"] = stepped.value().snapped_down;
    result["blocked"] = stepped.value().blocked;
    return result;
}

Dictionary JCPhysicsBridge::populate_from_pfx(const PackedByteArray &bytes) {
    Dictionary result;
    result["bodies_planned"] = static_cast<int64_t>(0);
    result["bodies_created"] = static_cast<int64_t>(0);
    result["created"] = Array();
    result["skipped"] = Array();
    result["error"] = Dictionary();

    const auto populated = session_.populate_from_pfx(span_from_packed(bytes), "physics_bridge");
    if (!populated.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(populated.error());
        return result;
    }
    const just_godot::JCPhysicsPopulateSummary &summary = populated.value();
    result["disposition"] = String("ok");
    result["bodies_planned"] = static_cast<int64_t>(summary.bodies_planned);
    result["bodies_created"] = static_cast<int64_t>(summary.bodies_created);
    // created/skipped are ordered vectors (creation order / plan order); no
    // map-iteration order leaks into the output.
    Array created;
    for (std::size_t i = 0; i < summary.created_handles.size(); ++i) {
        Dictionary entry;
        entry["handle"] = static_cast<int64_t>(summary.created_handles[i]);
        entry["object"] = i < summary.created_objects.size()
                              ? static_cast<int64_t>(summary.created_objects[i])
                              : static_cast<int64_t>(-1);
        created.push_back(entry);
    }
    result["created"] = created;
    Array skipped;
    for (const auto &entry : summary.skipped) {
        Dictionary item;
        item["object"] = static_cast<int64_t>(entry.first);
        item["reason"] = string_from_view(entry.second);
        skipped.push_back(item);
    }
    result["skipped"] = skipped;
    return result;
}

} // namespace godot
