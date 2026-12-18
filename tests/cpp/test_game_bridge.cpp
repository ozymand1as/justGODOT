// Game bridge pure-seam tests (docs/playability-plan.md W0.2/W0.4/W0.5): the
// input quantization contract (jc_quantize_input_axis / jc_quantize_input_
// frame), the W0.6 menu-action name mapping (jc_game_menu_event_from_name)
// and the W0.5 replay packer/unpacker (jc_pack_input_frames /
// jc_unpack_input_frames) plus the replay-equality gate: two sessions stepped
// from the SAME packed frames produce identical tick, snapshot and state
// hash. Synthetic JCInputFrames and in-memory sessions only — no engine, no
// Godot runtime, no corpus, no wall clock, no randomness, no original assets.
// The Godot-facing JCGameBridge (Variant mapping over JCGameSession) is
// covered by the extension smoke test and godot/tests/test_game_bridge.gd;
// these tests only call the pure seam and never touch the engine interface
// (that would crash without a running Godot).
#include "extension/game_bridge.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <optional>
#include <vector>

using namespace just_godot;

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
