#pragma once

#include "core/jc_error.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Step 9 (docs/next-steps.md): water, buoyancy, boats (M10) — the pure-C++
// math core. Engine-independent: no Godot types, no Jolt, no clock, no map
// iteration order. Every function is a pure function of its arguments, so
// identical inputs always produce identical forces/velocities and the
// canonical hash of the step output is reproducible bit-for-bit.
//
// Provenance (docs/implementation-plan.md section 1.3 evidence vocabulary):
//   - The sphere-cap volume/area formula, F_lift = 1000*Boyancy*V*9.82, the
//     normal/tangent drag split, the 1e-4 drag epsilon, the plane gate
//     expansion (0.1 + box.margin 0.05 = 0.15), the damping tail
//     (dampVal/factor/inverse-mass rewrite), the integrate order
//     (v += inv_mass*dt*F; v += dt*gravity; v *= max(0,1-rate*dt)), the boat
//     throttle/prop-point/thrust/displacement-gate/rudder formulas and the
//     rudder curve breakpoints are DECODED (exact guest formula;
//     docs/decoding-reference.md sections 7.15/7.16, addresses 0x8AF720,
//     0x8AF280, 0x8AFE60, 0x8F2DD0, 0xA73FB0, 0xA569B4, 0xA569A8, 0x8dadc0).
//   - The pfxBoyancy field offsets (SphereRad@0x00, Boyancy@0x04, Drag@0x08,
//     SideArea@0x0C, inline vec4 sphere centres @0x34) are DECODED
//     (docs/decoding-reference.md section 7.5). Little-endian float32
//     (guest x86).
//   - Constants not given by the decoded formulas are labelled in place.
//     The linear/angular damping rates are native substrate parameters the
//     caller supplies (labelled native); no new constant is invented here.
//
// Deferred to later increments (NOT in this module): the water-body
// ArrayMesh clipmap (levels 5..12, sea mask, recentre — rendering), the
// sea-chassis Jolt dynamic-body setup (convex hull of the visual RBMDL,
// decoded COM pivot, OffsetCenterOfMassShape, tensor diag 3.2e6,
// mGravityFactor 9.82/22) and the SEVE_008 float+drive verification (needs
// the archive). This file is the math only; the physics layer applies the
// forces to bodies and integrates.
// ---------------------------------------------------------------------------

// --- math -------------------------------------------------------------------

// Minimal 3-component float vector used by every function here. Member-major
// plain floats (no Godot/Jolt types). All operators are total in their
// arguments; NaN inputs propagate (gates written as strict `>` reject NaN).
struct JCVec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

inline constexpr bool operator==(const JCVec3 &a, const JCVec3 &b) noexcept {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

inline constexpr JCVec3 operator+(const JCVec3 &a, const JCVec3 &b) noexcept {
    return JCVec3{a.x + b.x, a.y + b.y, a.z + b.z};
}

inline constexpr JCVec3 operator-(const JCVec3 &a, const JCVec3 &b) noexcept {
    return JCVec3{a.x - b.x, a.y - b.y, a.z - b.z};
}

inline constexpr JCVec3 operator*(const JCVec3 &a, float s) noexcept {
    return JCVec3{a.x * s, a.y * s, a.z * s};
}

inline constexpr JCVec3 operator*(float s, const JCVec3 &a) noexcept {
    return a * s;
}

inline constexpr float jc_dot(const JCVec3 &a, const JCVec3 &b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

inline constexpr JCVec3 jc_cross(const JCVec3 &a, const JCVec3 &b) noexcept {
    return JCVec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

inline constexpr float jc_length_sq(const JCVec3 &a) noexcept {
    return jc_dot(a, a);
}

// --- decoded constants (docs/decoding-reference.md section 7.15) -----------

// Water density constant 0xA73FB0 = 1000 (DECODED; the guest literal).
inline constexpr float kJCWaterDensity = 1000.0f;

// Gravity magnitude 0xA569B4 = 9.82 used by F_lift (DECODED). Note this is
// the guest buoyancy constant, NOT the project's world gravity (-22 m/s^2).
inline constexpr float kJCBuoyancyGravity = 9.82f;

// Drag skip threshold on |v|^2, 0xA569A8 = 1e-4 (DECODED).
inline constexpr float kJCDragEpsilonSq = 1e-4f;

// Plane-gate expansion 0.1 + box.margin(0.05) = 0.15 (DECODED, section
// 7.15). Step 9 applies it as `water_level > aabb_min_y + 0.15`, strict
// (the step-9 task text spells the gate out this way; the decoded sentence
// describes the same 0.15 bound on the transformed AABB min.y).
inline constexpr float kJCWaterPlaneGateExpansion = 0.15f;

// --- sphere cap (DECODED, section 7.15 per-sphere apply 0x8AF280) ----------

// Sphere-cap result for one buoyancy sphere. `volume` is the displaced
// volume V in m^3, `area` the drag area A, `depth` the raw c.y - w input.
struct JCBuoyancySphereCap {
    float volume = 0.0f;
    float area = 0.0f;
    float depth = 0.0f;
};

// Exact guest sphere-cap formula. Inputs: sphere radius r (must be > 0 and
// finite; the caller validates models before calling), sphere centre y c.y
// and water level w, both world-space floats (metres, +Y up). Output:
// displaced volume/area per the decoded branches:
//   depth = c.y - w
//   depth >  r   -> V = A = 0            (sphere above water)
//   depth <= -r  -> V = (4/3)*pi*r^3, A = pi*r^2   (fully submerged)
//   otherwise    -> h = r - |depth|
//                   C = pi*h^2*(3r-h)/3
//                   V = depth >= 0 ? C : (4/3)*pi*r^3 - C
//                   d = r - h = |depth|
//                   A = r^2*acos(d/r) - d*sqrt(2rh-h^2)
// Infallible pure math (no error path in the guest formula).
JCBuoyancySphereCap jc_buoyancy_sphere_cap(float radius, float centre_y,
                                           float water_level) noexcept;

// Lift force magnitude (newtons, points +Y): F_lift = 1000 * Boyancy * V *
// 9.82 (DECODED). Inputs: displaced volume V in m^3 and the pfxBoyancy
// `Boyancy` scalar @0x04. Infallible pure math.
inline constexpr float jc_buoyancy_lift(float volume, float boyancy) noexcept {
    return kJCWaterDensity * boyancy * volume * kJCBuoyancyGravity;
}

// Water drag for one sphere point (DECODED, section 7.15). Inputs: the cap
// area A, the pfxBoyancy `Drag` scalar @0x08, `SideArea` @0x0C, the point
// velocity v = v_com + omega x r (world) and the body-local Z axis `a` in
// world space (unit length; the guest does not renormalise). Formula:
//   vn = dot(v,a); vt = v - vn*a
//   drag_n = -0.5*A*Drag*|vn|*vn
//   drag_t = -0.5*A*Drag*SideArea*|vt|        (scalar, direction vt)
//   F = a*drag_n + vt*drag_t
// Drag is SKIPPED (zero force) when |v|^2 <= 1e-4 (0xA569A8, DECODED).
// Infallible pure math.
JCVec3 jc_buoyancy_drag(float area, float drag, float side_area, const JCVec3 &point_velocity,
                        const JCVec3 &axis) noexcept;

// Water plane gate (DECODED, section 7.15): strict `water_level >
// transformed_AABB.min.y + 0.15` (expansion 0.1 + box.margin 0.05). Inputs:
// world water level and the transformed AABB min.y of the buoyancy body.
// Output: true when the body is processed for buoyancy this step. Strict `>`
// rejects NaN, so a NaN AABB never opens the gate.
inline constexpr bool jc_buoyancy_plane_gate(float water_level, float aabb_min_y) noexcept {
    return water_level > aabb_min_y + kJCWaterPlaneGateExpansion;
}

// --- pfxBoyancy model (DECODED layout, section 7.5) ------------------------

// pfxBoyancy fixed-part offsets (DECODED, section 7.5 corrected layout).
inline constexpr std::size_t kJCPfxBoyancySphereRadOffset = 0x00;
inline constexpr std::size_t kJCPfxBoyancyBoyancyOffset = 0x04;
inline constexpr std::size_t kJCPfxBoyancyDragOffset = 0x08;
inline constexpr std::size_t kJCPfxBoyancySideAreaOffset = 0x0C;
inline constexpr std::size_t kJCPfxBoyancySpheresArrayHeaderOffset = 0x10; // unused here
inline constexpr std::size_t kJCPfxBoyancyWaveFieldsOffset = 0x1C;         // unused: wave flag dead
inline constexpr std::size_t kJCPfxBoyancySpheresOffset = 0x34;            // inline vec4 centres

// A decoded buoyancy body model. `sphere_rad` is the shared SphereRad
// (sphere `w` is padding, not radius). `sphere_centres` are the local-space
// centres in payload order (vec4 x,y,z; w padding dropped). `aabb_min` is
// the RUNTIME transformed AABB minimum (the water plane gate reads min.y);
// it is not part of the payload, so the caller fills it per body instance.
struct JCBuoyancyModel {
    float sphere_rad = 0.0f;
    float boyancy = 0.0f;   // pfxBoyancy Boyancy @0x04
    float drag = 0.0f;      // pfxBoyancy Drag @0x08
    float side_area = 0.0f; // pfxBoyancy SideArea @0x0C
    std::vector<JCVec3> sphere_centres;
    JCVec3 aabb_min; // runtime transformed AABB min (water plane gate)
};

// Decodes a pfxBoyancy payload span. Inputs: the payload bytes (fixed part
// 0x34 then inline vec4 sphere centres; little-endian float32) and its size.
// The sphere count is derived from the span length: count = (size - 0x34) /
// 16 (the 0x10 array header is not read; the wave fields 0x1C..0x30 are not
// read by the force path — DECODED). Outputs: the model (aabb_min left
// zero; the caller sets it). Errors (JCResult): `malformed` when the span is
// shorter than 0x34 or not 16-byte aligned past 0x34; `invalid_argument`
// when SphereRad is <= 0 or any decoded float is not finite.
JCResult<JCBuoyancyModel> jc_buoyancy_model_from_bytes(const void *payload,
                                                       std::size_t size) noexcept;

// Per-step buoyancy inputs for one model instance. `water_level` is the
// world water plane. `sphere_centres_world` are the WORLD-space sphere
// centres (the caller transforms the model's decoded local centres; the
// formula needs c.y in world), one per sphere, in payload order.
// `sphere_point_velocities` are the world point velocities
// v = v_com + omega x r, same order. `local_z_axis_world` is the body-local
// Z drag axis in world space (unit length; the guest does not renormalise).
struct JCBuoyancyStep {
    float water_level = 0.0f;
    std::vector<JCVec3> sphere_centres_world;
    std::vector<JCVec3> sphere_point_velocities;
    JCVec3 local_z_axis_world;
};

// Per-step buoyancy output for one model instance. `sphere_forces` are the
// world forces (lift + drag), one per sphere, applied at the sphere centres
// (DECODED); `total_force` is their sum; `sum_volume` is the accumulator
// Sigma V in m^3 (DECODED: the accumulator is a volume sum, not an
// immersion-fraction sum); `gated` is true when the plane gate closed (no
// forces, zero volume).
struct JCBuoyancyResult {
    std::vector<JCVec3> sphere_forces;
    JCVec3 total_force;
    float sum_volume = 0.0f;
    bool gated = false;
};

// Computes the buoyancy forces for one model at one water level. Order per
// sphere (DECODED dispatch: Boyancy first): sphere cap -> lift (+Y) ->
// drag. The plane gate uses model.aabb_min.y (the runtime transformed AABB);
// when it closes, all forces are zero and sum_volume is 0. Errors
// (JCResult): `invalid_argument` when the model is invalid (radius <= 0,
// non-finite parameters), when either step vector differs in length from
// the sphere count, or when a step float is not finite; `malformed` is not
// produced here (byte validation lives in jc_buoyancy_model_from_bytes).
JCResult<JCBuoyancyResult> jc_buoyancy_model_forces(const JCBuoyancyModel &model,
                                                    const JCBuoyancyStep &step) noexcept;

// --- damping tail (DECODED, section 7.15) ----------------------------------

// Damping tail state. `seed` is the attach-time body mass (DECODED: seed =
// attach-time body mass). `damp_val` is the guest `state38`, which starts at
// the seed and is rewritten every step by jc_damping_tail_step.
struct JCDampingTailState {
    float seed = 0.0f;
    float damp_val = 0.0f;
};

// One damping-tail step (DECODED):
//   dampVal = 1000 * volume_sum * 1.1 + seed
//   factor = min(1, prevDampVal / dampVal)      (prevDampVal = state.damp_val)
//   vy *= factor                                 (caller applies to v.y)
//   next inverse mass = 1 / dampVal
//   next inverse inertia = original * seed / dampVal
// No X/Z permutation; the tail applies no impulse. The function rewrites
// `state.damp_val` to the new dampVal and returns the derived values.
// Errors (JCResult): `invalid_argument` when seed/prev/volume is not finite,
// the seed, previous dampVal or volume sum is negative, or dampVal is <= 0
// (division domain).
struct JCDampingTailStepResult {
    float damp_val = 0.0f;          // 1000*sumV*1.1 + seed
    float factor = 1.0f;            // min(1, prev/dampVal)
    float next_inv_mass = 0.0f;     // 1/dampVal
    float inv_inertia_scale = 1.0f; // seed/dampVal
};

JCResult<JCDampingTailStepResult> jc_damping_tail_step(float volume_sum,
                                                       JCDampingTailState &state) noexcept;

// Remaster force scaling for the current step: seed / prevDampVal (DECODED
// note, section 7.15). Returns 1.0 when prev_damp_val <= 0 or either input
// is not finite (guarded; the guest path does not divide by zero).
inline constexpr float jc_damping_tail_force_scale(float seed, float prev_damp_val) noexcept {
    if (!(prev_damp_val > 0.0f))
        return 1.0f;
    const float s = seed / prev_damp_val;
    return s == s ? s : 1.0f; // NaN guard (self-comparison)
}

// --- integration (DECODED, section 7.15 Havok integrateDynamics) ----------

// Linear integration, exact decoded order:
//   v += inverse_mass * dt * appliedForce
//   v += dt * gravity            // gravity is UNSCALED by the rewritten
//                                // inverse mass (DECODED)
//   v *= max(0, 1 - linear_rate*dt)
// Inputs: velocity (in/out), inverse mass, total applied force, dt, the
// gravity acceleration vector (caller supplies; e.g. the project world
// gravity), linear damping rate (native substrate parameter, caller
// supplies). Infallible.
inline constexpr void jc_integrate_linear(JCVec3 &velocity, float inv_mass, const JCVec3 &force,
                                          float dt, const JCVec3 &gravity,
                                          float linear_rate) noexcept {
    velocity = velocity + force * (inv_mass * dt);
    velocity = velocity + gravity * dt;
    const float decay = 1.0f - linear_rate * dt;
    velocity = velocity * (decay > 0.0f ? decay : 0.0f);
}

// Angular integration tail (DECODED): omega *= max(0, 1 - angular_rate*dt).
// The decoded guest snippet covers no angular force integration; applying
// torque to omega is the physics layer's job. Infallible.
inline constexpr void jc_integrate_angular(JCVec3 &omega, float dt, float angular_rate) noexcept {
    const float decay = 1.0f - angular_rate * dt;
    omega = omega * (decay > 0.0f ? decay : 0.0f);
}

// --- boat engine / rudder (DECODED, section 7.16) --------------------------

// pfxBoatEngine field offsets (DECODED, section 7.5; total 0x70).
inline constexpr std::size_t kJCPfxBoatEngineEnginePosOffset = 0x00;
inline constexpr std::size_t kJCPfxBoatEngineGraphicalOffsetOffset = 0x10;
inline constexpr std::size_t kJCPfxBoatEnginePropOffsetOffset = 0x20;
inline constexpr std::size_t kJCPfxBoatEngineEngineAxisOffset = 0x30;
inline constexpr std::size_t kJCPfxBoatEngineMaxAccelerationOffset = 0x40;
inline constexpr std::size_t kJCPfxBoatEngineMaxPropAngleOffset = 0x44;
inline constexpr std::size_t kJCPfxBoatEngineDisplacementLimitOffset = 0x48;
inline constexpr std::size_t kJCPfxBoatEngineRudderPositionCsOffset = 0x50;
inline constexpr std::size_t kJCPfxBoatEngineTurnForceOffset = 0x60;
inline constexpr std::size_t kJCPfxBoatEngineMaxTurnForceOffset = 0x64;

// Decoded pfxBoatEngine parameters. Setters (DECODED):
// runtime+0x6C = throttle * MaxAcceleration; runtime+0x70 = steer *
// MaxPropAngle; no clamp, no absolute value, so negative throttle is
// symmetric reverse. `max_prop_angle` is carried for the rudder input
// (prop_angle = steer * MaxPropAngle) but the engine force path only needs
// `max_acceleration`.
struct JCBoatEngineDesc {
    JCVec3 engine_pos;               // @0x00
    JCVec3 graphical_offset;         // @0x10 (visual only; unused by the math)
    JCVec3 prop_offset;              // @0x20 (only .y is used; native mirrors Z)
    JCVec3 engine_axis;              // @0x30
    float max_acceleration = 0.0f;   // @0x40 (newtons at throttle 1)
    float max_prop_angle = 0.0f;     // @0x44 (radians)
    float displacement_limit = 0.0f; // @0x48 (m^3; strict gate on Sigma V)
    JCVec3 rudder_position_cs;       // @0x50
    float turn_force = 0.0f;         // @0x60
    float max_turn_force = 0.0f;     // @0x64
};

// Prop point (DECODED): prop_local = EnginePos + PropOffset.y * EngineAxis.
// Only PropOffset.y is consumed. Infallible pure math.
inline constexpr JCVec3 jc_boat_prop_point(const JCBoatEngineDesc &engine) noexcept {
    return engine.engine_pos + engine.engine_axis * engine.prop_offset.y;
}

// Boat thrust (DECODED, section 7.16). Inputs: the engine description, the
// throttle (no clamp, no abs — negative is symmetric reverse), the body
// right axis in world space, the engine axis in world space, the force
// scale and the SAME-STEP buoyancy volume sum Sigma V (guest dispatch:
// Boyancy then boat engine with same-step volume). Gates (both strict /
// exact): zero throttle skips; the displacement gate requires Sigma V >
// limit. Formula:
//   direction = normalize(cross(body_right, engine_axis_world))
//   force = direction * throttle * MaxAcceleration * force_scale
// Output: the world thrust force (zero when a gate closes or the cross is
// degenerate — a parallel right/axis pair has no direction; that guard is a
// labelled native decision, guest behaviour unknown). Infallible.
JCVec3 jc_boat_thrust(const JCBoatEngineDesc &engine, float throttle, const JCVec3 &body_right,
                      const JCVec3 &engine_axis_world, float force_scale,
                      float sum_volume) noexcept;

// Rudder force curve (DECODED, guest table 0x8dadc0): breakpoints
// 0,4,8,12,16,20,24,180 -> 0.16,0.456,0.746,0.968,1.144,1.12,0.8,0.8,
// piecewise-linear over |x|, sign restored (curve(0) = 0.16, so zero
// deflection still steers; curve(-x) = -curve(x) for x != 0). Inputs: x in
// degrees (the caller feeds degrees(asin(dot)), so |x| <= 90; |x| >= 180
// clamps to the last breakpoint). Infallible pure math.
float jc_rudder_curve(float x) noexcept;

// Rudder inputs (DECODED, section 7.16). `velocity_com` is the body COM
// velocity, `omega` the angular velocity, `rudder_offset` the vector from
// the COM to the rudder point (world; r = RudderPositionCS - COM), all in
// the same frame. `prop_angle` is the setter value steer * MaxPropAngle
// (runtime+0x70). `right_native` is the body right axis (the guest formula
// negates it — native mirror convention). `up` is the body up axis in world
// space (upright gate up.y > 0.85). `turn_force`/`max_turn_force` come from
// pfxBoatEngine @0x60/@0x64.
struct JCBoatRudderInput {
    JCVec3 velocity_com;
    JCVec3 omega;
    JCVec3 rudder_offset;
    float prop_angle = 0.0f;
    JCVec3 right_native;
    JCVec3 up;
    float turn_force = 0.0f;
    float max_turn_force = 0.0f;
    float force_scale = 1.0f;
};

// Rudder force (DECODED, section 7.16). Gates (both strict): only when
// |v| > 0.5 (v = v_com + omega x r) and the entry upright gate up.y > 0.85.
// No |steer| factor, no steer gate, no displacement gate. Formula:
//   u = -normalize(v)
//   rot = Ry(-prop_angle) * (-right_native)
//   dot = clamp(rot.u, -1, 1)
//   dir_pre = rot - dot*u
//   dir = |dir_pre|^2 > 0.1 ? normalize(dir_pre) : dir_pre
//   curve_arg = degrees(asin(dot))
//   magnitude = min(|TurnForce| * |v|^2, MaxTurnForce)
//   force = curve(curve_arg) * magnitude * dir * force_scale
// Output: the world rudder force (zero when a gate closes). The Ry sign
// convention is the guest's (right-handed Y rotation); the "-right" negation
// is the decoded native mirror. Infallible pure math.
JCVec3 jc_boat_rudder(const JCBoatRudderInput &input) noexcept;

// SeaVehicle whole-body tail (DECODED, section 7.15):
//   J_tail = -dt * FrontArea * Drag * |v| * v
// point-less (no torque), applied post-boat, pre-integrate. Inputs: velocity
// v, pfxSeaVehicle FrontArea @0x1C, Drag @0x20 and dt. SEVE_008 has exact
// +0.0/+0.0 fields (inert). Infallible pure math.
JCVec3 jc_sea_vehicle_tail(const JCVec3 &velocity, float front_area, float drag, float dt) noexcept;

// --- full step dispatch (DECODED order: Boyancy -> boat -> tail -> integrate)

// One water-step dispatch input. Field provenance is per function above;
// the rates/gravity are caller-supplied substrate parameters.
struct JCWaterStepInput {
    float water_level = 0.0f;
    float dt = 0.0f;
    JCVec3 gravity;            // constant acceleration; never scaled by inv mass
    float linear_rate = 0.0f;  // linear damping rate (native substrate)
    float angular_rate = 0.0f; // angular damping rate (native substrate)
    float inv_mass = 0.0f;     // current inverse mass (pre-tail rewrite)
    JCVec3 velocity;           // current COM velocity
    JCVec3 omega;              // current angular velocity (damped, not force-integrated)
    JCBuoyancyStep buoyancy;   // water_level here is ignored; the outer field wins
    JCDampingTailState damping;
    // Boat propulsion (pfxBoatEngine): `engine` null skips thrust/rudder.
    const JCBoatEngineDesc *engine = nullptr;
    float throttle = 0.0f;
    JCVec3 body_right;
    JCVec3 engine_axis_world;
    // Rudder (pfxBoatEngine): `rudder` null skips the rudder.
    const JCBoatRudderInput *rudder = nullptr;
    // SeaVehicle tail (pfxSeaVehicle): zero FrontArea/Drag => inert tail.
    float front_area = 0.0f;
    float sea_drag = 0.0f;
    float force_scale = 1.0f;
};

// One water-step dispatch output. `hash` is a canonical FNV-1a 64 hash over
// the output fields in fixed order (velocity, omega, sum_volume, damp_val,
// damping_factor, buoyancy_force, boat_force, tail_force), float32 bit
// patterns, no wall-clock and no container iteration: identical inputs give
// identical hashes.
struct JCWaterStepOutput {
    JCVec3 velocity;         // after vy*=factor, force, gravity and rate decay
    JCVec3 omega;            // after angular rate decay
    float sum_volume = 0.0f; // same-step Sigma V (m^3)
    float damp_val = 0.0f;   // damping state after the step
    float damping_factor = 1.0f;
    JCVec3 buoyancy_force; // total lift+drag (world)
    JCVec3 boat_force;     // thrust + rudder (world)
    JCVec3 tail_force;     // SeaVehicle tail impulse-equivalent force (world)
    std::uint64_t hash = 0;
};

// Runs one full water step in the DECODED dispatch order:
//   1. Boyancy (plane gate -> sphere cap -> lift -> drag; accumulates Sigma V)
//   2. boat propulsion (thrust with the same-step strict Sigma V gate, then
//      rudder)
//   3. tail (SeaVehicle J_tail, point-less)
//   4. integrate (damping tail vy*=factor, then the decoded integrate order)
// Errors (JCResult): propagate jc_buoyancy_model_forces and
// jc_damping_tail_step errors; `invalid_argument` when dt < 0 or non-finite.
// The inverse mass rewritten by the tail applies from the NEXT step (the
// caller feeds next_inv_mass in as inv_mass next step; this function
// integrates with the supplied inv_mass). Deterministic.
JCResult<JCWaterStepOutput> jc_water_step(const JCBuoyancyModel &model,
                                          const JCWaterStepInput &input) noexcept;

} // namespace just_godot
