// Step 4 remainder (docs/next-steps.md "Physics simulation integration"):
// ragdoll tests — the 11-part/10-joint Jolt ragdoll model, the per-instance
// GroupFilterTable self-collision exclusion, and the versioned warm state
// (docs/decoding-reference.md sections 7.9/7.11). Synthetic scenes only —
// no original assets (the shipped corpus has NO ragdoll constraint set;
// section 7.11: construction is runtime policy), no Godot, no wall clock.
//
// Gates (bit-exact is the gate):
// - the 11-part/10-joint model builds (11 dynamic bodies through the existing
//   add_body path, 10 swing-twist joints through the constraint path, stable
//   ordinals from the decoded section 7.9 ranges) and steps deterministically
//   (identical inputs -> identical warm-state blob + canonical hash);
// - self-collision between the ragdoll's own parts is DISABLED (the
//   GroupFilterTable disables every intra-instance pair) while the ragdoll
//   collides with other bodies (ground rest, bit-exact) and inter-ragdoll
//   contacts ARE simulated (a ragdoll dropped onto another rests on it, and
//   the result differs bit-wise from the same drop without the other);
// - recreation/permutation bit-exact over fixed steps incl. inter-ragdoll
//   contacts (section 7.9: "recreated and permuted ragdolls are bit-exact");
// - capture/mutate/restore of the versioned warm state == uninterrupted
//   continuation (bit-exact state hash), incl. the serialize/deserialize
//   round trip; restore FAILS CLOSED on a joint-lambda mismatch (the world
//   stepped past the capture);
// - the warm state does NOT contain Jolt IDs or SaveState streams: two worlds
//   with different process-local body handles produce bit-identical blobs,
//   the blob is exactly the versioned layout size, and corruption is rejected
//   with named reasons;
// - the warm state rides the existing save/checkpoint record path
//   (JCRecordKind::ragdoll_warm_state) end to end.

#include "assets/skeleton_reader.hpp"
#include "assets/terrain_reader.hpp"
#include "physics/jc_physics_world.hpp"
#include "physics/ragdoll.hpp"
#include "physics/stable_order.hpp"
#include "runtime/checkpoint_service.hpp"
#include "runtime/ragdoll_death.hpp"
#include "runtime/save_system.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

using namespace just_godot;

namespace {

// 360 ticks = 3 s at the fixed 1/120 s dt: long enough for the ragdoll to
// fall, contact the ground and settle (the reference settle averages 1.4 s,
// max 1.5 s — section 7.11 — with headroom).
constexpr int kSettleSteps = 360;

// The static ground of every scene: top surface at y = 0 (the same ground as
// the world determinism tests, ordinal 0x110000 + index, section 7.9).
JCPhysicsBodyDesc make_ground(std::uint32_t stable_index = 0) {
    JCPhysicsBodyDesc desc;
    desc.shape = JCPhysicsShapeKind::box;
    desc.motion = JCPhysicsMotionKind::static_;
    desc.box_half_extents = {40.0f, 0.5f, 40.0f};
    desc.position = {0.0f, -0.5f, 0.0f};
    desc.stable_ordinal = 0x110000u + stable_index;
    return desc;
}

JCRagdollDesc make_ragdoll(std::array<float, 3> root, std::uint32_t logical, std::uint32_t group) {
    JCRagdollDesc desc;
    desc.root_position = root;
    desc.logical_index = logical;
    desc.collision_group_id = group;
    return desc;
}

// Adds the ground + one ragdoll; returns the world with the ragdoll handle.
// The ground is body handle 0; the eleven parts are handles 1..11 (creation
// order — the tests rely on it only for the mutate gate).
struct GroundedRagdoll {
    JCPhysicsWorld world;
    std::uint32_t ragdoll = 0;
};

GroundedRagdoll make_grounded_ragdoll(const JCRagdollDesc &desc) {
    GroundedRagdoll out;
    JCResult<std::uint32_t> ground = out.world.add_body(make_ground());
    REQUIRE(ground.has_value());
    JCResult<std::uint32_t> ragdoll = out.world.add_ragdoll(desc);
    REQUIRE(ragdoll.has_value());
    out.ragdoll = ragdoll.value();
    return out;
}

// Captures one ragdoll's warm state or fails the test.
JCRagdollWarmState capture(JCPhysicsWorld &world, std::uint32_t handle) {
    JCResult<JCRagdollWarmState> state = world.capture_ragdoll_warm_state(handle);
    REQUIRE(state.has_value());
    return state.value();
}

// Serializes or fails the test.
std::vector<std::uint8_t> serialize(const JCRagdollWarmState &state) {
    JCResult<std::vector<std::uint8_t>> blob = jc_ragdoll_warm_state_serialize(state);
    REQUIRE(blob.has_value());
    return blob.value();
}

bool blobs_equal(const std::vector<std::uint8_t> &a, const std::vector<std::uint8_t> &b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

// The world-space position of one part's "top" point given its part-lane
// local offset along +Y (the upper-leg top: COM + (0, half_height + radius,
// 0) in body space — the point that interpenetrates the pelvis at rest).
std::array<float, 3> part_top(const JCRagdollWarmStatePart &part, float local_top_y) {
    const std::array<float, 3> top =
        jc_ragdoll_rotate_by_rotation(part.rotation, {0.0f, local_top_y, 0.0f});
    return {part.position[0] + top[0], part.position[1] + top[1], part.position[2] + top[2]};
}

// Expresses one world-space offset in one part's body-local frame.
std::array<float, 3> to_body_local(const JCRagdollWarmStatePart &part,
                                   const std::array<float, 3> &world_offset) {
    const std::array<float, 4> conj = {-part.rotation[0], -part.rotation[1], -part.rotation[2],
                                       part.rotation[3]};
    return jc_ragdoll_rotate_by_rotation(conj, world_offset);
}

// The upper leg's top local offset along the limb axis (half height + radius
// of the native capsule model; the model table is the single source).
float upper_leg_top_local_y() {
    const JCRagdollPartModel &model =
        jc_ragdoll_part_model(static_cast<std::size_t>(JCRagdollPartKind::upper_leg_l));
    return model.capsule_half_height + model.radius;
}

} // namespace

// ---------------------------------------------------------------------------
// The native model tables (labelled; section 7.11: masses/damping/friction/
// restitution are labelled defaults, not decoded rig values; the 11/10
// topology and the shape kinds are decoded).
// ---------------------------------------------------------------------------

TEST_CASE("ragdoll model tables are the labelled native 11/10 model") {
    REQUIRE(kJCRagdollPartCount == 11);
    REQUIRE(kJCRagdollJointCount == 10);

    // Part kinds in the decoded lane order; shapes per section 7.11:
    // pelvis/torso boxes, head sphere, upper/lower arm and leg capsules.
    const JCRagdollPartKind expected_kinds[kJCRagdollPartCount] = {
        JCRagdollPartKind::pelvis,      JCRagdollPartKind::torso,
        JCRagdollPartKind::head,        JCRagdollPartKind::upper_arm_l,
        JCRagdollPartKind::upper_arm_r, JCRagdollPartKind::lower_arm_l,
        JCRagdollPartKind::lower_arm_r, JCRagdollPartKind::upper_leg_l,
        JCRagdollPartKind::upper_leg_r, JCRagdollPartKind::lower_leg_l,
        JCRagdollPartKind::lower_leg_r};
    const JCRagdollShapeKind expected_shapes[kJCRagdollPartCount] = {
        JCRagdollShapeKind::box,     JCRagdollShapeKind::box,     JCRagdollShapeKind::sphere,
        JCRagdollShapeKind::capsule, JCRagdollShapeKind::capsule, JCRagdollShapeKind::capsule,
        JCRagdollShapeKind::capsule, JCRagdollShapeKind::capsule, JCRagdollShapeKind::capsule,
        JCRagdollShapeKind::capsule, JCRagdollShapeKind::capsule};
    for (std::size_t i = 0; i < kJCRagdollPartCount; ++i) {
        const JCRagdollPartModel &model = jc_ragdoll_part_model(i);
        INFO("part " << i);
        REQUIRE(model.kind == expected_kinds[i]);
        REQUIRE(model.shape == expected_shapes[i]);
        REQUIRE(model.mass > 0.0f);
        REQUIRE(model.linear_damping >= 0.0f);
        REQUIRE(model.angular_damping >= 0.0f);
        REQUIRE(model.friction >= 0.0f);
        REQUIRE(model.restitution >= 0.0f);
        for (const float value : model.local_offset)
            REQUIRE(std::isfinite(value));
        if (model.shape == JCRagdollShapeKind::box) {
            for (const float extent : model.half_extents)
                REQUIRE(extent > 0.0f);
        } else if (model.shape == JCRagdollShapeKind::sphere) {
            REQUIRE(model.radius > 0.0f);
        } else {
            REQUIRE(model.radius > 0.0f);
            REQUIRE(model.capsule_half_height > 0.0f);
        }
    }

    // Joint topology: 10 swing-twists, one per non-root part; the root is the
    // pelvis (no joint has it as a child); every other part is the child of
    // exactly one joint; parents precede children in the lane order.
    std::uint32_t child_counts[kJCRagdollPartCount] = {};
    for (std::size_t j = 0; j < kJCRagdollJointCount; ++j) {
        const JCRagdollJointModel &model = jc_ragdoll_joint_model(j);
        INFO("joint " << j);
        REQUIRE(model.child_part < kJCRagdollPartCount);
        REQUIRE(model.parent_part < kJCRagdollPartCount);
        REQUIRE(model.child_part != model.parent_part);
        REQUIRE(model.parent_part < model.child_part);
        REQUIRE(model.child_part != 0); // the pelvis root carries no joint
        ++child_counts[model.child_part];
        // The constraint frames: unit, orthogonal axes; sane limits.
        const double twist_len = std::sqrt(model.twist_axis_local[0] * model.twist_axis_local[0] +
                                           model.twist_axis_local[1] * model.twist_axis_local[1] +
                                           model.twist_axis_local[2] * model.twist_axis_local[2]);
        const double plane_len = std::sqrt(model.plane_axis_local[0] * model.plane_axis_local[0] +
                                           model.plane_axis_local[1] * model.plane_axis_local[1] +
                                           model.plane_axis_local[2] * model.plane_axis_local[2]);
        REQUIRE(std::fabs(twist_len - 1.0) < 1.0e-5);
        REQUIRE(std::fabs(plane_len - 1.0) < 1.0e-5);
        const float dot = model.twist_axis_local[0] * model.plane_axis_local[0] +
                          model.twist_axis_local[1] * model.plane_axis_local[1] +
                          model.twist_axis_local[2] * model.plane_axis_local[2];
        REQUIRE(std::fabs(dot) < 1.0e-5f);
        REQUIRE(model.twist_min <= model.twist_max);
        REQUIRE(model.twist_min >= -3.1415927f);
        REQUIRE(model.twist_max <= 3.1415927f);
        REQUIRE(model.normal_half_cone >= 0.0f);
        REQUIRE(model.normal_half_cone <= 1.5707964f);
        REQUIRE(model.plane_half_cone >= 0.0f);
        REQUIRE(model.plane_half_cone <= 1.5707964f);
    }
    for (std::size_t i = 1; i < kJCRagdollPartCount; ++i)
        REQUIRE(child_counts[i] == 1u);
    REQUIRE(child_counts[0] == 0u);
}

// ---------------------------------------------------------------------------
// Build + step determinism (identical inputs -> identical state + hash).
// ---------------------------------------------------------------------------

TEST_CASE("ragdoll builds 11 parts and steps deterministically") {
    const JCRagdollDesc desc = make_ragdoll({0.0f, 3.0f, 0.0f}, 0, 0);
    GroundedRagdoll a = make_grounded_ragdoll(desc);
    GroundedRagdoll b = make_grounded_ragdoll(desc);
    REQUIRE(a.world.ragdoll_count() == 1);
    REQUIRE(a.world.body_count() == 12); // ground + 11 parts
    REQUIRE(a.world.body_count() == b.world.body_count());

    // Before any step: the part poses are the rest pose (root + root rotation
    // x local offset — the identity rotation keeps the offsets exact). The
    // expectations use the SAME float additions as the build path, so the
    // comparison is bit-exact by construction.
    const JCRagdollWarmState rest = capture(a.world, a.ragdoll);
    REQUIRE(rest.logical_index == 0);
    REQUIRE(rest.previous_dt == kJCPhysicsWorldDefaultDt);
    REQUIRE(rest.parts[0].position == desc.root_position); // pelvis at the root
    const std::array<float, 3> torso_expected = {0.0f, 3.0f + 0.28f, 0.0f};
    REQUIRE(rest.parts[1].position == torso_expected);
    const std::array<float, 3> head_expected = {0.0f, 3.0f + 0.62f, 0.0f};
    REQUIRE(rest.parts[2].position == head_expected);
    for (const JCRagdollWarmStatePart &part : rest.parts)
        REQUIRE(part.active == 1u);

    // 240 steps = 2 s: fall + ground contact + settle.
    for (int i = 0; i < 240; ++i) {
        REQUIRE(a.world.step());
        REQUIRE(b.world.step());
    }
    const JCRagdollWarmState state_a = capture(a.world, a.ragdoll);
    const JCRagdollWarmState state_b = capture(b.world, b.ragdoll);

    // Identical inputs -> identical state + hash: the warm-state structs are
    // bit-identical, the serialized blobs are byte-identical, the canonical
    // hashes are equal.
    REQUIRE(std::memcmp(&state_a, &state_b, sizeof(state_a)) == 0);
    REQUIRE(jc_ragdoll_warm_state_hash(state_a) == jc_ragdoll_warm_state_hash(state_b));
    const std::vector<std::uint8_t> blob_a = serialize(state_a);
    REQUIRE(blob_a.size() == kJCRagdollWarmStateBlobBytes);
    REQUIRE(blobs_equal(blob_a, serialize(state_b)));

    // The ragdoll actually moved and stayed on the ground (not tunneled, not
    // launched): the pelvis fell from y = 3 and rests above the ground top.
    REQUIRE(state_a.parts[0].position[1] < 2.0f);
    REQUIRE(state_a.parts[0].position[1] > 0.0f);
    for (const JCRagdollWarmStatePart &part : state_a.parts) {
        for (const float value : part.position)
            REQUIRE(std::isfinite(value));
    }

    // The canonical hash is sensitive to a changed scene (plan section 9.3).
    const JCRagdollDesc other = make_ragdoll({1.0f, 3.0f, 0.0f}, 0, 0);
    GroundedRagdoll c = make_grounded_ragdoll(other);
    for (int i = 0; i < 240; ++i)
        REQUIRE(c.world.step());
    const JCRagdollWarmState state_c = capture(c.world, c.ragdoll);
    REQUIRE(jc_ragdoll_warm_state_hash(state_c) != jc_ragdoll_warm_state_hash(state_a));
}

// ---------------------------------------------------------------------------
// Inter-ragdoll contacts + permutation bit-exactness (section 7.9:
// "recreated and permuted ragdolls are bit-exact over 85 steps including
// inter-ragdoll contacts" — gated here over a longer fixed step count).
// ---------------------------------------------------------------------------

TEST_CASE("inter-ragdoll contacts are simulated and permutation is bit-exact") {
    // Ragdoll A stands at the origin; ragdoll B charges into A's side with an
    // initial velocity (the desc's linear velocity applies to all eleven
    // parts). The two instances carry different collision-group ids, so Jolt
    // collides them (different groups collide): the impact is a real
    // inter-ragdoll contact (section 7.9 gates bit-exactness "including
    // inter-ragdoll contacts").
    JCRagdollDesc desc_a = make_ragdoll({0.0f, 1.6f, 0.0f}, 0, 1);
    JCRagdollDesc desc_b = make_ragdoll({0.9f, 1.6f, 0.0f}, 1, 2);
    desc_b.linear_velocity = {-3.5f, 0.0f, 0.0f};

    // World P: creation order ground, A, B. World Q: the ragdolls created in
    // the REVERSED order (the permutation gate) with the same logical
    // indices -> the same stable ordinals -> bit-exact results.
    JCPhysicsWorld world_p;
    REQUIRE(world_p.add_body(make_ground()).has_value());
    const JCResult<std::uint32_t> pa = world_p.add_ragdoll(desc_a);
    REQUIRE(pa.has_value());
    const JCResult<std::uint32_t> pb = world_p.add_ragdoll(desc_b);
    REQUIRE(pb.has_value());

    JCPhysicsWorld world_q;
    REQUIRE(world_q.add_body(make_ground()).has_value());
    const JCResult<std::uint32_t> qb = world_q.add_ragdoll(desc_b);
    REQUIRE(qb.has_value());
    const JCResult<std::uint32_t> qa = world_q.add_ragdoll(desc_a);
    REQUIRE(qa.has_value());

    // Control worlds: each ragdoll alone (no inter-ragdoll contact).
    GroundedRagdoll control_a = make_grounded_ragdoll(desc_a);
    GroundedRagdoll control_b = make_grounded_ragdoll(desc_b);

    for (int i = 0; i < kSettleSteps; ++i) {
        REQUIRE(world_p.step());
        REQUIRE(world_q.step());
        REQUIRE(control_a.world.step());
        REQUIRE(control_b.world.step());
    }

    // Permutation bit-exactness: same logical ragdolls -> bit-identical warm
    // states across the reversed creation order (the section 7.9 gate).
    const JCRagdollWarmState p_a = capture(world_p, pa.value());
    const JCRagdollWarmState p_b = capture(world_p, pb.value());
    const JCRagdollWarmState q_a = capture(world_q, qa.value());
    const JCRagdollWarmState q_b = capture(world_q, qb.value());
    REQUIRE(std::memcmp(&p_a, &q_a, sizeof(p_a)) == 0);
    REQUIRE(std::memcmp(&p_b, &q_b, sizeof(p_b)) == 0);
    REQUIRE(jc_ragdoll_warm_state_hash(p_a) == jc_ragdoll_warm_state_hash(q_a));
    REQUIRE(jc_ragdoll_warm_state_hash(p_b) == jc_ragdoll_warm_state_hash(q_b));
    REQUIRE(blobs_equal(serialize(p_a), serialize(q_a)));
    REQUIRE(blobs_equal(serialize(p_b), serialize(q_b)));

    // Inter-ragdoll contact IS simulated: each ragdoll's result differs
    // bit-wise from the same ragdoll WITHOUT the other (no contact would
    // leave the states identical to the control), and A was displaced by the
    // impact (it did not stay at its rest position).
    const JCRagdollWarmState r_a = capture(control_a.world, control_a.ragdoll);
    const JCRagdollWarmState r_b = capture(control_b.world, control_b.ragdoll);
    INFO("P.A pelvis: " << p_a.parts[0].position[0] << ", " << p_a.parts[0].position[1] << ", "
                        << p_a.parts[0].position[2] << " vs rest " << r_a.parts[0].position[0]
                        << ", " << r_a.parts[0].position[1] << ", " << r_a.parts[0].position[2]);
    REQUIRE(!blobs_equal(serialize(p_a), serialize(r_a)));
    REQUIRE(!blobs_equal(serialize(p_b), serialize(r_b)));
    const float dx = p_a.parts[0].position[0] - r_a.parts[0].position[0];
    const float dy = p_a.parts[0].position[1] - r_a.parts[0].position[1];
    const float dz = p_a.parts[0].position[2] - r_a.parts[0].position[2];
    const float displacement = std::sqrt(dx * dx + dy * dy + dz * dz);
    INFO("A displaced by " << displacement << " m");
    REQUIRE(displacement > 0.05f); // the impact moved A
}

// ---------------------------------------------------------------------------
// The GroupFilterTable: self-collision between the ragdoll's own parts is
// DISABLED, but the ragdoll collides with other bodies.
// ---------------------------------------------------------------------------

TEST_CASE("self-collision between the ragdoll's own parts is disabled") {
    // The pure decision policy (the arrangement the world builds: one table
    // per instance, every intra-instance pair disabled, different instances
    // in different groups, every non-ragdoll body groupless):
    // - same instance -> never collide (self-collision disabled);
    // - different instances -> collide (inter-ragdoll contacts);
    // - groupless (every other body) -> collide.
    REQUIRE_FALSE(jc_ragdoll_group_pair_can_collide(5, 2, 5, 7)); // same instance
    REQUIRE_FALSE(jc_ragdoll_group_pair_can_collide(5, 2, 5, 2)); // same part lane
    REQUIRE(jc_ragdoll_group_pair_can_collide(5, 2, 6, 7));       // other instance
    REQUIRE(jc_ragdoll_group_pair_can_collide(kJCRagdollNoCollisionGroup, 0, 5, 2));
    REQUIRE(jc_ragdoll_group_pair_can_collide(5, 2, kJCRagdollNoCollisionGroup, 0));
    REQUIRE(jc_ragdoll_group_pair_can_collide(kJCRagdollNoCollisionGroup, 0,
                                              kJCRagdollNoCollisionGroup, 0));
    // The table the world builds disables EVERY intra-instance pair (all 55
    // part pairs of one instance) and nothing else.
    for (std::uint32_t a = 0; a < kJCRagdollPartCount; ++a) {
        for (std::uint32_t b = a + 1; b < kJCRagdollPartCount; ++b) {
            INFO("part pair " << a << "/" << b);
            REQUIRE_FALSE(jc_ragdoll_group_pair_can_collide(7, a, 7, b)); // same instance
        }
    }
    for (std::uint32_t a = 0; a < kJCRagdollPartCount; ++a)
        REQUIRE(jc_ragdoll_group_pair_can_collide(7, a, 8, a)); // different instances

    // Behavioral gate: at rest the upper leg's top interpenetrates the pelvis
    // box by construction (the native rest pose overlaps — section 7.11's
    // "disables only self-collision" exists precisely so the parts may
    // overlap). If self-collision were enabled, Jolt's contact would push the
    // leg out of the pelvis within a few steps; with the table disabling the
    // pair, the hip joint holds the geometry and the penetration persists.
    // The ragdoll is captured mid-fall (30 steps = 0.25 s, still airborne,
    // legs hanging): the leg-top point must stay strictly inside the pelvis
    // box in the pelvis-local frame.
    const JCRagdollDesc desc = make_ragdoll({0.0f, 1.2f, 0.0f}, 0, 3);
    GroundedRagdoll world = make_grounded_ragdoll(desc);
    for (int i = 0; i < 30; ++i)
        REQUIRE(world.world.step());
    const JCRagdollWarmState state = capture(world.world, world.ragdoll);

    const float leg_top_y = upper_leg_top_local_y();
    const std::array<float, 3> leg_top = part_top(state.parts[7], leg_top_y);
    const std::array<float, 3> offset = {leg_top[0] - state.parts[0].position[0],
                                         leg_top[1] - state.parts[0].position[1],
                                         leg_top[2] - state.parts[0].position[2]};
    const std::array<float, 3> local = to_body_local(state.parts[0], offset);
    INFO("leg top in pelvis local frame: " << local[0] << ", " << local[1] << ", " << local[2]);
    const JCRagdollPartModel &pelvis = jc_ragdoll_part_model(0);
    // Strictly inside the pelvis box (the penetration persists; a contact
    // push-out would place the point on or outside the box surface).
    REQUIRE(std::fabs(local[0]) < pelvis.half_extents[0]);
    REQUIRE(std::fabs(local[1]) < pelvis.half_extents[1]);
    REQUIRE(std::fabs(local[2]) < pelvis.half_extents[2]);

    // And the ragdoll collides with the OTHER bodies: it rests on the ground
    // (the ground is groupless -> always collides), bit-exactly reproducible.
    for (int i = 0; i < kSettleSteps - 30; ++i)
        REQUIRE(world.world.step());
    const JCRagdollWarmState settled = capture(world.world, world.ragdoll);
    INFO("settled pelvis y: " << settled.parts[0].position[1]);
    REQUIRE(settled.parts[0].position[1] > 0.0f); // on the ground, not tunneled
    REQUIRE(settled.parts[0].position[1] < 1.2f); // fell from the drop height
    GroundedRagdoll again = make_grounded_ragdoll(desc);
    for (int i = 0; i < kSettleSteps; ++i)
        REQUIRE(again.world.step());
    REQUIRE(blobs_equal(serialize(settled), serialize(capture(again.world, again.ragdoll))));
}

// ---------------------------------------------------------------------------
// Capture/mutate/restore == uninterrupted continuation (the versioned warm
// state; bit-exact).
// ---------------------------------------------------------------------------

TEST_CASE("capture/mutate/restore == uninterrupted continuation") {
    const JCRagdollDesc desc = make_ragdoll({0.0f, 3.0f, 0.0f}, 2, 4);

    // Reference world R: steps 15 + 25 uninterrupted.
    GroundedRagdoll reference = make_grounded_ragdoll(desc);
    for (int i = 0; i < 15; ++i)
        REQUIRE(reference.world.step());
    for (int i = 0; i < 25; ++i)
        REQUIRE(reference.world.step());

    // World A: steps 15, captures, mutates, restores, steps 25.
    GroundedRagdoll world = make_grounded_ragdoll(desc);
    for (int i = 0; i < 15; ++i)
        REQUIRE(world.world.step());
    const JCRagdollWarmState captured = capture(world.world, world.ragdoll);
    // Mid-fall capture: every part active (the gate is not trivially asleep).
    for (const JCRagdollWarmStatePart &part : captured.parts)
        REQUIRE(part.active == 1u);
    const std::vector<std::uint8_t> captured_blob = serialize(captured);

    // Serialize/deserialize round trip: byte-identical (cross-process stable).
    const JCResult<JCRagdollWarmState> round_trip =
        jc_ragdoll_warm_state_deserialize(captured_blob);
    REQUIRE(round_trip.has_value());
    REQUIRE(blobs_equal(captured_blob, serialize(round_trip.value())));

    // Mutate: every part's velocities diverge (the ground is handle 0; the
    // eleven parts are handles 1..11 in creation order).
    for (std::uint32_t handle = 1; handle <= 11; ++handle) {
        world.world.set_body_linear_velocity(handle, {2.5f, 1.0f, -1.5f});
        world.world.set_body_angular_velocity(handle, {0.5f, 0.25f, -0.125f});
    }
    const JCRagdollWarmState mutated = capture(world.world, world.ragdoll);
    REQUIRE(!blobs_equal(captured_blob, serialize(mutated)));

    // Restore: succeeds (no step ran between capture and restore, so the
    // joint lambdas are untouched — the fail-closed check passes).
    const JCResult<std::size_t> restored =
        world.world.restore_ragdoll_warm_state(world.ragdoll, captured);
    REQUIRE(restored.has_value());
    REQUIRE(restored.value() == kJCRagdollPartCount);

    // Restore is complete: the post-restore state is bit-identical to the
    // capture (pose, velocities, activation, lambdas).
    const JCRagdollWarmState post_restore = capture(world.world, world.ragdoll);
    REQUIRE(blobs_equal(captured_blob, serialize(post_restore)));

    // Uninterrupted continuation: both worlds step 25 more from the same
    // state and land bit-identically.
    for (int i = 0; i < 25; ++i) {
        REQUIRE(world.world.step());
    }
    const JCRagdollWarmState final_a = capture(world.world, world.ragdoll);
    const JCRagdollWarmState final_r = capture(reference.world, reference.ragdoll);
    REQUIRE(std::memcmp(&final_a, &final_r, sizeof(final_a)) == 0);
    REQUIRE(jc_ragdoll_warm_state_hash(final_a) == jc_ragdoll_warm_state_hash(final_r));
    REQUIRE(blobs_equal(serialize(final_a), serialize(final_r)));
}

TEST_CASE("restore fails closed after stepping past the capture (lambda mismatch)") {
    const JCRagdollDesc desc = make_ragdoll({0.0f, 3.0f, 0.0f}, 2, 4);
    GroundedRagdoll world = make_grounded_ragdoll(desc);
    // 120 steps = 1 s: the ragdoll has landed and is settling — the joints
    // carry real, changing multipliers (in pure free fall they would stay at
    // their initial value: every part accelerates alike and the constraints
    // need no force).
    for (int i = 0; i < 120; ++i)
        REQUIRE(world.world.step());
    const JCRagdollWarmState captured = capture(world.world, world.ragdoll);

    // Step past the capture: the solver runs, the joint lambdas move.
    for (int i = 0; i < 10; ++i)
        REQUIRE(world.world.step());
    const JCRagdollWarmState after_steps = capture(world.world, world.ragdoll);
    bool lambda_moved = false;
    for (std::size_t j = 0; j < kJCRagdollJointCount; ++j) {
        if (std::memcmp(&captured.joints[j], &after_steps.joints[j],
                        sizeof(JCRagdollWarmStateJoint)) != 0) {
            lambda_moved = true;
            break;
        }
    }
    REQUIRE(lambda_moved); // the boundary is real: the lambdas diverged

    // Restore of the older capture FAILS CLOSED with the named reason (the
    // pinned Jolt exposes no lambda setter; applying it would diverge from
    // the uninterrupted world).
    const JCResult<std::size_t> restored =
        world.world.restore_ragdoll_warm_state(world.ragdoll, captured);
    REQUIRE_FALSE(restored.has_value());
    REQUIRE(restored.error().reason.find("ragdoll_warm_state_lambda_mismatch") !=
            std::string::npos);

    // Nothing was applied by the rejected restore (atomic).
    const JCRagdollWarmState after_rejected = capture(world.world, world.ragdoll);
    REQUIRE(blobs_equal(serialize(after_steps), serialize(after_rejected)));
}

// ---------------------------------------------------------------------------
// The warm state carries NO Jolt IDs / SaveState streams: two worlds with
// different process-local body handles produce bit-identical blobs.
// ---------------------------------------------------------------------------

TEST_CASE("warm state carries no Jolt ids: blob is process-local-id free") {
    const JCRagdollDesc desc = make_ragdoll({0.0f, 2.0f, 0.0f}, 3, 7);

    // World X: ground + ragdoll (the ragdoll parts are body handles 1..11).
    GroundedRagdoll world_x = make_grounded_ragdoll(desc);
    // World Y: three dummy bodies FIRST (shifting every later body handle /
    // Jolt BodyID), far from the ragdoll so they never interact with it.
    JCPhysicsWorld world_y;
    for (std::uint32_t i = 0; i < 3; ++i) {
        JCPhysicsBodyDesc dummy;
        dummy.shape = JCPhysicsShapeKind::box;
        dummy.motion = JCPhysicsMotionKind::dynamic;
        dummy.box_half_extents = {0.25f, 0.25f, 0.25f};
        dummy.position = {20.0f + static_cast<float>(i), 1.0f, 20.0f};
        dummy.mass = 2.0f;
        REQUIRE(world_y.add_body(dummy).has_value());
    }
    REQUIRE(world_y.add_body(make_ground()).has_value());
    const JCResult<std::uint32_t> ragdoll_y = world_y.add_ragdoll(desc);
    REQUIRE(ragdoll_y.has_value());

    for (int i = 0; i < 40; ++i) {
        REQUIRE(world_x.world.step());
        REQUIRE(world_y.step());
    }

    // Same ragdoll state (same logical index -> same stable ordinals -> same
    // simulation), different process-local handles: the blobs must be
    // byte-identical. A leaked BodyID/handle would break this.
    const JCRagdollWarmState state_x = capture(world_x.world, world_x.ragdoll);
    const JCRagdollWarmState state_y = capture(world_y, ragdoll_y.value());
    REQUIRE(blobs_equal(serialize(state_x), serialize(state_y)));
    REQUIRE(jc_ragdoll_warm_state_hash(state_x) == jc_ragdoll_warm_state_hash(state_y));

    // The blob is exactly the versioned layout size (no hidden extra stream:
    // never a Jolt SaveState stream).
    const std::vector<std::uint8_t> blob = serialize(state_x);
    REQUIRE(blob.size() == kJCRagdollWarmStateBlobBytes);
    // The blob is self-describing: magic + version + hash present.
    REQUIRE(jc_ragdoll_warm_state_deserialize(blob).has_value());
    // Two captures from the same world are identical (determinism).
    REQUIRE(blobs_equal(blob, serialize(capture(world_x.world, world_x.ragdoll))));
}

TEST_CASE("warm state blob validation rejects corruption with named reasons") {
    const JCRagdollDesc desc = make_ragdoll({0.0f, 2.0f, 0.0f}, 1, 1);
    GroundedRagdoll world = make_grounded_ragdoll(desc);
    for (int i = 0; i < 10; ++i)
        REQUIRE(world.world.step());
    const std::vector<std::uint8_t> blob = serialize(capture(world.world, world.ragdoll));

    auto expect_rejection = [](std::vector<std::uint8_t> corrupted, const std::string &reason) {
        const JCResult<JCRagdollWarmState> result = jc_ragdoll_warm_state_deserialize(corrupted);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason == reason);
    };

    // Baseline: the intact blob deserializes.
    REQUIRE(jc_ragdoll_warm_state_deserialize(blob).has_value());

    // Bad magic.
    std::vector<std::uint8_t> corrupted = blob;
    corrupted[0] ^= 0xFFu;
    expect_rejection(corrupted, "ragdoll warm state: bad magic");

    // Unknown format version.
    corrupted = blob;
    corrupted[4] ^= 0x01u;
    expect_rejection(corrupted, "ragdoll warm state: unknown format version");

    // Reserved field nonzero.
    corrupted = blob;
    corrupted[6] = 0x01u;
    expect_rejection(corrupted, "ragdoll warm state: reserved field nonzero");

    // Payload size mismatch.
    corrupted = blob;
    corrupted[8] ^= 0x01u;
    expect_rejection(corrupted, "ragdoll warm state: payload size mismatch");

    // Truncated data (one byte short).
    corrupted.assign(blob.begin(), blob.end() - 1);
    expect_rejection(corrupted, "ragdoll warm state: truncated data");

    // Trailing bytes (one byte over).
    corrupted = blob;
    corrupted.push_back(0x00u);
    expect_rejection(corrupted, "ragdoll warm state: trailing bytes");

    // Hash mismatch (one payload byte flipped).
    corrupted = blob;
    corrupted[kJCRagdollWarmStateHeaderBytes + 5] ^= 0x01u;
    expect_rejection(corrupted, "ragdoll warm state: hash mismatch");
}

// ---------------------------------------------------------------------------
// The warm state rides the existing save/checkpoint record path (versioned
// data, cross-process stable — never Jolt SaveState streams).
// ---------------------------------------------------------------------------

TEST_CASE("warm state rides the save/checkpoint record path") {
    // Kind plumbing: appended kind, name round trip, schema v1, fixed payload
    // size = the blob layout size.
    REQUIRE(std::string(jc_record_kind_name(JCRecordKind::ragdoll_warm_state)) ==
            "ragdoll_warm_state");
    REQUIRE(jc_record_kind_from_name("ragdoll_warm_state") == JCRecordKind::ragdoll_warm_state);
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::ragdoll_warm_state) == 1);
    REQUIRE(jc_record_payload_size(JCRecordKind::ragdoll_warm_state, 1) ==
            static_cast<std::uint16_t>(kJCRagdollWarmStateBlobBytes));

    // Capture (world A at step 15) -> record -> serialize -> deserialize ->
    // extract -> deserialize the blob -> restore into world B (same scene,
    // stepped 15) -> both step 25 more -> bit-identical finals. The reference
    // world R just steps 15 + 25.
    const JCRagdollDesc desc = make_ragdoll({0.0f, 3.0f, 0.0f}, 5, 5);
    GroundedRagdoll reference = make_grounded_ragdoll(desc);
    for (int i = 0; i < 15; ++i)
        REQUIRE(reference.world.step());
    for (int i = 0; i < 25; ++i)
        REQUIRE(reference.world.step());

    GroundedRagdoll world_a = make_grounded_ragdoll(desc);
    for (int i = 0; i < 15; ++i)
        REQUIRE(world_a.world.step());
    const std::vector<std::uint8_t> blob = serialize(capture(world_a.world, world_a.ragdoll));

    // The record set: a mission cursor (an earlier kind, unchanged) + the
    // ragdoll warm-state record (stable_id = the logical index).
    JCStateRecordSet records;
    JCStateRecord cursor;
    cursor.kind = JCRecordKind::mission_cursor;
    cursor.stable_id = 1;
    cursor.payload = JCMissionCursorRecord{7, 42};
    records.push_back(cursor);
    JCStateRecord warm;
    warm.kind = JCRecordKind::ragdoll_warm_state;
    warm.stable_id = 5;
    JCRagdollWarmStateRecord warm_payload;
    std::memcpy(warm_payload.bytes.data(), blob.data(), blob.size());
    warm.payload = warm_payload;
    records.push_back(warm);

    const JCResult<std::vector<std::uint8_t>> saved = jc_serialize_state_records(records);
    REQUIRE(saved.has_value());
    const JCResult<JCStateRecordSet> loaded = jc_deserialize_state_records(saved.value());
    REQUIRE(loaded.has_value());
    REQUIRE(loaded.value().size() == 2);
    REQUIRE(loaded.value()[1].kind == JCRecordKind::ragdoll_warm_state);
    REQUIRE(loaded.value()[1].stable_id == 5);
    const JCRagdollWarmStateRecord *loaded_payload =
        std::get_if<JCRagdollWarmStateRecord>(&loaded.value()[1].payload);
    REQUIRE(loaded_payload != nullptr);
    const JCResult<JCRagdollWarmState> restored_state = jc_ragdoll_warm_state_deserialize(
        std::span<const std::uint8_t>(loaded_payload->bytes.data(), loaded_payload->bytes.size()));
    REQUIRE(restored_state.has_value());
    REQUIRE(restored_state.value().logical_index == 5);

    // Restore into world B and continue: bit-identical to the reference.
    GroundedRagdoll world_b = make_grounded_ragdoll(desc);
    for (int i = 0; i < 15; ++i)
        REQUIRE(world_b.world.step());
    const JCResult<std::size_t> restored =
        world_b.world.restore_ragdoll_warm_state(world_b.ragdoll, restored_state.value());
    REQUIRE(restored.has_value());
    for (int i = 0; i < 25; ++i)
        REQUIRE(world_b.world.step());
    REQUIRE(blobs_equal(serialize(capture(world_b.world, world_b.ragdoll)),
                        serialize(capture(reference.world, reference.ragdoll))));

    // The checkpoint service services a request carrying the record set
    // end to end (the existing path, kind-agnostic): submit -> service ->
    // restore through the DEFAULT-OFF gate -> extract the warm state.
    JCCheckpointService service;
    const JCResult<std::size_t> submitted =
        service.submit(JCCheckpointRequest{11, 15, JCCheckpointRequestKind::immediate});
    REQUIRE(submitted.has_value());
    const JCResult<std::vector<JCServicedCheckpoint>> serviced = service.service_due(15, records);
    REQUIRE(serviced.has_value());
    REQUIRE(serviced.value().size() == 1);
    REQUIRE(serviced.value()[0].sequence == 1);
    JCStateRecordSet restored_records;
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    const JCResult<std::size_t> applied = jc_apply_state_restore(
        restored_records, std::span<const std::uint8_t>(serviced.value()[0].blob), gate);
    REQUIRE(applied.has_value());
    REQUIRE(applied.value() == 2);
    const JCRagdollWarmStateRecord *restored_warm =
        std::get_if<JCRagdollWarmStateRecord>(&restored_records[1].payload);
    REQUIRE(restored_warm != nullptr);
    REQUIRE(
        jc_ragdoll_warm_state_deserialize(
            std::span<const std::uint8_t>(restored_warm->bytes.data(), restored_warm->bytes.size()))
            .has_value());
    // The default-OFF gate still refuses (the warm state rides the same
    // explicit-restore contract as every other record).
    JCStateRecordSet refused_target;
    REQUIRE_FALSE(jc_apply_state_restore(refused_target,
                                         std::span<const std::uint8_t>(serviced.value()[0].blob),
                                         JCStateRestoreGate{})
                      .has_value());
}

// ---------------------------------------------------------------------------
// Contract rejections (invalid_argument / out_of_range, named reasons).
// ---------------------------------------------------------------------------

TEST_CASE("invalid ragdoll descriptions are rejected") {
    JCPhysicsWorld world;
    REQUIRE(world.add_body(make_ground()).has_value());

    // Non-finite root position.
    JCRagdollDesc bad = make_ragdoll({0.0f, 2.0f, 0.0f}, 0, 1);
    bad.root_position[1] = std::numeric_limits<float>::quiet_NaN();
    REQUIRE_FALSE(world.add_ragdoll(bad).has_value());

    // Zero-length root rotation.
    bad = make_ragdoll({0.0f, 2.0f, 0.0f}, 0, 1);
    bad.root_rotation = {0.0f, 0.0f, 0.0f, 0.0f};
    REQUIRE_FALSE(world.add_ragdoll(bad).has_value());

    // Logical index beyond the section 7.9 bound.
    bad = make_ragdoll({0.0f, 2.0f, 0.0f}, kJCStableRagdollLogicalMax, 1);
    REQUIRE_FALSE(world.add_ragdoll(bad).has_value());

    // Jolt's cInvalidGroup as the collision group id (the filter must apply).
    bad = make_ragdoll({0.0f, 2.0f, 0.0f}, 0, kJCRagdollNoCollisionGroup);
    REQUIRE_FALSE(world.add_ragdoll(bad).has_value());

    // A duplicate collision group id within the world.
    REQUIRE(world.add_ragdoll(make_ragdoll({0.0f, 2.0f, 0.0f}, 0, 9)).has_value());
    REQUIRE_FALSE(world.add_ragdoll(make_ragdoll({3.0f, 2.0f, 0.0f}, 1, 9)).has_value());
    REQUIRE(world.ragdoll_count() == 1); // the rejected call created nothing

    // Out-of-range capture/restore handles.
    REQUIRE_FALSE(world.capture_ragdoll_warm_state(1).has_value());
    JCRagdollWarmState state;
    state.logical_index = 0;
    REQUIRE_FALSE(world.restore_ragdoll_warm_state(1, state).has_value());

    // A warm state from another ragdoll (logical index mismatch).
    state.logical_index = 77;
    const JCResult<std::size_t> mismatched = world.restore_ragdoll_warm_state(0, state);
    REQUIRE_FALSE(mismatched.has_value());
    REQUIRE(mismatched.error().reason.find("logical index mismatch") != std::string::npos);

    // A non-finite applied field.
    state = capture(world, 0);
    state.parts[3].linear_velocity[0] = std::numeric_limits<float>::infinity();
    REQUIRE_FALSE(world.restore_ragdoll_warm_state(0, state).has_value());

    // Out-of-range active flag.
    state = capture(world, 0);
    state.parts[3].active = 2;
    REQUIRE_FALSE(world.restore_ragdoll_warm_state(0, state).has_value());
}

TEST_CASE("ragdoll body pool is bounded before any part is created") {
    // kJCPhysicsWorldMaxBodies = 1024: ground + 93 ragdolls = 1024 bodies;
    // the 94th is rejected BEFORE any of its parts is created (the world has
    // no removal API, so a rejected call must leave the pool untouched).
    JCPhysicsWorld world;
    REQUIRE(world.add_body(make_ground()).has_value());
    for (std::uint32_t logical = 0; logical < 93; ++logical) {
        const JCResult<std::uint32_t> added =
            world.add_ragdoll(make_ragdoll({0.0f, 2.0f, 0.0f}, logical, logical + 1));
        REQUIRE(added.has_value());
    }
    REQUIRE(world.body_count() == 1024);
    REQUIRE(world.ragdoll_count() == 93);
    const JCResult<std::uint32_t> overflow =
        world.add_ragdoll(make_ragdoll({0.0f, 2.0f, 0.0f}, 93, 94));
    REQUIRE_FALSE(overflow.has_value());
    REQUIRE(overflow.error().reason.find("body pool is full") != std::string::npos);
    REQUIRE(world.body_count() == 1024); // nothing created by the rejected call
    REQUIRE(world.ragdoll_count() == 93);
}

// ---------------------------------------------------------------------------
// W6.6 ragdoll death runtime wiring (docs/playability-plan.md W6.6)
// ---------------------------------------------------------------------------

namespace {

JcRagdollDeathSpawn death_spawn() {
    JcRagdollDeathSpawn spawn;
    spawn.feet = {1.0f, 2.0f, 3.0f};
    spawn.yaw = 0.7f;
    spawn.velocity = {0.5f, 0.0f, -0.25f};
    spawn.impulse = {0.0f, 0.0f, 2.0f};
    spawn.scale = 1.0f;
    spawn.seed = 0x1234567890abcdefull;
    return spawn;
}

float part_half_height(std::size_t part) {
    const JCRagdollPartModel &model = jc_ragdoll_part_model(part);
    switch (model.shape) {
    case JCRagdollShapeKind::box:
        return model.half_extents[1];
    case JCRagdollShapeKind::sphere:
        return model.radius;
    case JCRagdollShapeKind::capsule:
        return model.capsule_half_height + model.radius;
    }
    return 0.0f;
}

} // namespace

TEST_CASE("ragdoll death initializes the 11-part model from a death", "[ragdoll][death]") {
    const JcRagdollDeathSpawn spawn = death_spawn();
    const JcRagdollInstance instance = jc_ragdoll_death_init(7, 7, spawn);
    CHECK(instance.logical_index == 7);
    CHECK(instance.spawn_index == 7);
    CHECK(instance.active);
    CHECK(instance.ticks == 0);
    // The pelvis starts at the rest height above the feet.
    CHECK(instance.parts[0].position[0] == Catch::Approx(spawn.feet[0]).margin(0.5f));
    CHECK(instance.parts[0].position[1] ==
          Catch::Approx(spawn.feet[1] + kJcRagdollPelvisHeight).margin(0.01f));
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        CHECK(instance.parts[part].active);
        for (const float value : instance.parts[part].position) {
            CHECK(std::isfinite(value));
        }
        for (const float value : instance.parts[part].rotation) {
            CHECK(std::isfinite(value));
        }
    }
    // A non-finite spawn never produces NaN state.
    JcRagdollDeathSpawn bad = spawn;
    bad.feet = {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
    bad.yaw = std::numeric_limits<float>::infinity();
    const JcRagdollInstance fallback = jc_ragdoll_death_init(8, 8, bad);
    for (const JcRagdollPartState &part : fallback.parts) {
        for (const float value : part.position) {
            CHECK(std::isfinite(value));
        }
    }
}

TEST_CASE("dithered death: the ragdoll pose hash is deterministic across two runs",
          "[ragdoll][death]") {
    const JcRagdollDeathSpawn spawn = death_spawn();
    JcRagdollInstance first = jc_ragdoll_death_init(9, 9, spawn);
    JcRagdollInstance second = jc_ragdoll_death_init(9, 9, spawn);
    for (int tick = 0; tick < 120; ++tick) {
        jc_ragdoll_death_step(first, nullptr, TerrainSourceSlot::Physics);
        jc_ragdoll_death_step(second, nullptr, TerrainSourceSlot::Physics);
    }
    CHECK(jc_ragdoll_pose_hash(first) == jc_ragdoll_pose_hash(second));
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        CHECK(first.parts[part].position == second.parts[part].position);
        CHECK(first.parts[part].rotation == second.parts[part].rotation);
        CHECK(first.parts[part].linear_velocity == second.parts[part].linear_velocity);
        CHECK(first.parts[part].angular_velocity == second.parts[part].angular_velocity);
    }
    // A different death seed gives a different pose (the spread stream is
    // live, not ignored).
    JcRagdollDeathSpawn other = spawn;
    other.seed += 1;
    JcRagdollInstance third = jc_ragdoll_death_init(9, 9, other);
    for (int tick = 0; tick < 120; ++tick) {
        jc_ragdoll_death_step(third, nullptr, TerrainSourceSlot::Physics);
    }
    CHECK(jc_ragdoll_pose_hash(third) != jc_ragdoll_pose_hash(first));
}

TEST_CASE("ragdoll death warm state checkpoint round-trips cross-process", "[ragdoll][death]") {
    const JcRagdollDeathSpawn spawn = death_spawn();
    JcRagdollInstance uninterrupted = jc_ragdoll_death_init(5, 5, spawn);
    for (int tick = 0; tick < 60; ++tick) {
        jc_ragdoll_death_step(uninterrupted, nullptr, TerrainSourceSlot::Physics);
    }
    const JCRagdollWarmState captured = jc_ragdoll_death_capture(uninterrupted);
    CHECK(captured.logical_index == 5);
    CHECK(captured.previous_dt ==
          Catch::Approx(static_cast<float>(kJCCapsuleFixedDt)).margin(1e-7f));
    CHECK(captured.parts[0].active == 1);
    for (const JCRagdollWarmStatePart &part : captured.parts) {
        CHECK(std::isfinite(part.position[0]));
        CHECK(std::isfinite(part.rotation[3]));
    }

    // The blob is process-independent: two independent instances with the
    // same logical index and input produce identical bytes.
    JcRagdollInstance twin = jc_ragdoll_death_init(5, 5, spawn);
    for (int tick = 0; tick < 60; ++tick) {
        jc_ragdoll_death_step(twin, nullptr, TerrainSourceSlot::Physics);
    }
    const JCRagdollWarmState twin_captured = jc_ragdoll_death_capture(twin);
    auto blob = jc_ragdoll_warm_state_serialize(captured);
    auto twin_blob = jc_ragdoll_warm_state_serialize(twin_captured);
    REQUIRE(blob.has_value());
    REQUIRE(twin_blob.has_value());
    CHECK(blob.value() == twin_blob.value());
    CHECK(jc_ragdoll_warm_state_hash(captured) == jc_ragdoll_warm_state_hash(twin_captured));

    // Deserialize the blob (the checkpoint path) and restore into a fresh
    // instance: continuing both runs matches.
    auto decoded = jc_ragdoll_warm_state_deserialize(blob.value());
    REQUIRE(decoded.has_value());
    JcRagdollInstance restored = jc_ragdoll_death_init(5, 5, spawn);
    REQUIRE(jc_ragdoll_death_restore(restored, decoded.value()));
    CHECK(jc_ragdoll_pose_hash(restored) == jc_ragdoll_pose_hash(uninterrupted));
    for (int tick = 0; tick < 60; ++tick) {
        jc_ragdoll_death_step(uninterrupted, nullptr, TerrainSourceSlot::Physics);
        jc_ragdoll_death_step(restored, nullptr, TerrainSourceSlot::Physics);
    }
    CHECK(jc_ragdoll_pose_hash(restored) == jc_ragdoll_pose_hash(uninterrupted));

    // Restore fails closed on a foreign logical index or non-finite data.
    JCRagdollWarmState foreign = captured;
    foreign.logical_index = 6;
    CHECK_FALSE(jc_ragdoll_death_restore(restored, foreign));
    foreign = captured;
    foreign.parts[2].position[1] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(jc_ragdoll_death_restore(restored, foreign));
}

TEST_CASE("ragdoll death warm state rides the save record path", "[ragdoll][death]") {
    const JcRagdollDeathSpawn spawn = death_spawn();
    JcRagdollInstance instance = jc_ragdoll_death_init(3, 3, spawn);
    for (int tick = 0; tick < 30; ++tick) {
        jc_ragdoll_death_step(instance, nullptr, TerrainSourceSlot::Physics);
    }
    auto blob = jc_ragdoll_warm_state_serialize(jc_ragdoll_death_capture(instance));
    REQUIRE(blob.has_value());
    REQUIRE(blob.value().size() == kJCRagdollWarmStateBlobBytes);

    JCStateRecord record;
    record.kind = JCRecordKind::ragdoll_warm_state;
    record.stable_id = 3;
    JCRagdollWarmStateRecord payload;
    std::copy(blob.value().begin(), blob.value().end(), payload.bytes.begin());
    record.payload = payload;
    JCStateRecordSet records;
    records.push_back(record);
    auto bytes = jc_serialize_state_records(records);
    REQUIRE(bytes.has_value());
    auto decoded = jc_deserialize_state_records(bytes.value());
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == 1);
    const auto *stored = std::get_if<JCRagdollWarmStateRecord>(&decoded.value()[0].payload);
    REQUIRE(stored != nullptr);
    auto warm = jc_ragdoll_warm_state_deserialize(
        std::span<const std::uint8_t>(stored->bytes.data(), stored->bytes.size()));
    REQUIRE(warm.has_value());
    JcRagdollInstance restored = jc_ragdoll_death_init(3, 3, spawn);
    REQUIRE(jc_ragdoll_death_restore(restored, warm.value()));
    CHECK(jc_ragdoll_pose_hash(restored) == jc_ragdoll_pose_hash(instance));
}

TEST_CASE("ragdoll death rests on the ground plane", "[ragdoll][death]") {
    TerrainHeightfield field;
    field.samples.assign(kTerrainGridSampleCount, 0.0f);
    JcRagdollInstance instance = jc_ragdoll_death_init(2, 2, death_spawn());
    for (int tick = 0; tick < 300; ++tick) {
        jc_ragdoll_death_step(instance, &field, TerrainSourceSlot::Physics);
    }
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        CHECK(instance.parts[part].position[1] >= part_half_height(part) - 1e-3f);
        CHECK(std::isfinite(instance.parts[part].position[1]));
    }
}

TEST_CASE("ragdoll layout maps a skinned character skeleton when available", "[ragdoll][death]") {
    Skeleton skeleton;
    const auto bone = [](std::string name, std::int32_t parent, float x, float y, float z) {
        SkeletonBone out;
        out.name = std::move(name);
        out.parent = parent;
        out.bind_translation = {x, y, z};
        return out;
    };
    skeleton.bones.push_back(bone("root", -1, 0.0f, 0.0f, 0.0f));
    skeleton.bones.push_back(bone("pelvis", 0, 0.0f, 0.9f, 0.0f));
    skeleton.bones.push_back(bone("spine_01", 1, 0.0f, 0.3f, 0.0f));
    skeleton.bones.push_back(bone("head", 2, 0.0f, 0.6f, 0.0f));
    skeleton.bones.push_back(bone("upper_arm_l", 2, -0.25f, 0.1f, 0.0f));
    skeleton.bones.push_back(bone("lower_arm_l", 4, -0.1f, -0.3f, 0.0f));
    skeleton.bones.push_back(bone("upper_leg_l", 1, -0.1f, -0.4f, 0.0f));
    skeleton.bones.push_back(bone("lower_leg_l", 6, 0.0f, -0.4f, 0.0f));
    std::array<std::array<float, 3>, kJCRagdollPartCount> offsets{};
    float scale = 0.0f;
    REQUIRE(jc_ragdoll_layout_from_skeleton(skeleton, offsets, scale));
    CHECK(scale > 0.5f);
    CHECK(scale <= 2.0f);
    // The pelvis is the origin of the mapped layout.
    CHECK(offsets[0][0] == Catch::Approx(0.0f).margin(1e-5f));
    CHECK(offsets[0][1] == Catch::Approx(0.0f).margin(1e-5f));
    // The head maps above the pelvis (the accumulated bind translation).
    CHECK(offsets[2][1] > 0.5f);
    // The left arm maps to the left side.
    CHECK(offsets[3][0] < 0.0f);
    // A two-bone skeleton is unusable: the model table stays.
    Skeleton tiny;
    tiny.bones.push_back(bone("root", -1, 0.0f, 0.0f, 0.0f));
    tiny.bones.push_back(bone("pelvis", 0, 0.0f, 1.0f, 0.0f));
    CHECK_FALSE(jc_ragdoll_layout_from_skeleton(tiny, offsets, scale));
}
