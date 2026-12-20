#pragma once

#include "core/jc_error.hpp"
#include "physics/buoyancy.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Floating-body integration (docs/playability-plan.md W8.1, P5) — the seam
// between the decoded pfxBoyancy math core (src/physics/buoyancy.hpp) and a
// body's rigid state. Pure C++: no Godot types, no Jolt, no clock, no map
// iteration order. The physics/runtime layers apply this state to a Jolt body
// at the boundary.
//
// What is DECODED here (docs/decoding-reference.md sections 7.5/7.15/7.16):
//   - the pfxBoyancy model fields (SphereRad@0x00, Boyancy@0x04, Drag@0x08,
//     SideArea@0x0C, inline vec4 sphere centres @0x34) and the per-sphere
//     lift/drag formulas: they all come from jc_buoyancy_model_forces, which
//     this module calls unchanged;
//   - the full linear dispatch (Boyancy -> boat engine with the same-step
//     Sigma V gate -> SeaVehicle tail -> damping tail -> Havok integrate
//     order): this module delegates it to jc_water_step, the decoded
//     dispatch, and never re-implements it;
//   - the boat propulsion formulas (thrust at the prop point, rudder at
//     RudderPositionCS) from src/physics/buoyancy.hpp.
//
// What is NATIVE (labelled, never promoted to decoded):
//   - the ANGULAR force path: the decoded guest snippet covers only the
//     angular decay tail (omega *= max(0, 1 - angular_rate*dt)); accumulating
//     sphere/boat torques into omega is the physics layer's job (stated by
//     buoyancy.hpp). This module does omega += I^-1 * torque * dt before the
//     decoded decay, using the body's inertia diagonal.
//   - the rigid POSE integration (position += v*dt; q += 0.5*w*q*dt;
//     normalize) and the semi-implicit order (velocity first, then pose).
//     No decoded guest pose integrator was isolated; Havok's own integrator
//     is the substrate.
//   - the AABB used by the water plane gate when the caller supplies none:
//     the sphere-probe AABB (min centre y - radius) instead of the collision
//     shape's transformed AABB (the core contract takes the runtime AABB;
//     the session supplies the Jolt shape AABB when it has one).
//   - the linear/angular damping rates: substrate parameters supplied by
//     the caller (as in the core).
//
// Determinism: every function is a pure function of its arguments. Identical
// inputs produce bit-identical state and hashes: no wall clock, no
// iteration over unordered containers, fixed field order everywhere.
// ---------------------------------------------------------------------------

// Decoded sea-chassis constants (docs/decoding-reference.md section 7.16,
// SEVE_008): mass 80,000 kg, payload inertia tensor exactly diag(3.2e6),
// COM pivot (0.001177, 0.200, 0.000012). The guest gravity magnitude is 22
// and the sea chassis multiplies it by 9.82/22 = 0.4464, i.e. the buoyancy
// gravity 9.82 (DECODED). These are the defaults of JCFloatingBodyModel /
// the Jolt sea-chassis desc; a different vehicle's PFX values override them.
inline constexpr float kJCSve008Mass = 80000.0f;
inline constexpr float kJCSve008Inertia = 3.2e6f;
inline constexpr std::array<float, 3> kJCSve008CenterOfMass{0.001177f, 0.200f, 0.000012f};
inline constexpr float kJCGuestGravityMagnitude = 22.0f;
inline constexpr float kJCSeaChassisGravityFactor = kJCBuoyancyGravity / kJCGuestGravityMagnitude;

// The floating-body model: the decoded pfxBoyancy model plus the body's mass
// properties. `inertia_diagonal` is the body-local principal inertia (kg m^2;
// the decoded payload tensor diagonal for a sea chassis); `center_of_mass` is
// the decoded COM pivot in the same space as the sphere centres (the world
// centre of a payload-space point p is position + R * (p - center_of_mass)).
// `linear_rate`/`angular_rate` are the native substrate damping rates.
struct JCFloatingBodyModel {
    JCBuoyancyModel buoyancy;
    float mass = 1.0f; // kg
    std::array<float, 3> inertia_diagonal{1.0f, 1.0f, 1.0f};
    std::array<float, 3> center_of_mass{};
    float linear_rate = 0.0f;  // 1/s (native substrate parameter)
    float angular_rate = 0.0f; // 1/s (native substrate parameter)
};

// The floating body's rigid state (plain data; every field is checkpoint
// state). `rotation` is a unit quaternion (x, y, z, w); `damping` is the
// decoded damping-tail state (seed = attach-time mass). `ticks` is a counter
// only (never feeds the math).
struct JCFloatingBodyState {
    JCVec3 position{};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f};
    JCVec3 linear_velocity{};
    JCVec3 angular_velocity{};
    JCDampingTailState damping;
    std::uint64_t ticks = 0;
};

// Creates the initial state of one body: the pose is supplied, the velocity
// starts at rest and the damping tail is seeded with the attach-time mass
// (DECODED: seed = attach-time body mass; state38 starts at the seed).
// Errors (invalid_argument): a non-finite pose or a non-positive/non-finite
// mass.
[[nodiscard]] JCResult<JCFloatingBodyState>
jc_floating_body_state_init(const JCFloatingBodyModel &model, const JCVec3 &position,
                            const std::array<float, 4> &rotation) noexcept;

// One step's environment and controls. `inv_mass` is the inverse mass the
// decoded integrate order consumes (the damping tail rewrites it for the
// NEXT step: the output carries next_inv_mass). `aabb_min_y` is the runtime
// transformed AABB min.y the water plane gate reads; when unset the
// sphere-probe AABB is derived (native, see the file comment). The boat
// fields mirror JCWaterStepInput: `engine` null skips thrust/rudder,
// `rudder` null skips the rudder.
struct JCFloatingBodyStepInput {
    float water_level = 0.0f;
    float dt = 0.0f;
    JCVec3 gravity{0.0f, -22.0f, 0.0f};
    float inv_mass = 1.0f;
    std::optional<float> aabb_min_y;
    const JCBoatEngineDesc *engine = nullptr;
    float throttle = 0.0f;
    JCVec3 body_right{1.0f, 0.0f, 0.0f};
    JCVec3 engine_axis_world{0.0f, 1.0f, 0.0f};
    const JCBoatRudderInput *rudder = nullptr;
    float front_area = 0.0f;
    float sea_drag = 0.0f;
    float force_scale = 1.0f;
};

// One step's outcome. `state` is the integrated authority state (the
// checkpoint payload); the force read-outs are the presentation data.
// `next_inv_mass` is 1/damp_val (the tail rewrite for the next step).
// `hash` is a canonical FNV-1a 64 over the fixed output order (decoded water
// dispatch hash, torque, angular velocity, rotation, position, gated flag).
struct JCFloatingBodyStepOutput {
    JCFloatingBodyState state;
    float sum_volume = 0.0f;
    float damping_factor = 1.0f;
    float damp_val = 0.0f;
    float next_inv_mass = 0.0f;
    JCVec3 buoyancy_force{};
    JCVec3 boat_force{};
    JCVec3 tail_force{};
    JCVec3 torque{};
    bool gated = false;
    std::uint64_t hash = 0;
};

// Advances one floating body by one fixed step:
//   1. world sphere centres: c_w = position + R*(c_local - COM);
//      point velocities v + omega x r; drag axis R*(0,0,1);
//   2. the decoded linear dispatch through jc_water_step (plane gate ->
//      sphere cap -> lift -> drag -> boat thrust/rudder -> SeaVehicle tail ->
//      damping tail -> decoded integrate order);
//   3. NATIVE torque accumulation: tau = sum(r_i x F_i) + r_prop x F_thrust
//      + rudder_offset x F_rudder (thrust applies at the prop point, section
//      7.16; the tail is point-less);
//   4. NATIVE angular force path: omega += I_world^-1 * tau * dt, then the
//      decoded angular decay jc_integrate_angular;
//   5. NATIVE pose integration: position += v*dt; quaternion from omega,
//      normalized; ticks + 1.
// Errors (invalid_argument; a rejected step mutates nothing): non-finite
// model/state/input fields, mass/inertia/rates out of domain, a zero-length
// rotation, dt < 0, or any error forwarded by jc_water_step (the core's
// model/step validation). Deterministic.
[[nodiscard]] JCResult<JCFloatingBodyStepOutput>
jc_floating_body_step(const JCFloatingBodyModel &model, const JCFloatingBodyState &state,
                      const JCFloatingBodyStepInput &input) noexcept;

// Canonical 64-bit FNV-1a over the state in fixed field order (position,
// rotation, linear velocity, angular velocity, damping seed, damping value,
// ticks), floats by IEEE-754 bits. Identical states hash identically.
[[nodiscard]] std::uint64_t jc_floating_body_state_hash(const JCFloatingBodyState &state) noexcept;

// Rotates the body-local vector `local` by the unit quaternion `rotation`.
// Infallible pure math (a non-unit quaternion scales; the step normalizes).
[[nodiscard]] JCVec3 jc_rotate_by_quaternion(const std::array<float, 4> &rotation,
                                             const JCVec3 &local) noexcept;

// Sphere-probe AABB minimum (world): the minimum sphere centre y minus the
// sphere radius (the position when the model has no spheres). The labelled
// native stand-in for the collision shape's transformed AABB min.y.
[[nodiscard]] float jc_floating_body_sphere_aabb_min_y(const JCFloatingBodyModel &model,
                                                       const JCFloatingBodyState &state) noexcept;

} // namespace just_godot
