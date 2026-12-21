// M8 physics world determinism tests (M8 stage 1): headless bit-exact gates
// over the pinned, patched JoltPhysics v5.7.0 (docs/implementation-plan.md
// sections 7.9/9.3, docs/decoding-reference.md section 7.9). Synthetic scenes
// only — no corpus, no Godot, no file I/O.
//
// Scene: a static ground box (top surface at y = 0), a dynamic box and a
// dynamic sphere with distinct mass/shape, stamped with the stable ordinals
// of reference section 7.9 (statics 0x110000, dynamic props 0x150000+),
// falling under the documented fixed gravity (-22 m/s^2) at the documented
// fixed dt (1/120 s) for a fixed number of ticks.
//
// Gates (plan sections 7.9/9.3):
// - same setup + same steps -> bit-exact transforms (exact memcmp over the
//   raw transform bytes, never a tolerance);
// - permuted creation order + same stable ordinals -> bit-exact transforms
//   (the recreation/permutation property the stable-ordering patch exists
//   for);
// - a canonical FNV-1a snapshot hash that is stable across runs and sensitive
//   to a changed scene (plan section 9.3's diagnosable state hash);
// - rejection of invalid descriptions and out-of-range handles;
// - the documented constants (gravity, dt) and world move semantics.

#include "physics/jc_physics_world.hpp"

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

namespace {

// 240 ticks = 2 s at the fixed 1/120 s dt: long enough for both bodies to
// fall, contact the ground and settle.
constexpr int kStepCount = 240;

// Stable ordinals from docs/decoding-reference.md section 7.9: statics
// 0x110000 + static index, dynamic props 0x150000 + authored prop index.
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

// Builds a world from the given body descriptions in the given creation
// order; every add must succeed or the test fails with the description at
// fault.
JCPhysicsWorld make_world(std::initializer_list<JCPhysicsBodyDesc> descs) {
    JCPhysicsWorld world;
    for (const JCPhysicsBodyDesc &desc : descs) {
        JCResult<std::uint32_t> result = world.add_body(desc);
        REQUIRE(result.has_value());
    }
    return world;
}

std::vector<JCPhysicsBodyTransform> snapshot(const JCPhysicsWorld &world) {
    std::vector<JCPhysicsBodyTransform> out;
    for (std::size_t i = 0; i < world.body_count(); ++i) {
        JCResult<JCPhysicsBodyTransform> result =
            world.get_transform(static_cast<std::uint32_t>(i));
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

// One transform keyed by its stable ordinal, for cross-creation-order
// comparison. `ordinals` lists the ordinals in creation order (handle i has
// ordinals[i]); the result is sorted by ordinal.
struct OrdinalSnapshot {
    std::uint32_t ordinal = 0;
    JCPhysicsBodyTransform transform{};
};

std::vector<OrdinalSnapshot> ordinal_snapshot(const JCPhysicsWorld &world,
                                              std::initializer_list<std::uint32_t> ordinals) {
    std::vector<OrdinalSnapshot> out;
    std::size_t i = 0;
    for (std::uint32_t ordinal : ordinals) {
        JCResult<JCPhysicsBodyTransform> result =
            world.get_transform(static_cast<std::uint32_t>(i));
        REQUIRE(result.has_value());
        out.push_back(OrdinalSnapshot{ordinal, result.value()});
        ++i;
    }
    std::sort(out.begin(), out.end(), [](const OrdinalSnapshot &a, const OrdinalSnapshot &b) {
        return a.ordinal < b.ordinal;
    });
    return out;
}

// Canonical FNV-1a 64 hash over the snapshot bytes in handle order (plan
// section 9.3's diagnosable canonical state hash, stage 1 scope).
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

} // namespace

TEST_CASE("documented fixed-step constants") {
    REQUIRE(kJCPhysicsWorldDefaultDt == 1.0f / 120.0f);
    REQUIRE(kJCPhysicsWorldDefaultGravity == std::array<float, 3>{0.0f, -22.0f, 0.0f});

    JCPhysicsWorld world;
    REQUIRE(world.gravity() == kJCPhysicsWorldDefaultGravity);
    REQUIRE(world.body_count() == 0);
}

TEST_CASE("world steps under the documented fixed gravity") {
    JCPhysicsWorld world = make_world({make_ground(), make_box(), make_sphere()});
    REQUIRE(world.body_count() == 3);

    // Free-fall sanity before any contact: 12 steps = 0.1 s. Continuous free
    // fall gives y = 2 - 0.5 * 22 * 0.1^2 = 1.89 m; Jolt's semi-implicit
    // integration with the default 0.05 linear damping stays within 2 cm.
    for (int i = 0; i < 12; ++i)
        REQUIRE(world.step());
    JCResult<JCPhysicsBodyTransform> box_after_12 = world.get_transform(1);
    REQUIRE(box_after_12.has_value());
    const float expected_y = 2.0f - 0.5f * 22.0f * 0.01f;
    REQUIRE(std::fabs(box_after_12.value().position[1] - expected_y) < 0.02f);

    // Settle: 240 more steps (2.1 s total). The box rests on the ground top
    // at y ~ 0.5 (its half extent) and the sphere at y ~ 0.4 (its radius);
    // both stay above the ground plane and near rest height.
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(world.step());
    JCResult<JCPhysicsBodyTransform> box = world.get_transform(1);
    JCResult<JCPhysicsBodyTransform> sphere = world.get_transform(2);
    REQUIRE(box.has_value());
    REQUIRE(sphere.has_value());
    REQUIRE(box.value().position[1] > 0.45f);
    REQUIRE(box.value().position[1] < 0.55f);
    REQUIRE(sphere.value().position[1] > 0.35f);
    REQUIRE(sphere.value().position[1] < 0.45f);
}

TEST_CASE("same setup and steps reproduce bit-exact transforms") {
    JCPhysicsWorld a = make_world({make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(a.step());

    JCPhysicsWorld b = make_world({make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(b.step());

    std::vector<JCPhysicsBodyTransform> snaps_a = snapshot(a);
    std::vector<JCPhysicsBodyTransform> snaps_b = snapshot(b);
    REQUIRE(snaps_a.size() == 3);
    REQUIRE(snaps_a.size() == snaps_b.size());
    for (std::size_t i = 0; i < snaps_a.size(); ++i)
        REQUIRE(transforms_bit_equal(snaps_a[i], snaps_b[i]));
}

TEST_CASE("permuted creation order with the same stable ordinals is bit-exact") {
    // docs/decoding-reference.md section 7.9: recreated and permuted worlds
    // must match bit-for-bit over fixed steps. Same bodies, same ordinals,
    // different creation order (the sphere is created before the box in the
    // second world, so their Jolt BodyIDs swap).
    JCPhysicsWorld a = make_world({make_ground(), make_box(), make_sphere()});
    JCPhysicsWorld b = make_world({make_ground(), make_sphere(), make_box()});
    for (int i = 0; i < kStepCount; ++i) {
        REQUIRE(a.step());
        REQUIRE(b.step());
    }

    std::vector<OrdinalSnapshot> snaps_a =
        ordinal_snapshot(a, {kOrdinalGround, kOrdinalBox, kOrdinalSphere});
    std::vector<OrdinalSnapshot> snaps_b =
        ordinal_snapshot(b, {kOrdinalGround, kOrdinalSphere, kOrdinalBox});
    REQUIRE(snaps_a.size() == 3);
    REQUIRE(snaps_b.size() == 3);
    for (std::size_t i = 0; i < snaps_a.size(); ++i) {
        REQUIRE(snaps_a[i].ordinal == snaps_b[i].ordinal);
        REQUIRE(transforms_bit_equal(snaps_a[i].transform, snaps_b[i].transform));
    }
}

TEST_CASE("canonical snapshot hash is stable across runs and sensitive") {
    JCPhysicsWorld a = make_world({make_ground(), make_box(), make_sphere()});
    JCPhysicsWorld b = make_world({make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount; ++i) {
        REQUIRE(a.step());
        REQUIRE(b.step());
    }
    REQUIRE(hash_snapshots(snapshot(a)) == hash_snapshots(snapshot(b)));

    // Sensitivity: a different sphere radius changes the rest state, so the
    // canonical hash must differ (plan section 9.3: hashes diagnose
    // divergence; they are not decoration).
    JCPhysicsWorld c = make_world({make_ground(), make_box(), make_sphere(0.45f, 2.0f)});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(c.step());
    REQUIRE(hash_snapshots(snapshot(c)) != hash_snapshots(snapshot(a)));
}

TEST_CASE("invalid body descriptions are rejected") {
    JCPhysicsWorld world;
    const float nan = std::numeric_limits<float>::quiet_NaN();

    struct InvalidCase {
        std::string name;
        JCPhysicsBodyDesc desc;
    };
    std::vector<InvalidCase> cases;

    {
        JCPhysicsBodyDesc desc = make_box();
        desc.box_half_extents = {0.0f, 0.5f, 0.5f};
        cases.push_back({"zero box half extent", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.box_half_extents = {-0.5f, 0.5f, 0.5f};
        cases.push_back({"negative box half extent", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_sphere();
        desc.sphere_radius = 0.0f;
        cases.push_back({"zero sphere radius", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.position = {nan, 0.0f, 0.0f};
        cases.push_back({"non-finite position", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.rotation = {0.0f, 0.0f, 0.0f, nan};
        cases.push_back({"non-finite rotation", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.mass = nan;
        cases.push_back({"non-finite mass", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.mass = 0.0f;
        cases.push_back({"zero dynamic mass", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.mass = -1.0f;
        cases.push_back({"negative dynamic mass", desc});
    }
    {
        JCPhysicsBodyDesc desc = make_box();
        desc.shape = static_cast<JCPhysicsShapeKind>(200);
        cases.push_back({"unknown shape kind", desc});
    }

    for (const InvalidCase &invalid_case : cases) {
        CAPTURE(invalid_case.name);
        JCResult<std::uint32_t> result = world.add_body(invalid_case.desc);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::invalid_argument);
    }
    REQUIRE(world.body_count() == 0);

    // A static_ body ignores mass: mass 0 is valid for it.
    JCPhysicsBodyDesc ground = make_ground();
    ground.mass = 0.0f;
    REQUIRE(world.add_body(ground).has_value());
    REQUIRE(world.body_count() == 1);
}

TEST_CASE("out-of-range handle is rejected") {
    JCPhysicsWorld world = make_world({make_ground()});
    REQUIRE(world.body_count() == 1);

    JCResult<JCPhysicsBodyTransform> bad = world.get_transform(1);
    REQUIRE_FALSE(bad.has_value());
    REQUIRE(bad.error().code == JCErrorCode::out_of_range);

    REQUIRE(world.get_transform(0).has_value());
}

TEST_CASE("world is movable and keeps its state") {
    JCPhysicsWorld a = make_world({make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount; ++i)
        REQUIRE(a.step());
    std::vector<JCPhysicsBodyTransform> snaps_a = snapshot(a);

    JCPhysicsWorld b = std::move(a);
    REQUIRE(b.body_count() == 3);
    std::vector<JCPhysicsBodyTransform> snaps_b = snapshot(b);
    REQUIRE(snaps_b.size() == snaps_a.size());
    for (std::size_t i = 0; i < snaps_a.size(); ++i)
        REQUIRE(transforms_bit_equal(snaps_a[i], snaps_b[i]));

    // The moved world keeps simulating identically to a fresh one: 12 more
    // steps of the moved world must equal 252 steps of a fresh world.
    for (int i = 0; i < 12; ++i)
        REQUIRE(b.step());
    JCPhysicsWorld c = make_world({make_ground(), make_box(), make_sphere()});
    for (int i = 0; i < kStepCount + 12; ++i)
        REQUIRE(c.step());
    std::vector<JCPhysicsBodyTransform> snaps_c = snapshot(c);
    std::vector<JCPhysicsBodyTransform> snaps_b2 = snapshot(b);
    REQUIRE(snaps_b2.size() == snaps_c.size());
    for (std::size_t i = 0; i < snaps_b2.size(); ++i)
        REQUIRE(transforms_bit_equal(snaps_b2[i], snaps_c[i]));
}

TEST_CASE("island count helper counts connected dynamic components only") {
    using Edges = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
    const std::vector<std::uint8_t> three_dynamic = {1, 1, 1, 0, 0};
    REQUIRE(jc_count_physics_islands(three_dynamic.size(), three_dynamic, Edges{}) == 3);
    REQUIRE(jc_count_physics_islands(three_dynamic.size(), three_dynamic, Edges{{0, 1}}) == 2);
    // A static body is never an island and never merges two components.
    REQUIRE(jc_count_physics_islands(three_dynamic.size(), three_dynamic, Edges{{0, 3}}) == 3);
    REQUIRE(jc_count_physics_islands(three_dynamic.size(), three_dynamic, Edges{{0, 1}, {1, 2}}) ==
            1);
    // Self, out-of-range and static-to-static edges are ignored.
    REQUIRE(jc_count_physics_islands(three_dynamic.size(), three_dynamic,
                                     Edges{{0, 0}, {1, 99}, {3, 4}, {0, 2}, {2, 0}}) == 2);
    const std::vector<std::uint8_t> statics_only = {0, 0};
    REQUIRE(jc_count_physics_islands(statics_only.size(), statics_only, Edges{{0, 1}}) == 0);
    // A mismatched dynamic table is rejected, never read past its end.
    REQUIRE(jc_count_physics_islands(3, std::span<const std::uint8_t>(three_dynamic).first(2),
                                     Edges{}) == 0);
}

TEST_CASE("physics islands count dynamic contact components deterministically") {
    // Empty and static-only worlds have no islands.
    {
        JCPhysicsWorld empty;
        REQUIRE(empty.stats().islands == 0);
    }
    {
        JCPhysicsWorld ground = make_world({make_ground()});
        for (int i = 0; i < 30; ++i)
            REQUIRE(ground.step());
        REQUIRE(ground.stats().islands == 0);
    }
    // Two separated boxes resting on the same static ground are two islands.
    {
        JCPhysicsBodyDesc second = make_box();
        second.position = {6.0f, 2.0f, 0.0f};
        second.stable_ordinal = kOrdinalSphere;
        JCPhysicsWorld world = make_world({make_ground(), make_box(), second});
        for (int i = 0; i < kStepCount; ++i)
            REQUIRE(world.step());
        const JCPhysicsWorldStats stats = world.stats();
        REQUIRE(stats.bodies == 3);
        REQUIRE(stats.islands == 2);
    }
    // Two stacked boxes are one contact-connected island, and the count is
    // identical on a second run.
    {
        JCPhysicsBodyDesc lower = make_box();
        lower.position = {0.0f, 0.5f, 0.0f};
        JCPhysicsBodyDesc upper = make_box();
        upper.position = {0.0f, 1.5f, 0.0f};
        upper.stable_ordinal = kOrdinalSphere;
        const auto run = [&] {
            JCPhysicsWorld world = make_world({make_ground(), lower, upper});
            for (int i = 0; i < kStepCount; ++i)
                REQUIRE(world.step());
            return world.stats();
        };
        const JCPhysicsWorldStats first = run();
        REQUIRE(first.islands == 1);
        REQUIRE(first == run());
    }
}
