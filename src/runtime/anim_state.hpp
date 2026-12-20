#pragma once
#include "physics/capsule_controller.hpp"
#include "runtime/player_controller.hpp"

#include <cstddef>
#include <cstdint>

namespace just_godot {

// ---------------------------------------------------------------------------
// Animation state machine (sim side) — docs/playability-plan.md W3.3.
//
// Pure C++20, engine-independent (NO Godot types, no wall clock, no hidden
// globals). Lives in jc_player_controller (NOT jc_runtime): it consumes the
// JCPlayerState/JCInputFrame types and the decoded capsule constants of
// player_controller.hpp/capsule_controller.hpp, and jc_runtime must stay
// physics-free. jc_game (the session) links it transitively.
//
// Provenance: the STATE SET is the plan's W3.3 list (idle/walk/run/jump/fall/
// land/crouch/aim/fire/enter/exit/drive/freefall/parachute/dead) plus W4.5's
// Swim (appended at the end of the enum so every existing ordinal keeps its
// value) — a native selection over the deferred decoded animation sets (decoding-reference
// section 3.4: the `.as` set decode is deferred, so no decoded state names,
// transition table or clip mapping exists yet; everything here is labelled
// native). The TRANSITION THRESHOLDS reuse the decoded capsule constants
// (walk speed, run multiplier, jump speed, gravity — capsule_controller.hpp)
// where a decoded value exists; the remaining knobs (speed epsilon, freefall
// vertical-speed gate, one-shot minimums) are native constants named below.
// The animation-set evidence lands with section 3.4 and replaces the native
// table without changing the seam shape (state + seek policy out, cursor in
// the canonical hash).
//
// Determinism: jc_anim_next is a pure function of (current state, player
// state, extra input); jc_anim_cursor_advance folds it over the fixed tick
// (dt = kJCCapsuleFixedDt = 1/120 s, the session's clock). Identical input
// sequences produce bit-identical cursors; transitions RESET time_in_state.
// ---------------------------------------------------------------------------

// The W3.3 state set (native selection; see the file comment).
enum class JcAnimState : std::uint8_t {
    Idle = 0,
    Walk,
    Run,
    Jump,
    Fall,
    Land,
    Crouch,
    Aim,
    Fire,
    Enter,
    Exit,
    Drive,
    Freefall,
    Parachute,
    Dead,
    Swim, // W4.5: appended at the END so every existing ordinal keeps its
          // value (native label; no decoded animation-set evidence exists —
          // decoding-reference section 3.4 deferred).
};

// The state count (table bounds; the enum must stay dense 0..count-1).
inline constexpr std::size_t kJcAnimStateCount = 16;

// Stable lowercase name; out-of-range values read "unknown" (never crashes).
const char *jc_anim_state_name(JcAnimState state) noexcept;

// Clip seek policy the animation driver applies on a transition:
//   Restart — the state changed: the driver starts the state's clip from the
//             cursor's (reset) time.
//   Continue — same state: the driver keeps playing and only advances.
enum class JcAnimSeekPolicy : std::uint8_t {
    Continue = 0,
    Restart,
};

const char *jc_anim_seek_policy_name(JcAnimSeekPolicy policy) noexcept;

// Native transition knobs (labelled native; see the file comment). The speed
// epsilon sits far below the decoded walk speed (6.5 m/s) and above float
// noise; the freefall gate is a native stand-in until W4.4's decoded freefall
// constants land; the one-shot minimums pace the landing/settle beats at the
// fixed 1/120 s tick.
inline constexpr float kJcAnimSpeedEpsilon = 0.05f; // m/s; below -> not moving
inline constexpr float kJcAnimFreefallVy = -20.0f;  // m/s; <= -> Freefall (native)
inline constexpr float kJcAnimLandMinTime = 0.2f;   // s; Land one-shot minimum
inline constexpr float kJcAnimEnterMinTime = 0.0f;  // s; Enter is input-paced (W7 refines)
inline constexpr float kJcAnimExitMinTime = 0.0f;   // s; Exit is input-paced (W7 refines)

// The per-tick inputs beyond JCPlayerState the transition reads. The actions
// mask is the FILTERED frame's bits (kJCInputAction* — the same vocabulary
// the session consumed in phase 1/3); the three bools name producers that do
// not exist yet (deaths: W6; vehicles: W7; parachute: W4.4) so their states
// are reachable and testable today. Defaults keep every field inert: a
// default JcAnimInput makes jc_anim_next a pure function of the player state
// and the locomotion bits only.
struct JcAnimInput {
    std::uint32_t actions = 0;  // kJCInputAction* bits of this tick's frame
    float time_in_state = 0.0f; // the cursor's time in `current` (one-shot gates)
    bool dead = false;          // W6 outcome producer; explicit until then
    bool in_vehicle = false;    // W7 vehicle producer; explicit until then
    bool parachute = false;     // W4.4 deploy producer; explicit until then
    bool in_water = false;      // W4.5 water producer (the session's water
                                // state Wading/Swimming); explicit until then
};

// One transition outcome: the next state and the seek policy the driver
// applies (Restart exactly when the state changed).
struct JcAnimTransition {
    JcAnimState state = JcAnimState::Idle;
    JcAnimSeekPolicy seek = JcAnimSeekPolicy::Continue;
};

[[nodiscard]] bool jc_anim_transition_equal(const JcAnimTransition &a,
                                            const JcAnimTransition &b) noexcept;

// The pure transition function (W3.3). Inputs: the cursor's current state,
// the post-step player state (grounded flag + velocity + the event flags the
// capsule produced) and the extra input above. Output: the next state + seek
// policy. Priority ladder (FIRST match wins; documented so the table test can
// pin every edge):
//
//   1. extra.dead                     -> Dead (absorbing: Dead stays Dead).
//   2. extra.in_vehicle               -> Exit while the enter/exit action is
//                                        held (the seat-leaving beat), else
//                                        Drive (Enter/Exit are entered only
//                                        on foot).
//   3. extra.parachute && !grounded   -> Parachute (canopy flight; W4.4).
//      Flight wins over water: a canopy flight that lands in water reads
//      Parachute until it grounds (the session then engages the water state).
//   4. extra.in_water (W4.5)          -> Swim (from Fall/Land/Jump entering
//                                        the water, held while in water; the
//                                        producer is the session's water state
//                                        Wading/Swimming, never set while a
//                                        flight is in progress).
//   5. current == Swim && !extra.in_water && grounded
//                                     -> Idle (the exit-to-ground handback;
//                                        an airborne Swim falls through to the
//                                        airborne ladder below instead — e.g.
//                                        Jump when leaping out of the water).
//   6. enter/exit action held, on foot, grounded, current in the ground set
//      {Idle, Walk, Run, Crouch, Aim} -> Enter (seat-entry beat).
//   7. current == Enter               -> Enter while the action is held, else
//                                        Idle (input-paced one-shot).
//   8. current == Exit                -> Idle (one-shot end).
//   9. airborne (!grounded): rising (velocity.y > 0) -> Jump; at or below
//      kJcAnimFreefallVy -> Freefall; else -> Fall.
//  10. grounded && current airborne ({Jump, Fall, Freefall, Parachute})
//                                    -> Land (the landing beat; the one-shot
//                                       minimum below paces the settle).
//  11. grounded: current == Land && time_in_state < kJcAnimLandMinTime
//                                    -> Land (one-shot minimum).
//  12. grounded && attack action      -> Fire (held: stays; released: falls
//                                        through to the ground ladder).
//  13. grounded && current == Aim && aim held -> Aim (release falls through).
//  14. grounded && aim action         -> Aim.
//  15. grounded && crouch action      -> Crouch.
//  16. grounded locomotion: horizontal speed <= kJcAnimSpeedEpsilon -> Idle;
//      run action held -> Run; else Walk (the decoded walk/run speeds are
//      discrete — capsule_controller.hpp — so the run BIT, not a speed
//      threshold, selects Run; labelled native).
//
// The event flags (stepped_up/snapped_down/blocked) do not select states in
// the native table (they describe motion beats, not animation states); they
// stay in the signature so the decoded table can consume them with the 3.4
// evidence. Never reads a wall clock; never allocates.
[[nodiscard]] JcAnimTransition jc_anim_next(JcAnimState current, const JCPlayerState &player,
                                            const JcAnimInput &extra = {}) noexcept;

// The animation cursor (W3.3): the sim-side presentation state. Part of the
// session's canonical hash and snapshot; the Godot driver maps it to clip
// name + seek (game_root.gd; the mapping table is labelled native until the
// 3.4 evidence lands).
struct JcAnimCursor {
    JcAnimState state = JcAnimState::Idle;
    float time_in_state = 0.0f; // seconds in `state` (reset on transition)
    std::uint64_t tick = 0;     // advances by exactly 1 per advance() call
};

[[nodiscard]] bool jc_anim_cursor_equal(const JcAnimCursor &a, const JcAnimCursor &b) noexcept;

// Advances ONE fixed tick: computes jc_anim_next(cursor.state, player,
// extra-with-time) and folds it into the cursor. A transition (next.state !=
// cursor.state) RESETS time_in_state to 0; the same state adds `dt`. The
// tick counter always advances by exactly 1 (a rejected input is impossible:
// the function is total). `dt` defaults to the fixed clock's dt; a negative
// or non-finite dt is clamped to 0 (defensive; the session always passes the
// fixed dt). Deterministic: identical inputs -> bit-identical cursor.
[[nodiscard]] JcAnimCursor jc_anim_cursor_advance(const JcAnimCursor &cursor,
                                                  const JCPlayerState &player,
                                                  const JcAnimInput &extra = {},
                                                  float dt = kJCCapsuleFixedDt) noexcept;

// Canonical 64-bit FNV-1a over the cursor in fixed field order (state byte,
// time_in_state IEEE-754 bits, tick) — the same encoding rule as every other
// seam. This is the cursor's contribution to the session's canonical hash
// (game_session.cpp phase 11), so a restored run that reproduces the same
// cursor reproduces the same hash.
[[nodiscard]] std::uint64_t jc_anim_cursor_hash(const JcAnimCursor &cursor) noexcept;

} // namespace just_godot
