// W12.2 per-mission acceptance tests: the deterministic route harness, the
// completion definitions, engine-event lowering and the full shipped census.
//
// Provenance note: the harness pins this seam's documented route (native
// interpretation, mission_acceptance_harness.hpp), not original-engine parity.
// Synthetic in-memory MissionDefinitions cover the always-on cases; the full
// 201-mission census is an opt-in corpus TEST_CASE that skips itself when
// JC_GAME_ROOT is unset.

#include "mission_acceptance_harness.hpp"

#include "archive/archive_reader.hpp"
#include "mission/mission_catalog.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;
using namespace just_godot::test;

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
                             std::optional<MissionVec3> marker = std::nullopt) {
    MissionObject object = make_object(index, "CObjective", "Objective" + std::to_string(index));
    MissionObjectiveFields fields;
    fields.objective_key = std::string(key);
    fields.add_tokens = std::move(add_tokens);
    fields.complete_tokens = std::move(complete_tokens);
    object.objective = std::move(fields);
    object.marker = marker;
    return object;
}

MissionObject make_movie(std::size_t index, std::vector<std::string> play_tokens,
                         std::vector<std::string> stop_tokens,
                         std::vector<std::string> end_events = {}) {
    MissionObject object = make_object(index, "CGuiFMVObject", "Movie" + std::to_string(index));
    MissionMovieFields fields;
    fields.play_tokens = std::move(play_tokens);
    fields.stop_tokens = std::move(stop_tokens);
    fields.end_event_tokens = std::move(end_events);
    object.movie = std::move(fields);
    return object;
}

MissionObject make_dialog(std::size_t index, std::vector<std::string> start_tokens) {
    MissionObject object = make_object(index, "CDialog", "Dialog" + std::to_string(index));
    MissionDialogFields fields;
    fields.start_tokens = std::move(start_tokens);
    object.dialog = std::move(fields);
    return object;
}

MissionObject make_trigger(std::size_t index, MissionVec3 centre,
                           std::vector<std::string> enable_tokens,
                           std::vector<std::string> action_tokens) {
    MissionObject object = make_object(index, "CTrigger", "Trigger" + std::to_string(index));
    MissionTriggerFields fields;
    fields.enable_tokens = std::move(enable_tokens);
    fields.action_tokens = std::move(action_tokens);
    MissionTriggerVolume volume;
    volume.centre = centre;
    volume.half_extents = MissionVec3{10.0f, 10.0f, 10.0f};
    fields.volume = volume;
    object.trigger = std::move(fields);
    return object;
}

MissionObject make_distance_trigger(std::size_t index, std::string linked_object, float range) {
    MissionObject object =
        make_object(index, "CDistanceTrigger", "DistanceTrigger" + std::to_string(index));
    MissionDistanceTriggerFields fields;
    fields.linked_object = std::move(linked_object);
    fields.range = range;
    fields.action_tokens = {"dist_action"};
    fields.reset_tokens = {"dist_reset"};
    object.distance_trigger = std::move(fields);
    return object;
}

MissionObject make_named_target(std::size_t index, std::string_view display, MissionVec3 position) {
    MissionObject object = make_object(index, "CSimpleRigidObject", display);
    MissionTransform transform;
    transform.position = position;
    object.transform = transform;
    return object;
}

MissionToken make_token(std::string_view text) {
    MissionToken token;
    token.text = std::string(text);
    token.origin = "test";
    return token;
}

// A lowered global engine event is handled, changes no mission state and
// emits no command (documented routed disposition).
void check_routed(const MissionDefinition &definition, std::string_view token,
                  std::string_view system) {
    MissionRuntime runtime(definition);
    const std::uint64_t before = runtime.state_hash();
    const std::vector<WorldCommand> commands = runtime.process(make_token(token));
    INFO("token: " << token);
    CHECK(runtime.unhandled_report().tokens.empty());
    CHECK(commands.empty());
    CHECK(runtime.state_hash() == before);
    CHECK(jc_global_mission_event_system(token) == system);
}

} // namespace

// --- harness route and completion definition ---------------------------------

TEST_CASE("acceptance harness: objectives drive the route to complete",
          "[mission][acceptance][W12]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}),
        make_objective(1, "OBJ_B", {"b_add"}, {"b_done"}),
    });
    const MissionAcceptanceRun run = run_mission_acceptance("SYNTH", definition);
    CHECK(run.id == "SYNTH");
    CHECK(run.status == MissionAcceptanceStatus::complete);
    REQUIRE(run.objectives.size() == 2);
    CHECK(run.objectives_satisfied == 2);
    CHECK(run.objectives[0].key == "OBJ_A");
    CHECK(run.objectives[0].status == MissionObjectiveStatus::completed);
    CHECK(run.unhandled == 0);
    CHECK(run.commands == 0);
    CHECK(run.walk_tokens == 4);
    CHECK(std::string(jc_mission_acceptance_status_name(run.status)) == "complete");
}

TEST_CASE("acceptance harness: two runs produce identical evidence", "[mission][acceptance][W12]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}),
        make_movie(1, {"mv_play"}, {"mv_stop"}, {"mv_end"}),
    });
    const MissionAcceptanceEvidence evidence = run_mission_acceptance_twice("SYNTH", definition);
    CHECK(evidence.deterministic);
    CHECK(evidence.run.command_hash != 0);
    CHECK(evidence.run.token_hash != 0);
    CHECK(evidence.run.state_hash != 0);
    // A second independent call reproduces the same hashes.
    const MissionAcceptanceRun again = run_mission_acceptance("SYNTH", definition);
    CHECK(again.command_hash == evidence.run.command_hash);
    CHECK(again.state_hash == evidence.run.state_hash);
}

TEST_CASE("acceptance harness: an objective-less mission is a documented stop",
          "[mission][acceptance][W12]") {
    const MissionDefinition definition = make_definition({
        make_dialog(0, {"dlg_start"}),
    });
    const MissionAcceptanceRun run = run_mission_acceptance("SYNTH", definition);
    CHECK(run.status == MissionAcceptanceStatus::playing);
    CHECK(run.objectives.empty());
    CHECK(run.completion.find("no objectives added") != std::string::npos);
}

TEST_CASE("acceptance harness: a shipped gameover token fails the mission",
          "[mission][acceptance][W12]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}),
        make_dialog(1, {"gameover"}),
    });
    const MissionAcceptanceRun run = run_mission_acceptance("SYNTH", definition);
    CHECK(run.status == MissionAcceptanceStatus::failed);
    CHECK(run.completion.find("gameover") != std::string::npos);
}

TEST_CASE("acceptance harness: a playing outro movie is ended to complete",
          "[mission][acceptance][W12]") {
    // A movie with no authored stop list stays playing through the walk; the
    // route cannot end it, so completion stops at the outro gate.
    const MissionDefinition playing = make_definition({
        make_movie(0, {"mv_play"}, {}),
        make_objective(1, "OBJ_A", {"a_add"}, {"a_done"}),
    });
    MissionAcceptanceOptions no_finish;
    no_finish.finish_outro_movies = false;
    const MissionAcceptanceRun stopped = run_mission_acceptance("SYNTH", playing, no_finish);
    CHECK(stopped.status == MissionAcceptanceStatus::outro);
    CHECK(stopped.movies_finished == 0);
    CHECK(stopped.completion.find("FMV still playing") != std::string::npos);

    // A relay restarts the movie after the walk fed its stop token, so the
    // movie is playing when the objective completes: the finish loop ends it
    // through the authored stop token and the mission completes.
    MissionObject relay = make_object(1, "CRelay", "Relay");
    MissionRelayFields relay_fields;
    relay_fields.in_tokens = {"r_in"};
    relay_fields.out_tokens = {"mv_play"};
    relay.relay = std::move(relay_fields);
    const MissionDefinition restarting = make_definition({
        make_movie(0, {"mv_play"}, {"mv_stop"}, {"mv_end"}),
        relay,
        make_objective(2, "OBJ_A", {"a_add"}, {"a_done"}),
    });
    const MissionAcceptanceRun finished = run_mission_acceptance("SYNTH", restarting);
    CHECK(finished.status == MissionAcceptanceStatus::complete);
    CHECK(finished.movies_finished == 1);
    CHECK(finished.objectives_satisfied == 1);
}

TEST_CASE("acceptance harness: token classes name the address space",
          "[mission][acceptance][W12]") {
    CHECK(jc_mission_token_class("A1M1", "enable_mission_wanted") == "wanted");
    CHECK(jc_mission_token_class("A1M1", "{12345678-9ABC-DEF0-1234-56789ABCDEF0}::off") ==
          "object_event");
    CHECK(jc_mission_token_class("A1M1", "a1m1_sheldon_roadblock") == "mission_local");
    CHECK(jc_mission_token_class("A1M1", "A1M1_start") == "mission_local");
    CHECK(jc_mission_token_class("A1M1", "mystery_event") == "unknown");
    CHECK(jc_mission_token_class("", "a1m1_start") == "unknown");
}

TEST_CASE("acceptance harness: scripted positions sample authored geometry",
          "[mission][acceptance][W12]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}, MissionVec3{10.0f, 0.0f, 0.0f}),
        make_trigger(1, MissionVec3{1.0f, 2.0f, 3.0f}, {"trig_enable"}, {"trig_action"}),
        make_distance_trigger(2, "Target", 5.0f),
        make_named_target(3, "Target", MissionVec3{100.0f, 0.0f, 0.0f}),
    });
    const MissionAcceptanceRun run = run_mission_acceptance("SYNTH", definition);
    // Objective marker + trigger centre + distance script (target, outside,
    // back inside).
    CHECK(run.positions_sampled == 5);
    const MissionAcceptanceOptions no_positions = [] {
        MissionAcceptanceOptions options;
        options.scripted_positions = false;
        return options;
    }();
    CHECK(run_mission_acceptance("SYNTH", definition, no_positions).positions_sampled == 0);
}

TEST_CASE("acceptance census: aggregates are deterministic and counted",
          "[mission][acceptance][W12]") {
    const MissionDefinition completing = make_definition({
        make_objective(0, "OBJ_A", {"a_add"}, {"a_done"}),
    });
    const MissionDefinition stopping = make_definition({
        make_dialog(0, {"dlg_start"}),
    });
    const std::vector<MissionAcceptanceRun> runs = {
        run_mission_acceptance("A", completing),
        run_mission_acceptance("B", stopping),
        run_mission_acceptance("C", completing),
    };
    const MissionAcceptanceCensus census = jc_mission_acceptance_census(runs);
    CHECK(census.missions == 3);
    CHECK(census.complete == 2);
    CHECK(census.playing == 1);
    CHECK(census.failed == 0);
    CHECK(census.no_objectives == 1);
    CHECK(census.objectives_added == 2);
    CHECK(census.objectives_satisfied == 2);
    REQUIRE(census.stops.size() == 1);
    CHECK(census.stops.front().rfind("B: ", 0) == 0);
    const MissionAcceptanceCensus again = jc_mission_acceptance_census(runs);
    CHECK(again.aggregate_hash == census.aggregate_hash);
    // Input order is part of the aggregate identity.
    const std::vector<MissionAcceptanceRun> swapped = {runs[1], runs[0], runs[2]};
    CHECK(jc_mission_acceptance_census(swapped).aggregate_hash != census.aggregate_hash);
}

// --- global engine-event lowering (W12.2) ------------------------------------

TEST_CASE("global events: the table is deterministic and well-formed",
          "[mission][runtime][global][W12]") {
    const std::span<const MissionGlobalEventRule> first = jc_global_mission_event_rules();
    const std::span<const MissionGlobalEventRule> second = jc_global_mission_event_rules();
    REQUIRE(first.size() == second.size());
    CHECK(first.data() == second.data());
    REQUIRE(first.size() == 32);
    std::map<std::string_view, std::string_view> seen;
    for (const MissionGlobalEventRule &rule : first) {
        CHECK_FALSE(rule.token.empty());
        CHECK_FALSE(rule.system.empty());
        CHECK(seen.emplace(rule.token, rule.system).second); // unique tokens
        CHECK(jc_global_mission_event_system(rule.token) == rule.system);
    }
    CHECK(jc_global_mission_event_system("not_an_engine_event").empty());
}

TEST_CASE("global events: wanted requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token :
         {"activate_wanted", "captured_target", "deactivate_wanted", "enable_medium_wanted",
          "enable_mission_wanted", "enable_target_escaping2"}) {
        check_routed(definition, token, "wanted");
    }
}

TEST_CASE("global events: world streaming requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token :
         {"deactivate_area_worldsim", "disable_default_worldsim", "unload_worldsim"}) {
        check_routed(definition, token, "world_streaming");
    }
}

TEST_CASE("global events: population requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token :
         {"activate_civilians", "deactivate_civilians", "despawn_civilians"}) {
        check_routed(definition, token, "population");
    }
}

TEST_CASE("global events: province requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token : {"activate_province", "deactivate_province"}) {
        check_routed(definition, token, "province");
    }
}

TEST_CASE("global events: HUD message requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token : {"disable_info_mess", "enable_dialog_button", "show_dialog_icon",
                                   "show_interest_points_tutorial", "show_new_gue_safehouse_text",
                                   "show_switch_target_tutorial"}) {
        check_routed(definition, token, "hud_message");
    }
}

TEST_CASE("global events: faction requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token : {"_force_rico_faction", "_unforce_rico_faction"}) {
        check_routed(definition, token, "faction");
    }
}

TEST_CASE("global events: side-mission requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token : {"complete_sidemission", "driver_attack_sidemission",
                                   "driver_flee_sidemission", "fail_sidemission"}) {
        check_routed(definition, token, "side_mission");
    }
}

TEST_CASE("global events: traffic requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token : {"disable_default_traffic", "enable_default_traffic"}) {
        check_routed(definition, token, "traffic");
    }
}

TEST_CASE("global events: support requests are routed", "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    for (std::string_view token : {"disable_dropoff", "disable_extraction", "enable_extraction"}) {
        check_routed(definition, token, "support");
    }
}

TEST_CASE("global events: inventory requests are routed", "[mission][runtime][global][W12]") {
    check_routed(MissionDefinition{}, "exchange_stuff", "inventory");
}

TEST_CASE("global events: object-scoped {GUID}::event tokens are routed",
          "[mission][runtime][global][W12]") {
    const MissionDefinition definition;
    check_routed(definition, "{12345678-9ABC-DEF0-1234-56789ABCDEF0}::enter_safehouse",
                 "object_event");
    check_routed(definition, "{00000000-0000-0000-0000-000000000000}::off", "object_event");
    // Near misses are not object events: no braces, short GUID, misplaced
    // dashes, missing separator, empty event, trailing text only.
    for (std::string_view token :
         {"12345678-9ABC-DEF0-1234-56789ABCDEF0::off", "{12345678-9ABC-DEF0-1234-56789ABCDE}::off",
          "{1234567-89ABC-DEF0-1234-56789ABCDEF0}::off",
          "{12345678-9ABC-DEF0-1234-56789ABCDEF0}off",
          "{12345678-9ABC-DEF0-1234-56789ABCDEF0}::", "{12345678-9ABC-DEF0-1234-56789ABCDEF0}"}) {
        INFO("near miss: " << token);
        CHECK(jc_global_mission_event_system(token).empty());
    }
}

// --- Optional full census (opt-in via JC_GAME_ROOT) --------------------------
//
// Time budget: 201 mission parses dominate (~137 s measured in Debug on the
// reference install; the whole VM census is milliseconds). Budget 300 s. It is
// a corpus case: it skips itself without JC_GAME_ROOT and runs under the
// explicit `-R "corpus:"` pattern with the game root set.

TEST_CASE("corpus: every shipped mission runs the acceptance route when JC_GAME_ROOT is set",
          "[mission][census][corpus][W12]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    const JCResult<ArchiveReader> reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    const MissionCatalog catalog = MissionCatalog::shipped();

    std::vector<MissionAcceptanceRun> runs;
    runs.reserve(jc_shipped_missions().size());
    for (const ShippedMissionRecord &record : jc_shipped_missions()) {
        const JCResult<std::vector<std::uint8_t>> bytes =
            catalog.resolve_mission(record.id, reader.value());
        REQUIRE(bytes.has_value());
        const JCResult<MissionDefinition> parsed =
            jc_parse_mission(bytes.value(), record.archive_name);
        if (!parsed.has_value()) {
            INFO("parse failed for " << record.id << ": " << parsed.error().format());
        }
        REQUIRE(parsed.has_value());
        // Two runs per mission: identical evidence (hashes, objectives,
        // unhandled list). Parsing dominates the wall time, not the VM.
        const MissionAcceptanceEvidence evidence =
            run_mission_acceptance_twice(record.id, parsed.value());
        INFO(record.id);
        REQUIRE(evidence.deterministic);
        runs.push_back(evidence.run);
    }

    // Deterministic report: one line per mission in catalog order, then the
    // aggregate. Printed so the numbers are recorded in the test output.
    for (const MissionAcceptanceRun &run : runs) {
        std::vector<std::pair<std::size_t, std::string>> top;
        for (const auto &[text, count] : run.unhandled_token_counts) {
            top.emplace_back(count, text);
        }
        std::sort(top.begin(), top.end(), [](const auto &lhs, const auto &rhs) {
            return lhs.first != rhs.first ? lhs.first > rhs.first : lhs.second < rhs.second;
        });
        std::string top_text;
        for (std::size_t index = 0; index < std::min<std::size_t>(top.size(), 3); ++index) {
            top_text += (index == 0 ? "" : ",") + top[index].second;
        }
        std::size_t routed = 0;
        for (const auto &[system, count] : run.routed_engine_events) {
            (void)system;
            routed += count;
        }
        std::printf("%-24s %-8s obj=%zu/%zu unhandled=%-4zu routed=%-4zu cmd=%016llx "
                    "state=%016llx top=%s\n",
                    run.id.c_str(), jc_mission_acceptance_status_name(run.status),
                    run.objectives_satisfied, run.objectives.size(), run.unhandled, routed,
                    static_cast<unsigned long long>(run.command_hash),
                    static_cast<unsigned long long>(run.state_hash), top_text.c_str());
    }

    const MissionAcceptanceCensus census = jc_mission_acceptance_census(runs);
    std::printf("census: missions=%zu complete=%zu outro=%zu playing=%zu failed=%zu "
                "no_objectives=%zu objectives=%zu/%zu walk_tokens=%zu commands=%zu "
                "unhandled=%zu aggregate=%016llx\n",
                census.missions, census.complete, census.outro, census.playing, census.failed,
                census.no_objectives, census.objectives_satisfied, census.objectives_added,
                census.walk_tokens, census.commands, census.unhandled,
                static_cast<unsigned long long>(census.aggregate_hash));
    for (const auto &[token_class, count] : census.unhandled_by_class) {
        std::printf("remaining class %-16s %zu\n", token_class.c_str(), count);
    }
    for (const auto &[system, count] : census.routed_engine_events) {
        std::printf("routed class    %-16s %zu\n", system.c_str(), count);
    }
    for (const std::string &stop : census.stops) {
        std::printf("stop %s\n", stop.c_str());
    }

    // Pinned census (W12.2; deliberate update only). The route is the
    // harness's documented deterministic walk, so these values are exact on
    // the reference install; `unhandled` is a monotone ceiling (lowering rows
    // only decreases it).
    CHECK(census.missions == 201);
    CHECK(census.complete == 123);
    CHECK(census.outro == 0);
    CHECK(census.playing == 67);
    CHECK(census.failed == 11);
    CHECK(census.no_objectives == 66);
    CHECK(census.objectives_added == 349);
    CHECK(census.objectives_satisfied == 338);
    CHECK(census.walk_tokens == 13444);
    CHECK(census.commands == 5494);
    CHECK(census.unhandled <= 1504);
    // Aggregation invariants (never a silent skip): every mission has one
    // status, and every retained token has one class.
    CHECK(census.complete + census.outro + census.playing + census.failed == census.missions);
    CHECK(census.stops.size() == census.missions - census.complete);
    std::size_t classified = 0;
    for (const auto &[token_class, count] : census.unhandled_by_class) {
        (void)token_class;
        classified += count;
    }
    CHECK(classified == census.unhandled);
    CHECK(census.objectives_satisfied <= census.objectives_added);

    // Named routes end-to-end: A1M1 (the reference route) plus two more
    // shipped missions that complete.
    const auto find_run = [&runs](std::string_view id) -> const MissionAcceptanceRun * {
        for (const MissionAcceptanceRun &run : runs) {
            if (run.id == id) {
                return &run;
            }
        }
        return nullptr;
    };
    const MissionAcceptanceRun *a1m1 = find_run("A1M1");
    REQUIRE(a1m1 != nullptr);
    CHECK(a1m1->status == MissionAcceptanceStatus::complete);
    CHECK(a1m1->objectives.size() == 5);
    CHECK(a1m1->objectives_satisfied == 5);
    const MissionAcceptanceRun *a1m2 = find_run("A1M2");
    REQUIRE(a1m2 != nullptr);
    CHECK(a1m2->status == MissionAcceptanceStatus::complete);
    CHECK(a1m2->objectives.size() == 3);
    CHECK(a1m2->objectives_satisfied == 3);
    const MissionAcceptanceRun *a2m10 = find_run("A2M10");
    REQUIRE(a2m10 != nullptr);
    CHECK(a2m10->status == MissionAcceptanceStatus::complete);
    CHECK(a2m10->objectives.size() == 7);
    CHECK(a2m10->objectives_satisfied == 7);
}
