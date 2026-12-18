// Game bridge pure-seam tests (docs/playability-plan.md W0.2/W0.4/W0.5 +
// W4.2): the input quantization contract (jc_quantize_input_axis /
// jc_quantize_input_frame), the W0.6 menu-action name mapping
// (jc_game_menu_event_from_name), the W0.5 replay packer/unpacker
// (jc_pack_input_frames / jc_unpack_input_frames) plus the replay-equality
// gate: two sessions stepped from the SAME packed frames produce identical
// tick, snapshot and state hash, and the W4.2 camera seam
// (jc_camera_desired_position: the pitch = 0 identity with the decoded
// helper, the fixed-radius pitch orbit, the pitch clamp, the first-person
// eye variant and the total/deterministic contract). Synthetic JCInputFrames
// and in-memory sessions only — no engine, no Godot runtime, no corpus, no
// wall clock, no randomness, no original assets.
// The Godot-facing JCGameBridge (Variant mapping over JCGameSession) is
// covered by the extension smoke test and godot/tests/test_game_bridge.gd;
// these tests only call the pure seam and never touch the engine interface
// (that would crash without a running Godot).
#include "extension/game_bridge.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// One synthetic input frame with every field set (the quantized value type
// carries no ownership; the replay layout reads it verbatim).
JCInputFrame make_frame(std::uint32_t actions, std::int8_t move_x, std::int8_t move_z,
                        std::int8_t look_pitch, std::int8_t look_yaw) {
    JCInputFrame frame;
    frame.actions = actions;
    frame.move_x = move_x;
    frame.move_z = move_z;
    frame.look_pitch = look_pitch;
    frame.look_yaw = look_yaw;
    return frame;
}

// Value equality on two input frames (JCInputFrame is a plain struct with no
// operator==; the replay round-trip gate compares field by field).
bool frame_equal(const JCInputFrame &lhs, const JCInputFrame &rhs) noexcept {
    return lhs.actions == rhs.actions && lhs.move_x == rhs.move_x && lhs.move_z == rhs.move_z &&
           lhs.look_pitch == rhs.look_pitch && lhs.look_yaw == rhs.look_yaw;
}

// A session moved to the Playing flow state WITHOUT any mission (the
// test-9 semantics: stepping is safe, the tick advances, no mission state
// changes). Errors abort the test — every transition here is a documented
// valid edge.
std::unique_ptr<JCGameSession> make_playing_session() {
    auto created = JCGameSession::create();
    REQUIRE(created.has_value());
    JCGameSession *session = created.value().get();
    REQUIRE(session->transition(JCGameEvent::boot_complete).has_value());
    REQUIRE(session->transition(JCGameEvent::start_loading).has_value());
    REQUIRE(session->transition(JCGameEvent::loading_complete).has_value());
    REQUIRE(session->flow_state() == JCGameFlowState::Playing);
    return std::move(created.value());
}

} // namespace

// --- W0.4 quantization contract -------------------------------------------------

TEST_CASE("game bridge: axis quantization follows the lroundf(v * 127) clamped contract") {
    REQUIRE(jc_quantize_input_axis(0.0f) == 0);
    REQUIRE(jc_quantize_input_axis(1.0f) == 127);
    REQUIRE(jc_quantize_input_axis(-1.0f) == -127);
    // Out-of-range magnitudes clamp (never wrap, never reject).
    REQUIRE(jc_quantize_input_axis(2.0f) == 127);
    REQUIRE(jc_quantize_input_axis(-4.0f) == -127);
    // lroundf rounds half away from zero: 0.5 * 127 = 63.5 -> 64.
    REQUIRE(jc_quantize_input_axis(0.5f) == 64);
    REQUIRE(jc_quantize_input_axis(-0.5f) == -64);
    // Small magnitudes round to the nearest signed byte.
    REQUIRE(jc_quantize_input_axis(0.25f) == 32); // 31.75 -> 32
    REQUIRE(jc_quantize_input_axis(-0.25f) == -32);
    // Non-finite axes decay to 0 (labelled native policy).
    REQUIRE(jc_quantize_input_axis(std::numeric_limits<float>::quiet_NaN()) == 0);
    REQUIRE(jc_quantize_input_axis(std::numeric_limits<float>::infinity()) == 0);
    REQUIRE(jc_quantize_input_axis(-std::numeric_limits<float>::infinity()) == 0);
}

TEST_CASE("game bridge: sample quantization maps every field into the frame") {
    const JCGameInputSample sample{1.0f, -1.0f, 0.5f, -0.5f,
                                   kJCInputActionJump | kJCInputActionRun};
    const JCInputFrame frame = jc_quantize_input_frame(sample);
    REQUIRE(frame.actions == (kJCInputActionJump | kJCInputActionRun));
    REQUIRE(frame.move_x == 127);
    REQUIRE(frame.move_z == -127);
    REQUIRE(frame.look_pitch == 64);
    REQUIRE(frame.look_yaw == -64);

    // The default sample quantizes to the neutral frame.
    const JCInputFrame neutral = jc_quantize_input_frame(JCGameInputSample{});
    REQUIRE(neutral.actions == 0);
    REQUIRE(neutral.move_x == 0);
    REQUIRE(neutral.move_z == 0);
    REQUIRE(neutral.look_pitch == 0);
    REQUIRE(neutral.look_yaw == 0);
}

// --- W0.6 menu-action mapping ------------------------------------------------------

TEST_CASE("game bridge: menu action names map to the six flow events") {
    REQUIRE(jc_game_menu_event_from_name("boot_complete") == JCGameEvent::boot_complete);
    REQUIRE(jc_game_menu_event_from_name("start_loading") == JCGameEvent::start_loading);
    REQUIRE(jc_game_menu_event_from_name("loading_complete") == JCGameEvent::loading_complete);
    REQUIRE(jc_game_menu_event_from_name("mission_complete") == JCGameEvent::mission_complete);
    REQUIRE(jc_game_menu_event_from_name("mission_failed") == JCGameEvent::mission_failed);
    REQUIRE(jc_game_menu_event_from_name("to_front_end") == JCGameEvent::to_front_end);

    // Any other name (including the empty one) is nullopt — the bridge turns
    // that into a structured invalid_argument error.
    REQUIRE_FALSE(jc_game_menu_event_from_name("").has_value());
    REQUIRE_FALSE(jc_game_menu_event_from_name("Boot_Complete").has_value());
    REQUIRE_FALSE(jc_game_menu_event_from_name("jump").has_value());
}

// --- W0.5 replay packer/unpacker ----------------------------------------------------

TEST_CASE("game bridge: replay frames pack in the documented 8-byte layout") {
    const std::vector<JCInputFrame> frames = {
        make_frame(0x12345678u, -1, 127, -127, 0),
    };
    const std::vector<std::uint8_t> packed = jc_pack_input_frames(frames);
    REQUIRE(packed.size() == kJCReplayFrameSize);
    // actions: little-endian u32.
    REQUIRE(packed[0] == 0x78);
    REQUIRE(packed[1] == 0x56);
    REQUIRE(packed[2] == 0x34);
    REQUIRE(packed[3] == 0x12);
    // axes: signed bytes, verbatim.
    REQUIRE(packed[4] == 0xFF); // -1
    REQUIRE(packed[5] == 0x7F); // 127
    REQUIRE(packed[6] == 0x81); // -127
    REQUIRE(packed[7] == 0x00);

    // The empty span packs to the empty buffer.
    REQUIRE(jc_pack_input_frames({}).empty());
}

TEST_CASE("game bridge: replay unpack round-trips every field and rejects bad sizes") {
    const std::vector<JCInputFrame> frames = {
        make_frame(0u, 0, 0, 0, 0),
        make_frame(kJCInputActionAttack | kJCInputActionCrouch, 42, -43, 44, -45),
        make_frame(0xFFFFFFFFu, -128, 127, -128, 127),
    };
    const auto unpacked = jc_unpack_input_frames(jc_pack_input_frames(frames));
    REQUIRE(unpacked.has_value());
    REQUIRE(unpacked.value().size() == frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        REQUIRE(frame_equal(unpacked.value()[i], frames[i]));
    }

    // A length that is not a multiple of the frame size is a malformed error
    // (truncation or trailing bytes); nothing is returned.
    std::vector<std::uint8_t> truncated = jc_pack_input_frames(frames);
    truncated.pop_back();
    const auto rejected = jc_unpack_input_frames(truncated);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().code == JCErrorCode::malformed);

    // Empty bytes unpack to an empty frame list (a valid empty replay).
    const auto empty = jc_unpack_input_frames({});
    REQUIRE(empty.has_value());
    REQUIRE(empty.value().empty());
}

// --- W0.5 replay equality gate ----------------------------------------------------------

TEST_CASE("game bridge: two sessions from the same packed frames give identical tick and hash") {
    // One deterministic frame sequence (the pattern the session tests use):
    // axes sweep the quantized range, action bits rotate through the known
    // set. Built as Samples so the quantization contract is part of the path.
    std::vector<JCInputFrame> frames;
    for (std::uint64_t i = 0; i < 64; ++i) {
        const float phase = static_cast<float>(static_cast<int64_t>(i) % 16) / 15.0f - 1.0f;
        JCGameInputSample sample;
        sample.move_x = phase;
        sample.move_z = -phase;
        sample.look_pitch = phase * 0.5f;
        sample.look_yaw = -phase * 0.5f;
        sample.action_bits = (static_cast<std::uint32_t>(i) & kJCGameAllInputActions);
        frames.push_back(jc_quantize_input_frame(sample));
    }
    const std::vector<std::uint8_t> replay = jc_pack_input_frames(frames);

    // Two independent sessions, each unpacking the SAME replay bytes and
    // stepping the same frame count.
    auto first = make_playing_session();
    auto second = make_playing_session();
    const auto first_frames = jc_unpack_input_frames(replay);
    const auto second_frames = jc_unpack_input_frames(replay);
    REQUIRE(first_frames.has_value());
    REQUIRE(second_frames.has_value());

    JCGameSnapshot last_first;
    JCGameSnapshot last_second;
    for (const JCInputFrame &frame : first_frames.value()) {
        auto stepped = first->step(frame);
        REQUIRE(stepped.has_value());
        last_first = stepped.value();
    }
    for (const JCInputFrame &frame : second_frames.value()) {
        auto stepped = second->step(frame);
        REQUIRE(stepped.has_value());
        last_second = stepped.value();
    }

    REQUIRE(first->tick() == 64);
    REQUIRE(second->tick() == 64);
    REQUIRE(last_first.tick == last_second.tick);
    REQUIRE(last_first.state_hash == last_second.state_hash);
    REQUIRE(last_first.state_hash != 0);
    REQUIRE(jc_player_state_equal(last_first.player, last_second.player));
    REQUIRE(last_first == last_second);

    // A perturbed replay diverges: flipping one action bit changes the final
    // hash (the determinism gate's other half).
    auto perturbed = make_playing_session();
    std::vector<std::uint8_t> flipped = replay;
    flipped[0] = static_cast<std::uint8_t>(flipped[0] ^ 0x01u); // first frame actions bit 0 (jump)
    const auto flipped_frames = jc_unpack_input_frames(flipped);
    REQUIRE(flipped_frames.has_value());
    JCGameSnapshot last_perturbed;
    for (const JCInputFrame &frame : flipped_frames.value()) {
        auto stepped = perturbed->step(frame);
        REQUIRE(stepped.has_value());
        last_perturbed = stepped.value();
    }
    REQUIRE(last_perturbed.state_hash != last_first.state_hash);
}

// --- W0.4 native action-bit set (additive extension) --------------------------------

TEST_CASE(
    "game bridge: the native action bit set adds aim/enter-exit/use/reload/pause additively") {
    // The original four bits keep their values (byte compatibility: replay
    // files and frames written against the original set stay valid).
    REQUIRE(kJCInputActionJump == (1u << 0));
    REQUIRE(kJCInputActionRun == (1u << 1));
    REQUIRE(kJCInputActionCrouch == (1u << 2));
    REQUIRE(kJCInputActionAttack == (1u << 3));
    // The W0.4 additions are distinct bits in the documented order.
    REQUIRE(kJCInputActionAim == (1u << 4));
    REQUIRE(kJCInputActionEnterExit == (1u << 5));
    REQUIRE(kJCInputActionUse == (1u << 6));
    REQUIRE(kJCInputActionReload == (1u << 7));
    REQUIRE(kJCInputActionPause == (1u << 8));
    // Every bit (old and new) is in the allowed-inputs universe, and the
    // universe is exactly their union.
    const std::uint32_t union_of_bits =
        kJCInputActionJump | kJCInputActionRun | kJCInputActionCrouch | kJCInputActionAttack |
        kJCInputActionAim | kJCInputActionEnterExit | kJCInputActionUse | kJCInputActionReload |
        kJCInputActionPause;
    REQUIRE(kJCGameAllInputActions == union_of_bits);
    // The allowed-inputs table covers the new bits: Playing with no blocking
    // sub-state allows every known bit; any blocking sub-state allows none.
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstateNone) ==
            union_of_bits);
    REQUIRE(jc_game_allowed_actions(JCGameFlowState::Playing, kJCGameSubstatePaused) == 0);
    // An old-bits-only frame passes the filter unchanged (backward compat).
    const JCInputFrame legacy =
        make_frame(kJCInputActionJump | kJCInputActionAttack, 10, -10, 5, -5);
    const JCInputFrame filtered =
        jc_game_filter_frame(JCGameFlowState::Playing, kJCGameSubstateNone, legacy);
    REQUIRE(frame_equal(filtered, legacy));
}

TEST_CASE("game session: the pause bit toggles the pause substate and gates subsequent frames") {
    auto session = make_playing_session();
    REQUIRE(session->substates() == kJCGameSubstateNone);

    // Baseline: a move frame moves the player (the capsule controller runs on
    // the session's empty collision world; +z is the simulation forward).
    auto moved = session->step(make_frame(kJCInputActionRun, 0, 127, 0, 0));
    REQUIRE(moved.has_value());
    const float baseline_z = moved.value().player.position[2];
    REQUIRE(baseline_z > 0.0f);

    // Rising edge of the pause bit toggles kJCGameSubstatePaused on. Holding
    // the bit for further frames does NOT toggle again (rising edge only).
    auto paused = session->step(make_frame(kJCInputActionPause, 0, 0, 0, 0));
    REQUIRE(paused.has_value());
    REQUIRE((paused.value().substates & kJCGameSubstatePaused) != 0);
    auto still_paused = session->step(make_frame(kJCInputActionPause, 0, 0, 0, 0));
    REQUIRE(still_paused.has_value());
    REQUIRE((still_paused.value().substates & kJCGameSubstatePaused) != 0);

    // While paused, simulation input is gated: a move frame adds no
    // horizontal motion (the filter zeroes actions and axes; gravity keeps
    // integrating vertically, so the gate is asserted on the horizontal
    // plane — x/z position and x/z velocity are untouched).
    const JCPlayerState gated = still_paused.value().player;
    auto gated_step = session->step(make_frame(kJCInputActionRun, 0, 127, 0, 0));
    REQUIRE(gated_step.has_value());
    REQUIRE(gated_step.value().player.position[0] == gated.position[0]);
    REQUIRE(gated_step.value().player.position[2] == gated.position[2]);
    REQUIRE(gated_step.value().player.velocity[0] == gated.velocity[0]);
    REQUIRE(gated_step.value().player.velocity[2] == gated.velocity[2]);
    REQUIRE(gated_step.value().player.grounded == gated.grounded);
    // The pause bit itself still reaches the session while paused (it is a
    // session control bit consumed before the filter — or it could never
    // unpause): the next rising edge toggles the substate off.
    auto released = session->step(make_frame(0, 0, 0, 0, 0));
    REQUIRE(released.has_value());
    auto unpaused = session->step(make_frame(kJCInputActionPause, 0, 0, 0, 0));
    REQUIRE(unpaused.has_value());
    REQUIRE((unpaused.value().substates & kJCGameSubstatePaused) == 0);

    // Movement resumes after unpause (the gate was real, not a stop).
    auto resumed = session->step(make_frame(kJCInputActionRun, 0, 127, 0, 0));
    REQUIRE(resumed.has_value());
    REQUIRE(resumed.value().player.position[2] > gated_step.value().player.position[2]);
}

TEST_CASE("game bridge: replay with the new action bits stays session-equal") {
    // The replay-equality gate re-run with frames whose action bits live in
    // the W0.4 addition range (aim/use/reload/enter-exit/pause-free: the
    // pause bit would toggle substates identically on both sessions, but the
    // simulation-action bits are the point here).
    std::vector<JCInputFrame> frames;
    for (std::uint64_t i = 0; i < 32; ++i) {
        JCGameInputSample sample;
        sample.move_x = (static_cast<float>(static_cast<int64_t>(i) % 8) - 3.5f) / 4.0f;
        sample.move_z = 0.75f;
        sample.action_bits =
            static_cast<std::uint32_t>((kJCInputActionAim | kJCInputActionUse |
                                        kJCInputActionReload | kJCInputActionEnterExit) &
                                       ~(static_cast<std::uint32_t>(i) >> 2));
        frames.push_back(jc_quantize_input_frame(sample));
    }
    const std::vector<std::uint8_t> replay = jc_pack_input_frames(frames);

    auto first = make_playing_session();
    auto second = make_playing_session();
    const auto first_frames = jc_unpack_input_frames(replay);
    const auto second_frames = jc_unpack_input_frames(replay);
    REQUIRE(first_frames.has_value());
    REQUIRE(second_frames.has_value());
    JCGameSnapshot last_first;
    JCGameSnapshot last_second;
    for (const JCInputFrame &frame : first_frames.value()) {
        auto stepped = first->step(frame);
        REQUIRE(stepped.has_value());
        last_first = stepped.value();
    }
    for (const JCInputFrame &frame : second_frames.value()) {
        auto stepped = second->step(frame);
        REQUIRE(stepped.has_value());
        last_second = stepped.value();
    }
    REQUIRE(last_first.tick == 32);
    REQUIRE(last_first == last_second);
    REQUIRE(last_first.state_hash != 0);
}

// --- W4.2 camera seam (jc_camera_desired_position) -------------------------------

TEST_CASE("camera seam: third-person pitch 0 reproduces the decoded helper exactly") {
    // The pitch = 0 identity is exact (the seam short-circuits to
    // jc_third_person_camera_position — no atan2/sin round-trip).
    const std::array<float, 3> reference{1.5f, 2.5f, -3.5f};
    const float yaws[] = {0.0f, 1.0471975512f, 1.5707963268f, 3.1415926536f, -2.0f, 2.5f};
    for (float yaw : yaws) {
        for (float side : {1.0f, -1.0f}) {
            const auto seam =
                jc_camera_desired_position(reference, yaw, 0.0f, JCCameraMode::third_person, side);
            const auto helper = jc_third_person_camera_position(reference, yaw, side);
            REQUIRE(seam == helper);
        }
    }
}

TEST_CASE("camera seam: pitch orbits the camera around the reference on the fixed radius") {
    const std::array<float, 3> reference{0.0f, 1.0f, 0.0f};
    const float yaw = 0.7f;
    const auto base = jc_camera_desired_position(reference, yaw, 0.0f);
    const float orbit = std::sqrt(kJCCameraThirdPersonBack * kJCCameraThirdPersonBack +
                                  kJCCameraThirdPersonSide * kJCCameraThirdPersonSide +
                                  kJCCameraThirdPersonUp * kJCCameraThirdPersonUp);
    const float base_horizontal = std::sqrt((base[0] - reference[0]) * (base[0] - reference[0]) +
                                            (base[2] - reference[2]) * (base[2] - reference[2]));

    // Positive pitch orbits the camera UP: the orbit radius is preserved,
    // the height grows and the horizontal distance shrinks.
    const auto up = jc_camera_desired_position(reference, yaw, 0.5f);
    const float up_radius = std::sqrt((up[0] - reference[0]) * (up[0] - reference[0]) +
                                      (up[1] - reference[1]) * (up[1] - reference[1]) +
                                      (up[2] - reference[2]) * (up[2] - reference[2]));
    REQUIRE(up_radius == Approx(orbit).epsilon(0.0001f));
    REQUIRE(up[1] > base[1]);
    const float up_horizontal = std::sqrt((up[0] - reference[0]) * (up[0] - reference[0]) +
                                          (up[2] - reference[2]) * (up[2] - reference[2]));
    REQUIRE(up_horizontal < base_horizontal);

    // Negative pitch orbits the camera DOWN (toward the reference height).
    const auto down = jc_camera_desired_position(reference, yaw, -0.5f);
    const float down_radius = std::sqrt((down[0] - reference[0]) * (down[0] - reference[0]) +
                                        (down[1] - reference[1]) * (down[1] - reference[1]) +
                                        (down[2] - reference[2]) * (down[2] - reference[2]));
    REQUIRE(down_radius == Approx(orbit).epsilon(0.0001f));
    REQUIRE(down[1] < base[1]);

    // The shoulder/back ratio is preserved: the horizontal offset direction
    // is unchanged by pitch (the orbit keeps the shoulder alignment).
    REQUIRE(up[0] - reference[0] ==
            Approx((base[0] - reference[0]) * (up_horizontal / base_horizontal)).epsilon(0.001f));
}

TEST_CASE("camera seam: pitch clamps at the documented limit") {
    const std::array<float, 3> reference{0.0f, 0.0f, 0.0f};
    // kJCCameraMaxPitch is the seam's own clamp (labelled native policy).
    REQUIRE(kJCCameraMaxPitch == Approx(1.35f));
    REQUIRE(jc_camera_desired_position(reference, 0.3f, 10.0f) ==
            jc_camera_desired_position(reference, 0.3f, kJCCameraMaxPitch));
    REQUIRE(jc_camera_desired_position(reference, 0.3f, -10.0f) ==
            jc_camera_desired_position(reference, 0.3f, -kJCCameraMaxPitch));
}

TEST_CASE("camera seam: the first-person variant sits at the eye constants") {
    const std::array<float, 3> reference{0.0f, 0.0f, 0.0f};
    // Yaw 0, pitch 0: the eye is kJCCameraFirstPersonUp above and
    // kJCCameraFirstPersonBack behind the reference (-z).
    const auto level =
        jc_camera_desired_position(reference, 0.0f, 0.0f, JCCameraMode::first_person);
    REQUIRE(level[0] == Approx(0.0f));
    REQUIRE(level[1] == Approx(kJCCameraFirstPersonUp));
    REQUIRE(level[2] == Approx(-kJCCameraFirstPersonBack));

    // Yaw pi/2: the eye pulls back along +x's behind (-x). The z lane is
    // cos(pi/2) * back — 2e-8 in float, not exact zero (margin compare).
    const auto turned =
        jc_camera_desired_position(reference, 1.5707963268f, 0.0f, JCCameraMode::first_person);
    REQUIRE(turned[0] == Approx(-kJCCameraFirstPersonBack).epsilon(0.0001f));
    REQUIRE(turned[1] == Approx(kJCCameraFirstPersonUp));
    REQUIRE(turned[2] == Approx(0.0f).margin(0.0001f));

    // Pitched look: the eye pulls back along the pitched look direction
    // (yaw 0: look = (0, sin pitch, cos pitch)).
    const float pitch = 0.6f;
    const auto pitched =
        jc_camera_desired_position(reference, 0.0f, pitch, JCCameraMode::first_person);
    REQUIRE(pitched[0] == Approx(0.0f));
    REQUIRE(pitched[1] ==
            Approx(kJCCameraFirstPersonUp - kJCCameraFirstPersonBack * std::sin(pitch)));
    REQUIRE(pitched[2] == Approx(-kJCCameraFirstPersonBack * std::cos(pitch)));
}

TEST_CASE("camera seam: non-finite inputs propagate and identical inputs are deterministic") {
    const std::array<float, 3> reference{0.0f, 1.0f, 0.0f};
    // Total contract (same as the decoded helper): non-finite inputs
    // propagate non-finite outputs — the rig guards its own inputs.
    const auto nan_yaw =
        jc_camera_desired_position(reference, std::numeric_limits<float>::quiet_NaN(), 0.0f);
    REQUIRE(std::isnan(nan_yaw[0]));
    const auto nan_pitch = jc_camera_desired_position(
        reference, 0.0f, std::numeric_limits<float>::quiet_NaN(), JCCameraMode::first_person);
    REQUIRE(std::isnan(nan_pitch[1]));

    // Determinism: pure arithmetic — identical inputs, bit-identical outputs.
    for (JCCameraMode mode : {JCCameraMode::third_person, JCCameraMode::first_person}) {
        const auto first = jc_camera_desired_position(reference, 1.1f, -0.4f, mode);
        const auto second = jc_camera_desired_position(reference, 1.1f, -0.4f, mode);
        REQUIRE(first == second);
    }
}
