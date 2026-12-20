#include "runtime/anim_state.hpp"

#include <array>
#include <cmath>
#include <cstring>

namespace just_godot {

namespace {

// FNV-1a 64 offset basis / prime — the canonical hash encoding every seam in
// this repository uses (game_session.cpp, save_system.cpp, ...).
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

std::uint64_t fnv_feed(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

// The ground states the enter/exit action may interrupt (rule 4): the on-foot
// activity set. Fire is excluded (no seat entry mid-burst) and Land is
// excluded (the landing beat finishes first — the ladder's Land gate runs
// before the enter request is re-evaluated next tick).
bool jc_anim_ground_activity(JcAnimState state) noexcept {
    switch (state) {
    case JcAnimState::Idle:
    case JcAnimState::Walk:
    case JcAnimState::Run:
    case JcAnimState::Crouch:
    case JcAnimState::Aim:
        return true;
    default:
        return false;
    }
}

// The airborne states a grounded tick reads as "just landed" (rule 8).
bool jc_anim_airborne(JcAnimState state) noexcept {
    switch (state) {
    case JcAnimState::Jump:
    case JcAnimState::Fall:
    case JcAnimState::Freefall:
    case JcAnimState::Parachute:
        return true;
    default:
        return false;
    }
}

float horizontal_speed(const JCPlayerState &player) noexcept {
    return std::sqrt(player.velocity[0] * player.velocity[0] +
                     player.velocity[2] * player.velocity[2]);
}

} // namespace

const char *jc_anim_state_name(JcAnimState state) noexcept {
    static constexpr std::array<const char *, kJcAnimStateCount> kNames = {
        "idle", "walk",  "run",  "jump",  "fall",     "land",      "crouch", "aim",
        "fire", "enter", "exit", "drive", "freefall", "parachute", "dead",   "swim",
    };
    const auto index = static_cast<std::size_t>(state);
    return index < kNames.size() ? kNames[index] : "unknown";
}

const char *jc_anim_seek_policy_name(JcAnimSeekPolicy policy) noexcept {
    switch (policy) {
    case JcAnimSeekPolicy::Restart:
        return "restart";
    case JcAnimSeekPolicy::Continue:
        return "continue";
    }
    return "unknown";
}

bool jc_anim_transition_equal(const JcAnimTransition &a, const JcAnimTransition &b) noexcept {
    return a.state == b.state && a.seek == b.seek;
}

JcAnimTransition jc_anim_next(JcAnimState current, const JCPlayerState &player,
                              const JcAnimInput &extra) noexcept {
    // The seek policy invariant (by construction): Restart exactly when the
    // state changed, Continue when the state holds. Every rule below names
    // only the next state; this helper fixes the policy.
    const auto decide = [current](JcAnimState next) noexcept {
        JcAnimTransition transition;
        transition.state = next;
        transition.seek =
            (next != current) ? JcAnimSeekPolicy::Restart : JcAnimSeekPolicy::Continue;
        return transition;
    };
    // Rule 1: deaths absorb (W6 producer; no exit edge until respawn is
    // modelled — the cursor is reset externally on respawn).
    if (extra.dead || current == JcAnimState::Dead) {
        return decide(JcAnimState::Dead);
    }

    // Rule 2: seated. The enter/exit action held while seated is the
    // seat-leaving beat (the W7 producer clears in_vehicle when it lands);
    // otherwise the driver pose stays Drive.
    if (extra.in_vehicle) {
        if ((extra.actions & kJCInputActionEnterExit) != 0) {
            return decide(JcAnimState::Exit);
        }
        return decide(JcAnimState::Drive);
    }

    // Rule 3: canopy flight (W4.4 producer). Flight wins over water: a flight
    // that lands in water reads Parachute until it grounds.
    if (extra.parachute && !player.grounded) {
        return decide(JcAnimState::Parachute);
    }

    // Rule 4: in water (W4.5 producer — the session's water state
    // Wading/Swimming; never set while a flight is in progress). Swim covers
    // Fall/Land/Jump entering the water and holds while in water.
    if (extra.in_water) {
        return decide(JcAnimState::Swim);
    }

    // Rule 5: the exit-to-ground handback (Swim -> Idle when the water state
    // ends and the feet are on ground). An airborne Swim falls through to the
    // airborne ladder below (e.g. Jump when leaping out of the water).
    if (current == JcAnimState::Swim && player.grounded) {
        return decide(JcAnimState::Idle);
    }

    // Rule 4: seat-entry request from the on-foot ground set.
    const bool enter_held = (extra.actions & kJCInputActionEnterExit) != 0;
    if (enter_held && player.grounded && jc_anim_ground_activity(current)) {
        return decide(JcAnimState::Enter);
    }

    // Rule 5: the entry beat is input-paced (held = keep playing).
    if (current == JcAnimState::Enter) {
        return enter_held ? decide(JcAnimState::Enter) : decide(JcAnimState::Idle);
    }

    // Rule 6: the exit beat ends in Idle (one-shot; re-entry happens through
    // rule 4 on a later tick once the driver is back in the ground set).
    if (current == JcAnimState::Exit) {
        return decide(JcAnimState::Idle);
    }

    // Rule 7: airborne.
    if (!player.grounded) {
        if (player.velocity[1] > 0.0f) {
            return decide(JcAnimState::Jump);
        }
        if (player.velocity[1] <= kJcAnimFreefallVy) {
            return decide(JcAnimState::Freefall);
        }
        return decide(JcAnimState::Fall);
    }

    // Rule 8: the landing beat (any airborne state that touches ground).
    if (jc_anim_airborne(current)) {
        return decide(JcAnimState::Land);
    }

    // Rule 9: the landing one-shot minimum (pace the settle at the fixed
    // tick; then the ground ladder below takes over).
    if (current == JcAnimState::Land && extra.time_in_state < kJcAnimLandMinTime) {
        return decide(JcAnimState::Land);
    }

    // Rule 10: fire (held; a just-released burst falls through to the aim /
    // locomotion ladder below).
    const bool attack_held = (extra.actions & kJCInputActionAttack) != 0;
    if (attack_held) {
        return decide(JcAnimState::Fire);
    }

    // Rule 11: aim holds until released.
    const bool aim_held = (extra.actions & kJCInputActionAim) != 0;
    if (current == JcAnimState::Aim && aim_held) {
        return decide(JcAnimState::Aim);
    }

    // Rule 12: fresh aim request (from the ground ladder only — rule 7 kept
    // airborne states out).
    if (aim_held) {
        return decide(JcAnimState::Aim);
    }

    // Rule 13: crouch.
    if ((extra.actions & kJCInputActionCrouch) != 0) {
        return decide(JcAnimState::Crouch);
    }

    // Rule 14: locomotion. The decoded speeds are discrete (walk 6.5 m/s,
    // run x1.75 — capsule_controller.hpp), so the run BIT selects Run and
    // the speed epsilon only separates "not moving" from "moving".
    if (horizontal_speed(player) <= kJcAnimSpeedEpsilon) {
        return decide(JcAnimState::Idle);
    }
    if ((extra.actions & kJCInputActionRun) != 0) {
        return decide(JcAnimState::Run);
    }
    return decide(JcAnimState::Walk);
}

bool jc_anim_cursor_equal(const JcAnimCursor &a, const JcAnimCursor &b) noexcept {
    return a.state == b.state && a.time_in_state == b.time_in_state && a.tick == b.tick;
}

JcAnimCursor jc_anim_cursor_advance(const JcAnimCursor &cursor, const JCPlayerState &player,
                                    const JcAnimInput &extra, float dt) noexcept {
    // Defensive dt gate (the session always passes the fixed dt; a caller
    // passing garbage degrades to a time-less tick, never to NaN state).
    const float step = (std::isfinite(dt) && dt > 0.0f) ? dt : 0.0f;

    JcAnimInput framed = extra;
    framed.time_in_state = cursor.time_in_state;
    const JcAnimTransition next = jc_anim_next(cursor.state, player, framed);

    JcAnimCursor advanced;
    advanced.state = next.state;
    advanced.time_in_state = (next.state == cursor.state) ? cursor.time_in_state + step : 0.0f;
    advanced.tick = cursor.tick + 1;
    return advanced;
}

std::uint64_t jc_anim_cursor_hash(const JcAnimCursor &cursor) noexcept {
    const std::uint64_t hash = fnv_feed(kFnvOffsetBasis, &cursor.state, sizeof(cursor.state));
    // time_in_state by IEEE-754 bit pattern (the save system's float rule):
    // identical times hash identically, no float arithmetic in the hash.
    std::uint32_t time_bits = 0;
    static_assert(sizeof(time_bits) == sizeof(cursor.time_in_state),
                  "the cursor time hash assumes IEEE-754 binary32");
    std::memcpy(&time_bits, &cursor.time_in_state, sizeof(time_bits));
    const std::uint64_t with_time = fnv_feed(hash, &time_bits, sizeof(time_bits));
    return fnv_feed(with_time, &cursor.tick, sizeof(cursor.tick));
}

} // namespace just_godot
