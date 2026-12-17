#include "runtime/player_controller.hpp"

#include <cmath>
#include <utility>

namespace just_godot {

namespace {

// Structured error factory for this library (same shape as the capsule
// controller's; source names the failing seam).
JCError player_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "player_controller";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// FNV-1a 64 offset basis / prime — the canonical diagnostics hash of the
// step-order phase 11 (plan section 6.1; "canonical state hash" spirit,
// scoped to this seam, labelled native).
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

} // namespace

// --- Player controller -------------------------------------------------------

JCResult<JCPlayerController> JCPlayerController::create(const JCCapsuleCollisionWorld *world) {
    // Inputs: the borrowed collision world. Outputs: a controller with the
    // decoded default capsule dimensions (section 7.10). Errors: world null
    // or capsule creation failure (forwarded from JCCapsuleController).
    if (world == nullptr) {
        return JCResult<JCPlayerController>::err(
            player_error(JCErrorCode::invalid_argument, "collision world pointer is null"));
    }
    auto made = JCCapsuleController::create(world);
    if (!made.has_value()) {
        return JCResult<JCPlayerController>::err(made.error());
    }
    JCPlayerController controller;
    controller.world_ = world;
    controller.capsule_ = std::move(made.value());
    return JCResult<JCPlayerController>::ok(std::move(controller));
}

void JCPlayerController::set_state(const JCPlayerState &state) noexcept {
    // Split the unified state into the capsule state; the event flags are
    // this controller's own bookkeeping (they describe the last step only).
    JCCapsuleState capsule_state;
    capsule_state.position = state.position;
    capsule_state.velocity = state.velocity;
    capsule_state.grounded = state.grounded;
    capsule_->set_state(capsule_state);
    state_ = state;
}

JCResult<JCPlayerState> JCPlayerController::step(const JCInputFrame &frame) {
    // Inputs: one quantized JCInputFrame (plan section 6.2 — the single
    // input bridge; live and replay share this call). The quantized axes are
    // ints and decode to finite floats by construction, so no frame-level
    // finiteness check is needed here; the capsule controller rejects any
    // non-finite CURRENT STATE with invalid_argument and mutates nothing.
    //
    // Conversion (decoded controller rules, section 7.10; the discrete
    // walk/run speeds and the jump impulse are decoded, the frame->input
    // mapping below is the documented native bridge):
    //  - move axes decode a/127.0f into the desired XZ direction; the
    //    controller normalizes the direction and applies walk 6.5 m/s
    //    (x1.75 with the run bit);
    //  - the jump bit requests +7.5 m/s (grounded only — capsule rule).
    JCCapsuleInput input;
    input.desired_direction = {static_cast<float>(frame.move_x) / 127.0f, 0.0f,
                               static_cast<float>(frame.move_z) / 127.0f};
    input.running = (frame.actions & kJCInputActionRun) != 0u;
    input.jump = (frame.actions & kJCInputActionJump) != 0u;

    auto stepped = capsule_->step(input);
    if (!stepped.has_value()) {
        // Forward the capsule error verbatim (source "capsule"): it already
        // names the non-finite component; nothing mutated.
        return JCResult<JCPlayerState>::err(stepped.error());
    }

    state_.position = stepped.value().state.position;
    state_.velocity = stepped.value().state.velocity;
    state_.grounded = stepped.value().state.grounded;
    state_.stepped_up = stepped.value().stepped_up;
    state_.snapped_down = stepped.value().snapped_down;
    state_.blocked = stepped.value().blocked;
    return JCResult<JCPlayerState>::ok(state_);
}

// --- Camera state helper (native composition of decoded constants) ----------

std::array<float, 3> jc_third_person_camera_position(const std::array<float, 3> &player_reference,
                                                     float yaw_radians, float side_sign) noexcept {
    // Native approximation (labelled; reference section 7.14 constants):
    // camera = reference - forward * back + right * side * side_sign + up.
    // Yaw convention: yaw = 0 faces +z; forward = (sin yaw, 0, cos yaw);
    // right = (cos yaw, 0, -sin yaw). No collision, no wall clock.
    const float sin_yaw = std::sin(yaw_radians);
    const float cos_yaw = std::cos(yaw_radians);
    return {
        player_reference[0] - sin_yaw * kJCCameraThirdPersonBack +
            cos_yaw * kJCCameraThirdPersonSide * side_sign,
        player_reference[1] + kJCCameraThirdPersonUp,
        player_reference[2] - cos_yaw * kJCCameraThirdPersonBack -
            sin_yaw * kJCCameraThirdPersonSide * side_sign,
    };
}

// --- The minimal deterministic fixed-tick simulation step -------------------

JCResult<JCSimulationStep> JCSimulationStep::create(const JCCapsuleCollisionWorld *world, float x,
                                                    float z, float feet_y) {
    // Inputs: the borrowed collision world and the spawn point (x, z) with
    // the feet at feet_y. Outputs: a simulation step at tick 0 with the
    // player standing (grounded) at the spawn. Errors (invalid_argument):
    // null world, non-finite spawn floats, or player creation failure.
    if (world == nullptr) {
        return JCResult<JCSimulationStep>::err(
            player_error(JCErrorCode::invalid_argument, "collision world pointer is null"));
    }
    if (!std::isfinite(x) || !std::isfinite(z) || !std::isfinite(feet_y)) {
        return JCResult<JCSimulationStep>::err(
            player_error(JCErrorCode::invalid_argument, "spawn position component is non-finite"));
    }
    auto player = JCPlayerController::create(world);
    if (!player.has_value()) {
        return JCResult<JCSimulationStep>::err(player.error());
    }
    JCPlayerState spawn;
    spawn.position = {x, feet_y + player.value().feet_offset(), z};
    spawn.grounded = true;
    player.value().set_state(spawn);
    return JCResult<JCSimulationStep>::ok(JCSimulationStep(std::move(player.value())));
}

JCResult<JCGameStepResult> JCSimulationStep::step(const JCInputFrame &frame) {
    // The twelve phases of plan section 6.1, in order. Phases 1, 3 (player
    // only) and 11 are implemented; the rest are documented no-op seams
    // (see the class contract for owners). No allocation, no wall clock, no
    // map iteration — deterministic by construction.
    JCGameStepResult result;

    // Phase 1: consume one quantized JCInputFrame — done (the frame
    // parameter IS the consumed frame; quantized by construction).

    // Phase 2: mission token/command boundary — NO-OP seam (MissionRuntime
    // wiring is a later increment; the tick boundary here matches
    // kJCGameTicksPerSecond = kMissionTicksPerSecond = 120).

    // Phase 3: player and agent controllers — player implemented.
    auto stepped = player_.step(frame);
    if (!stepped.has_value()) {
        // Non-finite state (or capsule rejection): forward the error and
        // mutate nothing — the tick does NOT advance on a rejected step.
        return JCResult<JCGameStepResult>::err(stepped.error());
    }
    // Agent controllers — NO-OP seam (next-steps step 4).

    // Phases 4-10: AI decisions + spawn commands, vehicle controllers,
    // projectiles/effects, the stable-ordinal physics step (the player's own
    // motion already ran inside phase 3), outcomes/deaths/health/tokens,
    // animation cursors and the checkpoint request service — all NO-OP
    // seams with documented owners (later steps; see the class contract).

    // Phase 11: canonical diagnostics/hash sampling. The tick advances by
    // exactly one per successful step (plan section 6.1 fixed clock), and
    // the hash covers (post-step tick, player state bytes, event flags).
    ++tick_;
    result.tick = tick_;
    result.player = stepped.value();
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed(hash, &result.tick, sizeof(result.tick));
    hash = fnv_feed(hash, result.player.position.data(),
                    result.player.position.size() * sizeof(float));
    hash = fnv_feed(hash, result.player.velocity.data(),
                    result.player.velocity.size() * sizeof(float));
    const unsigned char flags = static_cast<unsigned char>(
        (result.player.grounded ? 1u : 0u) | (result.player.stepped_up ? 2u : 0u) |
        (result.player.snapped_down ? 4u : 0u) | (result.player.blocked ? 8u : 0u));
    hash = fnv_feed(hash, &flags, sizeof(flags));
    result.state_hash = hash;

    // Phase 12: visual interpolation state — NO-OP seam (rendering
    // interpolates only; never mutates simulation).

    return JCResult<JCGameStepResult>::ok(result);
}

} // namespace just_godot
