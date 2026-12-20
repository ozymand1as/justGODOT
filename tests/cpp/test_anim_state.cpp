// W3.3 animation state machine tests (docs/playability-plan.md W3.3;
// src/runtime/anim_state.hpp):
//
// Synthetic inputs only — no corpus, no Godot, no wall clock, no randomness
// (the single opt-in corpus case skips itself when JC_GAME_ROOT is unset).
//
// Gates:
// - the transition table is total and deterministic: every state x input
//   class resolves to a documented next state + seek policy, the seek
//   invariant (Restart exactly when the state changed) holds everywhere, and
//   every state is reachable from Idle (no gaps, no dead edges);
// - the cursor folds the table over the fixed tick: transitions RESET
//   time_in_state, held states accumulate, the tick advances by exactly 1
//   per advance; two identical runs produce bit-identical cursors (and
//   hashes);
// - the cursor hash separates states/times/ticks and is deterministic;
// - the opt-in corpus case builds the W3.2-verified skinned character
//   (KC_001.skl + kc_003_lod1.rbm) and drives the cursor through a few
//   states with jc_character_seek — every state lands on a finite pose.

#include "runtime/anim_state.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <set>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// A stationary grounded player (the Idle anchor).
JCPlayerState grounded_player(float x = 0.0f, float z = 0.0f) {
    JCPlayerState player;
    player.position = {x, 0.9f, z};
    player.velocity = {0.0f, 0.0f, 0.0f};
    player.grounded = true;
    return player;
}

// A walking player (+x at the decoded walk speed).
JCPlayerState walking_player() {
    JCPlayerState player = grounded_player();
    player.velocity = {kJCCapsuleWalkSpeed, 0.0f, 0.0f};
    return player;
}

// An airborne player with a given vertical speed.
JCPlayerState airborne_player(float vy) {
    JCPlayerState player = grounded_player();
    player.grounded = false;
    player.velocity = {0.0f, vy, 0.0f};
    return player;
}

JcAnimInput with_actions(std::uint32_t bits) {
    JcAnimInput input;
    input.actions = bits;
    return input;
}

} // namespace

// --- the transition table ----------------------------------------------------

TEST_CASE("anim state: names and counts are stable", "[anim_state]") {
    // W4.5: Swim is appended at the end (16 states); every pre-W4.5 ordinal
    // keeps its value.
    REQUIRE(kJcAnimStateCount == 16);
    CHECK(std::string(jc_anim_state_name(JcAnimState::Idle)) == "idle");
    CHECK(std::string(jc_anim_state_name(JcAnimState::Dead)) == "dead");
    CHECK(std::string(jc_anim_state_name(JcAnimState::Swim)) == "swim");
    CHECK(std::string(jc_anim_state_name(static_cast<JcAnimState>(200))) == "unknown");
    CHECK(std::string(jc_anim_seek_policy_name(JcAnimSeekPolicy::Restart)) == "restart");
    CHECK(std::string(jc_anim_seek_policy_name(JcAnimSeekPolicy::Continue)) == "continue");
}

TEST_CASE("anim state: ground locomotion ladder (table rows 12-14)", "[anim_state]") {
    const JCPlayerState idle = grounded_player();
    const JCPlayerState walking = walking_player();
    const JCPlayerState running = [] {
        JCPlayerState player = walking_player();
        player.velocity = {kJCCapsuleWalkSpeed * kJCCapsuleRunMultiplier, 0.0f, 0.0f};
        return player;
    }();

    // Standing grounded -> Idle.
    CHECK(jc_anim_next(JcAnimState::Idle, idle).state == JcAnimState::Idle);
    CHECK(jc_anim_next(JcAnimState::Walk, idle).state == JcAnimState::Idle);
    CHECK(jc_anim_next(JcAnimState::Run, idle).state == JcAnimState::Idle);
    CHECK(jc_anim_next(JcAnimState::Crouch, idle).state == JcAnimState::Idle);

    // Moving without the run bit -> Walk (the decoded speeds are discrete;
    // the run BIT selects Run).
    CHECK(jc_anim_next(JcAnimState::Idle, walking).state == JcAnimState::Walk);
    CHECK(jc_anim_next(JcAnimState::Idle, walking, with_actions(kJCInputActionRun)).state ==
          JcAnimState::Run);
    CHECK(jc_anim_next(JcAnimState::Idle, running, with_actions(kJCInputActionRun)).state ==
          JcAnimState::Run);
    // A run-speed player without the bit still reads Walk (native: bit, not
    // threshold).
    CHECK(jc_anim_next(JcAnimState::Run, running).state == JcAnimState::Walk);

    // Crouch wins over locomotion; aim wins over crouch.
    CHECK(jc_anim_next(JcAnimState::Idle, walking, with_actions(kJCInputActionCrouch)).state ==
          JcAnimState::Crouch);
    CHECK(jc_anim_next(JcAnimState::Idle, walking,
                       with_actions(kJCInputActionCrouch | kJCInputActionAim))
              .state == JcAnimState::Aim);
    // Aim holds until released; a fresh aim request restarts.
    CHECK(jc_anim_next(JcAnimState::Aim, idle, with_actions(kJCInputActionAim)).state ==
          JcAnimState::Aim);
    CHECK(jc_anim_next(JcAnimState::Aim, idle).state == JcAnimState::Idle);

    // Fire wins over aim/crouch/walk; releasing the attack falls through.
    CHECK(jc_anim_next(JcAnimState::Idle, walking, with_actions(kJCInputActionAttack)).state ==
          JcAnimState::Fire);
    CHECK(jc_anim_next(JcAnimState::Fire, walking, with_actions(kJCInputActionAttack)).state ==
          JcAnimState::Fire);
    CHECK(jc_anim_next(JcAnimState::Fire, walking).state == JcAnimState::Walk);
    // Enter requests are refused during Fire (Fire is not in the ground
    // set): a held attack keeps Fire; a released attack ends the burst (the
    // enter request alone reads Idle — the burst is over).
    CHECK(jc_anim_next(JcAnimState::Fire, idle,
                       with_actions(kJCInputActionAttack | kJCInputActionEnterExit))
              .state == JcAnimState::Fire);
    CHECK(jc_anim_next(JcAnimState::Fire, idle, with_actions(kJCInputActionEnterExit)).state ==
          JcAnimState::Idle);
}

TEST_CASE("anim state: airborne + landing (table rows 7-9)", "[anim_state]") {
    // Rising -> Jump; slow fall -> Fall; fast fall -> Freefall.
    CHECK(jc_anim_next(JcAnimState::Idle, airborne_player(1.0f)).state == JcAnimState::Jump);
    CHECK(jc_anim_next(JcAnimState::Jump, airborne_player(0.0f)).state == JcAnimState::Fall);
    CHECK(jc_anim_next(JcAnimState::Jump, airborne_player(-10.0f)).state == JcAnimState::Fall);
    CHECK(jc_anim_next(JcAnimState::Fall, airborne_player(kJcAnimFreefallVy)).state ==
          JcAnimState::Freefall);
    CHECK(jc_anim_next(JcAnimState::Fall, airborne_player(kJcAnimFreefallVy - 1.0f)).state ==
          JcAnimState::Freefall);

    // Any airborne state touching ground -> Land.
    for (const JcAnimState airborne :
         {JcAnimState::Jump, JcAnimState::Fall, JcAnimState::Freefall, JcAnimState::Parachute}) {
        CHECK(jc_anim_next(airborne, grounded_player()).state == JcAnimState::Land);
    }

    // The landing one-shot holds for kJcAnimLandMinTime, then the ladder
    // takes over.
    JcAnimInput early;
    early.time_in_state = kJcAnimLandMinTime - kJCCapsuleFixedDt;
    CHECK(jc_anim_next(JcAnimState::Land, grounded_player(), early).state == JcAnimState::Land);
    JcAnimInput done;
    done.time_in_state = kJcAnimLandMinTime;
    CHECK(jc_anim_next(JcAnimState::Land, grounded_player(), done).state == JcAnimState::Idle);
    CHECK(jc_anim_next(JcAnimState::Land, walking_player(), done).state == JcAnimState::Walk);
}

TEST_CASE("anim state: dead / vehicle / parachute / enter-exit (table rows 1-6)", "[anim_state]") {
    const JCPlayerState idle = grounded_player();

    // Dead absorbs from everywhere and stays.
    JcAnimInput dead = with_actions(kJCInputActionRun);
    dead.dead = true;
    for (const auto state : {JcAnimState::Idle, JcAnimState::Run, JcAnimState::Jump}) {
        CHECK(jc_anim_next(state, grounded_player(), dead).state == JcAnimState::Dead);
    }
    CHECK(jc_anim_next(JcAnimState::Dead, grounded_player(), with_actions(0)).state ==
          JcAnimState::Dead);

    // Seated: the enter/exit bit is the seat-leaving beat, otherwise Drive.
    JcAnimInput seated = with_actions(0);
    seated.in_vehicle = true;
    CHECK(jc_anim_next(JcAnimState::Idle, idle, seated).state == JcAnimState::Drive);
    CHECK(jc_anim_next(JcAnimState::Drive, idle, seated).state == JcAnimState::Drive);
    JcAnimInput leaving = with_actions(kJCInputActionEnterExit);
    leaving.in_vehicle = true;
    CHECK(jc_anim_next(JcAnimState::Drive, idle, leaving).state == JcAnimState::Exit);
    CHECK(jc_anim_next(JcAnimState::Exit, idle, leaving).state == JcAnimState::Exit);
    // Seat beat released: back to Drive (the W7 producer clears in_vehicle).
    CHECK(jc_anim_next(JcAnimState::Exit, idle, seated).state == JcAnimState::Drive);

    // Parachute while airborne; grounded parachute lands.
    JcAnimInput canopy = with_actions(0);
    canopy.parachute = true;
    CHECK(jc_anim_next(JcAnimState::Freefall, airborne_player(-25.0f), canopy).state ==
          JcAnimState::Parachute);
    CHECK(jc_anim_next(JcAnimState::Parachute, grounded_player(), canopy).state ==
          JcAnimState::Land);

    // Enter requests from the on-foot ground set; the entry beat is
    // input-paced; the exit beat ends in Idle.
    for (const JcAnimState from : {JcAnimState::Idle, JcAnimState::Walk, JcAnimState::Run,
                                   JcAnimState::Crouch, JcAnimState::Aim}) {
        CHECK(jc_anim_next(from, idle, with_actions(kJCInputActionEnterExit)).state ==
              JcAnimState::Enter);
    }
    CHECK(jc_anim_next(JcAnimState::Enter, idle, with_actions(kJCInputActionEnterExit)).state ==
          JcAnimState::Enter);
    CHECK(jc_anim_next(JcAnimState::Enter, idle).state == JcAnimState::Idle);
    CHECK(jc_anim_next(JcAnimState::Exit, idle).state == JcAnimState::Idle);
}

TEST_CASE("anim state: the seek invariant holds on every transition", "[anim_state]") {
    // Sweep every current state against the whole input class grid the
    // function reads: the returned policy must be Restart exactly when the
    // state changed, and the returned state must be in range.
    const std::vector<JCPlayerState> players = {
        grounded_player(),
        walking_player(),
        airborne_player(1.0f),
        airborne_player(-30.0f),
    };
    const std::vector<std::uint32_t> action_sets = {
        0,
        kJCInputActionRun,
        kJCInputActionCrouch,
        kJCInputActionAim,
        kJCInputActionAttack,
        kJCInputActionEnterExit,
        kJCInputActionRun | kJCInputActionAttack | kJCInputActionEnterExit,
    };
    for (std::size_t current = 0; current < kJcAnimStateCount; ++current) {
        const JcAnimState from = static_cast<JcAnimState>(current);
        for (const JCPlayerState &player : players) {
            for (const std::uint32_t actions : action_sets) {
                for (const bool dead : {false, true}) {
                    for (const bool in_vehicle : {false, true}) {
                        for (const bool parachute : {false, true}) {
                            JcAnimInput input = with_actions(actions);
                            input.dead = dead;
                            input.in_vehicle = in_vehicle;
                            input.parachute = parachute;
                            input.time_in_state = 0.5f;
                            const JcAnimTransition next = jc_anim_next(from, player, input);
                            const auto next_index = static_cast<std::size_t>(next.state);
                            REQUIRE(next_index < kJcAnimStateCount);
                            if (next.state != from) {
                                CHECK(next.seek == JcAnimSeekPolicy::Restart);
                            } else {
                                CHECK(next.seek == JcAnimSeekPolicy::Continue);
                            }
                        }
                    }
                }
            }
        }
    }
}

TEST_CASE("anim state: every state is reachable from Idle (no gaps)", "[anim_state]") {
    // BFS over the transition graph, generating each state's edge by the
    // documented inputs (the same rows the table tests pin).
    std::set<std::uint8_t> reached{static_cast<std::uint8_t>(JcAnimState::Idle)};
    std::vector<JcAnimState> frontier{JcAnimState::Idle};
    const JCPlayerState idle = grounded_player();
    const JCPlayerState walking = walking_player();

    const auto push = [&](JcAnimState from, const JcAnimInput &input, const JCPlayerState &player) {
        const JcAnimState next = jc_anim_next(from, player, input).state;
        if (reached.insert(static_cast<std::uint8_t>(next)).second) {
            frontier.push_back(next);
        }
    };

    while (!frontier.empty()) {
        const JcAnimState from = frontier.back();
        frontier.pop_back();
        push(from, with_actions(0), idle);                       // -> Idle / hold
        push(from, with_actions(0), walking);                    // -> Walk
        push(from, with_actions(kJCInputActionRun), walking);    // -> Run
        push(from, with_actions(kJCInputActionCrouch), idle);    // -> Crouch
        push(from, with_actions(kJCInputActionAim), idle);       // -> Aim
        push(from, with_actions(kJCInputActionAttack), idle);    // -> Fire
        push(from, with_actions(kJCInputActionEnterExit), idle); // -> Enter
        push(from, with_actions(0), airborne_player(1.0f));      // -> Jump
        push(from, with_actions(0), airborne_player(-5.0f));     // -> Fall
        push(from, with_actions(0), airborne_player(-30.0f));    // -> Freefall
        JcAnimInput canopy = with_actions(0);
        canopy.parachute = true;
        push(from, canopy, airborne_player(-30.0f)); // -> Parachute
        JcAnimInput water = with_actions(0);
        water.in_water = true;
        push(from, water, walking); // -> Swim (W4.5)
        JcAnimInput seated = with_actions(0);
        seated.in_vehicle = true;
        push(from, seated, idle); // -> Drive
        JcAnimInput leaving = with_actions(kJCInputActionEnterExit);
        leaving.in_vehicle = true;
        push(from, leaving, idle); // -> Exit
        JcAnimInput dead = with_actions(0);
        dead.dead = true;
        push(from, dead, idle);                         // -> Dead
        push(from, with_actions(0), grounded_player()); // landing -> Land
    }
    CHECK(reached.size() == kJcAnimStateCount);
}

// --- the cursor ---------------------------------------------------------------

TEST_CASE("anim cursor: advance folds the table; transitions reset the time", "[anim_state]") {
    JcAnimCursor cursor;
    CHECK(cursor.state == JcAnimState::Idle);
    CHECK(cursor.time_in_state == 0.0f);
    CHECK(cursor.tick == 0);

    // Ten idle ticks: the time accumulates by the fixed dt, the tick by 1.
    const JCPlayerState idle = grounded_player();
    for (int i = 0; i < 10; ++i) {
        cursor = jc_anim_cursor_advance(cursor, idle);
        CHECK(cursor.state == JcAnimState::Idle);
        CHECK(cursor.time_in_state == Approx(static_cast<float>(i + 1) * kJCCapsuleFixedDt));
        CHECK(cursor.tick == static_cast<std::uint64_t>(i + 1));
    }

    // One walking tick: the transition resets the time to 0.
    cursor = jc_anim_cursor_advance(cursor, walking_player());
    CHECK(cursor.state == JcAnimState::Walk);
    CHECK(cursor.time_in_state == 0.0f);
    CHECK(cursor.tick == 11);

    // Held walking accumulates again.
    cursor = jc_anim_cursor_advance(cursor, walking_player());
    CHECK(cursor.state == JcAnimState::Walk);
    CHECK(cursor.time_in_state == Approx(kJCCapsuleFixedDt));

    // A jump frame (airborne, rising) transitions and resets; the actions
    // travel through the extra input.
    cursor = jc_anim_cursor_advance(cursor, airborne_player(7.5f));
    CHECK(cursor.state == JcAnimState::Jump);
    CHECK(cursor.time_in_state == 0.0f);
    CHECK(cursor.tick == 13);
}

TEST_CASE("anim cursor: two identical runs are bit-identical (determinism)", "[anim_state]") {
    // A deterministic input pattern (no wall clock, no randomness): walk,
    // jump, fall, land, crouch, release — the same sequence twice.
    const auto frame_state = [](std::size_t i) {
        JCPlayerState player = grounded_player();
        if (i < 20) {
            player.velocity = {kJCCapsuleWalkSpeed, 0.0f, 0.0f};
        } else if (i < 40) {
            player.grounded = false;
            player.velocity = {kJCCapsuleWalkSpeed, 7.5f - static_cast<float>(i - 20) * 1.0f, 0.0f};
        } else if (i < 45) {
            player.velocity = {kJCCapsuleWalkSpeed * 0.5f, 0.0f, 0.0f};
        } else {
            player.velocity = {0.0f, 0.0f, 0.0f};
        }
        return player;
    };
    const auto frame_actions = [](std::size_t i) {
        if (i >= 20 && i < 40) {
            return kJCInputActionJump;
        }
        if (i >= 45 && i < 60) {
            return kJCInputActionCrouch;
        }
        return 0u;
    };

    JcAnimCursor first;
    JcAnimCursor second;
    for (std::size_t i = 0; i < 90; ++i) {
        const JCPlayerState player = frame_state(i);
        const JcAnimInput input = with_actions(frame_actions(i));
        first = jc_anim_cursor_advance(first, player, input);
        second = jc_anim_cursor_advance(second, player, input);
        REQUIRE(jc_anim_cursor_equal(first, second));
    }
    CHECK(jc_anim_cursor_hash(first) == jc_anim_cursor_hash(second));
    CHECK(first.tick == 90);

    // A perturbed stream (one different frame: a walk tick where the pattern
    // idles) diverges.
    JcAnimCursor perturbed;
    for (std::size_t i = 0; i < 90; ++i) {
        JCPlayerState player = frame_state(i);
        if (i == 70) {
            player.velocity = {kJCCapsuleWalkSpeed, 0.0f, 0.0f};
        }
        perturbed = jc_anim_cursor_advance(perturbed, player, with_actions(frame_actions(i)));
    }
    CHECK_FALSE(jc_anim_cursor_equal(first, perturbed));
}

TEST_CASE("anim cursor: the hash separates states, times and ticks", "[anim_state]") {
    JcAnimCursor base;
    base.state = JcAnimState::Walk;
    base.time_in_state = 0.5f;
    base.tick = 7;

    JcAnimCursor other = base;
    other.state = JcAnimState::Run;
    CHECK(jc_anim_cursor_hash(base) != jc_anim_cursor_hash(other));

    other = base;
    other.time_in_state = 0.5000001f;
    CHECK(jc_anim_cursor_hash(base) != jc_anim_cursor_hash(other));

    other = base;
    other.tick = 8;
    CHECK(jc_anim_cursor_hash(base) != jc_anim_cursor_hash(other));

    // Deterministic across calls.
    CHECK(jc_anim_cursor_hash(base) == jc_anim_cursor_hash(base));
}
