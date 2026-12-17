// Step 9 (docs/next-steps.md): water, buoyancy, boats (M10) math-core tests.
// Synthetic spheres, params and byte payloads only — no corpus, no Godot, no
// Jolt, no clock, no file I/O. Gates (docs/decoding-reference.md sections
// 7.15/7.16):
// - the exact guest sphere-cap volume/area formula (above / fully submerged /
//   partial, both depth signs, boundary depths);
// - F_lift = 1000*Boyancy*V*9.82 points up;
// - drag normal opposes vn, tangent opposes vt, skip when |v|^2 <= 1e-4;
// - the strict plane gate (water_level > transformed AABB min.y + 0.15);
// - the Sigma V accumulator sums volumes in m^3;
// - the pfxBoyancy byte decode (offsets, little-endian, w padding skipped,
//   malformed/invalid errors);
// - the damping tail (dampVal/factor/inverse-mass rewrite, factor clamp,
//   gravity unscaled by the rewritten inverse mass, integrate order);
// - the boat thrust direction/gates, the prop point, the rudder speed +
//   upright gates and the breakpoint curve, the SeaVehicle tail;
// - dispatch order Boyancy -> boat -> tail -> integrate with the same-step
//   volume, and the canonical-hash determinism gate (identical inputs ->
//   bit-identical outputs + hash).

#include "physics/buoyancy.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// Reference values for r = 0.75 (SEVE_008 sphere radius), computed in double
// precision from the decoded formula; float outputs must match within margin.
constexpr float kSphereRadius = 0.75f;
constexpr float kFullVolume = 1.7671458676442584f;    // (4/3)*pi*r^3
constexpr float kFullArea = 1.7671458676442586f;      // pi*r^2
constexpr float kHalfVolume = 0.8835729338221292f;    // (2/3)*pi*r^3
constexpr float kHalfArea = 0.8835729338221293f;      // pi*r^2/2
constexpr float kPartialVolume = 1.3854423602330985f; // depth = -0.3
constexpr float kPartialArea = 0.44587880163615445f;  // depth = -0.3

// Builds a synthetic little-endian pfxBoyancy payload: fixed part (SphereRad,
// Boyancy, Drag, SideArea, array header, wave fields) + `count` vec4 centres
// whose `w` lane holds junk that the decoder must skip.
std::vector<unsigned char> make_boyancy_payload(float sphere_rad, float boyancy, float drag,
                                                float side_area,
                                                const std::vector<JCVec3> &centres) {
    std::vector<unsigned char> bytes(kJCPfxBoyancySpheresOffset + centres.size() * 16, 0);
    auto put = [&](std::size_t offset, float value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    put(kJCPfxBoyancySphereRadOffset, sphere_rad);
    put(kJCPfxBoyancyBoyancyOffset, boyancy);
    put(kJCPfxBoyancyDragOffset, drag);
    put(kJCPfxBoyancySideAreaOffset, side_area);
    put(kJCPfxBoyancySpheresArrayHeaderOffset, static_cast<float>(centres.size()));
    for (std::size_t i = 0; i < centres.size(); ++i) {
        const std::size_t base = kJCPfxBoyancySpheresOffset + i * 16;
        put(base, centres[i].x);
        put(base + 4, centres[i].y);
        put(base + 8, centres[i].z);
        put(base + 12, -12345.0f); // w is padding, not radius (DECODED)
    }
    return bytes;
}

// A minimal valid model: one sphere, gate-open AABB.
JCBuoyancyModel make_model() {
    JCBuoyancyModel model;
    model.sphere_rad = kSphereRadius;
    model.boyancy = 1.0f;
    model.drag = 0.0f;
    model.side_area = 1.0f;
    model.sphere_centres = {JCVec3{0.0f, 0.0f, 0.0f}};
    model.aabb_min = JCVec3{-1.0f, -1.0f, -1.0f};
    return model;
}

JCBuoyancyStep make_step(float water_level) {
    JCBuoyancyStep step;
    step.water_level = water_level;
    step.sphere_centres_world = {JCVec3{0.0f, 0.0f, 0.0f}};
    step.sphere_point_velocities = {JCVec3{0.0f, 0.0f, 0.0f}};
    step.local_z_axis_world = JCVec3{0.0f, 0.0f, 1.0f};
    return step;
}

} // namespace

// --- sphere cap (DECODED exact guest formula) -------------------------------

TEST_CASE("sphere cap: fully submerged displaces the full sphere volume",
          "[buoyancy][sphere-cap]") {
    // depth = c.y - w = -5 <= -r: full submersion branch.
    const JCBuoyancySphereCap cap = jc_buoyancy_sphere_cap(kSphereRadius, -5.0f, 0.0f);
    REQUIRE(cap.volume == Approx(kFullVolume).margin(1e-5f));
    REQUIRE(cap.area == Approx(kFullArea).margin(1e-5f));
    REQUIRE(cap.depth == Approx(-5.0f));

    // Boundary: depth == -r takes the fully-submerged branch (<=).
    const JCBuoyancySphereCap edge = jc_buoyancy_sphere_cap(kSphereRadius, -kSphereRadius, 0.0f);
    REQUIRE(edge.volume == Approx(kFullVolume).margin(1e-5f));
    REQUIRE(edge.area == Approx(kFullArea).margin(1e-5f));
}

TEST_CASE("sphere cap: sphere above water displaces nothing", "[buoyancy][sphere-cap]") {
    const JCBuoyancySphereCap cap = jc_buoyancy_sphere_cap(kSphereRadius, 5.0f, 0.0f);
    REQUIRE(cap.volume == 0.0f);
    REQUIRE(cap.area == 0.0f);

    // Boundary: depth == r is the partial branch with h = 0 -> V = A = 0.
    const JCBuoyancySphereCap edge = jc_buoyancy_sphere_cap(kSphereRadius, kSphereRadius, 0.0f);
    REQUIRE(edge.volume == Approx(0.0f).margin(1e-6f));
    REQUIRE(edge.area == Approx(0.0f).margin(1e-6f));
}

TEST_CASE("sphere cap: partial branches match the decoded formula", "[buoyancy][sphere-cap]") {
    // Centre exactly at the water plane: half the sphere, both area halves.
    const JCBuoyancySphereCap half = jc_buoyancy_sphere_cap(kSphereRadius, 0.0f, 0.0f);
    REQUIRE(half.volume == Approx(kHalfVolume).margin(1e-5f));
    REQUIRE(half.area == Approx(kHalfArea).margin(1e-5f));

    // Centre below the plane (depth < 0): V = full sphere - cap above.
    const JCBuoyancySphereCap below = jc_buoyancy_sphere_cap(kSphereRadius, -0.3f, 0.0f);
    REQUIRE(below.volume == Approx(kPartialVolume).margin(1e-5f));
    REQUIRE(below.area == Approx(kPartialArea).margin(1e-5f));

    // Centre above the plane (depth > 0): V is the bottom cap C alone.
    const JCBuoyancySphereCap above = jc_buoyancy_sphere_cap(kSphereRadius, 0.3f, 0.0f);
    REQUIRE(above.volume == Approx(kFullVolume - kPartialVolume).margin(1e-5f));
    REQUIRE(above.area == Approx(kPartialArea).margin(1e-5f));
}

// --- lift -------------------------------------------------------------------

TEST_CASE("lift is 1000*Boyancy*V*9.82 and points up", "[buoyancy][lift]") {
    REQUIRE(jc_buoyancy_lift(1.0f, 1.0f) == Approx(1000.0f * 9.82f));
    REQUIRE(jc_buoyancy_lift(0.5f, 0.5f) == Approx(1000.0f * 0.5f * 0.5f * 9.82f));
    REQUIRE(jc_buoyancy_lift(0.0f, 1.0f) == 0.0f);
}

// --- drag -------------------------------------------------------------------

TEST_CASE("drag normal opposes vn along the axis", "[buoyancy][drag]") {
    // v along +Z axis: vn = 2, vt = 0 -> F = -0.5*A*Drag*|vn|*vn along Z.
    const JCVec3 f =
        jc_buoyancy_drag(2.0f, 1.5f, 3.0f, JCVec3{0.0f, 0.0f, 2.0f}, JCVec3{0.0f, 0.0f, 1.0f});
    const float expected = -0.5f * 2.0f * 1.5f * 2.0f * 2.0f; // -6
    REQUIRE(f.x == Approx(0.0f).margin(1e-6f));
    REQUIRE(f.y == Approx(0.0f).margin(1e-6f));
    REQUIRE(f.z == Approx(expected).margin(1e-5f));
    REQUIRE(f.z < 0.0f); // opposes +Z motion
}

TEST_CASE("drag tangent opposes vt scaled by SideArea", "[buoyancy][drag]") {
    // v along +X, axis +Z: vn = 0, vt = v -> F = vt * (-0.5*A*Drag*SA*|vt|).
    const JCVec3 f =
        jc_buoyancy_drag(2.0f, 1.5f, 3.0f, JCVec3{2.0f, 0.0f, 0.0f}, JCVec3{0.0f, 0.0f, 1.0f});
    const float drag_t = -0.5f * 2.0f * 1.5f * 3.0f * 2.0f; // -9
    REQUIRE(f.x == Approx(2.0f * drag_t).margin(1e-4f));    // -18
    REQUIRE(f.y == Approx(0.0f).margin(1e-6f));
    REQUIRE(f.z == Approx(0.0f).margin(1e-6f));
    REQUIRE(f.x < 0.0f); // opposes +X motion
}

TEST_CASE("drag skips when |v|^2 <= 1e-4", "[buoyancy][drag]") {
    const JCVec3 axis{0.0f, 0.0f, 1.0f};
    // |v|^2 = 2.5e-5 <= 1e-4: skipped even though vn != 0.
    REQUIRE(jc_buoyancy_drag(2.0f, 1.5f, 3.0f, JCVec3{0.0f, 0.0f, 0.005f}, axis) == JCVec3{});
    // Exactly at the epsilon: <= skips.
    const float eps_v = std::sqrt(kJCDragEpsilonSq);
    REQUIRE(jc_buoyancy_drag(2.0f, 1.5f, 3.0f, JCVec3{0.0f, 0.0f, eps_v}, axis) == JCVec3{});
    // Just above: drag applies.
    REQUIRE(jc_buoyancy_drag(2.0f, 1.5f, 3.0f, JCVec3{0.0f, 0.0f, eps_v * 1.5f}, axis) != JCVec3{});
    // Zero velocity: skipped.
    REQUIRE(jc_buoyancy_drag(2.0f, 1.5f, 3.0f, JCVec3{}, axis) == JCVec3{});
}

// --- plane gate ---------------------------------------------------------------

TEST_CASE("plane gate is strict water_level > aabb_min.y + 0.15", "[buoyancy][plane-gate]") {
    REQUIRE(jc_buoyancy_plane_gate(0.2f, 0.0f));        // 0.2 > 0.15
    REQUIRE_FALSE(jc_buoyancy_plane_gate(0.15f, 0.0f)); // strict: equal rejects
    REQUIRE_FALSE(jc_buoyancy_plane_gate(0.1f, 0.0f));
    REQUIRE(jc_buoyancy_plane_gate(0.0f, -1.0f)); // 0 > -0.85
    REQUIRE_FALSE(jc_buoyancy_plane_gate(std::numeric_limits<float>::quiet_NaN(), 0.0f));
}

// --- pfxBoyancy byte decode ----------------------------------------------------

TEST_CASE("pfxBoyancy decode reads the decoded layout and skips w padding", "[buoyancy][decode]") {
    const std::vector<JCVec3> centres = {
        JCVec3{1.0f, 2.5f, -3.0f},
        JCVec3{0.0f, 0.75f, 4.25f},
    };
    const std::vector<unsigned char> bytes =
        make_boyancy_payload(kSphereRadius, 0.9f, 0.4f, 2.0f, centres);

    const auto model = jc_buoyancy_model_from_bytes(bytes.data(), bytes.size());
    REQUIRE(model.has_value());
    REQUIRE(model.value().sphere_rad == Approx(kSphereRadius));
    REQUIRE(model.value().boyancy == Approx(0.9f));
    REQUIRE(model.value().drag == Approx(0.4f));
    REQUIRE(model.value().side_area == Approx(2.0f));
    REQUIRE(model.value().sphere_centres.size() == 2);
    REQUIRE(model.value().sphere_centres[0].x == Approx(1.0f));
    REQUIRE(model.value().sphere_centres[0].y == Approx(2.5f));
    REQUIRE(model.value().sphere_centres[0].z == Approx(-3.0f));
    REQUIRE(model.value().sphere_centres[1].z == Approx(4.25f));

    // Zero spheres (derived prototypes zero the authored count): valid.
    const std::vector<unsigned char> empty =
        make_boyancy_payload(kSphereRadius, 1.0f, 0.0f, 0.0f, {});
    const auto empty_model = jc_buoyancy_model_from_bytes(empty.data(), empty.size());
    REQUIRE(empty_model.has_value());
    REQUIRE(empty_model.value().sphere_centres.empty());
}

TEST_CASE("pfxBoyancy decode rejects malformed and invalid spans", "[buoyancy][decode]") {
    const std::vector<unsigned char> good =
        make_boyancy_payload(kSphereRadius, 1.0f, 0.0f, 0.0f, {JCVec3{0.0f, 0.0f, 0.0f}});

    SECTION("short span is malformed") {
        const auto r = jc_buoyancy_model_from_bytes(good.data(), kJCPfxBoyancySpheresOffset - 1);
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().code == JCErrorCode::malformed);
        REQUIRE(r.error().source == "buoyancy");
    }
    SECTION("unaligned tail is malformed") {
        const auto r = jc_buoyancy_model_from_bytes(good.data(), good.size() - 4);
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().code == JCErrorCode::malformed);
    }
    SECTION("zero radius is invalid") {
        std::vector<unsigned char> bytes = good;
        const float zero = 0.0f;
        std::memcpy(bytes.data() + kJCPfxBoyancySphereRadOffset, &zero, sizeof(zero));
        const auto r = jc_buoyancy_model_from_bytes(bytes.data(), bytes.size());
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().code == JCErrorCode::invalid_argument);
    }
    SECTION("NaN centre is invalid") {
        std::vector<unsigned char> bytes = good;
        const float nan_v = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(bytes.data() + kJCPfxBoyancySpheresOffset + 4, &nan_v, sizeof(nan_v));
        const auto r = jc_buoyancy_model_from_bytes(bytes.data(), bytes.size());
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().code == JCErrorCode::invalid_argument);
    }
    SECTION("null payload is invalid") {
        const auto r = jc_buoyancy_model_from_bytes(nullptr, good.size());
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().code == JCErrorCode::invalid_argument);
    }
}

// --- model forces + accumulator ----------------------------------------------

TEST_CASE("model forces: gate closed means no forces and zero volume", "[buoyancy][forces]") {
    JCBuoyancyModel model = make_model();
    model.aabb_min = JCVec3{0.0f, 10.0f, 0.0f}; // water far below the body
    const auto r = jc_buoyancy_model_forces(model, make_step(0.0f));
    REQUIRE(r.has_value());
    REQUIRE(r.value().gated);
    REQUIRE(r.value().sum_volume == 0.0f);
    REQUIRE(r.value().total_force == JCVec3{});
    for (const JCVec3 &f : r.value().sphere_forces)
        REQUIRE(f == JCVec3{});
}

TEST_CASE("model forces: submerged sphere lifts with 1000*Boyancy*V*9.82", "[buoyancy][forces]") {
    JCBuoyancyModel model = make_model();
    model.boyancy = 0.5f;
    model.drag = 0.0f;                                               // zero drag -> lift only
    const auto r = jc_buoyancy_model_forces(model, make_step(0.0f)); // centre at plane: half
    REQUIRE(r.has_value());
    REQUIRE_FALSE(r.value().gated);
    REQUIRE(r.value().sum_volume == Approx(kHalfVolume).margin(1e-5f));
    const float lift = 1000.0f * 0.5f * kHalfVolume * 9.82f;
    REQUIRE(r.value().total_force.y == Approx(lift).margin(1e-2f));
    REQUIRE(r.value().total_force.x == Approx(0.0f).margin(1e-5f));
    REQUIRE(r.value().total_force.z == Approx(0.0f).margin(1e-5f));
    REQUIRE(r.value().sphere_forces.size() == 1);
}

TEST_CASE("model forces: accumulator sums V over spheres (m^3)", "[buoyancy][forces]") {
    JCBuoyancyModel model = make_model();
    model.drag = 0.0f;
    model.sphere_centres = {JCVec3{0.0f, 0.0f, 0.0f}, JCVec3{0.0f, -5.0f, 0.0f},
                            JCVec3{0.0f, 5.0f, 0.0f}};
    JCBuoyancyStep step = make_step(0.0f);
    step.sphere_centres_world = model.sphere_centres;
    step.sphere_point_velocities = {JCVec3{}, JCVec3{}, JCVec3{}};
    const auto r = jc_buoyancy_model_forces(model, step);
    REQUIRE(r.has_value());
    // half + fully submerged + above water
    REQUIRE(r.value().sum_volume == Approx(kHalfVolume + kFullVolume).margin(1e-4f));
    REQUIRE(r.value().sphere_forces.size() == 3);
    // Above-water sphere contributes zero force.
    REQUIRE(r.value().sphere_forces[2] == JCVec3{});
}

TEST_CASE("model forces: count mismatch and bad params error", "[buoyancy][forces]") {
    JCBuoyancyModel model = make_model();
    JCBuoyancyStep step = make_step(0.0f);
    step.sphere_point_velocities.push_back(JCVec3{});
    const auto mismatch = jc_buoyancy_model_forces(model, step);
    REQUIRE_FALSE(mismatch.has_value());
    REQUIRE(mismatch.error().code == JCErrorCode::invalid_argument);

    JCBuoyancyModel bad = make_model();
    bad.sphere_rad = 0.0f;
    const auto zero_rad = jc_buoyancy_model_forces(bad, make_step(0.0f));
    REQUIRE_FALSE(zero_rad.has_value());
    REQUIRE(zero_rad.error().code == JCErrorCode::invalid_argument);
}

// --- damping tail --------------------------------------------------------------

TEST_CASE("damping tail matches the decoded formula", "[buoyancy][damping]") {
    JCDampingTailState state;
    state.seed = 80000.0f;
    state.damp_val = state.seed; // state38 starts at the seed

    const auto step = jc_damping_tail_step(kFullVolume, state);
    REQUIRE(step.has_value());
    // dampVal = 1000*sumV*1.1 + seed
    const float damp_val = 1000.0f * kFullVolume * 1.1f + 80000.0f;
    REQUIRE(step.value().damp_val == Approx(damp_val).margin(1e-2f));
    REQUIRE(state.damp_val == Approx(damp_val).margin(1e-2f)); // state38 rewrite
    // factor = min(1, prev/dampVal) = 80000/dampVal < 1
    REQUIRE(step.value().factor == Approx(80000.0f / damp_val).margin(1e-6f));
    REQUIRE(step.value().factor < 1.0f);
    // inverse mass / inertia rewrite
    REQUIRE(step.value().next_inv_mass == Approx(1.0f / damp_val).margin(1e-9f));
    REQUIRE(step.value().inv_inertia_scale == Approx(80000.0f / damp_val).margin(1e-6f));

    // Shrinking volume: prev > dampVal -> factor clamps to 1 (min(1, ...)).
    const auto shrink = jc_damping_tail_step(0.0f, state);
    REQUIRE(shrink.has_value());
    REQUIRE(shrink.value().damp_val == Approx(80000.0f));
    REQUIRE(shrink.value().factor == 1.0f);
}

TEST_CASE("damping tail rejects invalid domains", "[buoyancy][damping]") {
    JCDampingTailState zero;
    zero.seed = 0.0f;
    zero.damp_val = 0.0f;
    const auto zero_err = jc_damping_tail_step(0.0f, zero);
    REQUIRE_FALSE(zero_err.has_value()); // dampVal = 0 -> division domain
    REQUIRE(zero_err.error().code == JCErrorCode::invalid_argument);

    JCDampingTailState negative;
    negative.seed = -1.0f;
    negative.damp_val = -1.0f;
    REQUIRE_FALSE(jc_damping_tail_step(1.0f, negative).has_value());

    JCDampingTailState nan_state;
    nan_state.seed = std::numeric_limits<float>::quiet_NaN();
    nan_state.damp_val = 1.0f;
    REQUIRE_FALSE(jc_damping_tail_step(1.0f, nan_state).has_value());
}

TEST_CASE("remaster force scale is seed/prevDampVal with guards", "[buoyancy][damping]") {
    REQUIRE(jc_damping_tail_force_scale(80000.0f, 81100.0f) == Approx(80000.0f / 81100.0f));
    REQUIRE(jc_damping_tail_force_scale(80000.0f, 0.0f) == 1.0f);
    REQUIRE(jc_damping_tail_force_scale(80000.0f, -2.0f) == 1.0f);
    REQUIRE(jc_damping_tail_force_scale(std::numeric_limits<float>::quiet_NaN(), 1.0f) == 1.0f);
}

// --- integration ----------------------------------------------------------------

TEST_CASE("integrate follows the decoded order with unscaled gravity", "[buoyancy][integrate]") {
    SECTION("gravity is unscaled by the rewritten inverse mass") {
        JCVec3 v; // zero velocity
        const JCVec3 force;
        const JCVec3 gravity{0.0f, -22.0f, 0.0f};
        // inv_mass tiny (post-tail rewrite): gravity must NOT be scaled by it.
        jc_integrate_linear(v, 1.0f / 81943.86f, force, 0.5f, gravity, 0.0f);
        REQUIRE(v.y == Approx(-11.0f)); // dt*gravity only
        REQUIRE(v.x == Approx(0.0f));
        REQUIRE(v.z == Approx(0.0f));
    }
    SECTION("force term, gravity and rate decay compose in order") {
        JCVec3 v{1.0f, 2.0f, 3.0f};
        const JCVec3 force{80000.0f, 0.0f, 0.0f};
        const JCVec3 gravity{0.0f, -22.0f, 0.0f};
        // v += inv_mass*dt*F = 1*0.5*80000 = +40000 on x
        // v += dt*gravity = -11 on y
        // v *= max(0, 1 - 0.5*0.5) = 0.75
        jc_integrate_linear(v, 1.0f, force, 0.5f, gravity, 0.5f);
        REQUIRE(v.x == Approx(40001.0f * 0.75f));
        REQUIRE(v.y == Approx((2.0f - 11.0f) * 0.75f));
        REQUIRE(v.z == Approx(3.0f * 0.75f));
    }
    SECTION("decay clamps at zero") {
        JCVec3 v{1.0f, 1.0f, 1.0f};
        jc_integrate_linear(v, 1.0f, JCVec3{}, 2.0f, JCVec3{}, 5.0f); // 1-10 < 0 -> *0
        REQUIRE(v.x == 0.0f);
        REQUIRE(v.y == 0.0f);
        REQUIRE(v.z == 0.0f);
        JCVec3 omega{1.0f, 2.0f, 3.0f};
        jc_integrate_angular(omega, 2.0f, 5.0f);
        REQUIRE(omega == JCVec3{});
    }
}

// --- boat engine ------------------------------------------------------------------

TEST_CASE("prop point uses only PropOffset.y along EngineAxis", "[buoyancy][boat]") {
    JCBoatEngineDesc engine;
    engine.engine_pos = JCVec3{0.0f, 0.3f, 17.0f};  // SEVE_008
    engine.prop_offset = JCVec3{1.0f, 2.0f, -0.2f}; // only .y consumed
    engine.engine_axis = JCVec3{0.0f, 0.0f, 1.0f};
    const JCVec3 prop = jc_boat_prop_point(engine);
    REQUIRE(prop.x == Approx(0.0f));
    REQUIRE(prop.y == Approx(0.3f));
    REQUIRE(prop.z == Approx(19.0f)); // 17 + 2*1
}

TEST_CASE("boat thrust direction, gates and symmetric throttle", "[buoyancy][boat]") {
    JCBoatEngineDesc engine;
    engine.max_acceleration = 1950000.0f; // SEVE_008
    engine.displacement_limit = 0.1f;
    const JCVec3 right{1.0f, 0.0f, 0.0f};
    const JCVec3 axis{0.0f, 1.0f, 0.0f};
    // cross(right, axis) = (0,0,1): thrust along +Z for positive throttle.
    const JCVec3 f = jc_boat_thrust(engine, 1.0f, right, axis, 1.0f, 1.0f);
    REQUIRE(f.x == Approx(0.0f).margin(1e-4f));
    REQUIRE(f.y == Approx(0.0f).margin(1e-4f));
    REQUIRE(f.z == Approx(1950000.0f));

    // No clamp, no abs: negative throttle is symmetric reverse.
    const JCVec3 rev = jc_boat_thrust(engine, -1.0f, right, axis, 1.0f, 1.0f);
    REQUIRE(rev.z == Approx(-1950000.0f));

    // Zero throttle skips.
    REQUIRE(jc_boat_thrust(engine, 0.0f, right, axis, 1.0f, 1.0f) == JCVec3{});

    // Strict displacement gate: sumV must be > limit.
    REQUIRE(jc_boat_thrust(engine, 1.0f, right, axis, 1.0f, 0.1f) == JCVec3{});
    REQUIRE(jc_boat_thrust(engine, 1.0f, right, axis, 1.0f, 0.11f).z == Approx(1950000.0f));

    // force_scale scales the thrust linearly.
    REQUIRE(jc_boat_thrust(engine, 1.0f, right, axis, 0.5f, 1.0f).z == Approx(975000.0f));

    // Degenerate cross (axis parallel to right): no direction -> zero.
    REQUIRE(jc_boat_thrust(engine, 1.0f, right, right, 1.0f, 1.0f) == JCVec3{});
}

// --- rudder -------------------------------------------------------------------------

TEST_CASE("rudder curve hits every breakpoint and restores sign", "[buoyancy][rudder]") {
    REQUIRE(jc_rudder_curve(0.0f) == Approx(0.16f)); // zero deflection still steers
    REQUIRE(jc_rudder_curve(4.0f) == Approx(0.456f));
    REQUIRE(jc_rudder_curve(8.0f) == Approx(0.746f));
    REQUIRE(jc_rudder_curve(12.0f) == Approx(0.968f));
    REQUIRE(jc_rudder_curve(16.0f) == Approx(1.144f));
    REQUIRE(jc_rudder_curve(20.0f) == Approx(1.12f));
    REQUIRE(jc_rudder_curve(24.0f) == Approx(0.8f));
    REQUIRE(jc_rudder_curve(180.0f) == Approx(0.8f));
    REQUIRE(jc_rudder_curve(2.0f) == Approx(0.308f)); // piecewise linear midpoint
    REQUIRE(jc_rudder_curve(18.0f) == Approx(1.144f + (1.12f - 1.144f) * 0.5f)); // 16..20 mid
    REQUIRE(jc_rudder_curve(-4.0f) == Approx(-0.456f));                          // sign restored
    REQUIRE(jc_rudder_curve(1000.0f) == Approx(0.8f)); // past the last breakpoint
}

TEST_CASE("rudder gates: speed > 0.5 and upright up.y > 0.85", "[buoyancy][rudder]") {
    JCBoatRudderInput in;
    in.velocity_com = JCVec3{0.0f, 0.0f, 0.5f}; // |v| == 0.5 exactly
    in.right_native = JCVec3{1.0f, 0.0f, 0.0f};
    in.up = JCVec3{0.0f, 1.0f, 0.0f};
    in.turn_force = 1000.0f;
    in.max_turn_force = 400000.0f;
    REQUIRE(jc_boat_rudder(in) == JCVec3{}); // strict > rejects

    in.velocity_com = JCVec3{0.0f, 0.0f, 0.6f};
    REQUIRE(jc_boat_rudder(in) != JCVec3{});

    in.up = JCVec3{0.0f, 0.85f, 0.0f}; // upright gate strict
    REQUIRE(jc_boat_rudder(in) == JCVec3{});
    in.up = JCVec3{0.0f, 0.9f, 0.0f};
    REQUIRE(jc_boat_rudder(in) != JCVec3{});
}

TEST_CASE("rudder force follows the decoded formula", "[buoyancy][rudder]") {
    // v = (0,0,1): u = -normalize(v) = (0,0,-1); right = (1,0,0), prop_angle
    // = 0 -> rot = -right = (-1,0,0); dot = 0; dir_pre = rot (|.|^2 = 1 >
    // 0.1) -> dir = (-1,0,0). curve(0) = 0.16; magnitude = min(1000*1,
    // 400000) = 1000 -> force = (-160, 0, 0).
    JCBoatRudderInput in;
    in.velocity_com = JCVec3{0.0f, 0.0f, 1.0f};
    in.right_native = JCVec3{1.0f, 0.0f, 0.0f};
    in.up = JCVec3{0.0f, 1.0f, 0.0f};
    in.turn_force = 1000.0f;
    in.max_turn_force = 400000.0f;
    in.force_scale = 1.0f;
    const JCVec3 f = jc_boat_rudder(in);
    REQUIRE(f.x == Approx(-160.0f).margin(1e-3f));
    REQUIRE(f.y == Approx(0.0f).margin(1e-4f));
    REQUIRE(f.z == Approx(0.0f).margin(1e-4f));

    // omega contributes: v = v_com + omega x r.
    in.velocity_com = JCVec3{};
    in.omega = JCVec3{0.0f, 10.0f, 0.0f};
    in.rudder_offset = JCVec3{0.0f, 0.0f, 0.1f}; // omega x r = (1, 0, 0)
    const JCVec3 g = jc_boat_rudder(in);
    // v = (1,0,0): u = (-1,0,0); rot = (-1,0,0); dot = 1; dir_pre = 0 ->
    // |dir_pre|^2 <= 0.1 -> dir = dir_pre = 0 -> zero force (degenerate).
    REQUIRE(g == JCVec3{});

    // Magnitude clamp: min(|TurnForce|*|v|^2, MaxTurnForce).
    in.velocity_com = JCVec3{0.0f, 0.0f, 30.0f}; // |v|^2 = 900
    in.omega = JCVec3{};
    in.rudder_offset = JCVec3{};
    in.max_turn_force = 1000.0f; // clamp below |TF|*|v|^2 = 900000
    in.turn_force = 1000.0f;
    const JCVec3 clamped = jc_boat_rudder(in);
    // u = (0,0,-1), rot = (-1,0,0), dot = 0, dir = (-1,0,0); magnitude 1000;
    // curve(0) = 0.16 -> x = -160.
    REQUIRE(clamped.x == Approx(-160.0f).margin(1e-3f));
}

// --- SeaVehicle tail ---------------------------------------------------------------

TEST_CASE("SeaVehicle tail is -dt*FrontArea*Drag*|v|*v, point-less", "[buoyancy][tail]") {
    const JCVec3 v{0.0f, 0.0f, 2.0f};
    const JCVec3 j = jc_sea_vehicle_tail(v, 1.0f, 2.0f, 0.5f);
    // scalar = -0.5*1*2*2 = -2 -> J = (0,0,-4)
    REQUIRE(j.x == Approx(0.0f).margin(1e-6f));
    REQUIRE(j.y == Approx(0.0f).margin(1e-6f));
    REQUIRE(j.z == Approx(-4.0f));

    // SEVE_008 exact +0.0/+0.0 fields: inert.
    REQUIRE(jc_sea_vehicle_tail(v, 0.0f, 0.0f, 0.5f) == JCVec3{});
    // Zero velocity: zero tail.
    REQUIRE(jc_sea_vehicle_tail(JCVec3{}, 1.0f, 2.0f, 0.5f) == JCVec3{});
}

// --- dispatch + determinism --------------------------------------------------------

TEST_CASE("water step dispatches Boyancy -> boat -> tail -> integrate", "[buoyancy][dispatch]") {
    const JCBuoyancyModel model = make_model(); // sphere at plane, gate open
    JCBoatEngineDesc engine;
    engine.max_acceleration = 1950000.0f;
    engine.displacement_limit = 0.1f;
    JCBoatRudderInput rudder;
    rudder.velocity_com = JCVec3{0.0f, 0.0f, 1.0f};
    rudder.right_native = JCVec3{1.0f, 0.0f, 0.0f};
    rudder.up = JCVec3{0.0f, 1.0f, 0.0f};
    rudder.turn_force = 1000.0f;
    rudder.max_turn_force = 400000.0f;

    JCWaterStepInput in;
    in.water_level = 0.0f;
    in.dt = 1.0f / 120.0f;
    in.gravity = JCVec3{0.0f, -22.0f, 0.0f};
    in.inv_mass = 1.0f / 80000.0f;
    in.buoyancy = make_step(0.0f);
    in.damping.seed = 80000.0f;
    in.damping.damp_val = 80000.0f;
    in.engine = &engine;
    in.throttle = 1.0f;
    in.body_right = JCVec3{1.0f, 0.0f, 0.0f};
    in.engine_axis_world = JCVec3{0.0f, 1.0f, 0.0f};
    in.rudder = &rudder;
    in.front_area = 0.0f; // SEVE_008 inert tail
    in.sea_drag = 0.0f;
    in.force_scale = 1.0f;

    const auto out = jc_water_step(model, in);
    REQUIRE(out.has_value());
    // Same-step Sigma V: half-submerged sphere -> displacement gate open.
    REQUIRE(out.value().sum_volume == Approx(kHalfVolume).margin(1e-4f));
    REQUIRE(out.value().boat_force.z == Approx(1950000.0f).margin(1.0f));
    REQUIRE(out.value().boat_force.x == Approx(-160.0f).margin(1e-2f));
    REQUIRE(out.value().tail_force == JCVec3{});
    // Buoyancy: lift only (zero point velocity -> drag skipped).
    REQUIRE(out.value().buoyancy_force.y ==
            Approx(1000.0f * 1.0f * kHalfVolume * 9.82f).margin(1e-1f));
    // Damping tail: factor = seed/dampVal with the same-step volume.
    const float damp_val = 1000.0f * kHalfVolume * 1.1f + 80000.0f;
    REQUIRE(out.value().damp_val == Approx(damp_val).margin(1e-1f));
    REQUIRE(out.value().damping_factor == Approx(80000.0f / damp_val).margin(1e-5f));
    // Integrate: v = (0,0,0) * factor + inv_mass*dt*F + dt*gravity, rates 0.
    // x: (1/80000)*(1/120)*(-160) = -1.6667e-5; y: (1/80000)*(1/120)*lift
    //    - 22/120; z: (1/80000)*(1/120)*(1950000 - 160*0) approx 0.203125.
    const float inv_dt = in.inv_mass * in.dt;
    REQUIRE(out.value().velocity.x == Approx(inv_dt * (-160.0f)).margin(1e-6f));
    REQUIRE(out.value().velocity.y ==
            Approx(inv_dt * out.value().buoyancy_force.y - 22.0f * in.dt).margin(1e-4f));
    REQUIRE(out.value().velocity.z ==
            Approx(inv_dt * (1950000.0f - 160.0f * 0.0f) + 0.0f).margin(1e-3f));

    SECTION("gate closed: no buoyancy, no thrust, gravity only") {
        JCWaterStepInput dry = in;
        dry.water_level = -10.0f; // below aabb_min.y + 0.15 = -0.85
        dry.rudder = nullptr;     // isolate: no buoyancy, no rudder
        const auto r = jc_water_step(model, dry);
        REQUIRE(r.has_value());
        REQUIRE(r.value().sum_volume == 0.0f);
        REQUIRE(r.value().boat_force == JCVec3{}); // strict gate: 0 > 0.1 false
        REQUIRE(r.value().buoyancy_force == JCVec3{});
        REQUIRE(r.value().damping_factor == 1.0f); // prev == dampVal == seed
        REQUIRE(r.value().velocity.y == Approx(-22.0f * in.dt).margin(1e-6f));
    }

    SECTION("boat gate reads the same-step volume") {
        // Water between the plane gate (-0.85) and the sphere bottom: gate
        // open, but depth = 0.8 > r = 0.75 -> V = 0 -> strict boat gate
        // (0 > 0.1) closes: the identical engine now produces no thrust.
        JCWaterStepInput low = in;
        low.water_level = -0.8f;
        low.rudder = nullptr; // isolate the engine from the rudder force
        const auto r = jc_water_step(model, low);
        REQUIRE(r.has_value());
        REQUIRE(r.value().sum_volume == 0.0f);
        REQUIRE(r.value().boat_force == JCVec3{});
    }

    SECTION("negative dt errors") {
        JCWaterStepInput bad = in;
        bad.dt = -1.0f;
        const auto r = jc_water_step(model, bad);
        REQUIRE_FALSE(r.has_value());
        REQUIRE(r.error().code == JCErrorCode::invalid_argument);
    }
}

TEST_CASE("water step is deterministic: identical inputs -> identical bits + hash",
          "[buoyancy][determinism]") {
    const JCBuoyancyModel model = make_model();
    JCBoatEngineDesc engine;
    engine.max_acceleration = 1950000.0f;
    engine.displacement_limit = 0.1f;

    JCWaterStepInput in;
    in.water_level = 0.0f;
    in.dt = 1.0f / 120.0f;
    in.gravity = JCVec3{0.0f, -22.0f, 0.0f};
    in.linear_rate = 0.6f;
    in.angular_rate = 2.0f;
    in.inv_mass = 1.0f / 80000.0f;
    in.velocity = JCVec3{0.1f, -0.05f, 2.0f};
    in.omega = JCVec3{0.0f, 0.01f, 0.0f};
    in.buoyancy = make_step(0.0f);
    in.buoyancy.sphere_point_velocities = {JCVec3{0.1f, 0.0f, 2.0f}};
    in.damping.seed = 80000.0f;
    in.damping.damp_val = 80000.0f;
    in.engine = &engine;
    in.throttle = 0.75f;
    in.body_right = JCVec3{1.0f, 0.0f, 0.0f};
    in.engine_axis_world = JCVec3{0.0f, 1.0f, 0.0f};
    in.front_area = 4.0f;
    in.sea_drag = 2.0f;
    in.force_scale = 1.0f;

    const auto r1 = jc_water_step(model, in);
    const auto r2 = jc_water_step(model, in);
    REQUIRE(r1.has_value());
    REQUIRE(r2.has_value());
    const JCWaterStepOutput &first = r1.value();
    const JCWaterStepOutput &second = r2.value();

    // Bit-identical, not just approximate: field-wise equality over floats
    // and vectors (no memcmp: struct padding is not output state).
    REQUIRE(first.velocity.x == second.velocity.x);
    REQUIRE(first.velocity.y == second.velocity.y);
    REQUIRE(first.velocity.z == second.velocity.z);
    REQUIRE(first.omega.x == second.omega.x);
    REQUIRE(first.omega.y == second.omega.y);
    REQUIRE(first.omega.z == second.omega.z);
    REQUIRE(first.sum_volume == second.sum_volume);
    REQUIRE(first.damp_val == second.damp_val);
    REQUIRE(first.damping_factor == second.damping_factor);
    REQUIRE(first.buoyancy_force.x == second.buoyancy_force.x);
    REQUIRE(first.buoyancy_force.y == second.buoyancy_force.y);
    REQUIRE(first.buoyancy_force.z == second.buoyancy_force.z);
    REQUIRE(first.boat_force.x == second.boat_force.x);
    REQUIRE(first.boat_force.y == second.boat_force.y);
    REQUIRE(first.boat_force.z == second.boat_force.z);
    REQUIRE(first.tail_force.x == second.tail_force.x);
    REQUIRE(first.tail_force.y == second.tail_force.y);
    REQUIRE(first.tail_force.z == second.tail_force.z);
    REQUIRE(first.hash == second.hash);
    REQUIRE(first.hash != 0);

    // One changed input bit -> different hash (the hash covers the state).
    JCWaterStepInput changed = in;
    changed.throttle = 0.75f + std::numeric_limits<float>::epsilon();
    const auto r = jc_water_step(model, changed);
    REQUIRE(r.has_value());
    REQUIRE(r.value().hash != first.hash);
}
