// W8.1 buoyancy integration tests (docs/playability-plan.md W8.1): the
// floating-body seam over the decoded pfxBoyancy math core + the Jolt
// sea-chassis body. Synthetic bodies only — no corpus, no Godot, no clock.
//
// Covers: sphere cap below/above the plane through the integrated step, the
// plane-gate expansion (D4), the normal/tangent drag split, the damping tail,
// the decoded integrate order, float equilibrium at the documented
// waterline, two-run hash determinism, checkpoint round-trip (save records),
// boat thrust/displacement gate/rudder torque and non-finite rejection.

#include "physics/buoyancy_integration.hpp"
#include "physics/jc_physics_world.hpp"
#include "runtime/game_session.hpp"
#include "runtime/save_system.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

constexpr float kDt = 1.0f / 120.0f;

// One-sphere floating model: radius r, Boyancy/Drag/SideArea, mass and inertia.
JCFloatingBodyModel make_model(float radius = 1.0f, float boyancy = 1.0f, float drag = 0.0f,
                               float side_area = 0.0f, float mass = 1000.0f,
                               std::vector<JCVec3> centres = {JCVec3{0.0f, 0.0f, 0.0f}}) {
    JCFloatingBodyModel model;
    model.buoyancy.sphere_rad = radius;
    model.buoyancy.boyancy = boyancy;
    model.buoyancy.drag = drag;
    model.buoyancy.side_area = side_area;
    model.buoyancy.sphere_centres = std::move(centres);
    model.mass = mass;
    model.inertia_diagonal = {1000.0f, 1000.0f, 1000.0f};
    return model;
}

JCFloatingBodyState make_state(const JCFloatingBodyModel &model, float y,
                               const std::array<float, 4> &rotation = {0.0f, 0.0f, 0.0f, 1.0f}) {
    const auto state = jc_floating_body_state_init(model, JCVec3{0.0f, y, 0.0f}, rotation);
    REQUIRE(state.has_value());
    return state.value();
}

JCFloatingBodyStepInput make_input(float water_level = 0.0f, float dt = kDt) {
    JCFloatingBodyStepInput input;
    input.water_level = water_level;
    input.dt = dt;
    input.gravity = JCVec3{0.0f, 0.0f, 0.0f};
    input.inv_mass = 1.0f / 1000.0f;
    return input;
}

// Little-endian float32 write for synthetic pfxBoyancy payloads.
void write_f32(std::vector<std::uint8_t> &bytes, std::size_t offset, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    for (int i = 0; i < 4; ++i) {
        bytes[offset + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>((bits >> (8 * i)) & 0xFFu);
    }
}

} // namespace

TEST_CASE("floating body: sphere above the plane is gated and lifts nothing",
          "[buoyancy][floating]") {
    const JCFloatingBodyModel model = make_model();
    const JCFloatingBodyState state = make_state(model, 5.0f);
    const auto out = jc_floating_body_step(model, state, make_input());
    REQUIRE(out.has_value());
    CHECK(out.value().gated);
    CHECK(out.value().sum_volume == 0.0f);
    CHECK(out.value().buoyancy_force.y == 0.0f);
}

TEST_CASE("floating body: fully submerged sphere displaces the full volume and lifts",
          "[buoyancy][floating]") {
    const JCFloatingBodyModel model = make_model();
    const JCFloatingBodyState state = make_state(model, -5.0f);
    const auto out = jc_floating_body_step(model, state, make_input());
    REQUIRE(out.has_value());
    CHECK_FALSE(out.value().gated);
    const float full_volume = (4.0f / 3.0f) * 3.14159265358979323846f;
    CHECK(out.value().sum_volume == Approx(full_volume).margin(1.0e-6f));
    CHECK(out.value().buoyancy_force.x == 0.0f);
    CHECK(out.value().buoyancy_force.z == 0.0f);
    CHECK(out.value().buoyancy_force.y ==
          Approx(1000.0f * 1.0f * full_volume * 9.82f).margin(1.0e-2f));
    CHECK(out.value().buoyancy_force.y > 0.0f);
}

TEST_CASE("floating body: half-submerged sphere matches the decoded cap formula",
          "[buoyancy][floating]") {
    const JCFloatingBodyModel model = make_model();
    const JCFloatingBodyState state = make_state(model, 0.0f);
    const auto out = jc_floating_body_step(model, state, make_input());
    REQUIRE(out.has_value());
    // h = r, C = pi*r^2*(3r-r)/3 = 2*pi/3; depth = 0 -> V = C.
    const float half_volume = 3.14159265358979323846f * 2.0f / 3.0f;
    CHECK(out.value().sum_volume == Approx(half_volume).margin(1.0e-6f));
    CHECK(out.value().buoyancy_force.y == Approx(1000.0f * half_volume * 9.82f).margin(1.0e-2f));
}

TEST_CASE("floating body: plane gate uses the 0.15 outward expansion (D4)",
          "[buoyancy][floating][plane-gate]") {
    const JCFloatingBodyModel model = make_model();
    const JCFloatingBodyState state = make_state(model, 0.0f);
    // aabb_min = -0.15 exactly: strict 0 > -0.15 + 0.15 = 0 is false.
    JCFloatingBodyStepInput at_gate = make_input();
    at_gate.aabb_min_y = -0.15f;
    const auto closed = jc_floating_body_step(model, state, at_gate);
    REQUIRE(closed.has_value());
    CHECK(closed.value().gated);
    // Just below the bound opens the gate.
    JCFloatingBodyStepInput below = make_input();
    below.aabb_min_y = -0.151f;
    const auto open = jc_floating_body_step(model, state, below);
    REQUIRE(open.has_value());
    CHECK_FALSE(open.value().gated);
}

TEST_CASE("floating body: drag splits normal and tangent components",
          "[buoyancy][floating][drag]") {
    const JCFloatingBodyModel model = make_model(1.0f, 0.0f, 1.0f, 2.0f);
    JCFloatingBodyState state = make_state(model, 0.0f);
    const float half_area = 3.14159265358979323846f * 0.5f; // r^2*acos(0)

    SECTION("tangent velocity drags along vt with SideArea") {
        state.linear_velocity = JCVec3{1.0f, 0.0f, 0.0f}; // perpendicular to body Z
        const auto out = jc_floating_body_step(model, state, make_input());
        REQUIRE(out.has_value());
        CHECK(out.value().buoyancy_force.x ==
              Approx(-0.5f * half_area * 1.0f * 2.0f).margin(1.0e-6f));
        CHECK(out.value().buoyancy_force.y == 0.0f);
        CHECK(out.value().buoyancy_force.z == 0.0f);
    }
    SECTION("normal velocity drags along the body Z axis") {
        state.linear_velocity = JCVec3{0.0f, 0.0f, 1.0f}; // along body Z
        const auto out = jc_floating_body_step(model, state, make_input());
        REQUIRE(out.has_value());
        CHECK(out.value().buoyancy_force.z ==
              Approx(-0.5f * half_area * 1.0f * 1.0f).margin(1.0e-6f));
        CHECK(out.value().buoyancy_force.x == 0.0f);
    }
    SECTION("drag skips below the 1e-4 squared-speed epsilon") {
        state.linear_velocity = JCVec3{0.001f, 0.0f, 0.0f}; // |v|^2 = 1e-6
        const auto out = jc_floating_body_step(model, state, make_input());
        REQUIRE(out.has_value());
        CHECK(out.value().buoyancy_force.x == 0.0f);
    }
}

TEST_CASE("floating body: damping tail rewrites the inverse mass", "[buoyancy][floating]") {
    const JCFloatingBodyModel model = make_model();
    const JCFloatingBodyState state = make_state(model, -5.0f);
    const auto out = jc_floating_body_step(model, state, make_input());
    REQUIRE(out.has_value());
    const float expected_damp = 1000.0f * out.value().sum_volume * 1.1f + model.mass;
    CHECK(out.value().damp_val == Approx(expected_damp).margin(1.0e-2f));
    // The tail's factor is min(1, prev/dampVal); prev starts at the seed mass.
    CHECK(out.value().damping_factor == Approx(model.mass / expected_damp).margin(1.0e-6f));
    CHECK(out.value().next_inv_mass == Approx(1.0f / expected_damp).margin(1.0e-9f));
}

TEST_CASE("floating body: the decoded integrate order is preserved",
          "[buoyancy][floating][integrate]") {
    const JCFloatingBodyModel model = make_model();
    JCFloatingBodyState state = make_state(model, -5.0f);
    state.linear_velocity = JCVec3{0.0f, 1.0f, 0.0f};
    JCFloatingBodyStepInput input = make_input();
    input.gravity = JCVec3{0.0f, -22.0f, 0.0f};
    input.inv_mass = 1.0f / model.mass;
    const auto out = jc_floating_body_step(model, state, input);
    REQUIRE(out.has_value());
    // Decoded order: vy *= damping factor; v += inv_mass*dt*F; v += dt*gravity;
    // v *= max(0,1-rate*dt).
    const float rate = model.linear_rate;
    const float expected_y = ((1.0f * out.value().damping_factor +
                               input.inv_mass * input.dt * out.value().buoyancy_force.y) +
                              input.dt * -22.0f) *
                             (1.0f - rate * input.dt);
    CHECK(out.value().state.linear_velocity.y == Approx(expected_y).margin(1.0e-5f));
    // Damping tail applied before integration: factor starts below 1.
    CHECK(out.value().damping_factor < 1.0f);
}

TEST_CASE("floating body: a body settles at the documented waterline",
          "[buoyancy][floating][equilibrium]") {
    // One sphere r = 1, Boyancy 2, mass 1000 at the decoded sea-chassis
    // effective gravity 9.82. The decoded damping tail makes the effective
    // inverse mass 1/dampVal with dampVal = 1000*V*1.1 + mass, so the
    // equilibrium solves 1000*2*V*9.82 = 9.82*(1100*V + 1000), i.e.
    // V = 1.111 m^3: a cap of height h ~ 0.66, centre ~0.34 m ABOVE the plane.
    JCFloatingBodyModel model = make_model(1.0f, 2.0f, 0.0f, 0.0f, 1000.0f);
    model.linear_rate = 4.0f;
    JCFloatingBodyState state = make_state(model, 0.0f);
    JCFloatingBodyStepInput input = make_input();
    input.gravity = JCVec3{0.0f, -9.82f, 0.0f};
    input.inv_mass = 1.0f / model.mass;
    for (int i = 0; i < 4000; ++i) {
        const auto out = jc_floating_body_step(model, state, input);
        REQUIRE(out.has_value());
        state = out.value().state;
        input.inv_mass = out.value().next_inv_mass;
    }
    CHECK(state.position.y > 0.25f);
    CHECK(state.position.y < 0.45f);
    CHECK(std::fabs(state.linear_velocity.y) < 0.05f);
}

TEST_CASE("floating body: two runs produce identical hashes", "[buoyancy][floating][hash]") {
    JCFloatingBodyModel model = make_model(0.75f, 1.0f, 0.4f, 1.5f, 2000.0f,
                                           {JCVec3{0.0f, 0.0f, 1.0f}, JCVec3{0.0f, 0.0f, -1.0f}});
    model.linear_rate = 0.5f;
    model.angular_rate = 0.3f;
    JCFloatingBodyState state = make_state(model, 0.1f, {0.0f, 0.0f, 0.0f, 1.0f});
    state.linear_velocity = JCVec3{0.2f, 0.0f, 0.1f};
    JCFloatingBodyStepInput input = make_input();
    input.gravity = JCVec3{0.0f, -22.0f, 0.0f};
    input.inv_mass = 1.0f / model.mass;

    const auto run = [&](std::uint64_t &last_hash) {
        JCFloatingBodyState local = state;
        JCFloatingBodyStepInput local_input = input;
        for (int i = 0; i < 600; ++i) {
            const auto out = jc_floating_body_step(model, local, local_input);
            REQUIRE(out.has_value());
            local = out.value().state;
            local_input.inv_mass = out.value().next_inv_mass;
            last_hash = out.value().hash;
        }
        return local;
    };
    std::uint64_t hash_a = 0;
    std::uint64_t hash_b = 0;
    const JCFloatingBodyState a = run(hash_a);
    const JCFloatingBodyState b = run(hash_b);
    CHECK(hash_a == hash_b);
    CHECK(jc_floating_body_state_hash(a) == jc_floating_body_state_hash(b));
    CHECK(a.position == b.position);
    CHECK(a.rotation == b.rotation);
}

TEST_CASE("floating body: the pfxBoyancy payload builds the authority model",
          "[buoyancy][floating][pfx]") {
    // Decoded pfxBoyancy layout (section 7.5): fixed part 0x34 then inline
    // vec4 sphere centres. The PFX floating rigid body supplies the mass
    // properties (section 7.2) and the decoded COM pivot (section 7.16).
    std::vector<std::uint8_t> bytes(0x34 + 16, 0);
    write_f32(bytes, kJCPfxBoyancySphereRadOffset, 0.75f);
    write_f32(bytes, kJCPfxBoyancyBoyancyOffset, 1.5f);
    write_f32(bytes, kJCPfxBoyancyDragOffset, 2.0f);
    write_f32(bytes, kJCPfxBoyancySideAreaOffset, 0.5f);
    write_f32(bytes, kJCPfxBoyancySpheresOffset + 0, 0.0f);
    write_f32(bytes, kJCPfxBoyancySpheresOffset + 4, 0.0f);
    write_f32(bytes, kJCPfxBoyancySpheresOffset + 8, 1.0f);
    const auto decoded = jc_buoyancy_model_from_bytes(bytes.data(), bytes.size());
    REQUIRE(decoded.has_value());
    CHECK(decoded.value().sphere_rad == 0.75f);
    CHECK(decoded.value().sphere_centres.size() == 1);

    JCFloatingBodyModel model;
    model.buoyancy = decoded.value();
    model.mass = kJCSve008Mass;
    model.inertia_diagonal = {kJCSve008Inertia, kJCSve008Inertia, kJCSve008Inertia};
    model.center_of_mass = kJCSve008CenterOfMass;
    const auto state =
        jc_floating_body_state_init(model, JCVec3{0.0f, 70.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f});
    REQUIRE(state.has_value());
    JCFloatingBodyStepInput input;
    input.water_level = 70.0f;
    input.dt = kDt;
    input.inv_mass = 1.0f / model.mass;
    const auto stepped = jc_floating_body_step(model, state.value(), input);
    REQUIRE(stepped.has_value());
    CHECK(stepped.value().sum_volume > 0.0f);
    CHECK(std::isfinite(stepped.value().state.position.y));
}

TEST_CASE("floating body: checkpoint state round-trips through the save records",
          "[buoyancy][floating][checkpoint]") {
    const JCFloatingBodyModel model = make_model();
    JCFloatingBodyState state = make_state(model, -2.0f);
    state.linear_velocity = JCVec3{0.5f, -0.25f, 1.5f};
    state.angular_velocity = JCVec3{0.1f, 0.2f, -0.3f};
    state.damping.damp_val = 1234.5f;
    state.rotation = {0.0f, 0.38268343f, 0.0f, 0.92387953f};

    JCStateRecord record;
    record.kind = JCRecordKind::floating_body_state;
    record.stable_id = 7;
    JCFloatingBodyStateRecord payload;
    payload.stable_index = 3;
    payload.position = {state.position.x, state.position.y, state.position.z};
    payload.rotation = state.rotation;
    payload.linear_velocity = {state.linear_velocity.x, state.linear_velocity.y,
                               state.linear_velocity.z};
    payload.angular_velocity = {state.angular_velocity.x, state.angular_velocity.y,
                                state.angular_velocity.z};
    payload.damp_val = state.damping.damp_val;
    record.payload = payload;
    const JCStateRecordSet records{record};

    const auto bytes = jc_serialize_state_records(records);
    REQUIRE(bytes.has_value());
    const auto decoded = jc_deserialize_state_records(bytes.value());
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == 1);
    const auto *restored = std::get_if<JCFloatingBodyStateRecord>(&decoded.value()[0].payload);
    REQUIRE(restored != nullptr);
    CHECK(restored->stable_index == 3);
    CHECK(restored->position == payload.position);
    CHECK(restored->rotation == payload.rotation);
    CHECK(restored->linear_velocity == payload.linear_velocity);
    CHECK(restored->angular_velocity == payload.angular_velocity);
    CHECK(restored->damp_val == payload.damp_val);
}

TEST_CASE("floating body: boat thrust honours the same-step displacement gate",
          "[buoyancy][floating][boat]") {
    const JCFloatingBodyModel model = make_model(); // fully submerged: sum V > 0.1
    const JCFloatingBodyState state = make_state(model, -5.0f);
    JCBoatEngineDesc engine;
    engine.max_acceleration = 1000.0f;
    engine.displacement_limit = 0.1f;
    engine.engine_axis = JCVec3{0.0f, 1.0f, 0.0f};
    engine.prop_offset = JCVec3{0.0f, 1.0f, 0.0f};
    JCFloatingBodyStepInput input = make_input();
    input.engine = &engine;
    input.throttle = 1.0f;
    input.body_right = JCVec3{1.0f, 0.0f, 0.0f};
    input.engine_axis_world = JCVec3{0.0f, 1.0f, 0.0f};
    const auto out = jc_floating_body_step(model, state, input);
    REQUIRE(out.has_value());
    // direction = normalize(cross(right, axis)) = +Z.
    CHECK(out.value().boat_force.x == 0.0f);
    CHECK(out.value().boat_force.z == Approx(1000.0f).margin(1.0e-4f));
    // Prop point is (0,1,0): torque = r x F = +X * force.
    CHECK(out.value().torque.x == Approx(1000.0f).margin(1.0e-4f));

    JCBoatEngineDesc closed = engine;
    closed.displacement_limit = 10.0f; // strict Sigma V > limit fails
    input.engine = &closed;
    const auto gated = jc_floating_body_step(model, state, input);
    REQUIRE(gated.has_value());
    CHECK(gated.value().boat_force.z == 0.0f);

    // Zero throttle skips too (negative throttle is symmetric reverse).
    input.engine = &engine;
    input.throttle = 0.0f;
    const auto idle = jc_floating_body_step(model, state, input);
    REQUIRE(idle.has_value());
    CHECK(idle.value().boat_force.z == 0.0f);
    input.throttle = -1.0f;
    const auto reverse = jc_floating_body_step(model, state, input);
    REQUIRE(reverse.has_value());
    CHECK(reverse.value().boat_force.z == Approx(-1000.0f).margin(1.0e-4f));
}

TEST_CASE("floating body: rudder force applies at the rudder offset",
          "[buoyancy][floating][rudder]") {
    // No spheres: no buoyancy torque; engine null so the rudder is the only
    // force. The expected torque is r x F from the decoded rudder function.
    JCFloatingBodyModel model = make_model(1.0f, 0.0f, 0.0f, 0.0f, 1000.0f, {});
    const JCFloatingBodyState state = make_state(model, 0.0f);
    JCBoatRudderInput rudder;
    rudder.velocity_com = JCVec3{0.0f, 0.0f, 5.0f};
    rudder.rudder_offset = JCVec3{1.0f, 0.0f, 0.0f};
    rudder.right_native = JCVec3{1.0f, 0.0f, 0.0f};
    rudder.up = JCVec3{0.0f, 1.0f, 0.0f};
    rudder.turn_force = 1000.0f;
    rudder.max_turn_force = 400000.0f;
    JCFloatingBodyStepInput input = make_input();
    input.rudder = &rudder;
    const auto out = jc_floating_body_step(model, state, input);
    REQUIRE(out.has_value());
    const JCVec3 expected_force = jc_boat_rudder(rudder);
    CHECK(jc_length_sq(expected_force) > 0.0f);
    const JCVec3 expected_torque = jc_cross(rudder.rudder_offset, expected_force);
    CHECK(out.value().torque.x == Approx(expected_torque.x).margin(1.0e-4f));
    CHECK(out.value().torque.y == Approx(expected_torque.y).margin(1.0e-4f));
    CHECK(out.value().torque.z == Approx(expected_torque.z).margin(1.0e-4f));
}

TEST_CASE("floating body: non-finite and out-of-domain inputs are rejected",
          "[buoyancy][floating][errors]") {
    const JCFloatingBodyModel model = make_model();
    const JCFloatingBodyState state = make_state(model, -1.0f);

    SECTION("non-finite dt") {
        JCFloatingBodyStepInput input = make_input();
        input.dt = std::nanf("");
        const auto out = jc_floating_body_step(model, state, input);
        REQUIRE_FALSE(out.has_value());
        CHECK(out.error().code == JCErrorCode::invalid_argument);
    }
    SECTION("negative dt") {
        JCFloatingBodyStepInput input = make_input();
        input.dt = -1.0f;
        CHECK_FALSE(jc_floating_body_step(model, state, input).has_value());
    }
    SECTION("non-finite mass") {
        JCFloatingBodyModel broken = model;
        broken.mass = std::nanf("");
        CHECK_FALSE(jc_floating_body_step(broken, state, make_input()).has_value());
    }
    SECTION("zero inertia lane") {
        JCFloatingBodyModel broken = model;
        broken.inertia_diagonal = {0.0f, 1.0f, 1.0f};
        CHECK_FALSE(jc_floating_body_step(broken, state, make_input()).has_value());
    }
    SECTION("zero-length rotation") {
        JCFloatingBodyState broken = state;
        broken.rotation = {0.0f, 0.0f, 0.0f, 0.0f};
        CHECK_FALSE(jc_floating_body_step(model, broken, make_input()).has_value());
    }
    SECTION("non-finite velocity") {
        JCFloatingBodyState broken = state;
        broken.linear_velocity = JCVec3{0.0f, std::nanf(""), 0.0f};
        CHECK_FALSE(jc_floating_body_step(model, broken, make_input()).has_value());
    }
    SECTION("non-finite boat engine") {
        JCBoatEngineDesc engine;
        engine.max_acceleration = std::nanf("");
        JCFloatingBodyStepInput input = make_input();
        input.engine = &engine;
        CHECK_FALSE(jc_floating_body_step(model, state, input).has_value());
    }
    SECTION("init rejects a zero rotation") {
        const auto out = jc_floating_body_state_init(model, JCVec3{}, {0.0f, 0.0f, 0.0f, 0.0f});
        REQUIRE_FALSE(out.has_value());
        CHECK(out.error().code == JCErrorCode::invalid_argument);
    }
}

// --- the Jolt sea chassis (docs/decoding-reference.md section 7.16) ---------

TEST_CASE("sea chassis: decoded dynamic body with the 9.82/22 gravity factor",
          "[buoyancy][floating][jolt]") {
    JCPhysicsWorld world;
    JCPhysicsSeaChassisDesc desc;
    desc.hull.shape = JCPhysicsShapeKind::box;
    desc.hull.box_half_extents = {2.0f, 0.5f, 10.0f};
    desc.position = {3.0f, 70.0f, -4.0f};
    // The box hull's own COM is zero; the body position is the sea-chassis
    // pivot (a nonzero shape COM would shift the reported COM by -shapeCOM).
    desc.shape_center_of_mass = {0.0f, 0.0f, 0.0f};
    const auto added = world.add_sea_chassis(desc);
    REQUIRE(added.has_value());
    CHECK(world.body_count() == 1);
    const auto transform = world.get_transform(added.value());
    REQUIRE(transform.has_value());
    CHECK(transform.value().position[0] == Approx(3.0f));
    CHECK(transform.value().position[1] == Approx(70.0f));
    CHECK(transform.value().position[2] == Approx(-4.0f));
    const auto gravity_factor = world.body_gravity_factor(added.value());
    REQUIRE(gravity_factor.has_value());
    CHECK(gravity_factor.value() == Approx(9.82f / 22.0f));
    // The decoded tensor diagonal is carried verbatim (the sea-chassis setup
    // does not derive it from the hull).
    const auto mass = world.body_mass(added.value());
    REQUIRE(mass.has_value());
    CHECK(mass.value() == Approx(kJCSve008Mass));
}

// --- session wiring (W8.1): floating vehicles in the vehicle phase ----------

namespace {

// A Playing session (no mission) with one registered vehicle and one
// configured floating body seeded at the analytic waterline.
struct FloatingSession {
    JCPhysicsWorld world;
    std::unique_ptr<JCGameSession> session;

    FloatingSession() {
        auto made = JCGameSession::create();
        REQUIRE(made.has_value());
        session = std::move(made.value());
        REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
        REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
        REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
        session->attach_physics_world(&world);
        REQUIRE(session->set_water_locomotion(true, 70.0f).has_value());

        ActorDefinition definition;
        definition.spawn_index = 0;
        definition.kind = ActorKind::vehicle;
        definition.transform.authored = true;
        definition.transform.values = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f,  0.0f,
                                       0.0f, 0.0f, 1.0f, 0.0f, 70.0f, 0.0f};
        REQUIRE(session->entity_registry().register_actor(definition).has_value());

        JCFloatingBodyConfig config;
        config.model = make_model(1.0f, 2.0f, 0.0f, 0.0f, 1000.0f);
        config.model.linear_rate = 4.0f;
        config.model.angular_rate = 1.0f;
        config.hull.shape = JCPhysicsShapeKind::box;
        config.hull.box_half_extents = {2.0f, 0.5f, 5.0f};
        config.stable_ordinal = 0x140000;
        REQUIRE(session->set_floating_body_config(0, config).has_value());

        JCFloatingBodyRuntimeState seed;
        seed.active = true;
        seed.position = {0.0f, 70.34f, 0.0f}; // the analytic waterline (B=2, m=1000)
        seed.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
        seed.damp_val = 1000.0f;
        seed.ticks = 1;
        REQUIRE(session->entity_registry().set_floating_body_state(0, seed).has_value());
    }

    void run(int steps) {
        JCInputFrame frame;
        for (int i = 0; i < steps; ++i) {
            REQUIRE(session->step(frame).has_value());
        }
    }
};

} // namespace

TEST_CASE("game session: the floating vehicle steps, snapshots and checkpoints",
          "[buoyancy][floating][session]") {
    FloatingSession fixture;
    fixture.run(600);

    const JCFloatingBodyRuntimeState *state = fixture.session->floating_body_state(0);
    REQUIRE(state != nullptr);
    CHECK(state->active);
    CHECK(state->ticks > 1);
    CHECK(state->position[1] > 70.1f);
    CHECK(state->position[1] < 70.5f);
    CHECK(state->world_handle != kInvalidVehicleWorldHandle);
    CHECK(fixture.world.body_count() == 1); // the sea chassis exists

    const JCGameSnapshot snapshot = fixture.session->current_snapshot();
    REQUIRE(snapshot.floating_bodies.rows.size() == 1);
    CHECK(snapshot.floating_bodies.count == 1);
    CHECK(snapshot.floating_bodies.active == 1);
    CHECK(snapshot.floating_bodies.rows[0].vehicle == 0);
    CHECK(snapshot.floating_bodies.rows[0].active);
    CHECK(snapshot.floating_bodies.rows[0].state_hash != 0);
    CHECK(snapshot.floating_bodies.state_hash != 0);
    // The session hash folds the floating aggregate (a changed row changes it).
    const std::uint64_t before = fixture.session->state_hash();
    JCFloatingBodyRuntimeState bumped = *state;
    bumped.position[0] += 1.0f;
    REQUIRE(fixture.session->entity_registry().set_floating_body_state(0, bumped).has_value());
    fixture.run(1);
    CHECK(fixture.session->state_hash() != before);

    // Checkpoint round-trip: capture, disturb, restore.
    const JCFloatingBodyRuntimeState captured = *fixture.session->floating_body_state(0);
    const JCStateRecordSet capture = fixture.session->capture_save_state();
    bool carries = false;
    for (const JCStateRecord &record : capture) {
        carries = carries || record.kind == JCRecordKind::floating_body_state;
    }
    CHECK(carries);
    const auto bytes = jc_serialize_state_records(capture);
    REQUIRE(bytes.has_value());
    JCFloatingBodyRuntimeState disturbed = captured;
    disturbed.position[0] = 42.0f;
    disturbed.linear_velocity[0] = 3.0f;
    REQUIRE(fixture.session->entity_registry().set_floating_body_state(0, disturbed).has_value());
    fixture.run(30);
    CHECK(fixture.session->floating_body_state(0)->position[0] != captured.position[0]);
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    gate.expected_backend = kSaveBackendNative;
    REQUIRE(fixture.session->restore_save_state(bytes.value(), gate).has_value());
    const JCFloatingBodyRuntimeState *restored = fixture.session->floating_body_state(0);
    REQUIRE(restored != nullptr);
    CHECK(restored->active);
    CHECK(restored->position == captured.position);
    CHECK(restored->rotation == captured.rotation);
    CHECK(restored->linear_velocity == captured.linear_velocity);
    CHECK(restored->angular_velocity == captured.angular_velocity);
    CHECK(restored->damp_val == captured.damp_val);
}

TEST_CASE("game session: two identical floating runs hash identically",
          "[buoyancy][floating][session][hash]") {
    const auto run_once = []() {
        FloatingSession fixture;
        fixture.run(300);
        return fixture.session->current_snapshot().floating_bodies.state_hash;
    };
    const std::uint64_t first = run_once();
    const std::uint64_t second = run_once();
    CHECK(first == second);
    CHECK(first != 0);
}

TEST_CASE("sea chassis: convex hull path and structured rejections", "[buoyancy][floating][jolt]") {
    JCPhysicsWorld world;
    JCPhysicsSeaChassisDesc desc;
    desc.hull.shape = JCPhysicsShapeKind::convex_hull;
    desc.hull.convex_radius = 0.05f;
    desc.hull.convex_vertices = {{-1.0f, 0.0f, -2.0f},
                                 {1.0f, 0.0f, -2.0f},
                                 {1.0f, 0.0f, 2.0f},
                                 {-1.0f, 0.0f, 2.0f},
                                 {0.0f, 1.0f, 0.0f}};
    const auto added = world.add_sea_chassis(desc);
    REQUIRE(added.has_value());
    CHECK(world.body_count() == 1);

    JCPhysicsSeaChassisDesc broken = desc;
    broken.mass = 0.0f;
    CHECK_FALSE(world.add_sea_chassis(broken).has_value());
    broken = desc;
    broken.shape_center_of_mass = {std::nanf(""), 0.0f, 0.0f};
    CHECK_FALSE(world.add_sea_chassis(broken).has_value());
    broken = desc;
    broken.inertia_diagonal = {3.2e6f, 0.0f, 3.2e6f};
    CHECK_FALSE(world.add_sea_chassis(broken).has_value());
    broken = desc;
    broken.gravity_factor = std::nanf("");
    CHECK_FALSE(world.add_sea_chassis(broken).has_value());
    CHECK(world.body_count() == 1);
}
