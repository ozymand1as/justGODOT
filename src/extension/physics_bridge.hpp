#pragma once

#include "physics/capsule_controller.hpp"
#include "physics/jc_physics_world.hpp"
#include "physics/pfx_shape_mapping.hpp"

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// Physics bridge — the Godot-facing seam over the deterministic physics
// substrate (docs/implementation-plan.md sections 1.3/6.5/7.x;
// docs/decoding-reference.md sections 7.7/7.9/7.10).
//
// Provenance (plan section 1.3): the substrate is existing open software —
// JCPhysicsWorld is the pinned JoltPhysics v5.7.0 world with the
// stable-ordering patch (jc_physics_world.hpp), JCCapsuleController is the
// decoded section 7.10 kinematic capsule controller (capsule_controller.hpp)
// and jc_pfx_populate_world is the decoded PFX shape mapping
// (pfx_shape_mapping.hpp). This bridge adds only ownership and Godot
// Dictionary mapping on top: it forwards every call unchanged and invents no
// field, constant or policy of its own. The only bridge-level conventions
// are the Dictionary field names below (which mirror the substrate struct
// fields exactly) and the rejection rules for malformed Dictionaries
// (structured errors, never coercion, never a crash).
//
// Layering (same pattern as the mission bridge):
//
// - A pure session seam (namespace just_godot, no Godot types):
//   JCPhysicsSession owns one JCPhysicsWorld plus, lazily, one
//   JCCapsuleCollisionWorld and the capsule controllers created from it. It
//   exposes the rigid-body world, the capsule subsystem and the PFX populate
//   path with the substrate's own typed arguments and JCResult errors. It is
//   unit-tested without a running engine (tests/cpp/test_physics_bridge.cpp).
// - The Godot-facing JCPhysicsBridge class: a stateful RefCounted that wraps
//   one session and maps JCPhysicsBodyDesc / JCCapsuleState /
//   JCCapsuleInput / transforms to/from Godot Dictionaries. Its behaviour is
//   covered by the headless extension smoke test.
//
// Determinism (plan sections 7.3/7.9/9.3): the bridge forwards every call to
// the session unchanged. No wall clock, no randomness, no hidden globals and
// no map-iteration order in any output (created/skipped PFX reports come from
// ordered vectors in plan/creation order). Identical add_body/step sequences
// therefore produce bit-identical transforms — the substrate's own
// guarantee, which the bridge does not dilute.
//
// Errors: the substrate reports structured JCError values (invalid_argument /
// out_of_range / unsupported / malformed); the bridge surfaces them as the
// same {code, source, offset, reason, formatted} Dictionary the other bridges
// use, plus a "disposition" key. Bridge-level rejections (a wrong-typed or
// mis-sized Dictionary key, a negative handle) are invalid_argument errors
// sourced "physics_bridge" and never mutate state. Malformed input never
// crashes: every entry point returns a structured result.
//
// Threading: main-thread only, like every other bridge. The worlds underneath
// are single-threaded and not reentrant; calling these methods from a worker
// thread or from inside another call is undefined.
// ---------------------------------------------------------------------------

namespace just_godot {

// Stateful per-instance physics session: owns one rigid-body JCPhysicsWorld
// and, lazily (on the first capsule call), one JCCapsuleCollisionWorld plus
// the JCCapsuleControllers created from it. The collision world lives behind
// a unique_ptr because the controllers borrow its address; the controllers
// live behind unique_ptrs so their ids (indices) stay stable for the session
// lifetime — neither substrate has a removal API at this stage.
//
// Every method forwards to the substrate; the contracts below are the
// substrate's (jc_physics_world.hpp, capsule_controller.hpp,
// pfx_shape_mapping.hpp) and are not re-stated in full here.
//
// Move-only (the world is move-only); default-constructible (the world
// constructor is infallible). Not copyable.
class JCPhysicsSession {
public:
    JCPhysicsSession() = default;

    JCPhysicsSession(const JCPhysicsSession &) = delete;
    JCPhysicsSession &operator=(const JCPhysicsSession &) = delete;
    JCPhysicsSession(JCPhysicsSession &&) = default;
    JCPhysicsSession &operator=(JCPhysicsSession &&) = default;

    // --- Rigid-body world (forwards to JCPhysicsWorld) ----------------------

    // Adds one body per the JCPhysicsBodyDesc contract and returns its
    // handle. Errors (invalid_argument/unsupported): the world's own —
    // non-finite floats, non-positive dimensions/mass, full pool, or a Jolt
    // rejection. The description is never mutated.
    [[nodiscard]] JCResult<std::uint32_t> add_body(const JCPhysicsBodyDesc &desc);

    // Advances the simulation by exactly one fixed kJCPhysicsWorldDefaultDt
    // tick. False when Jolt reported a cache-full condition (see
    // JCPhysicsWorld::step); there is no other failure path.
    bool step();

    // Transform snapshot of one body. Errors (out_of_range): handle >=
    // body_count().
    [[nodiscard]] JCResult<JCPhysicsBodyTransform> get_transform(std::uint32_t handle) const;

    // Number of bodies added so far (handles 0..body_count()-1 are valid).
    [[nodiscard]] std::size_t body_count() const noexcept { return world_.body_count(); }

    // --- Vehicle constraint (W7.3; forwards to JCPhysicsWorld) --------------

    // Adds one land vehicle per the JCPhysicsVehicleDesc contract and returns
    // its vehicle handle. The chassis goes through add_body (it counts toward
    // the body pool); errors are the world's (invalid_argument/unsupported).
    [[nodiscard]] JCResult<std::uint32_t> add_vehicle(const JCPhysicsVehicleDesc &desc);

    // Number of vehicles added so far (handles 0..vehicle_count()-1 valid).
    [[nodiscard]] std::size_t vehicle_count() const noexcept { return world_.vehicle_count(); }

    // Sets one driver input frame (the native +1 = right steering convention;
    // the world negates it at the Jolt call site only). An out-of-range handle
    // is the world's documented no-op.
    void set_vehicle_input(std::uint32_t handle, const JCPhysicsVehicleInput &input);

    // Carries the native engine model's checkpoint state (RPM/gear/clutch
    // slip/torque). Out-of-range handle: documented no-op.
    void set_vehicle_engine_state(std::uint32_t handle, const JCVehicleEngineState &state);

    // Wires the native engine model's axle force/omega into the vehicle.
    // Out-of-range handle: documented no-op.
    void set_vehicle_engine_output(std::uint32_t handle,
                                   const JCPhysicsVehicleEngineOutput &output);

    // Full vehicle readback. Errors (out_of_range): handle >= vehicle_count().
    [[nodiscard]] JCResult<JCPhysicsVehicleState> get_vehicle_state(std::uint32_t handle) const;

    // --- W8.1 sea chassis (forwards to JCPhysicsWorld) -----------------------
    // Adds one sea-chassis dynamic body (decoded COM pivot, OffsetCenterOfMass
    // Shape, verbatim tensor, mGravityFactor 9.82/22) and returns its body
    // handle. Errors are the world's (invalid_argument/unsupported).
    [[nodiscard]] JCResult<std::uint32_t> add_sea_chassis(const JCPhysicsSeaChassisDesc &desc);
    // Jolt MotionProperties read-backs of one body. Errors (out_of_range).
    [[nodiscard]] JCResult<float> body_gravity_factor(std::uint32_t handle) const;
    [[nodiscard]] JCResult<float> body_mass(std::uint32_t handle) const;

    // Overrides the gravity vector (m/s^2). The world uses components
    // verbatim with no validation, so the session checks finiteness here and
    // returns false (no mutation) for a non-finite component. Default:
    // kJCPhysicsWorldDefaultGravity.
    [[nodiscard]] bool set_gravity(const std::array<float, 3> &gravity) noexcept;

    // The current gravity vector (m/s^2).
    [[nodiscard]] std::array<float, 3> gravity() const noexcept { return world_.gravity(); }

    // --- Capsule subsystem (lazy collision world + controllers) -------------

    // Adds one static box/OBB proxy to the capsule collision world (created
    // on demand) and returns its handle (index into the box list, stable for
    // the session lifetime). Errors (invalid_argument): the
    // JCStaticBoxDesc contract — non-finite floats, non-positive half
    // extents, a zero-length rotation, or the full box pool.
    [[nodiscard]] JCResult<std::uint32_t> add_capsule_static_box(const JCStaticBoxDesc &desc);

    // Number of capsule static boxes added so far (0 until the collision
    // world exists). Iteration order for collision resolution is this
    // insertion order (deterministic).
    [[nodiscard]] std::size_t capsule_static_box_count() const noexcept;

    // Creates one kinematic capsule controller over the session collision
    // world (created on demand) with the given decoded dimensions and
    // returns its id (index into the controller list, stable for the session
    // lifetime). Errors (invalid_argument): radius/height non-finite or
    // non-positive. The controller starts at the origin state with the
    // decoded cylinder half-height jc_capsule_cylinder_half_height(height,
    // radius).
    [[nodiscard]] JCResult<std::uint32_t> create_capsule(float radius, float height);

    // Replaces one capsule's state wholesale (spawn/restore). Precondition
    // (the controller's contract): every float in position/velocity is
    // finite — a non-finite state is stored verbatim and rejected at the
    // next capsule_step with invalid_argument (no mutation). Returns false
    // (no mutation) for an unknown id.
    bool set_capsule_state(std::uint32_t id, const JCCapsuleState &state) noexcept;

    // Advances one capsule by exactly one fixed kJCCapsuleFixedDt tick and
    // returns the new state plus the stepped_up/snapped_down/blocked flags.
    // Errors (invalid_argument): unknown id, or any non-finite component of
    // the input direction or of the current state; a rejected step mutates
    // nothing.
    [[nodiscard]] JCResult<JCCapsuleStepResult> capsule_step(std::uint32_t id,
                                                             const JCCapsuleInput &input);

    // The current state of one capsule, or nullptr for an unknown id.
    // Position is the capsule centre (the JCCapsuleState contract).
    [[nodiscard]] const JCCapsuleState *capsule_state(std::uint32_t id) const noexcept;

    // Number of capsule controllers created so far.
    [[nodiscard]] std::size_t capsule_count() const noexcept { return capsules_.size(); }

    // --- PFX populate (jc_parse_pfx_graph + jc_pfx_populate_world) ----------

    // Parses `bytes` as a bare tagged PFX payload and creates every mappable
    // body in the session world, in plan order (deterministic). Errors
    // (malformed/unsupported): jc_parse_pfx_graph's structured failures — the
    // world is untouched. Bodies the mapping layer skips (deferred shape
    // classes, unmapped motion bytes, unresolved references) are reported in
    // the summary's `skipped` list with a reason, never errors. The world may
    // already hold bodies: handles continue its list and only still-zero
    // ordinals are stamped.
    [[nodiscard]] JCResult<JCPhysicsPopulateSummary>
    populate_from_pfx(std::span<const std::uint8_t> bytes, std::string_view source = "PFX");

private:
    JCPhysicsWorld world_;
    std::unique_ptr<JCCapsuleCollisionWorld> capsule_world_;
    std::vector<std::unique_ptr<JCCapsuleController>> capsules_;
};

} // namespace just_godot

namespace godot {

// Godot-facing physics bridge: one instance owns one JCPhysicsSession (one
// rigid-body world plus, lazily, one capsule collision world and its
// controllers). Stateful per instance: add_body populates, step advances,
// get_transform inspects; the capsule methods drive the kinematic controller
// by id. Every method is main-thread only.
//
// Field mapping (faithful to jc_physics_world.hpp / capsule_controller.hpp /
// pfx_shape_mapping.hpp; no invented fields):
//
// - A body description Dictionary carries exactly the JCPhysicsBodyDesc
//   fields: "shape" ("box"/"sphere"/"capsule"/"convex_hull"/"compound"),
//   "motion" ("dynamic"/"static" — the enum spelling static_ is a C++
//   keyword), "box_half_extents" (Array[3]), "sphere_radius", "position"
//   (Array[3]), "rotation" (Array[4], x/y/z/w), "mass", "stable_ordinal",
//   "capsule_radius", "capsule_half_height", "capsule_axis_rotation"
//   (Array[4]), "capsule_offset" (Array[3]), "convex_radius",
//   "convex_vertices" (Array[Array[3]]), "compound_children"
//   (Array[Dictionary] with the CompoundChild fields "shape",
//   "half_extents", "radius", "capsule_half_height", "capsule_axis_rotation",
//   "offset", "rotation", "convex_vertices", "convex_radius"),
//   "shape_offset" (Array[3]), "friction", "restitution", "linear_damping",
//   "angular_damping", "linear_velocity" (Array[3]), "angular_velocity"
//   (Array[3]), "provided_inertia" and "inertia_diagonal" (Array[3]).
//   A missing key reads as the JCPhysicsBodyDesc default; a present key with
//   a wrong type or wrong Array size is a structured rejection (never
//   coerced). Value validation (finiteness, positivity) stays with the
//   world, whose errors are surfaced verbatim.
// - get_transform returns {position: Array[3], rotation: Array[4]}.
// - A capsule state Dictionary carries exactly the JCCapsuleState fields:
//   "position" (Array[3], the capsule centre), "velocity" (Array[3]) and
//   "grounded" (bool); missing keys read as the struct defaults (zero state).
// - A capsule input Dictionary carries exactly the JCCapsuleInput fields:
//   "direction" (Array[3]; the y component is ignored by the controller),
//   "running" (bool) and "jump" (bool); missing keys read as the struct
//   defaults (no move, walk, no jump).
// - capsule_step returns {state: Dictionary, stepped_up, snapped_down,
//   blocked: bool} — the JCCapsuleStepResult fields verbatim.
// - populate_from_pfx returns the JCPhysicsPopulateSummary fields:
//   "bodies_planned", "bodies_created", "created" (Array[Dictionary] with
//   "handle"/"object", in creation order) and "skipped" (Array[Dictionary]
//   with "object"/"reason", in plan order).
//
// Result convention: fallible methods return a Dictionary with
// "disposition" ("ok"/"error"), the method's payload keys and, on error, an
// "error" Dictionary {code, source, offset, reason, formatted} (the same
// shape as the other bridges). Infallible inspection methods (body_count,
// capsule_count, capsule_static_box_count, gravity, step, capsule_state)
// return their value directly; capsule_state returns an empty Dictionary for
// an unknown id (the empty-container convention, not an error path).
class JCPhysicsBridge : public RefCounted {
    GDCLASS(JCPhysicsBridge, RefCounted)

protected:
    static void _bind_methods();

public:
    // Adds one body per the body-description contract above and returns
    // {disposition, handle, error}: "handle" is the world handle (>= 0) on
    // "ok", -1 on "error". The description is never mutated; a rejected
    // description never changes the world.
    Dictionary add_body(const Dictionary &desc);

    // Advances the rigid-body world by one fixed 1/120 s tick. False only
    // when Jolt reported a cache-full condition (some contacts were ignored);
    // there is no error path.
    bool step();

    // Returns {disposition, position: Array[3], rotation: Array[4], error}
    // for one body handle. "error" is an empty Dictionary on "ok"; on
    // "error" (out-of-range handle, including negative) position/rotation are
    // empty Arrays.
    Dictionary get_transform(int64_t handle);

    // Number of bodies added so far (handles 0..body_count()-1 are valid).
    int64_t body_count() const;

    // Overrides the gravity vector (m/s^2) and returns {disposition, error}.
    // "gravity" must be an Array of three finite numbers; anything else (or
    // a non-finite component) is a structured rejection with no mutation.
    // Default: (0, -22, 0).
    Dictionary set_gravity(const Array &gravity);

    // The current gravity vector as Array[3] (m/s^2).
    Array gravity() const;

    // Adds one land vehicle (W7.3) and returns {disposition, handle, error}.
    // "desc" carries exactly the JCPhysicsVehicleDesc fields:
    //   "chassis": the body-description Dictionary above;
    //   "up" (Array[3]), "forward" (Array[3]), "max_pitch_roll_angle";
    //   "wheels": Array of exactly four wheel Dictionaries with the
    //     JCPhysicsVehicleWheelDesc fields ("position" Array[3],
    //     "suspension_direction" Array[3], "suspension_force_point_offset"
    //     Array[3], "radius", "width", "suspension_min_length",
    //     "suspension_max_length", "suspension_strength_kn_per_m",
    //     "suspension_damping_kn_s_per_m", "steerable", "driven",
    //     "handbrake", "brake_torque", "handbrake_torque", "max_steer_angle",
    //     "tire_friction", "tire_max_friction", "wheel_mass",
    //     "wheel_angular_damping");
    //   "engine": the JCPhysicsVehicleEngineDesc fields ("peak_torque",
    //     "torque_at_min", "torque_at_max", "resistance_at_min",
    //     "resistance_at_opt", "resistance_at_max", "rpm_min", "rpm_opt",
    //     "rpm_max", "clutch_slip_rpm", "primary_ratio", "reverse_ratio",
    //     "upshift_rpm", "downshift_rpm", "clutch_delay",
    //     "gear_ratios" Array, "gear_count");
    //   "drive_mode": "native" (default) or "jolt_engine".
    // A missing key reads as the struct default; a present key with a wrong
    // type/size is a structured rejection (never coerced). Value validation
    // stays with the world, whose errors are surfaced verbatim.
    Dictionary add_vehicle(const Dictionary &desc);

    // Number of vehicles added so far.
    int64_t vehicle_count() const;

    // Sets one driver input frame and returns {disposition, error}. "input"
    // carries the JCPhysicsVehicleInput fields ("throttle", "steering" with
    // +1 = right, "brake", "handbrake" bool); missing keys read as the struct
    // defaults. Out-of-range handle: the world's documented no-op (still
    // "ok" — the setter has no error path).
    Dictionary set_vehicle_input(int64_t handle, const Dictionary &input);

    // Carries one vehicle's native engine checkpoint state and returns
    // {disposition, error}. "state" carries the JCVehicleEngineState fields
    // ("engine_rpm", "clutch_slip_rpm", "clutch_transmitted_torque",
    // "current_gear" int).
    Dictionary set_vehicle_engine_state(int64_t handle, const Dictionary &state);

    // Wires the native engine model's outputs and returns {disposition,
    // error}. "output" carries "axle_force" and "engine_omega".
    Dictionary set_vehicle_engine_output(int64_t handle, const Dictionary &output);

    // W8.1: adds one sea chassis and returns {disposition, handle, error}.
    // "desc" carries "hull" (a JCPhysicsBodyDesc Dictionary: shape fields) plus
    // optional "mass", "inertia_diagonal" [3], "shape_center_of_mass" [3],
    // "position" [3], "rotation" [4], "gravity_factor", "friction",
    // "restitution", "linear_damping", "angular_damping", "stable_ordinal".
    Dictionary add_sea_chassis(const Dictionary &desc);

    // W8.1: one sea-chassis body readback {disposition, position, rotation,
    // gravity_factor, mass, error}. Errors (out_of_range): the body handle is
    // not a body of this session.
    Dictionary sea_chassis_state(int64_t handle);

    // Returns the JCPhysicsVehicleState readback as {disposition, position:
    // Array[3], rotation: Array[4], linear_velocity: Array[3], wheels: Array of
    // four {contact, suspension_length, angular_velocity, steer_angle},
    // suspension_frequency_hz: Array[4], suspension_damping_ratio: Array[4],
    // grounded_wheels, chassis_active, engine_state: Dictionary,
    // engine_output: Dictionary, drive_mode: String, clutch_strength,
    // clutch_strength_derived, clutch_slip_rpm, error}. On error (out-of-range
    // handle, including negative) the payload keys are empty/default and
    // "error" is set.
    Dictionary get_vehicle_state(int64_t handle);

    // Adds one static box/OBB proxy to the capsule collision world and
    // returns {disposition, handle, error}. "desc" carries exactly the
    // JCStaticBoxDesc fields: "center" (Array[3]), "half_extents" (Array[3])
    // and "rotation" (Array[4], x/y/z/w); missing keys read as the struct
    // defaults (which the world's positivity/finiteness checks then reject —
    // a static box always needs all three fields supplied).
    Dictionary add_capsule_static_box(const Dictionary &desc);

    // Number of capsule static boxes added so far.
    int64_t capsule_static_box_count() const;

    // Creates one capsule controller with the given decoded dimensions (metres;
    // the defaults are radius 0.35, height 1.8) and returns
    // {disposition, id, error}. Non-finite or non-positive dimensions are a
    // structured rejection; the capsule list is unchanged on error.
    Dictionary create_capsule(double radius, double height);

    // Number of capsule controllers created so far (ids 0..capsule_count()-1
    // are valid).
    int64_t capsule_count() const;

    // Replaces one capsule's state wholesale (spawn/restore) and returns
    // {disposition, error}. "state" carries the capsule-state fields above;
    // an unknown id is a structured rejection. A non-finite state is stored
    // verbatim (the controller's contract) and rejected at the next
    // capsule_step.
    Dictionary set_capsule_state(int64_t id, const Dictionary &state);

    // The current state of one capsule as {position: Array[3], velocity:
    // Array[3], grounded: bool}, or an empty Dictionary for an unknown id
    // (inspection, not an error path).
    Dictionary capsule_state(int64_t id) const;

    // Advances one capsule by one fixed 1/120 s tick and returns
    // {disposition, state, stepped_up, snapped_down, blocked, error}:
    // "state" is the capsule-state Dictionary above (the new state on
    // "ok"; the unchanged zero state on "error"), the three flags are the
    // JCCapsuleStepResult event flags. An unknown id or a non-finite input/
    // state is a structured rejection that mutates nothing.
    Dictionary capsule_step(int64_t id, const Dictionary &input);

    // Parses one bare tagged PFX payload and creates every mappable body in
    // the world, returning {disposition, bodies_planned, bodies_created,
    // created, skipped, error} (see the class comment for the summary
    // fields). Malformed bytes are a structured "error" (the world is
    // untouched); skipped bodies are reported in "skipped" with their reason,
    // never errors.
    Dictionary populate_from_pfx(const PackedByteArray &bytes);

private:
    just_godot::JCPhysicsSession session_;
};

} // namespace godot
