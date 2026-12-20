// Physics bridge seam tests (M8): headless deterministic gates over the
// JCPhysicsSession seam (docs/implementation-plan.md sections 1.3/6.5/7.x/10,
// milestone M8; docs/decoding-reference.md sections 7.7/7.9/7.10). Synthetic
// body descriptions, synthetic static boxes and synthetic PFX byte graphs
// only — no corpus, no Godot, no wall clock, no randomness, no file I/O.
//
// physics_bridge.cpp also contains the Godot-facing JCPhysicsBridge class, so
// this target compiles it and links godot-cpp; the tests only call the pure
// JCPhysicsSession seam and never touch the engine interface (that would
// crash without a running Godot). The Godot-facing Dictionary mapping is
// covered by the headless extension smoke test.
//
// Coverage:
// - the rigid-body world through the session: add/step/get_transform,
//   gravity-pull sanity, a body at rest staying put, out-of-range handles;
// - determinism: identical add_body/step sequences -> bit-identical
//   transforms (exact memcmp, the section 7.9 hash approach) and a sensitive
//   canonical FNV-1a snapshot hash;
// - structured rejection of invalid descriptions, gravity vectors and capsule
//   ids/dimensions (never a crash, never a mutation);
// - the capsule subsystem through the session: walk/run speed, grounded
//   support, the jump arc, step-up over a low box, the block flag against a
//   too-high box, non-finite input/state rejection without mutation and
//   bit-identical trajectories;
// - populate_from_pfx: a synthetic two-body graph (one created, one skipped
//   with a reason), handle continuation, malformed bytes and an object-less
//   graph.

#include "extension/physics_bridge.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

// 240 ticks = 2 s at the fixed 1/120 s dt (the world determinism test's
// settle horizon).
constexpr int kStepCount = 240;

// Stable ordinals from docs/decoding-reference.md section 7.9.
constexpr std::uint32_t kOrdinalGround = 0x110000;
constexpr std::uint32_t kOrdinalBox = 0x150000;
constexpr std::uint32_t kOrdinalSphere = 0x150001;

JCPhysicsBodyDesc make_ground() {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::box;
    desc.motion = JCPhysicsMotionKind::static_;
    desc.box_half_extents = {40.0f, 0.5f, 40.0f};
    desc.position = {0.0f, -0.5f, 0.0f}; // top surface at y = 0
    desc.stable_ordinal = kOrdinalGround;
    return desc;
}

JCPhysicsBodyDesc make_box() {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::box;
    desc.motion = JCPhysicsMotionKind::dynamic;
    desc.box_half_extents = {0.5f, 0.5f, 0.5f};
    desc.position = {0.0f, 2.0f, 0.0f};
    desc.mass = 5.0f;
    desc.stable_ordinal = kOrdinalBox;
    return desc;
}

JCPhysicsBodyDesc make_sphere(float radius = 0.4f, float mass = 2.0f) {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::sphere;
    desc.motion = JCPhysicsMotionKind::dynamic;
    desc.sphere_radius = radius;
    desc.position = {2.0f, 3.0f, 0.0f};
    desc.mass = mass;
    desc.stable_ordinal = kOrdinalSphere;
    return desc;
}

// Adds every description or fails the test with the error formatted.
void add_all(JCPhysicsSession &session, const std::vector<JCPhysicsBodyDesc> &descs) {
    for (const JCPhysicsBodyDesc &desc : descs) {
        JCResult<std::uint32_t> result = session.add_body(desc);
        REQUIRE(result.has_value());
    }
}

std::vector<JCPhysicsBodyTransform> snapshot(const JCPhysicsSession &session, std::size_t count) {
    std::vector<JCPhysicsBodyTransform> out;
    for (std::size_t i = 0; i < count; ++i) {
        JCResult<JCPhysicsBodyTransform> result =
            session.get_transform(static_cast<std::uint32_t>(i));
        REQUIRE(result.has_value());
        out.push_back(result.value());
    }
    return out;
}

// Bit-exact comparison over the raw transform bytes (catches -0.0 vs 0.0 and
// any single-ULP drift; the structs are trivially copyable float arrays).
bool transforms_bit_equal(const JCPhysicsBodyTransform &a, const JCPhysicsBodyTransform &b) {
    return std::memcmp(&a, &b, sizeof(a)) == 0;
}

// Canonical FNV-1a 64 hash over the snapshot bytes in handle order (the
// world determinism test's hash, reused at the seam level).
std::uint64_t hash_snapshots(const std::vector<JCPhysicsBodyTransform> &snaps) {
    std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a 64 offset basis
    for (const JCPhysicsBodyTransform &t : snaps) {
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(&t);
        for (std::size_t i = 0; i < sizeof(t); ++i) {
            hash ^= bytes[i];
            hash *= 0x100000001b3ull; // FNV-1a 64 prime
        }
    }
    return hash;
}

// --- Capsule scene helpers (static-box support only: the bridge does not
// --- expose terrain; the controller tests gate the terrain path) --------------

JCStaticBoxDesc make_static_box(std::array<float, 3> center, std::array<float, 3> half_extents) {
    JCStaticBoxDesc desc;
    desc.center = center;
    desc.half_extents = half_extents;
    desc.rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    return desc;
}

// Spawns a capsule (the decoded default dimensions) with its feet at feet_y
// at (x, z) through the session; grounded sets the initial support flag.
std::uint32_t spawn_capsule(JCPhysicsSession &session, float x, float z, float feet_y,
                            bool grounded) {
    JCResult<std::uint32_t> created =
        session.create_capsule(kJCCapsuleDefaultRadius, kJCCapsuleDefaultHeight);
    REQUIRE(created.has_value());
    JCCapsuleState state;
    state.position = {x, feet_y + kJCCapsuleDefaultHeight * 0.5f, z};
    state.grounded = grounded;
    REQUIRE(session.set_capsule_state(created.value(), state));
    return created.value();
}

JCCapsuleInput walk_x(float sign) {
    JCCapsuleInput input;
    input.desired_direction = {sign, 0.0f, 0.0f};
    return input;
}

// Canonical FNV-1a 64 hash over the raw state bytes (the capsule controller
// test's hash, reused at the seam level).
std::uint64_t hash_state(const JCCapsuleState &state) {
    std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a 64 offset basis
    const auto feed = [&hash](const void *data, std::size_t size) {
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        for (std::size_t i = 0; i < size; ++i) {
            hash ^= bytes[i];
            hash *= 0x100000001b3ull; // FNV-1a 64 prime
        }
    };
    feed(state.position.data(), state.position.size() * sizeof(float));
    feed(state.velocity.data(), state.velocity.size() * sizeof(float));
    const unsigned char grounded = state.grounded ? 1u : 0u;
    feed(&grounded, sizeof(grounded));
    return hash;
}

// --- Synthetic PFX byte graph builders (test_pfx_shape_mapping.cpp idiom) ----

void push_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xFFu));
}

std::vector<std::uint8_t> pfx_header() {
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'P', 'F', 'X', 0});
    push_u32(out, 1); // version
    push_u32(out, 1); // count (semantics unpinned)
    out.insert(out.end(), 56, 0);
    return out;
}

void push_name(std::vector<std::uint8_t> &out, std::uint32_t index, std::string_view name) {
    push_u32(out, kPfxMagicName);
    push_u32(out, 4 + static_cast<std::uint32_t>(name.size()));
    push_u32(out, index);
    out.insert(out.end(), name.begin(), name.end());
    push_u32(out, kPfxMagicNameEnd);
}

void push_data_a(std::vector<std::uint8_t> &out, std::uint32_t object, std::uint32_t parent,
                 std::uint32_t class_index, const std::vector<std::uint8_t> &payload) {
    push_u32(out, kPfxMagicDataA);
    push_u32(out, static_cast<std::uint32_t>(payload.size()));
    push_u32(out, object);
    push_u32(out, parent);
    push_u32(out, class_index);
    out.insert(out.end(), payload.begin(), payload.end());
    push_u32(out, kPfxMagicDataAEnd);
}

class PfxGraphBuilder {
public:
    void add_name(std::string_view class_name, std::uint32_t index) {
        push_name(bytes_, index, class_name);
    }
    void add_object(std::uint32_t object, std::uint32_t parent, std::uint32_t class_index,
                    const std::vector<std::uint8_t> &payload) {
        push_data_a(bytes_, object, parent, class_index, payload);
    }
    const std::vector<std::uint8_t> &bytes() const { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_ = pfx_header();
};

std::vector<std::uint8_t> zeros(std::size_t size) {
    return std::vector<std::uint8_t>(size, 0);
}

void push_u32_at(std::vector<std::uint8_t> &payload, std::size_t offset, std::uint32_t value) {
    if (payload.size() < offset + 4)
        payload.resize(offset + 4, 0);
    payload[offset + 0] = static_cast<std::uint8_t>(value & 0xFFu);
    payload[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    payload[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    payload[offset + 3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

void put_f32(std::vector<std::uint8_t> &payload, std::size_t offset, float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    push_u32_at(payload, offset, bits);
}

void put_vec3(std::vector<std::uint8_t> &payload, std::size_t offset,
              const std::array<float, 3> &v) {
    put_f32(payload, offset, v[0]);
    put_f32(payload, offset + 4, v[1]);
    put_f32(payload, offset + 8, v[2]);
}

// A minimal hkRigidBody payload (docs section 7.2 members): shape reference,
// position, identity rotation, mass and the motion-type byte. Everything else
// stays zero (zero inertia tensor -> the CalculateInertia fallback; zero COM
// -> zero shape offset).
std::vector<std::uint8_t> rb_payload(std::uint32_t shape_object, std::uint8_t motion, float mass,
                                     float position_y) {
    std::vector<std::uint8_t> payload = zeros(kPfxRigidBodySize);
    push_u32_at(payload, kPfxRbShapeRef, shape_object);
    put_vec3(payload, kPfxRbPosition, {1.5f, position_y, -3.0f});
    put_f32(payload, kPfxRbRotation + 12, 1.0f); // identity quaternion w
    put_f32(payload, kPfxRbMass, mass);
    payload[kPfxRbMotionType] = motion;
    return payload;
}

std::vector<std::uint8_t> box_payload(const std::array<float, 3> &extents) {
    std::vector<std::uint8_t> payload = zeros(kPfxBoxShapeSize);
    put_f32(payload, kPfxBoxMargin, 0.05f);
    put_vec3(payload, kPfxBoxHalfExtents, extents);
    return payload;
}

// A two-rigid-body graph: object 10 (dynamic, motion byte 4, box shape 11)
// plus object 12 (unmapped motion byte 0, box shape 13). The first maps, the
// second skips with a named reason.
std::vector<std::uint8_t> two_body_graph() {
    PfxGraphBuilder builder;
    builder.add_name(kPfxClassNameRigidBody, 0);
    builder.add_name(kPfxClassNameBoxShape, 1);
    builder.add_object(10, kPfxNoParent, 0, rb_payload(11, kPfxMotionTypeDynamic, 200.0f, 2.25f));
    builder.add_object(11, kPfxNoParent, 1, box_payload({0.5f, 0.5f, 0.5f}));
    builder.add_object(12, kPfxNoParent, 0, rb_payload(13, 0, 200.0f, 5.0f));
    builder.add_object(13, kPfxNoParent, 1, box_payload({0.25f, 0.25f, 0.25f}));
    return builder.bytes();
}

} // namespace

// --- Rigid-body world through the session -------------------------------------

TEST_CASE("physics bridge: rigid world falls under gravity and settles",
          "[physics][physics-bridge]") {
    JCPhysicsSession session;
    REQUIRE(session.body_count() == 0);
    REQUIRE(session.gravity() == kJCPhysicsWorldDefaultGravity);

    add_all(session, {make_ground(), make_box(), make_sphere()});
    REQUIRE(session.body_count() == 3);

    // Initial transforms mirror the descriptions exactly (set positions are
    // exactly representable; the narrowing is exact).
    JCResult<JCPhysicsBodyTransform> initial_box = session.get_transform(1);
    REQUIRE(initial_box.has_value());
    REQUIRE(initial_box.value().position[0] == 0.0f);
    REQUIRE(initial_box.value().position[1] == 2.0f);
    REQUIRE(initial_box.value().position[2] == 0.0f);
    REQUIRE(initial_box.value().rotation[3] == 1.0f); // identity (x, y, z, w)

    // Free-fall sanity before any contact: 12 steps = 0.1 s. Continuous free
    // fall gives y = 2 - 0.5 * 22 * 0.1^2 = 1.89 m; Jolt's semi-implicit
    // integration with the default 0.05 linear damping stays within 2 cm.
    for (int i = 0; i < 12; ++i)
        REQUIRE(session.step());
    JCResult<JCPhysicsBodyTransform> box_after_12 = session.get_transform(1);
    REQUIRE(box_after_12.has_value());
    const float expected_y = 2.0f - 0.5f * 22.0f * 0.01f;
    REQUIRE(std::fabs(box_after_12.value().position[1] - expected_y) < 0.02f);

    // Settle: 240 more steps (2.1 s total). The box rests on the ground top
    // at y ~ 0.5 (its half extent) and the sphere at y ~ 0.4 (its radius);
    // a body at rest stays there.
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(session.step());
    JCResult<JCPhysicsBodyTransform> box = session.get_transform(1);
    JCResult<JCPhysicsBodyTransform> sphere = session.get_transform(2);
    REQUIRE(box.has_value());
    REQUIRE(sphere.has_value());
    REQUIRE(box.value().position[1] > 0.45f);
    REQUIRE(box.value().position[1] < 0.55f);
    REQUIRE(sphere.value().position[1] > 0.35f);
    REQUIRE(sphere.value().position[1] < 0.45f);

    // The static ground never moves.
    JCResult<JCPhysicsBodyTransform> ground = session.get_transform(0);
    REQUIRE(ground.has_value());
    REQUIRE(ground.value().position[1] == -0.5f);

    // Out-of-range handles are structured errors, never crashes.
    JCResult<JCPhysicsBodyTransform> missing = session.get_transform(3);
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().code == JCErrorCode::out_of_range);
}

TEST_CASE("physics bridge: identical add/step sequences are bit-identical",
          "[physics][physics-bridge]") {
    JCPhysicsSession a;
    add_all(a, {make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(a.step());

    JCPhysicsSession b;
    add_all(b, {make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(b.step());

    const std::vector<JCPhysicsBodyTransform> snaps_a = snapshot(a, 3);
    const std::vector<JCPhysicsBodyTransform> snaps_b = snapshot(b, 3);
    REQUIRE(snaps_a.size() == 3);
    REQUIRE(snaps_a.size() == snaps_b.size());
    for (std::size_t i = 0; i < snaps_a.size(); ++i)
        REQUIRE(transforms_bit_equal(snaps_a[i], snaps_b[i]));
    REQUIRE(hash_snapshots(snaps_a) == hash_snapshots(snaps_b));

    // Sensitivity: a different sphere radius changes the rest state, so the
    // canonical hash must differ.
    JCPhysicsSession c;
    add_all(c, {make_ground(), make_box(), make_sphere(0.45f, 2.0f)});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(c.step());
    REQUIRE(hash_snapshots(snapshot(c, 3)) != hash_snapshots(snaps_a));
}

TEST_CASE("physics bridge: invalid descriptions, gravity and capsule ids are rejected",
          "[physics][physics-bridge]") {
    JCPhysicsSession session;

    struct InvalidCase {
        std::string name;
        JCPhysicsBodyDesc desc;
    };
    std::vector<InvalidCase> cases;

    {
        JCPhysicsBodyDesc desc = make_box();
        desc.mass = kNaN;
        cases.push_back({"NaN mass", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.box_half_extents = {0.0f, 0.5f, 0.5f};
        cases.push_back({"zero box half extent", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.mass = 0.0f;
        cases.push_back({"zero dynamic mass", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.rotation = {0.0f, 0.0f, 0.0f, 0.0f}; // zero-length quaternion
        cases.push_back({"zero-length rotation", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_sphere();
        desc.sphere_radius = kNaN;
        cases.push_back({"NaN sphere radius", desc});
    }

    for (const InvalidCase &invalid : cases) {
        JCResult<std::uint32_t> result = session.add_body(invalid.desc);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::invalid_argument);
        REQUIRE_FALSE(result.error().reason.empty());
    }
    REQUIRE(session.body_count() == 0); // every rejection left the world empty

    // Gravity: a non-finite vector is rejected without mutation; a finite one
    // applies verbatim.
    REQUIRE_FALSE(session.set_gravity({0.0f, kNaN, 0.0f}));
    REQUIRE(session.gravity() == kJCPhysicsWorldDefaultGravity);
    REQUIRE(session.set_gravity({0.0f, -9.81f, 0.0f}));
    REQUIRE(session.gravity()[1] == -9.81f);
    REQUIRE(session.set_gravity(kJCPhysicsWorldDefaultGravity));

    // Capsule guards: unknown ids and degenerate dimensions are structured
    // rejections; the lists are unchanged.
    REQUIRE(session.capsule_count() == 0);
    REQUIRE(session.capsule_state(0) == nullptr);
    REQUIRE_FALSE(session.set_capsule_state(0, JCCapsuleState{}));
    REQUIRE_FALSE(session.capsule_step(0, JCCapsuleInput{}).has_value());
    REQUIRE(session.capsule_step(0, JCCapsuleInput{}).error().code ==
            JCErrorCode::invalid_argument);

    REQUIRE_FALSE(session.create_capsule(0.0f, kJCCapsuleDefaultHeight).has_value());
    REQUIRE_FALSE(session.create_capsule(kJCCapsuleDefaultRadius, -1.0f).has_value());
    REQUIRE_FALSE(session.create_capsule(kNaN, kJCCapsuleDefaultHeight).has_value());
    REQUIRE(session.capsule_count() == 0);

    // Invalid static boxes: zero half extents and non-finite centres are
    // rejected; the box list is unchanged.
    REQUIRE_FALSE(
        session.add_capsule_static_box(make_static_box({0.0f, 0.0f, 0.0f}, {0.0f, 0.5f, 0.5f}))
            .has_value());
    REQUIRE_FALSE(
        session.add_capsule_static_box(make_static_box({kNaN, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f}))
            .has_value());
    REQUIRE(session.capsule_static_box_count() == 0);
}

// --- Capsule subsystem through the session ------------------------------------

TEST_CASE("physics bridge: capsule walks at the decoded speed and stays grounded",
          "[physics][physics-bridge]") {
    JCPhysicsSession session;
    // A big flat static box: top surface at y = 0, walkable.
    REQUIRE(
        session.add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
            .has_value());
    REQUIRE(session.capsule_static_box_count() == 1);
    const std::uint32_t id = spawn_capsule(session, 0.0f, 0.0f, 0.0f, true);
    REQUIRE(session.capsule_count() == 1);

    // Walk: 120 ticks = 1 s at 6.5 m/s; the ground clamp keeps the feet on
    // the box top every tick.
    for (int tick = 0; tick < 120; ++tick) {
        JCResult<JCCapsuleStepResult> result = session.capsule_step(id, walk_x(1.0f));
        REQUIRE(result.has_value());
        REQUIRE(result.value().state.grounded);
        REQUIRE_FALSE(result.value().stepped_up);
        REQUIRE_FALSE(result.value().blocked);
        REQUIRE(result.value().state.velocity[0] == Approx(kJCCapsuleWalkSpeed).epsilon(1e-5f));
    }
    const JCCapsuleState *state = session.capsule_state(id);
    REQUIRE(state != nullptr);
    REQUIRE(state->position[0] == Approx(kJCCapsuleWalkSpeed).epsilon(1e-4f));
    REQUIRE(state->position[1] == Approx(0.9f).epsilon(1e-4f)); // feet on y = 0
    REQUIRE(state->grounded);

    // Run multiplies the walk speed by 1.75 in a fresh session.
    JCPhysicsSession runner;
    REQUIRE(
        runner.add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {20.0f, 0.5f, 10.0f}))
            .has_value());
    const std::uint32_t run_id = spawn_capsule(runner, 0.0f, 0.0f, 0.0f, true);
    JCCapsuleInput run_input = walk_x(1.0f);
    run_input.running = true;
    for (int tick = 0; tick < 120; ++tick)
        REQUIRE(runner.capsule_step(run_id, run_input).has_value());
    REQUIRE(runner.capsule_state(run_id)->position[0] ==
            Approx(kJCCapsuleWalkSpeed * kJCCapsuleRunMultiplier).epsilon(1e-4f));
}

TEST_CASE("physics bridge: capsule jump is a deterministic airborne arc",
          "[physics][physics-bridge]") {
    JCPhysicsSession session;
    REQUIRE(
        session.add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
            .has_value());
    const std::uint32_t id = spawn_capsule(session, 0.0f, 0.0f, 0.0f, true);

    JCCapsuleInput jump;
    jump.jump = true;
    JCResult<JCCapsuleStepResult> first = session.capsule_step(id, jump);
    REQUIRE(first.has_value());
    // The jump impulse applies while grounded: +7.5 m/s up, support released.
    REQUIRE(first.value().state.velocity[1] == Approx(kJCCapsuleJumpSpeed).epsilon(1e-5f));
    REQUIRE_FALSE(first.value().state.grounded);
    REQUIRE(first.value().state.position[1] > 0.9f);

    // Airborne: a jump intent mid-arc changes nothing (no double jump, no
    // coyote time in this stage) — the vertical velocity stays ballistic.
    JCResult<JCCapsuleStepResult> second = session.capsule_step(id, JCCapsuleInput{});
    REQUIRE(second.has_value());
    REQUIRE_FALSE(second.value().state.grounded);
    JCResult<JCCapsuleStepResult> mid_jump = session.capsule_step(id, jump);
    REQUIRE(mid_jump.has_value());
    REQUIRE_FALSE(mid_jump.value().state.grounded);
    REQUIRE(mid_jump.value().state.velocity[1] != Approx(kJCCapsuleJumpSpeed).epsilon(1e-5f));

    // Ballistic arc: the apex is above 2.0 m (the discrete-Euler apex is
    // ~0.9 + 1.31 m), x never moves (no horizontal intent), and the capsule
    // re-grounds on the box top well within 150 ticks (flight ~0.68 s ~
    // 82 ticks).
    float max_y = mid_jump.value().state.position[1];
    bool regrounded = false;
    for (int tick = 3; tick < 150; ++tick) {
        JCResult<JCCapsuleStepResult> result = session.capsule_step(id, JCCapsuleInput{});
        REQUIRE(result.has_value());
        max_y = std::max(max_y, result.value().state.position[1]);
        if (result.value().state.grounded) {
            regrounded = true;
            break;
        }
    }
    REQUIRE(max_y > 2.0f);
    REQUIRE(regrounded);
    const JCCapsuleState *state = session.capsule_state(id);
    REQUIRE(state != nullptr);
    REQUIRE(state->position[0] == Approx(0.0f).epsilon(1e-5f));
    REQUIRE(state->position[1] == Approx(0.9f).epsilon(1e-3f));
}

TEST_CASE("physics bridge: capsule steps up onto a low box and snaps back down",
          "[physics][physics-bridge]") {
    JCPhysicsSession session;
    REQUIRE(
        session.add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
            .has_value());
    // A platform whose top is 0.5 m above the floor (within the 0.6 m step),
    // spanning x in [2, 4].
    REQUIRE(session.add_capsule_static_box(make_static_box({3.0f, 0.0f, 0.0f}, {1.0f, 0.5f, 2.0f}))
                .has_value());
    const std::uint32_t id = spawn_capsule(session, 0.0f, 0.0f, 0.0f, true);

    bool saw_step = false;
    for (int tick = 0; tick < 60; ++tick) {
        JCResult<JCCapsuleStepResult> result = session.capsule_step(id, walk_x(1.0f));
        REQUIRE(result.has_value());
        saw_step = saw_step || result.value().stepped_up;
        REQUIRE_FALSE(result.value().blocked);
    }
    REQUIRE(saw_step);
    // After 60 ticks (3.25 m) the capsule stands on the platform top (0.5 m):
    // ground = max(floor, flat static top) under the footprint.
    REQUIRE(session.capsule_state(id)->position[1] == Approx(1.4f).epsilon(1e-3f));
    REQUIRE(session.capsule_state(id)->grounded);
    REQUIRE(session.capsule_state(id)->position[0] ==
            Approx(60.0f / 120.0f * kJCCapsuleWalkSpeed).epsilon(1e-3f));

    // Past the platform edge (x = 4) the capsule leaves support and snaps
    // down onto the floor within the 2.0 m snap distance: at 120 ticks (6.5 m)
    // it stands back on the floor, grounded.
    for (int tick = 60; tick < 120; ++tick)
        REQUIRE(session.capsule_step(id, walk_x(1.0f)).has_value());
    REQUIRE(session.capsule_state(id)->position[1] == Approx(0.9f).epsilon(1e-3f));
    REQUIRE(session.capsule_state(id)->grounded);
    REQUIRE(session.capsule_state(id)->position[0] ==
            Approx(120.0f / 120.0f * kJCCapsuleWalkSpeed).epsilon(1e-3f));
}

TEST_CASE("physics bridge: capsule is blocked by a too-high box", "[physics][physics-bridge]") {
    JCPhysicsSession session;
    REQUIRE(
        session.add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
            .has_value());
    // A wall whose top is 2.0 m above the floor (above the 0.6 m step): its
    // vertical face at x = 3.5 blocks.
    REQUIRE(session.add_capsule_static_box(make_static_box({4.0f, 1.0f, 0.0f}, {0.5f, 1.0f, 2.0f}))
                .has_value());
    const std::uint32_t id = spawn_capsule(session, 0.0f, 0.0f, 0.0f, true);

    bool saw_block = false;
    for (int tick = 0; tick < 120; ++tick) {
        JCResult<JCCapsuleStepResult> result = session.capsule_step(id, walk_x(1.0f));
        REQUIRE(result.has_value());
        saw_block = saw_block || result.value().blocked;
        // Stop-and-slide: the capsule never passes the face (x = 3.5 - the
        // 0.35 m radius).
        REQUIRE(result.value().state.position[0] < 3.5f);
    }
    REQUIRE(saw_block);
    REQUIRE(session.capsule_state(id)->position[0] == Approx(3.15f).epsilon(0.02f));
    REQUIRE(session.capsule_state(id)->grounded);
}

TEST_CASE("physics bridge: capsule non-finite inputs and states are rejected",
          "[physics][physics-bridge]") {
    JCPhysicsSession session;
    REQUIRE(
        session.add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
            .has_value());
    const std::uint32_t id = spawn_capsule(session, 0.0f, 0.0f, 0.0f, true);
    const std::uint64_t before = hash_state(*session.capsule_state(id));

    // A non-finite direction is rejected and mutates nothing.
    JCCapsuleInput broken = walk_x(1.0f);
    broken.desired_direction[0] = kNaN;
    JCResult<JCCapsuleStepResult> rejected = session.capsule_step(id, broken);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::invalid_argument);
    REQUIRE(hash_state(*session.capsule_state(id)) == before);

    // A non-finite state is stored verbatim (the controller's contract) and
    // rejected at the next step without mutation.
    JCCapsuleState poisoned;
    poisoned.position = {0.0f, 0.9f, 0.0f};
    poisoned.velocity = {kNaN, 0.0f, 0.0f};
    poisoned.grounded = true;
    REQUIRE(session.set_capsule_state(id, poisoned));
    REQUIRE_FALSE(session.capsule_step(id, JCCapsuleInput{}).has_value());
    REQUIRE(session.capsule_state(id)->velocity[0] != session.capsule_state(id)->velocity[0]);
}

TEST_CASE("physics bridge: identical capsule sequences are bit-identical",
          "[physics][physics-bridge]") {
    const auto run = [](std::uint64_t &out_hash) {
        JCPhysicsSession session;
        REQUIRE(
            session
                .add_capsule_static_box(make_static_box({0.0f, -0.5f, 0.0f}, {10.0f, 0.5f, 10.0f}))
                .has_value());
        REQUIRE(
            session.add_capsule_static_box(make_static_box({3.0f, 0.0f, 0.0f}, {1.0f, 0.5f, 2.0f}))
                .has_value());
        const std::uint32_t id = spawn_capsule(session, 0.0f, 0.0f, 0.0f, true);
        std::uint64_t hash = 0xcbf29ce484222325ull;
        for (int tick = 0; tick < 240; ++tick) {
            JCCapsuleInput input = walk_x(1.0f);
            if (tick == 60)
                input.jump = true;
            if (tick == 150)
                input.running = true;
            JCResult<JCCapsuleStepResult> result = session.capsule_step(id, input);
            REQUIRE(result.has_value());
            const std::uint64_t state_hash = hash_state(result.value().state);
            hash = (hash ^ state_hash) * 0x100000001b3ull;
        }
        out_hash = hash;
    };

    std::uint64_t hash_a = 0;
    std::uint64_t hash_b = 0;
    run(hash_a);
    run(hash_b);
    REQUIRE(hash_a == hash_b);
    REQUIRE(hash_a != 0);
}

// --- PFX populate through the session -----------------------------------------

TEST_CASE("physics bridge: populate_from_pfx creates, skips and rejects",
          "[physics][physics-bridge][pfx-mapping]") {
    // A valid two-body graph: object 10 maps (dynamic, motion byte 4), object
    // 12 skips (unmapped motion byte 0) with a named reason.
    const std::vector<std::uint8_t> graph = two_body_graph();
    JCPhysicsSession session;
    JCResult<JCPhysicsPopulateSummary> populated = session.populate_from_pfx(graph);
    REQUIRE(populated.has_value());
    REQUIRE(populated.value().bodies_planned == 2);
    REQUIRE(populated.value().bodies_created == 1);
    REQUIRE(populated.value().created_handles.size() == 1);
    REQUIRE(populated.value().created_handles[0] == 0);
    REQUIRE(populated.value().created_objects.size() == 1);
    REQUIRE(populated.value().created_objects[0] == 10);
    REQUIRE(populated.value().skipped.size() == 1);
    REQUIRE(populated.value().skipped[0].first == 12);
    REQUIRE(populated.value().skipped[0].second.find("unmapped motion") != std::string::npos);

    // The created body is a real world body: it starts at its authored COM
    // position and falls under the fixed gravity.
    REQUIRE(session.body_count() == 1);
    JCResult<JCPhysicsBodyTransform> initial = session.get_transform(0);
    REQUIRE(initial.has_value());
    REQUIRE(initial.value().position[1] == 2.25f);
    for (int i = 0; i < 12; ++i)
        REQUIRE(session.step());
    JCResult<JCPhysicsBodyTransform> after = session.get_transform(0);
    REQUIRE(after.has_value());
    REQUIRE(after.value().position[1] < 2.25f);
    REQUIRE(after.value().position[1] > 2.0f);

    // Handle continuation: a populated world that already holds bodies keeps
    // its list; the new body's handle continues it.
    JCPhysicsSession continuing;
    REQUIRE(continuing.add_body(make_ground()).has_value());
    JCResult<JCPhysicsPopulateSummary> more = continuing.populate_from_pfx(graph);
    REQUIRE(more.has_value());
    REQUIRE(more.value().bodies_created == 1);
    REQUIRE(more.value().created_handles[0] == 1);
    REQUIRE(continuing.body_count() == 2);

    // Malformed bytes: a structured error; the world is untouched.
    JCPhysicsSession broken;
    const std::vector<std::uint8_t> garbage = {0x01, 0x02, 0x03};
    JCResult<JCPhysicsPopulateSummary> rejected = broken.populate_from_pfx(garbage);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::malformed);
    REQUIRE(broken.body_count() == 0);

    // An object-less graph (header + one NAME record) is valid and empty.
    PfxGraphBuilder empty_builder;
    empty_builder.add_name(kPfxClassNameBoxShape, 0);
    JCPhysicsSession empty_session;
    JCResult<JCPhysicsPopulateSummary> empty =
        empty_session.populate_from_pfx(empty_builder.bytes());
    REQUIRE(empty.has_value());
    REQUIRE(empty.value().bodies_planned == 0);
    REQUIRE(empty.value().bodies_created == 0);
    REQUIRE(empty.value().skipped.empty());
    REQUIRE(empty_session.body_count() == 0);
}

// --- W7.3: vehicle constraint through the session seam ------------------------

namespace {

// A small flat four-wheeler: 1200 kg box chassis, four ray-cast wheels on the
// reference layout (front steerable, rear driven). Synthetic fixture only.
JCPhysicsVehicleDesc make_vehicle_desc() {
    JCPhysicsVehicleDesc desc;
    desc.chassis.shape = JCPhysicsShapeKind::box;
    desc.chassis.motion = JCPhysicsMotionKind::dynamic;
    desc.chassis.box_half_extents = {1.0f, 0.4f, 2.0f};
    desc.chassis.position = {0.0f, 1.0f, 0.0f};
    desc.chassis.mass = 1200.0f;
    desc.chassis.stable_ordinal = 0x140000; // vehicle stable class base (section 7.9)
    desc.drive_mode = JCPhysicsVehicleDriveMode::native;
    const std::array<float, 3> positions[4] = {
        {0.8f, -0.3f, 1.2f}, {-0.8f, -0.3f, 1.2f}, {0.8f, -0.3f, -1.2f}, {-0.8f, -0.3f, -1.2f}};
    for (std::size_t i = 0; i < 4; ++i) {
        JCPhysicsVehicleWheelDesc &wheel = desc.wheels[i];
        wheel.position = positions[i];
        wheel.radius = 0.51f;
        wheel.width = 0.4f;
        wheel.suspension_min_length = 0.04f;
        wheel.suspension_max_length = 0.5f;
        wheel.suspension_strength_kn_per_m = 30.0f;
        wheel.suspension_damping_kn_s_per_m = 9.0f;
        wheel.steerable = i < 2;
        wheel.driven = i >= 2;
        wheel.handbrake = i >= 2;
        wheel.brake_torque = 1500.0f;
        wheel.handbrake_torque = 1500.0f;
        wheel.tire_friction = 0.55f;
        wheel.wheel_mass = 20.0f;
    }
    JCPhysicsVehicleEngineDesc &engine = desc.engine;
    engine.peak_torque = 700.0f;
    engine.torque_at_min = 0.5f;
    engine.torque_at_max = 0.5f;
    engine.resistance_at_min = 0.25f;
    engine.resistance_at_opt = 0.35f;
    engine.resistance_at_max = 1.0f;
    engine.rpm_min = 1000.0f;
    engine.rpm_opt = 4800.0f;
    engine.rpm_max = 9000.0f;
    engine.clutch_slip_rpm = 2000.0f;
    engine.primary_ratio = 8.236f;
    engine.reverse_ratio = 3.375f;
    engine.upshift_rpm = 7000.0f;
    engine.downshift_rpm = 3200.0f;
    const float gears[] = {3.375f, 2.25f, 1.5f, 1.3f};
    for (std::size_t i = 0; i < 4; ++i)
        engine.gear_ratios[i] = gears[i];
    engine.gear_count = 4;
    return desc;
}

} // namespace

TEST_CASE("physics bridge: the vehicle constraint drives through the session",
          "[physics][physics-bridge][vehicle]") {
    JCPhysicsSession session;
    REQUIRE(session.add_body(make_ground()).has_value());
    const JCResult<std::uint32_t> added = session.add_vehicle(make_vehicle_desc());
    REQUIRE(added.has_value());
    CHECK(session.vehicle_count() == 1u);
    // The chassis counts toward the body pool (ground + chassis).
    CHECK(session.body_count() == 2u);

    // Settle on the flat ground: four grounded wheels.
    for (int i = 0; i < 240; ++i)
        REQUIRE(session.step());
    const JCResult<JCPhysicsVehicleState> resting = session.get_vehicle_state(added.value());
    REQUIRE(resting.has_value());
    CHECK(resting.value().grounded_wheels == 4u);
    const float start_z = resting.value().transform.position[2];

    // Forward: full throttle + the pure engine model's axle force.
    session.set_vehicle_input(added.value(), JCPhysicsVehicleInput{1.0f, 0.0f, 0.0f, false});
    session.set_vehicle_engine_output(added.value(), JCPhysicsVehicleEngineOutput{5000.0f, 0.0f});
    session.set_vehicle_engine_state(added.value(),
                                     JCVehicleEngineState{3000.0f, 800.0f, 150.0f, 1});
    for (int i = 0; i < 360; ++i)
        REQUIRE(session.step());
    const JCResult<JCPhysicsVehicleState> forward = session.get_vehicle_state(added.value());
    REQUIRE(forward.has_value());
    CHECK(forward.value().transform.position[2] > start_z + 1.0f);
    CHECK(forward.value().linear_velocity[2] > 0.5f);
    // The engine state/output are carried as checkpoint state and reported.
    CHECK(forward.value().engine_state.engine_rpm == 3000.0f);
    CHECK(forward.value().engine_state.current_gear == 1);
    CHECK(forward.value().engine_output.axle_force == 5000.0f);

    // Reverse: brake to a stop, then a negative axle force moves the chassis
    // back along -Z.
    session.set_vehicle_engine_output(added.value(), JCPhysicsVehicleEngineOutput{});
    session.set_vehicle_input(added.value(), JCPhysicsVehicleInput{0.0f, 0.0f, 1.0f, false});
    for (int i = 0; i < 240; ++i)
        REQUIRE(session.step());
    const JCResult<JCPhysicsVehicleState> stopped = session.get_vehicle_state(added.value());
    REQUIRE(stopped.has_value());
    session.set_vehicle_input(added.value(), JCPhysicsVehicleInput{-1.0f, 0.0f, 0.0f, false});
    session.set_vehicle_engine_output(added.value(), JCPhysicsVehicleEngineOutput{-5000.0f, 0.0f});
    for (int i = 0; i < 360; ++i)
        REQUIRE(session.step());
    const JCResult<JCPhysicsVehicleState> reverse = session.get_vehicle_state(added.value());
    REQUIRE(reverse.has_value());
    CHECK(reverse.value().transform.position[2] < stopped.value().transform.position[2]);

    // Steering: native +1 = right reaches the Jolt wheels (the world negates
    // the sign at the Jolt call site only) and changes the chassis heading.
    const std::array<float, 4> pre_steer_rotation = reverse.value().transform.rotation;
    session.set_vehicle_input(added.value(), JCPhysicsVehicleInput{1.0f, 1.0f, 0.0f, false});
    session.set_vehicle_engine_output(added.value(), JCPhysicsVehicleEngineOutput{5000.0f, 0.0f});
    for (int i = 0; i < 240; ++i)
        REQUIRE(session.step());
    const JCResult<JCPhysicsVehicleState> steered = session.get_vehicle_state(added.value());
    REQUIRE(steered.has_value());
    bool any_steered = false;
    for (const JCPhysicsVehicleWheelState &wheel : steered.value().wheels)
        any_steered = any_steered || wheel.steer_angle != 0.0f;
    CHECK(any_steered);
    CHECK(steered.value().transform.rotation != pre_steer_rotation);

    // Out-of-range readback is a structured error; the setters are the
    // documented no-ops.
    const JCResult<JCPhysicsVehicleState> missing = session.get_vehicle_state(9);
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == JCErrorCode::out_of_range);
    session.set_vehicle_input(9, JCPhysicsVehicleInput{1.0f, 1.0f, 1.0f, true});
    session.set_vehicle_engine_state(9, JCVehicleEngineState{});
    session.set_vehicle_engine_output(9, JCPhysicsVehicleEngineOutput{1.0f, 1.0f});
    CHECK(session.vehicle_count() == 1u);

    // Determinism: an identical add/input/step sequence is bit-identical.
    const auto run = []() {
        JCPhysicsSession run_session;
        REQUIRE(run_session.add_body(make_ground()).has_value());
        const JCResult<std::uint32_t> vehicle = run_session.add_vehicle(make_vehicle_desc());
        REQUIRE(vehicle.has_value());
        for (int i = 0; i < 240; ++i)
            REQUIRE(run_session.step());
        run_session.set_vehicle_input(vehicle.value(),
                                      JCPhysicsVehicleInput{0.75f, -0.5f, 0.0f, false});
        run_session.set_vehicle_engine_output(vehicle.value(),
                                              JCPhysicsVehicleEngineOutput{4000.0f, 10.0f});
        for (int i = 0; i < 240; ++i)
            REQUIRE(run_session.step());
        const JCResult<JCPhysicsVehicleState> state =
            run_session.get_vehicle_state(vehicle.value());
        REQUIRE(state.has_value());
        return state.value();
    };
    const JCPhysicsVehicleState first = run();
    const JCPhysicsVehicleState second = run();
    CHECK(transforms_bit_equal(first.transform, second.transform));
    CHECK(jc_vehicle_state_hash(0u, first) == jc_vehicle_state_hash(0u, second));
}
