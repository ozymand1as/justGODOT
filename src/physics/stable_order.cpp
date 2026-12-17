// Step 4 (docs/next-steps.md): stable body ordering — the pure ordinal
// policy of docs/implementation-plan.md section 7.3 and
// docs/decoding-reference.md section 7.9. See src/physics/stable_order.hpp
// for the full contract, the decoded ranges and the provenance labels.
//
// Pure logic: no Jolt, no Godot, no clock, no container iteration order.
// Every function is deterministic in its arguments alone.

#include "physics/stable_order.hpp"

#include <utility>

namespace just_godot {
namespace {

// True when the class value is one of the ten declared enumerators.
bool class_valid(JCPhysicsBodyClass body_class) noexcept {
    return body_class >= JCPhysicsBodyClass::terrain &&
           body_class <= JCPhysicsBodyClass::ragdoll_joint;
}

JCError make_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "stable_order";
    error.offset = 0; // no byte stream: validation failures carry no offset
    error.reason = std::move(reason);
    return error;
}

} // namespace

JCResult<std::uint32_t> jc_stable_ordinal(JCPhysicsBodyClass body_class,
                                          std::uint32_t index) noexcept {
    if (!class_valid(body_class))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "unknown body class"));

    const std::uint32_t base = jc_stable_class_base(body_class);

    switch (body_class) {
    case JCPhysicsBodyClass::terrain:
    case JCPhysicsBodyClass::player:
    case JCPhysicsBodyClass::vehicle:
    case JCPhysicsBodyClass::vehicle_constraint:
        if (index != 0)
            return JCResult<std::uint32_t>::err(
                make_error(JCErrorCode::out_of_range, "single-slot class requires index 0"));
        return JCResult<std::uint32_t>::ok(base);
    case JCPhysicsBodyClass::static_:
    case JCPhysicsBodyClass::agent:
    case JCPhysicsBodyClass::prop:
    case JCPhysicsBodyClass::hinge:
        if (index >= kJCStableOrdinalRangeSize)
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::out_of_range, "index exceeds the class range (0x10000 slots)"));
        return JCResult<std::uint32_t>::ok(base + index);
    case JCPhysicsBodyClass::ragdoll_part:
    case JCPhysicsBodyClass::ragdoll_joint: {
        const std::uint32_t logical = index / kJCStableRagdollSubPerLogical;
        if (logical >= kJCStableRagdollLogicalMax)
            return JCResult<std::uint32_t>::err(make_error(
                JCErrorCode::out_of_range, "ragdoll logical index must be < 0x8000 (section 7.9)"));
        return JCResult<std::uint32_t>::ok(base + index);
    }
    }
    return JCResult<std::uint32_t>::err(
        make_error(JCErrorCode::invalid_argument, "unknown body class"));
}

bool jc_stable_pair_less(const JCStableBodyKey &a, const JCStableBodyKey &b) noexcept {
    const std::uint32_t eff_a = jc_stable_effective_ordinal(a);
    const std::uint32_t eff_b = jc_stable_effective_ordinal(b);
    if (eff_a != eff_b)
        return eff_a < eff_b;
    return a.body_id < b.body_id;
}

JCStablePairKey jc_stable_pair_key(const JCStableBodyKey &a, std::uint32_t sub_a,
                                   const JCStableBodyKey &b, std::uint32_t sub_b) noexcept {
    const std::uint32_t eff_a = jc_stable_effective_ordinal(a);
    const std::uint32_t eff_b = jc_stable_effective_ordinal(b);

    // Normalize the unordered pair by effective ordinal first; the body id
    // breaks ties only when the two effective ordinals are equal (two
    // unstamped bodies sharing an id lane cannot occur inside one world,
    // but the key must stay total regardless).
    std::uint32_t lo_eff = eff_a, hi_eff = eff_b;
    std::uint32_t lo_sub = sub_a, hi_sub = sub_b;
    if (eff_b < eff_a || (eff_a == eff_b && b.body_id < a.body_id)) {
        lo_eff = eff_b;
        hi_eff = eff_a;
        lo_sub = sub_b;
        hi_sub = sub_a;
    }
    return JCStablePairKey{lo_eff, hi_eff, lo_sub, hi_sub};
}

bool jc_stable_pair_key_less(const JCStablePairKey &a, const JCStablePairKey &b) noexcept {
    if (a.lo_effective != b.lo_effective)
        return a.lo_effective < b.lo_effective;
    if (a.hi_effective != b.hi_effective)
        return a.hi_effective < b.hi_effective;
    if (a.lo_sub != b.lo_sub)
        return a.lo_sub < b.lo_sub;
    return a.hi_sub < b.hi_sub;
}

JCStableOrdinalAllocator::JCStableOrdinalAllocator() noexcept {
    for (std::uint32_t i = 0; i < kJCStableNumBodyClasses; ++i)
        next_[i] = jc_stable_class_base(static_cast<JCPhysicsBodyClass>(i));
}

JCResult<std::uint32_t> JCStableOrdinalAllocator::allocate(JCPhysicsBodyClass body_class) noexcept {
    if (!class_valid(body_class))
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "unknown body class"));

    const std::uint32_t slot = static_cast<std::uint32_t>(body_class);

    // Class bound: single-slot classes take exactly one ordinal; indexed
    // classes take kJCStableOrdinalRangeSize; ragdoll classes enumerate
    // logical*64 + sub slots up to the section 7.9 logical bound.
    std::uint32_t bound;
    switch (body_class) {
    case JCPhysicsBodyClass::terrain:
    case JCPhysicsBodyClass::player:
    case JCPhysicsBodyClass::vehicle:
    case JCPhysicsBodyClass::vehicle_constraint:
        bound = 1;
        break;
    case JCPhysicsBodyClass::static_:
    case JCPhysicsBodyClass::agent:
    case JCPhysicsBodyClass::prop:
    case JCPhysicsBodyClass::hinge:
        bound = kJCStableOrdinalRangeSize;
        break;
    case JCPhysicsBodyClass::ragdoll_part:
    case JCPhysicsBodyClass::ragdoll_joint:
        bound = kJCStableRagdollLogicalMax * kJCStableRagdollSubPerLogical;
        break;
    default:
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::invalid_argument, "unknown body class"));
    }

    const std::uint32_t offset = next_[slot] - jc_stable_class_base(body_class);
    if (offset >= bound)
        return JCResult<std::uint32_t>::err(
            make_error(JCErrorCode::out_of_range, "class ordinal range is exhausted"));

    const std::uint32_t ordinal = next_[slot];
    ++next_[slot];
    return JCResult<std::uint32_t>::ok(ordinal);
}

bool JCStableOrdinalAllocator::seed(JCPhysicsBodyClass body_class,
                                    std::uint32_t highest_restored_ordinal) noexcept {
    if (!class_valid(body_class))
        return false;

    const std::uint32_t slot = static_cast<std::uint32_t>(body_class);
    const std::uint32_t base = jc_stable_class_base(body_class);

    // The seed must be a real ordinal of this class and the appended slot
    // (highest + 1) must stay inside the class bound.
    std::uint32_t bound;
    switch (body_class) {
    case JCPhysicsBodyClass::terrain:
    case JCPhysicsBodyClass::player:
    case JCPhysicsBodyClass::vehicle:
    case JCPhysicsBodyClass::vehicle_constraint:
        bound = 1;
        break;
    case JCPhysicsBodyClass::static_:
    case JCPhysicsBodyClass::agent:
    case JCPhysicsBodyClass::prop:
    case JCPhysicsBodyClass::hinge:
        bound = kJCStableOrdinalRangeSize;
        break;
    case JCPhysicsBodyClass::ragdoll_part:
    case JCPhysicsBodyClass::ragdoll_joint:
        bound = kJCStableRagdollLogicalMax * kJCStableRagdollSubPerLogical;
        break;
    default:
        return false;
    }

    if (highest_restored_ordinal < base)
        return false;
    // The appended slot (highest + 1) must stay strictly inside the class
    // bound: a fully consumed range (including every single-slot class)
    // has no room to append and the seed is rejected.
    const std::uint32_t offset = highest_restored_ordinal - base;
    if (offset + 1 >= bound)
        return false;

    next_[slot] = highest_restored_ordinal + 1;
    seeded_[slot] = true;
    return true;
}

bool JCStableOrdinalAllocator::seeded(JCPhysicsBodyClass body_class) const noexcept {
    if (!class_valid(body_class))
        return false;
    return seeded_[static_cast<std::uint32_t>(body_class)];
}

std::uint32_t JCStableOrdinalAllocator::next_ordinal(JCPhysicsBodyClass body_class) const noexcept {
    if (!class_valid(body_class))
        return 0;
    return next_[static_cast<std::uint32_t>(body_class)];
}

} // namespace just_godot
