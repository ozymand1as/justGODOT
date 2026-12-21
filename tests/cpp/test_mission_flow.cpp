// Mission flow tests (docs/playability-plan.md W5.5): objectives -> HUD text
// (mission CSV), markers, counters, the outcome state machine
// (Playing -> Complete | Failed), the outro-movie gate and the mission
// checkpoint blob (flow + full VM snapshot round-trip).
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (mission_flow.hpp), not original-engine parity. Synthetic
// in-memory MissionDefinitions and CSV text only in the base run; the A1M1
// corpus walk is an opt-in TEST_CASE that skips itself when JC_GAME_ROOT is
// unset.

#include "mission/mission_flow.hpp"

#include "archive/archive_reader.hpp"
#include "mission/mission_csv.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic.bl";
    return definition;
}

MissionObject make_object(std::size_t root_index, std::string_view class_name,
                          std::string_view display = {}) {
    MissionObject object;
    object.root_index = root_index;
    object.class_name = std::string(class_name);
    if (!display.empty()) {
        object.display = std::string(display);
    }
    return object;
}

MissionObject make_objective(std::size_t index, std::string_view key,
                             std::vector<std::string> add_tokens,
                             std::vector<std::string> complete_tokens = {},
                             std::optional<MissionVec3> marker = std::nullopt,
                             std::string_view icon = {}) {
    MissionObject object = make_object(index, "CObjective", "Objective" + std::to_string(index));
    MissionObjectiveFields fields;
    fields.objective_key = std::string(key);
    fields.add_tokens = std::move(add_tokens);
    fields.complete_tokens = std::move(complete_tokens);
    object.objective = std::move(fields);
    object.marker = marker;
    if (!icon.empty()) {
        object.icon = std::string(icon);
    }
    return object;
}

MissionObject make_movie(std::size_t index, std::vector<std::string> play_tokens,
                         std::vector<std::string> stop_tokens,
                         std::vector<std::string> end_events = {},
                         std::vector<std::string> skip_events = {}) {
    MissionObject object = make_object(index, "CGuiFMVObject", "Movie" + std::to_string(index));
    MissionMovieFields fields;
    fields.play_tokens = std::move(play_tokens);
    fields.stop_tokens = std::move(stop_tokens);
    fields.end_event_tokens = std::move(end_events);
    fields.skip_event_tokens = std::move(skip_events);
    object.movie = std::move(fields);
    return object;
}

MissionObject make_counter(std::size_t index, std::int32_t target,
                           std::vector<std::string> add_events,
                           std::vector<std::string> enable_events) {
    MissionObject object = make_object(index, "CGuiCounterObject", "Assault_2");
    MissionCounterFields fields;
    fields.target = target;
    fields.add_events = std::move(add_events);
    fields.enable_events = std::move(enable_events);
    object.counter = std::move(fields);
    return object;
}

MissionToken make_token(std::string text, std::uint64_t sequence = 0) {
    MissionToken token;
    token.text = std::move(text);
    token.origin = "test";
    token.sequence = sequence;
    return token;
}

MissionCsvTable make_text() {
    const std::string csv = "#D#obj_1#D#,#D#Meet with Sheldon#D#\n"
                            "#D#obj_2#D#,#D#Man the mounted gun#D#\n";
    return jc_parse_mission_csv(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(csv.data()), csv.size()));
}

std::span<const std::uint8_t> bytes_of(std::string_view text) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(text.data()),
                                         text.size());
}

MissionObject make_relay(std::size_t index, std::vector<std::string> in_tokens,
                         std::vector<std::string> out_tokens,
                         std::vector<std::string> extra_enable_tokens = {},
                         std::vector<std::string> extra_disable_tokens = {}) {
    MissionObject object = make_object(index, "CRelay", "Relay" + std::to_string(index));
    MissionRelayFields fields;
    fields.in_tokens = std::move(in_tokens);
    fields.out_tokens = std::move(out_tokens);
    fields.extra_enable_tokens = std::move(extra_enable_tokens);
    fields.extra_disable_tokens = std::move(extra_disable_tokens);
    object.relay = std::move(fields);
    return object;
}

std::vector<std::uint8_t> hex_bytes(std::string_view hex) {
    const auto nibble = [](char digit) -> std::uint8_t {
        return digit <= '9' ? static_cast<std::uint8_t>(digit - '0')
                            : static_cast<std::uint8_t>(digit - 'a' + 10);
    };
    std::vector<std::uint8_t> bytes;
    bytes.reserve(hex.size() / 2);
    for (std::size_t index = 0; index + 1 < hex.size(); index += 2) {
        bytes.push_back(
            static_cast<std::uint8_t>((nibble(hex[index]) << 4) | nibble(hex[index + 1])));
    }
    return bytes;
}

} // namespace

TEST_CASE("mission flow: objective HUD resolves CSV text, markers and counters",
          "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_1", {"o1_add"}, {"o1_done"}, MissionVec3{1.0f, 2.0f, 3.0f},
                       "icon_objective"),
        make_objective(1, "OBJ_2", {"o2_add"}, {}),
        make_counter(2, 2, {"killed"}, {"arm"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    const MissionCsvTable text = make_text();

    REQUIRE(flow.pristine());
    REQUIRE(flow.outcome() == MissionOutcome::playing);

    // First objective added: current, CSV text resolved case-insensitively,
    // marker present, one active row.
    (void)runtime.process(make_token("o1_add", 0));
    flow.observe(runtime);
    MissionHudState hud = flow.hud(runtime, text);
    REQUIRE(hud.mission_active);
    REQUIRE(hud.objectives.size() == 1);
    CHECK(hud.objectives[0].key == "OBJ_1");
    CHECK(hud.objectives[0].text == "Meet with Sheldon");
    CHECK(hud.objectives[0].text_localized);
    CHECK(hud.objectives[0].current);
    CHECK(hud.objectives[0].has_marker);
    CHECK(hud.objectives[0].marker.x == 1.0f);
    CHECK(hud.objectives[0].marker.y == 2.0f);
    CHECK(hud.objectives[0].marker.z == 3.0f);
    CHECK(hud.objectives[0].icon == "icon_objective");
    CHECK(hud.active_objective_key == "OBJ_1");
    CHECK(hud.active_objective_text == "Meet with Sheldon");
    REQUIRE(hud.markers.size() == 1);
    CHECK(hud.markers[0].key == "OBJ_1");
    CHECK(hud.markers[0].active);
    CHECK(hud.objectives_active == 1);
    CHECK(hud.objectives_satisfied == 0);

    // Counter: disarmed ignores adds, arming enables, two kills complete it.
    (void)runtime.process(make_token("killed", 1));
    flow.observe(runtime);
    CHECK(runtime.counters()[0].count == 0); // disarmed
    (void)runtime.process(make_token("arm", 2));
    (void)runtime.process(make_token("killed", 3));
    (void)runtime.process(make_token("killed", 4));
    flow.observe(runtime);
    hud = flow.hud(runtime, text);
    REQUIRE(hud.counters.size() == 1);
    CHECK(hud.counters[0].name == "Assault_2");
    CHECK(hud.counters[0].count == 2);
    REQUIRE(hud.counters[0].target.has_value());
    CHECK(*hud.counters[0].target == 2);
    CHECK(hud.counters[0].completed);

    // Completing the first objective and adding the second moves "current".
    (void)runtime.process(make_token("o1_done", 5));
    (void)runtime.process(make_token("o2_add", 6));
    flow.observe(runtime);
    hud = flow.hud(runtime, text);
    REQUIRE(hud.objectives.size() == 2);
    CHECK(hud.objectives[0].status == MissionObjectiveStatus::completed);
    CHECK_FALSE(hud.objectives[0].current);
    CHECK(hud.objectives[1].current);
    CHECK(hud.objectives[1].text == "Man the mounted gun");
    CHECK(hud.active_objective_key == "OBJ_2");
    CHECK_FALSE(hud.markers[0].active);
    CHECK(hud.markers.size() == 1); // objective 2 ships no marker: none invented
    CHECK(hud.objectives_active == 1);
    CHECK(hud.objectives_satisfied == 1);
}

TEST_CASE("mission flow: complete path waits for a playing outro movie", "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_movie(0, {"mv_play"}, {"mv_stop"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    const MissionCsvTable text;

    // The outro starts first.
    (void)runtime.process(make_token("mv_play", 0));
    flow.observe(runtime);
    CHECK(flow.outcome() == MissionOutcome::playing);
    CHECK(flow.hud(runtime, text).movies_queued == 1);

    // Completion is requested while the movie plays: the outcome waits in
    // `outro` and the mission is not complete yet.
    flow.request_complete();
    flow.observe(runtime);
    CHECK(flow.outcome() == MissionOutcome::outro);
    CHECK_FALSE(flow.mission_complete());
    MissionHudState hud = flow.hud(runtime, text);
    CHECK(hud.outcome == MissionOutcome::outro);
    CHECK(hud.complete_requested);
    CHECK_FALSE(hud.mission_complete);
    REQUIRE(hud.outro_movie.has_value());
    CHECK(*hud.outro_movie == 0);

    // The movie ends: mission.complete latches.
    (void)runtime.process(make_token("mv_stop", 1));
    flow.observe(runtime);
    CHECK(flow.outcome() == MissionOutcome::complete);
    CHECK(flow.mission_complete());
    hud = flow.hud(runtime, text);
    CHECK(hud.mission_complete);
    CHECK(hud.movies_queued == 1);
    CHECK(hud.movies_finished == 1);

    // Terminal: a later failure request is ignored.
    flow.fail("late");
    CHECK(flow.outcome() == MissionOutcome::complete);
    CHECK(flow.failure_reason().empty());
}

TEST_CASE("mission flow: the FMV finish hook feeds the authored stop/skip token",
          "[mission][flow][fmv]") {
    // W11.1: the movie layer reports "ended" or "skipped"; the VM owns the
    // row and the authored end token. The playing -> stopped edge is what the
    // flow counts as a finished movie.
    const MissionDefinition definition = make_definition({
        make_movie(0, {"mv_play"}, {"mv_stop"}, {"mv_end"}, {"mv_skip"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    const MissionCsvTable text;

    (void)runtime.process(make_token("mv_play", 0));
    flow.observe(runtime);
    CHECK(flow.hud(runtime, text).movies_queued == 1);

    // Natural end feeds the stop token; the VM emits queue_movie(false).
    const MissionMovieFinish natural = runtime.finish_movie(false);
    CHECK(natural.found);
    CHECK_FALSE(natural.skipped);
    CHECK(natural.token.text == "mv_stop");
    CHECK(natural.token.origin == "Movie0");
    REQUIRE(natural.commands.size() == 1U);
    CHECK(natural.commands.front().kind == WorldCommandKind::queue_movie);
    CHECK_FALSE(natural.commands.front().enabled);
    flow.observe(runtime);
    CHECK(flow.hud(runtime, text).movies_finished == 1);

    // Skip input feeds the skip-event token instead.
    (void)runtime.process(make_token("mv_play", 2));
    flow.observe(runtime);
    const MissionMovieFinish skipped = runtime.finish_movie(true);
    CHECK(skipped.found);
    CHECK(skipped.skipped);
    CHECK(skipped.token.text == "mv_skip");
    flow.observe(runtime);
    CHECK(flow.hud(runtime, text).movies_finished == 2);

    // No playing row: an idempotent no-op, never a second end token.
    const MissionMovieFinish again = runtime.finish_movie(true);
    CHECK_FALSE(again.found);
    CHECK(again.token.text.empty());
    CHECK(again.commands.empty());
}

TEST_CASE("mission flow: all objectives satisfied requests completion", "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}),
        make_objective(1, "OBJ_B", {"b_add"}, {"b_done"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);

    (void)runtime.process(make_token("a_add", 0));
    (void)runtime.process(make_token("b_add", 1));
    (void)runtime.process(make_token("a_done", 2));
    flow.observe(runtime);
    CHECK_FALSE(flow.complete_requested()); // one objective still active
    (void)runtime.process(make_token("b_done", 3));
    flow.observe(runtime);
    CHECK(flow.complete_requested());
    CHECK(flow.mission_complete());
    CHECK(flow.outcome() == MissionOutcome::complete);
}

TEST_CASE("mission flow: failure path from the gameover token and explicit fail",
          "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ", {"add"}, {"done"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);

    // The engine-produced `gameover` token is the decoded failure signal.
    flow.observe_token(make_token("gameover"));
    CHECK(flow.outcome() == MissionOutcome::failed);
    CHECK(flow.failure_reason() == "gameover");
    CHECK_FALSE(flow.mission_complete());

    // Failed is terminal: objectives completing afterwards never complete it.
    (void)runtime.process(make_token("add", 0));
    (void)runtime.process(make_token("done", 1));
    flow.observe(runtime);
    CHECK(flow.outcome() == MissionOutcome::failed);
    CHECK_FALSE(flow.mission_complete());

    // Explicit failure on a fresh flow (player death, W6).
    MissionFlow second(definition);
    second.fail("player_death");
    CHECK(second.outcome() == MissionOutcome::failed);
    CHECK(second.failure_reason() == "player_death");
    CHECK(jc_mission_outcome_name(second.outcome()) == std::string_view("failed"));
}

TEST_CASE("mission flow: identical runs produce identical HUD and hash", "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}, MissionVec3{4.0f, 5.0f, 6.0f}),
        make_movie(1, {"mv_play"}, {"mv_stop"}),
        make_counter(2, 2, {"killed"}, {"arm"}),
    });
    const auto run = [&definition]() {
        MissionRuntime runtime(definition);
        MissionFlow flow(definition);
        std::vector<std::string> tokens{"a_add",  "arm",    "killed",  "mv_play",
                                        "a_done", "killed", "mv_stop", "unknown_token"};
        for (std::size_t index = 0; index < tokens.size(); ++index) {
            (void)runtime.process(make_token(tokens[index], index));
            flow.observe(runtime);
        }
        return std::make_pair(flow.state_hash(), flow.hud(runtime, make_text()));
    };
    const auto first = run();
    const auto second = run();
    CHECK(first.first == second.first);
    CHECK(first.second == second.second);
}

TEST_CASE("mission flow: checkpoint blob round-trips the flow and the full VM", "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}, MissionVec3{1.0f, 2.0f, 3.0f}),
        make_objective(1, "OBJ_B", {"b_add"}, {"b_done"}),
        make_movie(2, {"mv_play"}, {"mv_stop"}),
        make_counter(3, 2, {"killed"}, {"arm"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    const std::vector<std::string> prefix{"a_add",  "b_add",   "arm",
                                          "killed", "mv_play", "unknown_token"};
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        (void)runtime.process(make_token(prefix[index], index));
        flow.observe(runtime);
    }
    const std::uint64_t vm_hash = runtime.state_hash();
    const std::uint64_t flow_hash = flow.state_hash();
    const MissionHudState hud = flow.hud(runtime, make_text());
    const std::vector<std::uint8_t> blob = flow.checkpoint_blob(runtime);
    REQUIRE_FALSE(blob.empty());
    REQUIRE(blob.size() <= kJCMissionCheckpointBlobBytes);

    // Move the state forward, then restore the blob.
    (void)runtime.process(make_token("a_done", 100));
    (void)runtime.process(make_token("killed", 101));
    (void)runtime.process(make_token("mv_stop", 102));
    flow.observe(runtime);
    REQUIRE(runtime.state_hash() != vm_hash);
    REQUIRE(flow.state_hash() != flow_hash);

    REQUIRE(flow.restore_checkpoint_blob(std::span<const std::uint8_t>(blob.data(), blob.size()),
                                         runtime));
    CHECK(runtime.state_hash() == vm_hash);
    CHECK(flow.state_hash() == flow_hash);
    const MissionHudState restored_hud = flow.hud(runtime, make_text());
    CHECK(restored_hud.outcome == hud.outcome);
    CHECK(restored_hud.complete_requested == hud.complete_requested);
    CHECK(restored_hud.mission_complete == hud.mission_complete);
    CHECK(restored_hud.movies_queued == hud.movies_queued);
    CHECK(restored_hud.movies_finished == hud.movies_finished);
    CHECK(restored_hud.outro_movie == hud.outro_movie);
    CHECK(restored_hud.objectives == hud.objectives);
    CHECK(restored_hud.markers == hud.markers);
    CHECK(restored_hud.counters == hud.counters);
    if (restored_hud.counters.size() == hud.counters.size() && !hud.counters.empty()) {
        CHECK(restored_hud.counters[0].count == hud.counters[0].count);
        CHECK(restored_hud.counters[0].enabled == hud.counters[0].enabled);
        CHECK(restored_hud.counters[0].completed == hud.counters[0].completed);
        CHECK(restored_hud.counters[0].name == hud.counters[0].name);
        CHECK(restored_hud.counters[0].target == hud.counters[0].target);
        CHECK(restored_hud.counters[0].object_index == hud.counters[0].object_index);
    }
    CHECK(restored_hud == hud);

    // From the restored point the run continues identically to a fresh run
    // replayed to the same point.
    MissionRuntime replay(definition);
    MissionFlow replay_flow(definition);
    for (std::size_t index = 0; index < prefix.size(); ++index) {
        (void)replay.process(make_token(prefix[index], index));
        replay_flow.observe(replay);
    }
    REQUIRE(replay.state_hash() == vm_hash);
    for (std::size_t index = 0; index < 3; ++index) {
        const std::string next = index == 0 ? "a_done" : (index == 1 ? "b_done" : "mv_stop");
        const std::vector<WorldCommand> restored_commands =
            runtime.process(make_token(next, 200 + index));
        const std::vector<WorldCommand> replay_commands =
            replay.process(make_token(next, 200 + index));
        flow.observe(runtime);
        replay_flow.observe(replay);
        CHECK(restored_commands == replay_commands);
        CHECK(runtime.state_hash() == replay.state_hash());
        CHECK(flow.state_hash() == replay_flow.state_hash());
    }

    // A corrupted blob is rejected and changes nothing.
    std::vector<std::uint8_t> corrupted = blob;
    corrupted[corrupted.size() / 2] ^= 0xFFu;
    const std::uint64_t before_vm = runtime.state_hash();
    const std::uint64_t before_flow = flow.state_hash();
    CHECK_FALSE(flow.restore_checkpoint_blob(
        std::span<const std::uint8_t>(corrupted.data(), corrupted.size()), runtime));
    CHECK(runtime.state_hash() == before_vm);
    CHECK(flow.state_hash() == before_flow);

    // A truncated blob is rejected too.
    CHECK_FALSE(flow.restore_checkpoint_blob(
        std::span<const std::uint8_t>(blob.data(), blob.size() / 2), runtime));
    CHECK(runtime.state_hash() == before_vm);
    CHECK(flow.state_hash() == before_flow);

    // An OLDER inner blob version (v1 predates the W5.2 distance-trigger rows)
    // is still rejected cleanly: only v2 and v3 have a read path, and nothing
    // changes on rejection.
    std::vector<std::uint8_t> old_version = blob;
    old_version[4] = 1; // version u16 little-endian at offset 4
    old_version[5] = 0;
    CHECK_FALSE(flow.restore_checkpoint_blob(
        std::span<const std::uint8_t>(old_version.data(), old_version.size()), runtime));
    CHECK(runtime.state_hash() == before_vm);
    CHECK(flow.state_hash() == before_flow);
}

TEST_CASE("mission flow: a v2 checkpoint blob restores relays enabled", "[mission][flow]") {
    // Golden v2 blob (JCMF version 2, relay rows carry only the one-shot out
    // flag), captured before W14.8 from this exact definition after feeding
    // a_add and relay_in. v2 predates the relay enable state, so the read
    // path must restore enabled=true (the pre-W14.8 behaviour) while keeping
    // out_fired and the unhandled report.
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}, MissionVec3{1.0f, 2.0f, 3.0f}),
        make_relay(1, {"relay_in"}, {"relay_out"}, {"relay_en"}, {"relay_dis"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    const std::vector<std::uint8_t> blob = hex_bytes(
        "4a434d4602001400e200000011c21288710536a500000000000000000000000000000000000000ffffffff00"
        "0000000000000001000000000000000000000000000000010000000000000000000000050000004f424a5f41"
        "0000000000000000000000000000000000000000000001000000010000000000000000000000000000000000"
        "0000000000000000000000000000000000000001000000000000000000000100000000000001000000070000"
        "00756e6b6e6f776e0900000072656c61795f6f75740600000052656c61793100000000000000000000000000"
        "0000000100000007000000756e6b6e6f776e0100000000000000");
    REQUIRE(blob.size() > 6);
    REQUIRE(blob[4] == 2); // stored JCMF version
    REQUIRE(flow.restore_checkpoint_blob(std::span<const std::uint8_t>(blob), runtime));
    REQUIRE(runtime.relays().size() == 1);
    CHECK(runtime.relays()[0].enabled);
    CHECK(runtime.relays()[0].out_fired);
    REQUIRE(runtime.objectives().size() == 1);
    CHECK(runtime.objectives()[0].status == MissionObjectiveStatus::active);
    CHECK(runtime.objectives()[0].key == "OBJ_A");
    REQUIRE(runtime.unhandled_report().tokens.size() == 1);
    CHECK(runtime.unhandled_report().tokens[0].token.text == "relay_out");
}

TEST_CASE("mission flow: a v3 blob round-trips the relay enable state", "[mission][flow]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}),
        make_relay(1, {"relay_in"}, {"relay_out"}, {"relay_en"}, {"relay_dis"}),
    });
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    (void)runtime.process(make_token("a_add", 0));
    (void)runtime.process(make_token("relay_dis", 1));
    flow.observe(runtime);
    REQUIRE_FALSE(runtime.relays()[0].enabled);
    const std::vector<std::uint8_t> blob = flow.checkpoint_blob(runtime);
    REQUIRE_FALSE(blob.empty());
    REQUIRE(blob[4] == 3); // stored JCMF version

    // Move the state forward (enable, fire), then restore: the disabled,
    // unfired relay comes back exactly.
    (void)runtime.process(make_token("relay_en", 2));
    (void)runtime.process(make_token("relay_in", 3));
    REQUIRE(runtime.relays()[0].enabled);
    REQUIRE(runtime.relays()[0].out_fired);
    REQUIRE(flow.restore_checkpoint_blob(std::span<const std::uint8_t>(blob), runtime));
    CHECK_FALSE(runtime.relays()[0].enabled);
    CHECK_FALSE(runtime.relays()[0].out_fired);

    // Round-trip determinism: re-capturing the restored state is byte-identical.
    CHECK(flow.checkpoint_blob(runtime) == blob);
}

TEST_CASE("mission flow: restore rejects a blob from a different mission", "[mission][flow]") {
    const MissionDefinition first = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}),
        make_movie(1, {"mv_play"}, {"mv_stop"}),
    });
    const MissionDefinition second = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}),
        make_movie(1, {"mv_play"}, {"mv_stop"}),
        make_movie(2, {"mv2_play"}, {"mv2_stop"}),
    });
    MissionRuntime first_runtime(first);
    MissionFlow first_flow(first);
    first_flow.request_complete();
    const std::vector<std::uint8_t> blob = first_flow.checkpoint_blob(first_runtime);
    REQUIRE_FALSE(blob.empty());

    MissionRuntime second_runtime(second);
    MissionFlow second_flow(second);
    const std::uint64_t before = second_runtime.state_hash();
    CHECK_FALSE(second_flow.restore_checkpoint_blob(
        std::span<const std::uint8_t>(blob.data(), blob.size()), second_runtime));
    CHECK(second_runtime.state_hash() == before);
    CHECK(second_flow.pristine());
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: A1M1 objective flow walk when JC_GAME_ROOT is set", "[mission][flow][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);

    const std::vector<SarcMatch> mission_matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(mission_matches.empty());
    auto mission_payload =
        reader.value().read_entry(mission_matches.front().record, mission_matches.front().name);
    REQUIRE(mission_payload);
    auto parsed = jc_parse_mission(mission_payload.value(), mission_matches.front().name);
    REQUIRE(parsed.has_value());
    const MissionDefinition &definition = parsed.value();

    const std::vector<SarcMatch> text_matches = reader.value().find_entries("a1m1_mission.csv");
    REQUIRE_FALSE(text_matches.empty());
    auto text_payload =
        reader.value().read_entry(text_matches.front().record, text_matches.front().name);
    REQUIRE(text_payload);
    const MissionCsvTable text = jc_parse_mission_csv(text_payload.value());

    MissionRuntime runtime(definition);
    MissionFlow flow(definition);
    std::uint64_t sequence = 0;
    auto feed = [&](const std::string &token) {
        (void)runtime.process(make_token(token, sequence++));
        flow.observe(runtime);
    };
    // Authored token walk: every CObjective list in root order. This is the
    // force-complete surface, not a played route: the real A1M1 5/5 route also
    // needs the beach combat (Assault_2 counter, truck kill), the MG vehicle
    // mount, the roadblock sequence trigger and the safehouse trigger, i.e.
    // the input bot + combat/AI of P3/P4.
    for (const MissionObject &object : definition.objects) {
        if (!object.objective.has_value()) {
            continue;
        }
        for (const std::string &token : object.objective->add_tokens) {
            feed(token);
        }
        for (const std::string &token : object.objective->complete_tokens) {
            feed(token);
        }
        for (const std::string &token : object.objective->force_tokens) {
            feed(token);
        }
        for (const std::string &token : object.objective->next_tokens) {
            feed(token);
        }
    }

    const MissionHudState hud = flow.hud(runtime, text);
    REQUIRE(hud.objectives.size() == definition.objects_of_class("CObjective").size());
    CHECK(hud.objectives_satisfied == hud.objectives.size());
    CHECK(hud.objectives_active == 0);
    CHECK(hud.mission_complete);
    CHECK(flow.outcome() == MissionOutcome::complete);

    // Every shipped objective key resolves its CSV English text, and the first
    // objective's decoded marker/name pins the graph evidence.
    for (const MissionObjectiveHud &row : hud.objectives) {
        CHECK(row.text_localized);
        CHECK_FALSE(row.text.empty());
    }
    REQUIRE_FALSE(hud.objectives.empty());
    const MissionObjectiveHud *meet_sheldon = nullptr;
    for (const MissionObjectiveHud &row : hud.objectives) {
        if (row.key == "OBJECTIVE_M01_1_a") {
            meet_sheldon = &row;
        }
    }
    REQUIRE(meet_sheldon != nullptr);
    CHECK(meet_sheldon->text == "Meet with Sheldon in El Rosario");
    REQUIRE(meet_sheldon->has_marker);
    CHECK(meet_sheldon->marker.x == Approx(14694.705f));
    CHECK(meet_sheldon->marker.y == Approx(71.658f));
    CHECK(meet_sheldon->marker.z == Approx(-13808.998f));
}
