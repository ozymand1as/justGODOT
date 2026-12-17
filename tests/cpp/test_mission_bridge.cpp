#include "extension/mission_bridge.hpp"

#include "mission/mission_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// JCMissionSession seam tests (docs/implementation-plan.md sections 1.3/6.3).
// Synthetic Raw Property mission bytes only — no corpus, no Godot, no wall
// clock, no randomness. The Godot-facing JCMissionBridge Dictionary mapping is
// covered by the headless extension smoke test.

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- Synthetic Raw Property builders (same idiom as the mission reader tests)

void push_u8(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void push_u16(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
}

void push_u32(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
    push_u8(bytes, value >> 16);
    push_u8(bytes, value >> 24);
}

void push_f32(Bytes &bytes, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    push_u32(bytes, bits);
}

void push_ascii(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

// Variant payloads: string (type 3) and Float32 (type 2).
Bytes var_string(std::string_view text) {
    Bytes bytes;
    push_u8(bytes, 3);
    push_u16(bytes, static_cast<std::uint32_t>(text.size()));
    push_ascii(bytes, text);
    return bytes;
}

Bytes var_float(float value) {
    Bytes bytes;
    push_u8(bytes, 2);
    push_f32(bytes, value);
    return bytes;
}

struct HashedField {
    std::uint32_t id = 0;
    Bytes variant;
};

// A root node whose fields live in one hashed child node, mirroring the
// shipped mission layout (fields nested one level below the root).
Bytes mission_root(const std::vector<HashedField> &fields) {
    Bytes inner;
    push_u8(inner, 1);  // section_count
    push_u16(inner, 5); // type 5: hashed variants
    push_u16(inner, static_cast<std::uint32_t>(fields.size()));
    for (const HashedField &field : fields) {
        push_u32(inner, field.id);
        const Bytes &variant = field.variant;
        inner.insert(inner.end(), variant.begin(), variant.end());
    }
    Bytes outer;
    push_u8(outer, 1);  // section_count
    push_u16(outer, 4); // type 4: hashed children
    push_u16(outer, 1);
    push_u32(outer, 0x1FF2AF9AU); // arbitrary hashed child id
    outer.insert(outer.end(), inner.begin(), inner.end());
    return outer;
}

Bytes class_field(std::string_view class_name) {
    return var_string(class_name);
}

HashedField hashed_field(std::uint32_t id, Bytes variant) {
    return HashedField{id, std::move(variant)};
}

// The shared synthetic mission: four roots in fixed order.
//  0: CObjective     key "smoke_key", add "smoke_add_1", complete "smoke_done"
//  1: CAgentSpawnPoint template "smoke_agent.ee", no spawn trigger (present)
//  2: CDialog        sound "smoke_line.sob", start "smoke_talk"
//  3: CTimerObject   listen "smoke_listen", fire "smoke_fired", delay 0.5 s
Bytes synthetic_mission_bytes() {
    Bytes bytes;
    const Bytes objective = mission_root({
        hashed_field(mission_property::kClassId, class_field("CObjective")),
        hashed_field(mission_property::kObjectiveKeyId, var_string("smoke_key")),
        hashed_field(mission_property::kObjectiveAddId, var_string("smoke_add_1")),
        hashed_field(mission_property::kObjectiveCompleteId, var_string("smoke_done")),
    });
    const Bytes spawn = mission_root({
        hashed_field(mission_property::kClassId, class_field("CAgentSpawnPoint")),
        hashed_field(mission_property::kSpawnTemplateId, var_string("smoke_agent.ee")),
    });
    const Bytes dialog = mission_root({
        hashed_field(mission_property::kClassId, class_field("CDialog")),
        hashed_field(mission_property::kDialogSoundId, var_string("smoke_line.sob")),
        hashed_field(mission_property::kDialogStartId, var_string("smoke_talk")),
    });
    const Bytes timer = mission_root({
        hashed_field(mission_property::kClassId, class_field("CTimerObject")),
        hashed_field(mission_property::kTimerListenId, var_string("smoke_listen")),
        hashed_field(mission_property::kTimerFireId, var_string("smoke_fired")),
        hashed_field(mission_property::kTimerDelayId, var_float(0.5f)),
    });
    bytes.insert(bytes.end(), objective.begin(), objective.end());
    bytes.insert(bytes.end(), spawn.begin(), spawn.end());
    bytes.insert(bytes.end(), dialog.begin(), dialog.end());
    bytes.insert(bytes.end(), timer.begin(), timer.end());
    return bytes;
}

std::span<const std::uint8_t> span_of(const Bytes &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

MissionToken make_token(std::string_view text, std::uint64_t tick = 0) {
    MissionToken token;
    token.text = std::string(text);
    token.tick = tick;
    return token;
}

} // namespace

TEST_CASE("mission bridge session loads a synthetic mission with counts", "[mission-bridge]") {
    JCMissionSession session;
    REQUIRE_FALSE(session.loaded());
    REQUIRE(session.state_hash() == 0);
    REQUIRE(session.tick() == 0);
    REQUIRE(session.start_level().empty());
    REQUIRE(session.advance(10).empty());
    REQUIRE(session.process_token(make_token("anything")).empty());
    REQUIRE(session.unhandled_report().tokens.empty());
    session.reset(); // no-op while unloaded

    const Bytes bytes = synthetic_mission_bytes();
    const JCMissionLoadOutcome outcome = session.load_mission(span_of(bytes));
    REQUIRE(outcome.ok);
    REQUIRE(outcome.error.reason.empty());
    REQUIRE(outcome.object_count == 4);
    REQUIRE(outcome.objective_count == 1);
    REQUIRE(session.loaded());
}

TEST_CASE("mission bridge session fails cleanly on malformed bytes", "[mission-bridge]") {
    JCMissionSession session;
    // Load a valid mission first, then a malformed payload: the failure must
    // leave the session unloaded (no stale mixture) and report a structured
    // error — never a crash.
    const Bytes good = synthetic_mission_bytes();
    REQUIRE(session.load_mission(span_of(good)).ok);

    const Bytes truncated = {0x01, 0x05}; // one section promised, header cut short
    const JCMissionLoadOutcome outcome = session.load_mission(span_of(truncated));
    REQUIRE_FALSE(outcome.ok);
    REQUIRE_FALSE(session.loaded());
    REQUIRE(session.state_hash() == 0);
    REQUIRE_FALSE(outcome.error.reason.empty());
    REQUIRE(outcome.error.source == "mission");
    REQUIRE(session.start_level().empty());

    // Empty bytes are valid: an empty mission, not an error.
    const Bytes empty;
    const JCMissionLoadOutcome empty_outcome = session.load_mission(span_of(empty));
    REQUIRE(empty_outcome.ok);
    REQUIRE(empty_outcome.object_count == 0);
    REQUIRE(empty_outcome.objective_count == 0);
}

TEST_CASE("mission bridge session start_level emits present spawns", "[mission-bridge]") {
    JCMissionSession session;
    const Bytes bytes = synthetic_mission_bytes();
    REQUIRE(session.load_mission(span_of(bytes)).ok);

    const std::vector<WorldCommand> commands = session.start_level();
    REQUIRE(commands.size() == 1);
    const WorldCommand &spawn = commands[0];
    REQUIRE(spawn.kind == WorldCommandKind::spawn_agent);
    REQUIRE(spawn.subject == "smoke_agent.ee");
    REQUIRE(spawn.source_object == 1); // CAgentSpawnPoint root index
    REQUIRE(spawn.tick == 0);
    REQUIRE(spawn.sequence == 0);
    REQUIRE(std::string(jc_world_command_kind_name(spawn.kind)) == "spawn_agent");

    // Idempotent through the VM: a second call emits nothing.
    REQUIRE(session.start_level().empty());
}

TEST_CASE("mission bridge session processes tokens and emits commands", "[mission-bridge]") {
    JCMissionSession session;
    const Bytes bytes = synthetic_mission_bytes();
    REQUIRE(session.load_mission(span_of(bytes)).ok);

    // Dialog start emits play_audio with the dialog's sound asset.
    const std::vector<WorldCommand> talk = session.process_token(make_token("smoke_talk"));
    REQUIRE(talk.size() == 1);
    REQUIRE(talk[0].kind == WorldCommandKind::play_audio);
    REQUIRE(talk[0].subject == "smoke_line.sob");
    REQUIRE(talk[0].source_object == 2); // CDialog root index
    REQUIRE(talk[0].sequence == 0);

    // Objective add and timer listen change state without emitting commands.
    REQUIRE(session.process_token(make_token("smoke_add_1")).empty());
    REQUIRE(session.process_token(make_token("smoke_listen")).empty());

    // An unknown token is handled-rejected nowhere: retained in full.
    REQUIRE(session.process_token(make_token("bogus")).empty());
    const MissionUnhandledReport &report = session.unhandled_report();
    REQUIRE(report.tokens.size() == 1);
    REQUIRE(report.tokens[0].token == make_token("bogus"));
    REQUIRE(report.tokens[0].system == "unknown");
    REQUIRE(report.counts_by_system.at("unknown") == 1);
}

TEST_CASE("mission bridge session advance fires timers on the fixed clock", "[mission-bridge]") {
    JCMissionSession session;
    const Bytes bytes = synthetic_mission_bytes();
    REQUIRE(session.load_mission(span_of(bytes)).ok);
    REQUIRE(session.process_token(make_token("smoke_listen")).empty());

    // Delay 0.5 s at 120 Hz = 60 ticks; one tick short changes nothing.
    REQUIRE(session.advance(59).empty());
    REQUIRE(session.tick() == 59);

    // The timer fires: its fire token chains through the pending queue and is
    // retained unhandled (no list matches "smoke_fired"), in full.
    REQUIRE(session.advance(1).empty());
    REQUIRE(session.tick() == 60);
    const MissionUnhandledReport &report = session.unhandled_report();
    REQUIRE(report.tokens.size() == 1);
    REQUIRE(report.tokens[0].token.text == "smoke_fired");
    REQUIRE(report.tokens[0].token.tick == 60);
    REQUIRE(report.tokens[0].system == "unknown");
}

TEST_CASE("mission bridge session hash is stable across identical sequences", "[mission-bridge]") {
    const Bytes bytes = synthetic_mission_bytes();

    auto run_sequence = [](const Bytes &mission) {
        JCMissionSession session;
        REQUIRE(
            session.load_mission(std::span<const std::uint8_t>(mission.data(), mission.size())).ok);
        session.start_level();
        session.process_token(make_token("smoke_talk"));
        session.process_token(make_token("smoke_add_1"));
        session.process_token(make_token("smoke_listen"));
        session.advance(60);
        session.process_token(make_token("bogus"));
        return std::pair<std::uint64_t, std::uint64_t>{session.state_hash(), session.tick()};
    };

    const auto first = run_sequence(bytes);
    const auto second = run_sequence(bytes);
    REQUIRE(first.first == second.first); // canonical hash identical
    REQUIRE(first.second == second.second);

    // The same sequence observed one token earlier must hash differently:
    // the state-changing token is visible in the hash.
    JCMissionSession partial;
    REQUIRE(partial.load_mission(span_of(bytes)).ok);
    partial.start_level();
    partial.process_token(make_token("smoke_talk"));
    REQUIRE(partial.state_hash() != first.first);

    // Reset returns the session to fresh post-load state.
    JCMissionSession session;
    REQUIRE(session.load_mission(span_of(bytes)).ok);
    const std::uint64_t loaded_hash = session.state_hash();
    session.start_level();
    session.process_token(make_token("bogus"));
    REQUIRE(session.state_hash() != loaded_hash);
    session.reset();
    REQUIRE(session.state_hash() == loaded_hash);
    REQUIRE(session.tick() == 0);
    REQUIRE(session.unhandled_report().tokens.empty());
    // The present spawn is available again after reset.
    REQUIRE(session.start_level().size() == 1);
}
