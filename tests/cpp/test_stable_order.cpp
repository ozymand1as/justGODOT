// Step 4 (docs/next-steps.md): stable body-ordering tests — the pure ordinal
// policy of docs/implementation-plan.md section 7.3 and
// docs/decoding-reference.md section 7.9, plus the world-level gate the
// policy exists for: a scene built in different creation orders from
// module-assigned ordinals steps bit-exactly. Synthetic scenes only — no
// corpus, no Godot, no clock, no file I/O.
//
// Gates:
// - the ordinal table matches the decoded section 7.9 ranges exactly;
// - index bounds (single-slot, 0x10000 range, ragdoll logical < 0x8000)
//   are enforced with structured errors;
// - assignment is permutation-stable: the same (class, index) multiset in
//   different insertion orders yields identical ordinals;
// - the effective-ordinal rule (stamped ? ordinal : 0x80000000 | body id)
//   and the (effective ordinal, BodyID) pair orientation are total;
// - captured-pair keys are order-independent and canonically sortable;
// - the allocator hands out the class sequence, rejects exhaustion, and a
//   post-restore seed appends logical slots without renumbering;
// - world gate: permuted creation order with module-assigned ordinals ->
//   bit-identical transforms over fixed steps (the stage 1 determinism
//   tests keep gating the same property with hand-stamped ordinals).

#include "physics/stable_order.hpp"

#include "physics/jc_physics_world.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace just_godot;

namespace {

// 240 ticks = 2 s at the fixed 1/120 s dt (the stage 1 test gate count).
constexpr int kStepCount = 240;

bool transforms_bit_equal(const JCPhysicsBodyTransform &a, const JCPhysicsBodyTransform &b) {
    return std::memcmp(&a, &b, sizeof(a)) == 0;
}

// One body of the synthetic scene: its class/index pair and its description.
struct SceneItem {
    JCPhysicsBodyClass body_class;
    std::uint32_t index;
    JCPhysicsBodyDesc desc;
};

// The synthetic scene: one terrain ground, two static walls, two dynamic
// prop boxes and two dynamic prop spheres with distinct shapes/masses so a
// swapped transform is detectable. Ordinals come from jc_stable_ordinal,
// never from hand-typed constants.
std::vector<SceneItem> make_scene() {
    std::vector<SceneItem> items;

    SceneItem ground;
    ground.body_class = JCPhysicsBodyClass::terrain;
    ground.index = 0;
    ground.desc.shape = JCPhysicsShapeKind::box;
    ground.desc.motion = JCPhysicsMotionKind::static_;
    ground.desc.box_half_extents = {40.0f, 0.5f, 40.0f};
    ground.desc.position = {0.0f, -0.5f, 0.0f}; // top surface at y = 0
    items.push_back(ground);

    SceneItem wall;
    wall.body_class = JCPhysicsBodyClass::static_;
    wall.index = 0;
    wall.desc.shape = JCPhysicsShapeKind::box;
    wall.desc.motion = JCPhysicsMotionKind::static_;
    wall.desc.box_half_extents = {0.5f, 2.0f, 4.0f};
    wall.desc.position = {-6.0f, 2.0f, 0.0f};
    items.push_back(wall);

    SceneItem wall2 = wall;
    wall2.index = 1;
    wall2.desc.position = {6.0f, 2.0f, 0.0f};
    items.push_back(wall2);

    SceneItem box;
    box.body_class = JCPhysicsBodyClass::prop;
    box.index = 0;
    box.desc.shape = JCPhysicsShapeKind::box;
    box.desc.motion = JCPhysicsMotionKind::dynamic;
    box.desc.box_half_extents = {0.5f, 0.5f, 0.5f};
    box.desc.position = {0.0f, 2.0f, 0.0f};
    box.desc.mass = 5.0f;
    items.push_back(box);

    SceneItem sphere;
    sphere.body_class = JCPhysicsBodyClass::prop;
    sphere.index = 1;
    sphere.desc.shape = JCPhysicsShapeKind::sphere;
    sphere.desc.motion = JCPhysicsMotionKind::dynamic;
    sphere.desc.sphere_radius = 0.4f;
    sphere.desc.position = {2.0f, 3.0f, 0.0f};
    sphere.desc.mass = 2.0f;
    items.push_back(sphere);

    SceneItem box2 = box;
    box2.index = 2;
    box2.desc.position = {-2.0f, 4.0f, 1.0f};
    box2.desc.mass = 8.0f;
    items.push_back(box2);

    SceneItem sphere2 = sphere;
    sphere2.index = 3;
    sphere2.desc.position = {1.0f, 5.0f, -1.0f};
    sphere2.desc.sphere_radius = 0.6f;
    sphere2.desc.mass = 3.0f;
    items.push_back(sphere2);

    return items;
}

} // namespace

TEST_CASE("stable ordinal table matches the decoded section 7.9 ranges") {
    struct Expectation {
        JCPhysicsBodyClass body_class;
        std::uint32_t index;
        std::uint32_t expected;
    };
    const std::vector<Expectation> expectations = {
        {JCPhysicsBodyClass::terrain, 0, 0x100000},
        {JCPhysicsBodyClass::static_, 0, 0x110000},
        {JCPhysicsBodyClass::static_, 7, 0x110007},
        {JCPhysicsBodyClass::player, 0, 0x120000},
        {JCPhysicsBodyClass::agent, 0, 0x130000},
        {JCPhysicsBodyClass::agent, 3, 0x130003},
        {JCPhysicsBodyClass::vehicle, 0, 0x140000},
        {JCPhysicsBodyClass::prop, 0, 0x150000},
        {JCPhysicsBodyClass::prop, 12, 0x15000C},
        {JCPhysicsBodyClass::ragdoll_part, 0, 0x200000},       // logical 0, part 0
        {JCPhysicsBodyClass::ragdoll_part, 65, 0x200041},      // logical 1, part 1
        {JCPhysicsBodyClass::vehicle_constraint, 0, 0x300000}, // single slot
        {JCPhysicsBodyClass::hinge, 0, 0x310000},
        {JCPhysicsBodyClass::hinge, 5, 0x310005},
        {JCPhysicsBodyClass::ragdoll_joint, 0, 0x400000},   // logical 0, joint 0
        {JCPhysicsBodyClass::ragdoll_joint, 129, 0x400081}, // logical 2, joint 1
    };
    for (const Expectation &e : expectations) {
        JCResult<std::uint32_t> result = jc_stable_ordinal(e.body_class, e.index);
        REQUIRE(result.has_value());
        CHECK(result.value() == e.expected);
    }
}

TEST_CASE("stable ordinal index bounds are enforced") {
    // Single-slot classes reject a non-zero index.
    for (JCPhysicsBodyClass cls :
         {JCPhysicsBodyClass::terrain, JCPhysicsBodyClass::player, JCPhysicsBodyClass::vehicle,
          JCPhysicsBodyClass::vehicle_constraint}) {
        JCResult<std::uint32_t> result = jc_stable_ordinal(cls, 1);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == JCErrorCode::out_of_range);
    }
    // Indexed classes reject index >= 0x10000.
    for (JCPhysicsBodyClass cls : {JCPhysicsBodyClass::static_, JCPhysicsBodyClass::agent,
                                   JCPhysicsBodyClass::prop, JCPhysicsBodyClass::hinge}) {
        JCResult<std::uint32_t> result = jc_stable_ordinal(cls, kJCStableOrdinalRangeSize);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == JCErrorCode::out_of_range);
        CHECK(jc_stable_ordinal(cls, kJCStableOrdinalRangeSize - 1).has_value());
    }
    // Ragdoll classes reject logical >= 0x8000 (section 7.9 bound).
    for (JCPhysicsBodyClass cls :
         {JCPhysicsBodyClass::ragdoll_part, JCPhysicsBodyClass::ragdoll_joint}) {
        const std::uint32_t max_index =
            (kJCStableRagdollLogicalMax - 1) * kJCStableRagdollSubPerLogical + 63;
        CHECK(jc_stable_ordinal(cls, max_index).has_value());
        JCResult<std::uint32_t> result = jc_stable_ordinal(cls, max_index + 1);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == JCErrorCode::out_of_range);
    }
    // An out-of-range class value is rejected (invalid_argument).
    JCResult<std::uint32_t> result = jc_stable_ordinal(static_cast<JCPhysicsBodyClass>(99), 0);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::invalid_argument);
}

TEST_CASE("ordinal assignment is permutation-stable over insertion orders") {
    // The same (class, index) multiset in two different insertion orders
    // yields identical ordinals per item: jc_stable_ordinal is a pure
    // function of (class, index), so no creation order can renumber.
    const std::vector<SceneItem> scene = make_scene();
    std::vector<std::uint32_t> forward;
    std::vector<std::uint32_t> reversed;
    for (const SceneItem &item : scene) {
        JCResult<std::uint32_t> result = jc_stable_ordinal(item.body_class, item.index);
        REQUIRE(result.has_value());
        forward.push_back(result.value());
    }
    for (std::size_t i = scene.size(); i-- > 0;) {
        JCResult<std::uint32_t> result = jc_stable_ordinal(scene[i].body_class, scene[i].index);
        REQUIRE(result.has_value());
        reversed.push_back(result.value());
    }
    std::reverse(reversed.begin(), reversed.end());
    CHECK(forward == reversed);
    // Distinct items keep distinct ordinals (no collisions inside the scene).
    std::vector<std::uint32_t> sorted = forward;
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

TEST_CASE("effective ordinal follows the stamped/unstamped rule") {
    // Stamped: the ordinal is used verbatim (section 7.9).
    JCStableBodyKey stamped{0x150000, 42};
    CHECK(jc_stable_effective_ordinal(stamped) == 0x150000);
    // Unstamped: 0x80000000 | body id.
    JCStableBodyKey unstamped{0, 7};
    CHECK(jc_stable_effective_ordinal(unstamped) == (0x80000000u | 7u));
    // Stamped always orders before unstamped (stamped < 0x80000000).
    CHECK(jc_stable_pair_less(stamped, unstamped));
    CHECK_FALSE(jc_stable_pair_less(unstamped, stamped));
}

TEST_CASE("pair orientation is total by (effective ordinal, body id)") {
    const JCStableBodyKey a{0x110000, 3};
    const JCStableBodyKey b{0x110000, 9}; // same ordinal, higher body id
    const JCStableBodyKey c{0x150000, 1};
    const JCStableBodyKey d{0, 2}; // unstamped

    CHECK(jc_stable_pair_less(a, b));
    CHECK_FALSE(jc_stable_pair_less(b, a));
    CHECK(jc_stable_pair_less(b, c)); // ordinal decides before body id
    CHECK(jc_stable_pair_less(c, d)); // stamped before unstamped

    // Totality probe over a small key set: irreflexive, antisymmetric and
    // transitive on every ordered triple.
    const std::vector<JCStableBodyKey> keys = {a, b, c, d, {0, 0}, {0, 1}};
    for (const JCStableBodyKey &x : keys) {
        CHECK_FALSE(jc_stable_pair_less(x, x));
        for (const JCStableBodyKey &y : keys) {
            for (const JCStableBodyKey &z : keys) {
                if (jc_stable_pair_less(x, y) && jc_stable_pair_less(y, z))
                    CHECK(jc_stable_pair_less(x, z));
                if (jc_stable_pair_less(x, y))
                    CHECK_FALSE(jc_stable_pair_less(y, x));
            }
        }
    }
}

TEST_CASE("captured pair keys are order-independent and canonically sortable") {
    const JCStableBodyKey ground{0x110000, 3};
    const JCStableBodyKey prop{0x150000, 8};
    const JCStableBodyKey unstamped_a{0, 1};
    const JCStableBodyKey unstamped_b{0, 5};

    // Swapping the pair yields the identical key (unordered by effective
    // ordinal, body-id tie-break).
    const JCStablePairKey k1 = jc_stable_pair_key(ground, 0, prop, 2);
    const JCStablePairKey k2 = jc_stable_pair_key(prop, 2, ground, 0);
    CHECK(std::memcmp(&k1, &k2, sizeof(k1)) == 0);
    CHECK(k1.lo_effective == 0x110000);
    CHECK(k1.hi_effective == 0x150000);
    CHECK(k1.lo_sub == 0);
    CHECK(k1.hi_sub == 2);

    // Equal effective ordinals fall back to the body id for the ordering.
    const JCStablePairKey k3 = jc_stable_pair_key(unstamped_a, 1, unstamped_b, 0);
    const JCStablePairKey k4 = jc_stable_pair_key(unstamped_b, 0, unstamped_a, 1);
    CHECK(std::memcmp(&k3, &k4, sizeof(k3)) == 0);
    CHECK(k3.lo_effective == (0x80000000u | 1u));
    CHECK(k3.hi_effective == (0x80000000u | 5u));
    CHECK(k3.lo_sub == 1);
    CHECK(k3.hi_sub == 0);

    // Canonical sort: a shuffled key list sorts to the same sequence.
    std::vector<JCStablePairKey> keys = {k4, k1, jc_stable_pair_key(prop, 0, ground, 1)};
    std::sort(keys.begin(), keys.end(), jc_stable_pair_key_less);
    std::sort(keys.begin(), keys.end(), jc_stable_pair_key_less); // idempotent
    CHECK(jc_stable_pair_key_less(keys[0], keys[1]));
    CHECK(jc_stable_pair_key_less(keys[1], keys[2]));
    // Irreflexive.
    for (const JCStablePairKey &k : keys)
        CHECK_FALSE(jc_stable_pair_key_less(k, k));
}

TEST_CASE("allocator hands out the class sequence and rejects exhaustion") {
    JCStableOrdinalAllocator allocator;

    // Fresh allocator: the first allocate of each class equals the pure
    // assignment at index 0.
    for (std::uint32_t cls = 0; cls < kJCStableNumBodyClasses; ++cls) {
        const auto body_class = static_cast<JCPhysicsBodyClass>(cls);
        JCResult<std::uint32_t> result = allocator.allocate(body_class);
        REQUIRE(result.has_value());
        const JCResult<std::uint32_t> pure = jc_stable_ordinal(body_class, 0);
        REQUIRE(pure.has_value());
        CHECK(result.value() == pure.value());
    }
    // Indexed classes continue the sequence.
    CHECK(allocator.allocate(JCPhysicsBodyClass::prop).value() == 0x150001);
    CHECK(allocator.allocate(JCPhysicsBodyClass::prop).value() == 0x150002);
    CHECK(allocator.next_ordinal(JCPhysicsBodyClass::prop) == 0x150003);

    // Single-slot classes exhaust after one ordinal.
    JCResult<std::uint32_t> second_player = allocator.allocate(JCPhysicsBodyClass::player);
    REQUIRE_FALSE(second_player.has_value());
    CHECK(second_player.error().code == JCErrorCode::out_of_range);

    // Ragdoll classes exhaust at the logical bound.
    JCStableOrdinalAllocator ragdoll_allocator;
    const std::uint32_t ragdoll_bound = kJCStableRagdollLogicalMax * kJCStableRagdollSubPerLogical;
    for (std::uint32_t i = 0; i < ragdoll_bound; ++i)
        REQUIRE(ragdoll_allocator.allocate(JCPhysicsBodyClass::ragdoll_part).has_value());
    JCResult<std::uint32_t> overflow = ragdoll_allocator.allocate(JCPhysicsBodyClass::ragdoll_part);
    REQUIRE_FALSE(overflow.has_value());
    CHECK(overflow.error().code == JCErrorCode::out_of_range);

    // Invalid class values are rejected.
    CHECK_FALSE(allocator.allocate(static_cast<JCPhysicsBodyClass>(99)).has_value());
    CHECK(allocator.next_ordinal(static_cast<JCPhysicsBodyClass>(99)) == 0);
    CHECK_FALSE(allocator.seeded(static_cast<JCPhysicsBodyClass>(99)));
}

TEST_CASE("post-restore seed appends logical slots without renumbering") {
    // Pre-restore: props 0..2 allocated (0x150000..0x150002).
    JCStableOrdinalAllocator allocator;
    for (int i = 0; i < 3; ++i)
        REQUIRE(allocator.allocate(JCPhysicsBodyClass::prop).has_value());

    // Restore: a scene whose highest prop ordinal is 0x150005 (the restored
    // world holds more props than this allocator handed out). Seeding moves
    // the counter past the restored range.
    REQUIRE(allocator.seed(JCPhysicsBodyClass::prop, 0x150005));
    CHECK(allocator.seeded(JCPhysicsBodyClass::prop));
    CHECK(allocator.next_ordinal(JCPhysicsBodyClass::prop) == 0x150006);

    // Post-restore creation appends: the next ordinal is 0x150006, and the
    // pure assignment of the restored slots is untouched (nothing was
    // renumbered — jc_stable_ordinal is a pure function and the allocator
    // only ever moved one counter).
    JCResult<std::uint32_t> appended = allocator.allocate(JCPhysicsBodyClass::prop);
    REQUIRE(appended.has_value());
    CHECK(appended.value() == 0x150006);
    for (std::uint32_t i = 0; i <= 5; ++i) {
        const JCResult<std::uint32_t> pure = jc_stable_ordinal(JCPhysicsBodyClass::prop, i);
        REQUIRE(pure.has_value());
        CHECK(pure.value() == 0x150000 + i);
    }

    // Bad seeds are rejected and leave the counter untouched.
    const std::uint32_t before = allocator.next_ordinal(JCPhysicsBodyClass::agent);
    CHECK_FALSE(allocator.seed(JCPhysicsBodyClass::agent, 0x10FFFF));  // below the base
    CHECK_FALSE(allocator.seed(JCPhysicsBodyClass::agent, 0x12FFFF));  // outside the range
    CHECK_FALSE(allocator.seed(JCPhysicsBodyClass::player, 0x120000)); // no room to append
    CHECK(allocator.next_ordinal(JCPhysicsBodyClass::agent) == before);
    CHECK_FALSE(allocator.seeded(JCPhysicsBodyClass::agent));

    // Ragdoll seed respects the logical bound: the last legal ragdoll slot
    // (logical_max*64 - 1) leaves no room to append; one below does.
    JCStableOrdinalAllocator ragdoll_allocator;
    const std::uint32_t last_slot = kJCStableRagdollLogicalMax * kJCStableRagdollSubPerLogical - 1;
    CHECK_FALSE(ragdoll_allocator.seed(JCPhysicsBodyClass::ragdoll_joint,
                                       kJCStableOrdinalRagdollJointBase + last_slot));
    CHECK(ragdoll_allocator.seed(JCPhysicsBodyClass::ragdoll_joint,
                                 kJCStableOrdinalRagdollJointBase + last_slot - 1));
    CHECK(ragdoll_allocator.next_ordinal(JCPhysicsBodyClass::ragdoll_joint) ==
          kJCStableOrdinalRagdollJointBase + last_slot);
}

TEST_CASE("scene built in different creation orders steps bit-exactly") {
    // The world-level gate for the policy: ordinals come from
    // jc_stable_ordinal (never hand-typed), world A builds the scene in
    // scene order, world B builds it in reverse creation order. The
    // ordinals per body are identical by construction, and the patched Jolt
    // must produce bit-identical transforms over the fixed steps (the same
    // property the stage 1 tests gate with hand-stamped ordinals).
    const std::vector<SceneItem> scene = make_scene();

    // Builds a world from the given scene-index order; returns the world,
    // the stamped ordinal per handle and the scene index per handle.
    struct Built {
        JCPhysicsWorld world;
        std::vector<std::uint32_t> ordinals;  // per handle
        std::vector<std::size_t> scene_index; // per handle
    };
    auto build = [&](const std::vector<std::size_t> &order) {
        Built built;
        for (std::size_t scene_i : order) {
            const SceneItem &item = scene[scene_i];
            const JCResult<std::uint32_t> ordinal = jc_stable_ordinal(item.body_class, item.index);
            REQUIRE(ordinal.has_value());
            JCPhysicsBodyDesc desc = item.desc;
            desc.stable_ordinal = ordinal.value();
            REQUIRE(built.world.add_body(desc).has_value());
            built.ordinals.push_back(ordinal.value());
            built.scene_index.push_back(scene_i);
        }
        return built;
    };

    std::vector<std::size_t> forward(scene.size());
    for (std::size_t i = 0; i < scene.size(); ++i)
        forward[i] = i;
    std::vector<std::size_t> reversed = forward;
    std::reverse(reversed.begin(), reversed.end());

    Built world_a = build(forward);
    Built world_b = build(reversed);

    // Identical body ordinals regardless of creation order (matched by
    // scene index, since handle order differs).
    for (std::size_t i = 0; i < scene.size(); ++i) {
        CHECK(world_a.ordinals[i] == world_b.ordinals[reversed[i]]);
    }

    for (int i = 0; i < kStepCount; ++i) {
        REQUIRE(world_a.world.step());
        REQUIRE(world_b.world.step());
    }

    // Bit-identical transforms over the raw bytes, matched by scene index.
    for (std::size_t i = 0; i < scene.size(); ++i) {
        const std::size_t handle_b = reversed[i];
        const JCResult<JCPhysicsBodyTransform> ta =
            world_a.world.get_transform(static_cast<std::uint32_t>(i));
        const JCResult<JCPhysicsBodyTransform> tb =
            world_b.world.get_transform(static_cast<std::uint32_t>(handle_b));
        REQUIRE(ta.has_value());
        REQUIRE(tb.has_value());
        CHECK(transforms_bit_equal(ta.value(), tb.value()));
    }
}
