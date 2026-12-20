#pragma once
#include "core/jc_error.hpp"
#include "physics/capsule_controller.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace just_godot {

// ---------------------------------------------------------------------------
// Player controller + minimal fixed-tick game loop seam — STEP 3 of
// docs/next-steps.md (docs/implementation-plan.md sections 6.1/6.2/6.5 and
// milestone "player controller + fixed-tick game loop"; camera constants from
// docs/decoding-reference.md section 7.14).
//
// Substrate: pure C++20, engine-independent (NO Godot types, no wall clock,
// no hidden globals). This library lives in src/runtime because it is a
// simulation seam (fixed-tick step order, plan section 6.1), not collision
// geometry: it consumes the existing deterministic kinematic capsule
// controller (src/physics/capsule_controller.hpp, plan section 6.5 /
// decoding-reference section 7.10) and adds the input bridge type and the
// documented step-order structure around it.
//
// Determinism: every step consumes exactly one JCInputFrame and advances an
// integer tick by one at dt = 1/120 s (the same fixed clock as the capsule
// controller and MissionRuntime). Identical input sequences produce
// bit-identical tick, player state and canonical state hash. Rendering,
// Godot input events and replay files are NOT part of this path — they all
// reduce to JCInputFrame (plan section 6.2: live input and replay share the
// entire simulation path).
// ---------------------------------------------------------------------------

// --- The single input bridge type (plan section 6.2) -----------------------

// Stable action bit indices. A bit set in JCInputFrame::actions means the
// action is held/reported this tick; edge detection (press vs hold) is a
// consumer concern, never hidden state in the frame itself. Provenance: the
// action SET is a native selection (the decoded input path preserves a
// single bridge, plan section 13 item 9; individual game actions are not
// yet decoded — labelled native). The W0.4 additions below extend the set
// additively (bits 0-3 keep their values, so replay files and frames written
// against the original set stay byte-compatible); the extended members are
// part of the same native selection (aim/enter-exit/use/reload mirror the
// original action vocabulary; pause is a session control bit, consumed by
// JCGameSession before the allowed-inputs filter — see game_session.hpp).
inline constexpr std::uint32_t kJCInputActionJump = 1u << 0;
inline constexpr std::uint32_t kJCInputActionRun = 1u << 1;
inline constexpr std::uint32_t kJCInputActionCrouch = 1u << 2;
inline constexpr std::uint32_t kJCInputActionAttack = 1u << 3;
inline constexpr std::uint32_t kJCInputActionAim = 1u << 4;
inline constexpr std::uint32_t kJCInputActionEnterExit = 1u << 5; // F
inline constexpr std::uint32_t kJCInputActionUse = 1u << 6;       // E; parachute deploy/use
inline constexpr std::uint32_t kJCInputActionReload = 1u << 7;
inline constexpr std::uint32_t kJCInputActionPause = 1u << 8;
// W6.2 combat actions (appended at the end: bits 0-8 keep their values, so
// replay files written against the original set stay byte-compatible).
inline constexpr std::uint32_t kJCInputActionSwitchWeapon = 1u << 9;
inline constexpr std::uint32_t kJCInputActionMelee = 1u << 10;

// Quantization contract (plan section 6.2: "mouse look is quantized before
// simulation"; the analog axes are quantized the same way): every analog
// axis is stored as a signed 8-bit value in [-127, 127].
//  - Live input: the Godot InputMap bridge (later increment, NOT this file)
//    converts an analog value v in [-1, 1] with lroundf(v * 127.0f),
//    clamped to [-127, 127].
//  - Replay input: files store the same signed bytes, so replay and live
//    produce byte-identical frames and share the simulation path.
//  - Decode: an axis value a decodes to a / 127.0f in [-1, 1]; the capsule
//    controller normalizes the movement direction, so the decoded magnitude
//    only selects direction this increment (analog speed scaling is a later
//    native decision — the decoded controller spec section 7.10 defines
//    walk/run as discrete speeds, labelled).
// Quantized axes are ints: a frame can never carry a non-finite value.
// Non-finite REJECTION happens at the controller boundary (state validation,
// JCCapsuleController::step contract).
struct JCInputFrame {
    // Stable action bitmask (kJCInputAction* bits). Unknown bits are ignored
    // by consumers; the frame is a value type with no ownership.
    std::uint32_t actions = 0;
    // Movement direction axes in the simulation's XZ plane: move_x is world
    // +x, move_z is world +z, each quantized to [-127, 127].
    std::int8_t move_x = 0;
    std::int8_t move_z = 0;
    // Look deltas for this tick (mouse/stick), quantized to [-127, 127];
    // the simulation stores them but this increment does not consume them
    // (no camera node yet). Documented so replay files are complete.
    std::int8_t look_pitch = 0;
    std::int8_t look_yaw = 0;
};

// --- Player controller ------------------------------------------------------

// One player state snapshot after a tick: the capsule state (position is the
// capsule centre; see JCCapsuleState) plus the three decoded event flags of
// this tick (JCCapsuleStepResult: stepped up onto a flat top within the 0.6 m
// step-up height; snapped down within the 2.0 m snap distance; blocked by a
// horizontal blocker with stop-and-slide resolution).
struct JCPlayerState {
    std::array<float, 3> position{};
    std::array<float, 3> velocity{};
    bool grounded = false;
    bool stepped_up = false;
    bool snapped_down = false;
    bool blocked = false;
};

// Drives the deterministic kinematic capsule controller (section 7.10:
// radius 0.35 m, height 1.8 m, walk 6.5 m/s, run x1.75, jump +7.5 m/s,
// step-up 0.6 m, snap-down 2.0 m, gravity -22 m/s^2, fixed dt 1/120 s —
// all decoded constants live in capsule_controller.hpp and are used, never
// redefined, here). The player is a kinematic capsule; no dynamic rigid body
// in this increment.
//
// Move-only; holds the capsule controller by value and a borrowed pointer to
// the collision world (the world must outlive the controller). No hidden
// globals, no allocation.
class JCPlayerController {
public:
    // Creates a player controller for `world` with the decoded default
    // capsule dimensions. Errors (invalid_argument): world is null, or the
    // capsule dimensions are rejected by JCCapsuleController::create.
    [[nodiscard]] static JCResult<JCPlayerController> create(const JCCapsuleCollisionWorld *world);

    JCPlayerController(const JCPlayerController &) = delete;
    JCPlayerController &operator=(const JCPlayerController &) = delete;
    JCPlayerController(JCPlayerController &&) = default;
    JCPlayerController &operator=(JCPlayerController &&) = default;

    // Replaces the player state wholesale (spawn, restore). Same contract as
    // JCCapsuleController::set_state: stored verbatim; a non-finite state is
    // rejected at the next step() with invalid_argument (no mutation).
    void set_state(const JCPlayerState &state) noexcept;

    // The current state (event flags describe the most recent step; false
    // before the first step).
    [[nodiscard]] const JCPlayerState &state() const noexcept { return state_; }

    // Advances ONE fixed capsule tick (dt = kJCCapsuleFixedDt = 1/120 s)
    // driven by one JCInputFrame:
    //  - move axes decode to the controller's desired XZ direction
    //    (a / 127.0f; the controller normalizes the direction);
    //  - the run action bit selects the x1.75 run multiplier;
    //  - the jump action bit requests the +7.5 m/s jump (takes effect while
    //    grounded only — the capsule controller's decoded rule).
    // Inputs: the frame (value type, quantized — never non-finite) and the
    // current state. Outputs: the new state plus this tick's event flags.
    // Errors (invalid_argument): any non-finite component of the current
    // state; a rejected step mutates nothing.
    [[nodiscard]] JCResult<JCPlayerState> step(const JCInputFrame &frame);

    // Decoded geometry pass-throughs (section 7.10 constants). Precondition:
    // the controller was created (the capsule optional is filled).
    [[nodiscard]] float radius() const noexcept { return capsule_->radius(); }
    [[nodiscard]] float height() const noexcept { return capsule_->height(); }
    [[nodiscard]] float feet_offset() const noexcept { return capsule_->feet_offset(); }

private:
    // JCCapsuleController is only constructible through its static create()
    // (which validates the world), so the capsule lives in an optional that
    // create() fills; the state accessors run only on a created controller.
    JCPlayerController() = default;

    const JCCapsuleCollisionWorld *world_ = nullptr;
    std::optional<JCCapsuleController> capsule_;
    JCPlayerState state_{};
};

// --- Camera state helper (constants decoded/reference section 7.14) ---------
//
// Native third-person default camera: 1.8 m up, 3.8 m back, 0.9 m side from
// the player; first-person 0.62 m up / 0.48 m back; camera segment 0.25 m
// margin / 0.6 m minimum distance; eye-pull margin 0.12 m; bounded push
// 3.5 m. Provenance: the CONSTANTS are decoded/native-documented values from
// the original camera (reference section 7.14); the offset composition below
// is a native approximation (labelled native) — the actual camera NODE,
// segment raycast collision and vegetation filtering are deferred (no Godot
// in this increment). These offsets never enter player/vehicle collision.

inline constexpr float kJCCameraThirdPersonUp = 1.8f;   // metres above the player reference
inline constexpr float kJCCameraThirdPersonBack = 3.8f; // metres behind
inline constexpr float kJCCameraThirdPersonSide = 0.9f; // metres to the side
inline constexpr float kJCCameraFirstPersonUp = 0.62f;
inline constexpr float kJCCameraFirstPersonBack = 0.48f;
inline constexpr float kJCCameraSegmentMargin = 0.25f;     // segment collision margin
inline constexpr float kJCCameraSegmentMinDistance = 0.6f; // minimum segment distance
inline constexpr float kJCCameraEyePull = 0.12f;           // eye-pull margin
inline constexpr float kJCCameraBoundedPush = 3.5f;        // bounded push cap

// Desired third-person camera position for a player reference point and a
// yaw, computed natively (labelled native; see above). Yaw convention:
// yaw = 0 faces world +z; forward = (sin yaw, 0, cos yaw); right =
// (cos yaw, 0, -sin yaw). `side_sign` selects the shoulder side (+1 right,
// -1 left). Output is pure arithmetic on the decoded constants — no
// collision, no wall clock, deterministic.
std::array<float, 3> jc_third_person_camera_position(const std::array<float, 3> &player_reference,
                                                     float yaw_radians,
                                                     float side_sign = 1.0f) noexcept;

// --- The minimal deterministic fixed-tick simulation step -------------------

// Fixed clock (plan section 6.1): integer tick, dt = 1/120 s. The same value
// as kMissionTicksPerSecond (mission) and the capsule fixed dt; defined here
// so this seam does not depend on the mission library.
inline constexpr std::uint64_t kJCGameTicksPerSecond = 120;
inline constexpr double kJCGameFixedDt = 1.0 / 120.0;

// One step outcome: the tick AFTER this step, the player state, and the
// canonical diagnostics hash sampled at step 11 (see below). player_valid is
// false only when the player controller rejected its step (the whole step is
// then failed with invalid_argument and this struct is not produced).
struct JCGameStepResult {
    std::uint64_t tick = 0; // tick after this step (first step -> 1)
    JCPlayerState player{};
    std::uint64_t state_hash = 0;
};

// The step-order seam (plan section 6.1). step() advances ONE fixed tick and
// runs the twelve documented phases in order. THIS increment fully
// implements phases 1, 3 (player only) and 11; the rest are clearly-labelled
// no-op seams with documented owners (later steps):
//
//   1. Consume one quantized JCInputFrame ......... IMPLEMENTED (the frame
//      parameter; quantized by construction, never wall clock).
//   2. Mission token/command boundary ............. NO-OP seam. Owner: wire
//      MissionRuntime::advance(1) + WorldCommand drain (next-steps step 2).
//   3. Player and agent controllers ............... PLAYER IMPLEMENTED;
//      agent controller NO-OP seam (next-steps step 4 / plan 6.5).
//   4. AI decisions and spawn commands ............ NO-OP seam (step 4).
//   5. Vehicle controllers and route state ........ NO-OP seam (step 4+).
//   6. Projectile and effect simulation ........... NO-OP seam (later).
//   7. Physics step in stable ordinal order ....... NO-OP for the world; the
//      player's own motion IS this increment's physics (the capsule
//      controller tick inside phase 3). Jolt ordering integration is
//      next-steps step 4 (plan section 7.3).
//   8. Apply body outcomes, deaths, health, tokens  NO-OP seam (later).
//   9. Animation cursors and presentation state ... NO-OP seam (later).
//  10. Checkpoint request service ................. NO-OP seam (next-steps
//      step 2 sinks).
//  11. Canonical diagnostics/hash sampling ........ IMPLEMENTED: an FNV-1a
//      64 hash over (tick, player state bytes, event flags), recomputed
//      every step (no chained history in this increment — labelled native;
//      the plan's canonical-hash spirit, scoped to this seam).
//  12. Visual interpolation state ................. NO-OP seam (rendering
//      interpolates only; never mutates simulation).
//
// Determinism: identical JCInputFrame sequences -> identical tick, player
// state and state_hash, bit for bit. No map iteration, no wall clock, no
// allocation in step(). Errors (invalid_argument): a null collision world at
// create(), or a non-finite player state at step() (the capsule controller
// rejects it and mutates nothing; the tick does NOT advance on a rejected
// step).
class JCSimulationStep {
public:
    // Creates a simulation step for `world` with the player spawned at
    // (x, z) standing on `feet_y` (grounded). Errors (invalid_argument):
    // world is null, non-finite spawn floats, or capsule creation failure.
    [[nodiscard]] static JCResult<JCSimulationStep> create(const JCCapsuleCollisionWorld *world,
                                                           float x = 0.0f, float z = 0.0f,
                                                           float feet_y = 0.0f);

    JCSimulationStep(const JCSimulationStep &) = delete;
    JCSimulationStep &operator=(const JCSimulationStep &) = delete;
    JCSimulationStep(JCSimulationStep &&) = default;
    JCSimulationStep &operator=(JCSimulationStep &&) = default;

    // The current fixed-clock tick; starts at 0 and advances by exactly 1
    // per successful step(). Never reads a wall clock (plan section 6.1).
    [[nodiscard]] std::uint64_t tick() const noexcept { return tick_; }

    // The current player state (event flags of the most recent step).
    [[nodiscard]] const JCPlayerState &player_state() const noexcept { return player_.state(); }

    // Advances ONE fixed tick per the twelve-phase order above. Inputs: one
    // JCInputFrame. Outputs: the post-step tick, player state and canonical
    // state_hash. Errors (invalid_argument): a non-finite player state
    // (nothing mutates; the tick does not advance).
    [[nodiscard]] JCResult<JCGameStepResult> step(const JCInputFrame &frame);

private:
    // Only create() constructs (it validates the world and the spawn state).
    explicit JCSimulationStep(JCPlayerController player) : player_(std::move(player)) {}

    std::uint64_t tick_ = 0;
    JCPlayerController player_;
};

} // namespace just_godot
