#pragma once

#include "core/jc_error.hpp"

#include <cstdint>

namespace just_godot {

// ---------------------------------------------------------------------------
// Step 4 (docs/next-steps.md): stable body ordering — the pure ordinal layer
// of docs/implementation-plan.md section 7.3 and docs/decoding-reference.md
// section 7.9 ("Stable solver ordering"). The pinned Jolt patch already
// consumes a stamped stable ordinal per body (BodyCreationSettings::
// mStableOrdinal, stamped by JCPhysicsWorld::add_body); this module is the
// caller-facing policy that DECIDES those ordinals, plus the pure ordering
// primitives (effective ordinal, pair orientation, captured-pair keys) the
// patch reproduces inside Jolt.
//
// Provenance: the stable ranges and the effective-ordinal rule are decoded
// (docs/decoding-reference.md section 7.9, measured on the jcause-rework
// patch); the class names and the allocator below are the native substrate
// arrangement of plan section 7.3. Nothing here touches Jolt, Godot, the
// clock or any container iteration order: every function is a pure function
// of its arguments, so the same scene always produces the same ordinals no
// matter which order bodies are created in (permutation stability).
//
// Ordinal ranges (docs/decoding-reference.md section 7.9):
//
//   terrain            0x100000              (single slot)
//   statics            0x110000 + index
//   player             0x120000              (single slot)
//   agent capsules     0x130000 + index
//   vehicle chassis    0x140000              (single slot)
//   dynamic props      0x150000 + index
//   ragdoll part       0x200000 + logical*64 + part
//   vehicle constraint 0x300000              (single slot)
//   hinge              0x310000 + index
//   ragdoll joint      0x400000 + logical*64 + joint
//
// The ragdoll logical index is bounded by 0x8000 (section 7.9). Note the
// decoded part range can reach into the constraint ranges when the logical
// index grows large; the ordering primitives below fall back to the body id
// on equal effective ordinals, so ordering stays total even then. The
// "<0xB0000 dynamic slots" bound of section 7.9 is the native slot-ARRAY
// index bound (the jcause-rework slot allocator), not an ordinal bound:
// every decoded ordinal range above starts at 0x100000, so it is not
// enforced here (labelled, not invented).
//
// Effective ordinal (section 7.9, the patched Jolt's rule):
//
//   stamped ? mStableOrdinal : 0x80000000 | BodyID.GetIndexAndSequenceNumber()
//
// Contact sort keys hash the two effective ordinals (lo/hi split) in
// canonical order, constraint priority ties and CCD cast ties use the
// effective ordinal, and pair orientation orders by (effective ordinal,
// BodyID). JCStableBodyKey/JCStablePairKey model exactly those three
// decisions as pure values so the policy is unit-testable without Jolt.
//
// Post-restore creation (plan section 7.3: "body creation after restore
// appends logical slots; it cannot renumber existing items"): the pure
// jc_stable_ordinal(cls, index) never renumbers anything by construction.
// JCStableOrdinalAllocator models the runtime side: it hands out
// base+counter per class and can be seeded from a restored scene's highest
// ordinal, so bodies created after a restore append past the restored slots
// instead of reusing or renumbering them.
//
// No serialization happens here; ordinals are u32 values. No hidden globals:
// the allocator holds its counters by value.
// ---------------------------------------------------------------------------

// The ordered body classes of section 7.9. `static_` keeps the trailing
// underscore (C++ keyword), matching JCPhysicsMotionKind::static_.
enum class JCPhysicsBodyClass : std::uint8_t {
    terrain,            // the terrain heightfield body (single slot)
    static_,            // static level geometry (indexed)
    player,             // the player capsule/chassis (single slot)
    agent,              // agent capsules (indexed)
    vehicle,            // vehicle chassis (single slot)
    prop,               // dynamic props (indexed, authored instance index)
    ragdoll_part,       // ragdoll part (logical ragdoll * 64 + part)
    vehicle_constraint, // the vehicle constraint (single slot)
    hinge,              // limited hinges (indexed)
    ragdoll_joint,      // ragdoll joint (logical ragdoll * 64 + joint)
};

// Number of classes (array size for per-class state).
inline constexpr std::uint32_t kJCStableNumBodyClasses = 10;

// Base ordinals per class (docs/decoding-reference.md section 7.9).
inline constexpr std::uint32_t kJCStableOrdinalTerrainBase = 0x100000;
inline constexpr std::uint32_t kJCStableOrdinalStaticBase = 0x110000;
inline constexpr std::uint32_t kJCStableOrdinalPlayerBase = 0x120000;
inline constexpr std::uint32_t kJCStableOrdinalAgentBase = 0x130000;
inline constexpr std::uint32_t kJCStableOrdinalVehicleBase = 0x140000;
inline constexpr std::uint32_t kJCStableOrdinalPropBase = 0x150000;
inline constexpr std::uint32_t kJCStableOrdinalRagdollPartBase = 0x200000;
inline constexpr std::uint32_t kJCStableOrdinalVehicleConstraintBase = 0x300000;
inline constexpr std::uint32_t kJCStableOrdinalHingeBase = 0x310000;
inline constexpr std::uint32_t kJCStableOrdinalRagdollJointBase = 0x400000;

// Indexed-class range size: every indexed class (statics, agents, props,
// hinges) must stay strictly below the next base, so the index is bounded
// by 0x10000 slots per class.
inline constexpr std::uint32_t kJCStableOrdinalRangeSize = 0x10000;

// Ragdoll sub-element count per logical ragdoll (part/joint lane width).
inline constexpr std::uint32_t kJCStableRagdollSubPerLogical = 64;

// Ragdoll logical index bound (section 7.9: "ragdoll logical index
// <0x8000").
inline constexpr std::uint32_t kJCStableRagdollLogicalMax = 0x8000;

// The unstamped fallback base: 0x80000000 | BodyID index/sequence (section
// 7.9). Stamped ordinals are always < 0x80000000, so a stamped body always
// orders before an unstamped one.
inline constexpr std::uint32_t kJCStableOrdinalUnstampedBase = 0x80000000u;

// Base ordinal of one class (0 for an unknown class value).
[[nodiscard]] inline constexpr std::uint32_t
jc_stable_class_base(JCPhysicsBodyClass body_class) noexcept {
    switch (body_class) {
    case JCPhysicsBodyClass::terrain:
        return kJCStableOrdinalTerrainBase;
    case JCPhysicsBodyClass::static_:
        return kJCStableOrdinalStaticBase;
    case JCPhysicsBodyClass::player:
        return kJCStableOrdinalPlayerBase;
    case JCPhysicsBodyClass::agent:
        return kJCStableOrdinalAgentBase;
    case JCPhysicsBodyClass::vehicle:
        return kJCStableOrdinalVehicleBase;
    case JCPhysicsBodyClass::prop:
        return kJCStableOrdinalPropBase;
    case JCPhysicsBodyClass::ragdoll_part:
        return kJCStableOrdinalRagdollPartBase;
    case JCPhysicsBodyClass::vehicle_constraint:
        return kJCStableOrdinalVehicleConstraintBase;
    case JCPhysicsBodyClass::hinge:
        return kJCStableOrdinalHingeBase;
    case JCPhysicsBodyClass::ragdoll_joint:
        return kJCStableOrdinalRagdollJointBase;
    }
    return 0;
}

// True when the class is a single-slot class (terrain, player, vehicle,
// vehicle constraint): index must be 0.
[[nodiscard]] inline constexpr bool
jc_stable_class_single_slot(JCPhysicsBodyClass body_class) noexcept {
    switch (body_class) {
    case JCPhysicsBodyClass::terrain:
    case JCPhysicsBodyClass::player:
    case JCPhysicsBodyClass::vehicle:
    case JCPhysicsBodyClass::vehicle_constraint:
        return true;
    case JCPhysicsBodyClass::static_:
    case JCPhysicsBodyClass::agent:
    case JCPhysicsBodyClass::prop:
    case JCPhysicsBodyClass::ragdoll_part:
    case JCPhysicsBodyClass::hinge:
    case JCPhysicsBodyClass::ragdoll_joint:
        return false;
    }
    return false;
}

// Resolves one stable ordinal (docs/decoding-reference.md section 7.9).
//
// Inputs: `body_class` selects the range; `index` is the class-specific slot
// index — for the indexed classes (statics, agents, props, hinges) the
// 0..kJCStableOrdinalRangeSize-1 slot index, for the ragdoll classes the
// encoded logical*64 + sub index (logical < kJCStableRagdollLogicalMax,
// sub < kJCStableRagdollSubPerLogical), and 0 for the single-slot classes.
// Outputs: the ordinal base + index, or an error. Pure and deterministic:
// the same inputs always give the same ordinal, in any creation order.
// Errors (invalid_argument): an out-of-range class value. (out_of_range):
// a non-zero index on a single-slot class, an index >= the class range, or
// a ragdoll logical index >= kJCStableRagdollLogicalMax.
[[nodiscard]] JCResult<std::uint32_t> jc_stable_ordinal(JCPhysicsBodyClass body_class,
                                                        std::uint32_t index) noexcept;

// One body identity for the ordering primitives: the stamped stable ordinal
// (0 = unstamped, the section 7.9 fallback applies) and the Jolt body id
// (index + sequence number packed, used only as the tie-break).
struct JCStableBodyKey {
    std::uint32_t stable_ordinal = 0;
    std::uint32_t body_id = 0;
};

// The effective ordinal of one body (section 7.9):
// stamped ? stable_ordinal : kJCStableOrdinalUnstampedBase | body_id.
// Pure; the patched Jolt computes the same value inside its sort keys.
[[nodiscard]] inline std::uint32_t
jc_stable_effective_ordinal(const JCStableBodyKey &body) noexcept {
    return body.stable_ordinal != 0 ? body.stable_ordinal
                                    : (kJCStableOrdinalUnstampedBase | body.body_id);
}

// Pair orientation order (section 7.9: pair orientation uses
// (effective ordinal, BodyID)): total order on body keys. Stamped bodies
// order before unstamped ones (stamped ordinals are < 0x80000000); equal
// effective ordinals fall back to the body id, so the order is total even
// when two bodies share an ordinal.
[[nodiscard]] bool jc_stable_pair_less(const JCStableBodyKey &a, const JCStableBodyKey &b) noexcept;

// The captured-pair key of section 7.9 ("captured contact/CCD pairs sort by
// unordered stable pair and sub-shape ids"): the two effective ordinals
// normalized low/high, and — only when the two effective ordinals are
// equal — the two body ids normalized the same way, with the sub-shape ids
// attached in the same normalized order. Pure value; comparison below.
struct JCStablePairKey {
    std::uint32_t lo_effective = 0;
    std::uint32_t hi_effective = 0;
    std::uint32_t lo_sub = 0;
    std::uint32_t hi_sub = 0;
};

// Builds the captured-pair key for the unordered pair (a, sub_a) /
// (b, sub_b). Deterministic and order-independent: swapping a and b yields
// the identical key.
[[nodiscard]] JCStablePairKey jc_stable_pair_key(const JCStableBodyKey &a, std::uint32_t sub_a,
                                                 const JCStableBodyKey &b,
                                                 std::uint32_t sub_b) noexcept;

// Total order on captured-pair keys: lexicographic over (lo_effective,
// hi_effective, lo_sub, hi_sub). Used to sort captured contact/CCD pairs
// into the canonical order the patch restores.
[[nodiscard]] bool jc_stable_pair_key_less(const JCStablePairKey &a,
                                           const JCStablePairKey &b) noexcept;

// Per-class ordinal allocator for the creation path and post-restore
// appends (plan section 7.3). Counters start at each class base; allocate()
// hands out base + counter and advances the counter, so the same allocation
// sequence always yields the same ordinals. seed() moves one class counter
// past a restored scene's highest ordinal, which is how bodies created
// after a restore append logical slots WITHOUT renumbering existing ones
// (the pure jc_stable_ordinal above never renumbers by construction; the
// allocator is the runtime counterpart). Value type: no globals, no
// allocation, move-only semantics are trivial.
class JCStableOrdinalAllocator {
public:
    // Constructs an allocator with every class counter at its base.
    JCStableOrdinalAllocator() noexcept;

    // Hands out the next ordinal of `body_class` and advances its counter.
    // Errors (invalid_argument): an out-of-range class value.
    // (out_of_range): the class range is exhausted (the counter reached the
    // class bound: kJCStableOrdinalRangeSize for indexed classes, 1 for
    // single-slot classes, kJCStableRagdollLogicalMax*64 for ragdoll
    // classes).
    [[nodiscard]] JCResult<std::uint32_t> allocate(JCPhysicsBodyClass body_class) noexcept;

    // Seeds `body_class` from a restored scene: the next allocate() returns
    // highest_restored_ordinal + 1 (appending a new logical slot), and every
    // ordinal <= highest_restored_ordinal stays assigned to its restored
    // body (nothing is renumbered). The seed must lie inside the class
    // range; a bad seed is ignored (the counter is untouched) and
    // seeded() reports false — callers that need the failure path check it.
    // For the ragdoll classes the seeded ordinal must also respect the
    // logical bound (the next slot must stay < base + logical_max*64).
    bool seed(JCPhysicsBodyClass body_class, std::uint32_t highest_restored_ordinal) noexcept;

    // True when seed() accepted the last seed for `body_class` since
    // construction (diagnostic; no side effects).
    [[nodiscard]] bool seeded(JCPhysicsBodyClass body_class) const noexcept;

    // Peeks the ordinal the next allocate() would return for
    // `body_class` without advancing (0 for an invalid class). Does not
    // fail on an exhausted range: the caller checks allocate() for that.
    [[nodiscard]] std::uint32_t next_ordinal(JCPhysicsBodyClass body_class) const noexcept;

private:
    // Next ordinal per class (initialized to the class base).
    std::uint32_t next_[kJCStableNumBodyClasses] = {};
    // Per-class seed bookkeeping (diagnostic only).
    bool seeded_[kJCStableNumBodyClasses] = {};
};

} // namespace just_godot
