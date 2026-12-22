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
#include "assets/blo_reader.hpp"
#include "mission/mission_catalog.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"
#include "mission/mission_world_map.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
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

// --- archive inventory helpers (corpus sweep; same walk as the W1.2 corpus) --

std::string lowercase(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char character : text) {
        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }
    return result;
}

bool ends_with_ci(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) {
        return false;
    }
    for (std::size_t index = 0; index < suffix.size(); ++index) {
        const char lhs = text[text.size() - suffix.size() + index];
        const char rhs = suffix[index];
        const auto lower = [](char character) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        };
        if (lower(lhs) != lower(rhs)) {
            return false;
        }
    }
    return true;
}

std::string path_base(std::string_view path) {
    const std::size_t cut = path.find_last_of("\\/");
    return std::string(cut == std::string_view::npos ? path : path.substr(cut + 1));
}

// Every .blo payload in archive inventory order (record order, entry order):
// the set the W1.2 scene index walks (reference build_scene_index parity).
std::vector<std::pair<std::string, std::vector<std::uint8_t>>>
collect_blo_payloads(const ArchiveReader &reader) {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> blobs;
    for (const PcTabRecord &record : reader.table().records()) {
        const JCResult<std::vector<SarcEntry>> entries = reader.list_sarc(record);
        if (!entries.has_value()) {
            continue; // not a SARC record
        }
        const JCResult<std::vector<std::uint8_t>> payload = reader.read_payload(record);
        if (!payload.has_value()) {
            continue;
        }
        for (const SarcEntry &entry : entries.value()) {
            if (!ends_with_ci(entry.name, ".blo") || entry.size == 0) {
                continue;
            }
            const std::uint64_t end = static_cast<std::uint64_t>(entry.offset) + entry.size;
            if (end > payload.value().size()) {
                continue;
            }
            blobs.emplace_back(
                path_base(entry.name),
                std::vector<std::uint8_t>(
                    payload.value().begin() + static_cast<std::ptrdiff_t>(entry.offset),
                    payload.value().begin() + static_cast<std::ptrdiff_t>(end)));
        }
    }
    return blobs;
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
    // Default walk mode: the static feed does not treat an authored terminal
    // token as a request from the mission's own state machine.
    const MissionAcceptanceRun skipped = run_mission_acceptance("SYNTH", definition);
    CHECK(skipped.status == MissionAcceptanceStatus::playing);
    CHECK(skipped.terminal_tokens_skipped == 1);

    // Legacy exhaustive mode feeds every authored token, including gameover.
    MissionAcceptanceOptions exhaustive;
    exhaustive.feed_terminal_tokens = true;
    const MissionAcceptanceRun run = run_mission_acceptance("SYNTH", definition, exhaustive);
    CHECK(run.status == MissionAcceptanceStatus::failed);
    CHECK(run.completion.find("gameover") != std::string::npos);
    CHECK(run.terminal_tokens_skipped == 0);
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

// --- playability sweep (W12.4) ----------------------------------------------

TEST_CASE("sweep: playable requires VM completion and an assembled world",
          "[mission][acceptance][W12]") {
    MissionAcceptanceRun run;
    run.id = "SYNTH";
    run.status = MissionAcceptanceStatus::complete;
    run.completion = "complete: MissionFlow";
    MissionSweepWorld world;
    world.mapped = true;
    world.resolved = true;
    world.scene = "st_test.blo";
    world.assembled = true;
    world.top_level_records = 7;
    const MissionSweepRecord record = jc_mission_sweep_record(run, world, MissionCategory::mission);
    CHECK(record.verdict == MissionSweepVerdict::playable);
    CHECK(record.vm_complete);
    CHECK(record.reasons.empty());
    CHECK(jc_mission_sweep_line(record).find(" playable ") != std::string::npos);

    world.assembled = false;
    world.detail = "payload missing";
    const MissionSweepRecord blocked =
        jc_mission_sweep_record(run, world, MissionCategory::mission);
    CHECK(blocked.verdict == MissionSweepVerdict::blocked);
    REQUIRE(blocked.reasons.size() == 1);
    CHECK(blocked.reasons.front() == "world_not_assembled");
}

TEST_CASE("sweep: categories decide whether the mission definition applies",
          "[mission][acceptance][W12]") {
    MissionAcceptanceRun run;
    run.id = "SYNTH";
    run.status = MissionAcceptanceStatus::playing;
    run.completion = "stop: playing - no objectives added";
    MissionSweepWorld world;
    world.mapped = true;
    world.assembled = true;

    // An objective-less activity is not an objective mission: its completion is
    // its own world/session mechanic, reported - never a faked objective.
    const MissionSweepRecord activity =
        jc_mission_sweep_record(run, world, MissionCategory::activity);
    CHECK(activity.verdict == MissionSweepVerdict::blocked);
    CHECK(activity.reasons == std::vector<std::string>{"activity_mechanic"});

    // A global table (or briefing/area) is not a mission at all.
    const MissionSweepRecord global = jc_mission_sweep_record(run, world, MissionCategory::global);
    CHECK(global.verdict == MissionSweepVerdict::not_applicable);
    CHECK(global.reasons == std::vector<std::string>{"not_a_mission"});
    CHECK(jc_mission_sweep_line(global).find(" not_applicable ") != std::string::npos);
}

TEST_CASE("sweep: activity evidence names the owners and counts lifecycle requests",
          "[mission][acceptance][W12]") {
    MissionObject manager = make_object(0, "CDropoffManager", "CDropoffManager1");
    MissionObject trigger = make_object(1, "CTrigger", "DropoffTrigger");
    MissionTriggerFields trigger_fields;
    trigger_fields.action_tokens = {"waiting_for_mission_complete", "complete_sidemission"};
    trigger_fields.event_tokens = {"complete_sidemission", "fail_sidemission"};
    trigger.trigger = std::move(trigger_fields);
    const MissionDefinition definition = make_definition({manager, trigger});

    const MissionActivityEvidence evidence = jc_mission_activity_evidence(definition);
    CHECK(evidence.mechanic == "dropoff_manager");
    CHECK_FALSE(evidence.decoded);
    CHECK(evidence.managers == 1);
    CHECK(evidence.complete_requests == 2);
    CHECK(evidence.fail_requests == 1);

    MissionAcceptanceRun run;
    run.id = "SIDEMISSIONDROPOFF";
    run.status = MissionAcceptanceStatus::playing;
    run.completion = "stop: playing - no objectives added";
    MissionSweepWorld world;
    world.mapped = true;
    world.assembled = true;
    const MissionSweepRecord record =
        jc_mission_sweep_record(run, world, MissionCategory::activity, evidence);
    CHECK(record.verdict == MissionSweepVerdict::blocked);
    CHECK(record.reasons == std::vector<std::string>{"activity_mechanic"});
    CHECK(record.activity == evidence);
    const std::string line = jc_mission_sweep_line(record);
    CHECK(line.find(" activity=dropoff_manager decoded=0 ") != std::string::npos);
    CHECK(line.find(" complete_req=2 fail_req=1 ") != std::string::npos);
}

TEST_CASE("sweep: only a decoded activity mechanic reports activity_complete",
          "[mission][acceptance][W12]") {
    MissionAcceptanceRun run;
    run.id = "SYNTH_ACTIVITY";
    run.status = MissionAcceptanceStatus::playing;
    run.completion = "stop: playing - no objectives added";
    MissionSweepWorld world;
    world.mapped = true;
    world.assembled = true;

    MissionActivityEvidence decoded;
    decoded.mechanic = "safehouse";
    decoded.decoded = true;
    decoded.managers = 1;
    decoded.complete_requests = 1;
    const MissionSweepRecord complete =
        jc_mission_sweep_record(run, world, MissionCategory::activity, decoded);
    CHECK(complete.verdict == MissionSweepVerdict::activity_complete);
    CHECK(complete.reasons.empty());
    CHECK(std::string(jc_mission_sweep_verdict_name(complete.verdict)) == "activity_complete");

    // A competing fail request keeps it blocked: the static walk cannot pick
    // the branch the player's state machine would.
    MissionActivityEvidence competing = decoded;
    competing.fail_requests = 1;
    CHECK(jc_mission_sweep_record(run, world, MissionCategory::activity, competing).verdict ==
          MissionSweepVerdict::blocked);

    // An undecoded mechanic never completes, even with a complete request.
    MissionActivityEvidence undecoded = decoded;
    undecoded.decoded = false;
    CHECK(jc_mission_sweep_record(run, world, MissionCategory::activity, undecoded).verdict ==
          MissionSweepVerdict::blocked);

    // A retained token keeps it blocked too: activity completion is not a
    // reason to hide an unhandled token.
    MissionAcceptanceRun missing = run;
    missing.unhandled_tokens = {"mystery_event"};
    missing.unhandled_by_class = {{"unknown", 1}};
    CHECK(jc_mission_sweep_record(missing, world, MissionCategory::activity, decoded).verdict ==
          MissionSweepVerdict::blocked);

    const std::vector<MissionSweepRecord> records = {
        complete, jc_mission_sweep_record(run, world, MissionCategory::activity, undecoded)};
    const MissionSweepCensus census = jc_mission_sweep_census(records);
    CHECK(census.activity_complete == 1);
    CHECK(census.activity_complete_by_category.at("activity") == 1);
    CHECK(census.blocked == 1);
    CHECK(census.activity_mechanic_counts.at("safehouse") == 1);
    CHECK(census.activity_mechanic_decoded_counts.empty());
}

TEST_CASE("sweep: a blocked mission names its exact missing token and class",
          "[mission][acceptance][W12]") {
    MissionAcceptanceRun run;
    run.id = "A1M1";
    run.status = MissionAcceptanceStatus::playing;
    run.completion = "stop: playing - no objectives added";
    run.unhandled_tokens = {"a1m1_start", "mystery_event"};
    run.unhandled_by_class = {{"mission_local", 1}, {"unknown", 1}};
    MissionSweepWorld world;
    world.mapped = true;
    world.assembled = true;
    const MissionSweepRecord record = jc_mission_sweep_record(run, world, MissionCategory::mission);
    CHECK(record.verdict == MissionSweepVerdict::blocked);
    CHECK(record.missing_tokens == std::vector<std::string>{"a1m1_start", "mystery_event"});
    CHECK(record.missing_by_class.at("mission_local") == 1);
    CHECK(record.missing_by_class.at("unknown") == 1);
    const std::string line = jc_mission_sweep_line(record);
    CHECK(line.find("mission_local=1") != std::string::npos);
    CHECK(line.find("unknown=1") != std::string::npos);
    CHECK(line.find("vm_no_objectives") != std::string::npos);
}

TEST_CASE("sweep: the census aggregates and the report hash is deterministic",
          "[mission][acceptance][W12]") {
    const auto make = [](std::string id, MissionAcceptanceStatus status,
                         std::vector<std::string> missing, bool assembled,
                         MissionCategory category = MissionCategory::mission) {
        MissionAcceptanceRun run;
        run.id = std::move(id);
        run.status = status;
        for (const std::string &token : missing) {
            run.unhandled_tokens.push_back(token);
            ++run.unhandled_by_class[jc_mission_token_class(run.id, token)];
        }
        MissionSweepWorld world;
        world.mapped = true;
        world.resolved = true;
        world.scene = "st_test.blo";
        world.assembled = assembled;
        return jc_mission_sweep_record(run, world, category);
    };
    const std::vector<MissionSweepRecord> records = {
        make("A", MissionAcceptanceStatus::complete, {}, true),
        make("B", MissionAcceptanceStatus::playing, {"b_start"}, true),
        make("C", MissionAcceptanceStatus::complete, {}, false),
    };
    const MissionSweepCensus census = jc_mission_sweep_census(records);
    CHECK(census.missions == 3);
    CHECK(census.playable == 1);
    CHECK(census.blocked == 2);
    CHECK(census.not_applicable == 0);
    CHECK(census.vm_complete == 2);
    CHECK(census.world_mapped == 3);
    CHECK(census.world_resolved == 3);
    CHECK(census.fallback_worlds == 0);
    CHECK(census.renderable == 2);
    CHECK(census.entries_by_category.at("mission") == 3);
    CHECK(census.playable_by_category.at("mission") == 1);
    CHECK(census.blocked_by_category.at("mission") == 2);
    CHECK(census.blocked_by_class.at("mission_local") == 1);
    CHECK(census.blocked_by_reason.at("vm_no_objectives") == 1);
    CHECK(census.blocked_by_reason.at("vm_missing_tokens") == 1);
    CHECK(census.blocked_by_reason.at("world_not_assembled") == 1);
    CHECK(census.missing_token_counts.at("b_start") == 1);
    const MissionSweepCensus again = jc_mission_sweep_census(records);
    CHECK(again.report_hash == census.report_hash);
    // Input order is part of the report identity.
    const std::vector<MissionSweepRecord> swapped = {records[1], records[0], records[2]};
    CHECK(jc_mission_sweep_census(swapped).report_hash != census.report_hash);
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
    std::vector<MissionDefinition> definitions;
    definitions.reserve(jc_shipped_missions().size());
    for (const ShippedMissionRecord &record : jc_shipped_missions()) {
        const JCResult<std::vector<std::uint8_t>> bytes =
            catalog.resolve_mission(record.id, reader.value());
        REQUIRE(bytes.has_value());
        JCResult<MissionDefinition> parsed = jc_parse_mission(bytes.value(), record.archive_name);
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
        definitions.push_back(std::move(parsed.value()));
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

    // W12.4: the world half of the sweep. One .blo inventory for every
    // mission; each mission maps through the W1.2 cover rule and the mapped
    // scene payload is checked headless (present, parses, has top-level
    // records). Rendering stays frontend: assembly is the honest C++ bound.
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> blobs =
        collect_blo_payloads(reader.value());
    REQUIRE_FALSE(blobs.empty());
    std::vector<MissionBloPayload> views;
    views.reserve(blobs.size());
    for (const auto &[name, payload] : blobs) {
        views.push_back(MissionBloPayload{name, payload});
    }
    std::vector<MissionSweepRecord> sweep;
    sweep.reserve(runs.size());
    for (std::size_t index = 0; index < runs.size(); ++index) {
        MissionSweepWorld world;
        const JCResult<MissionWorldMapReport> mapped =
            jc_map_mission_world(runs[index].id, definitions[index], views);
        if (mapped.has_value()) {
            const MissionWorldMapReport &report = mapped.value();
            world.mapped = true;
            world.resolved = report.match.resolved;
            world.fallback = report.fallback;
            world.scene = report.scene;
            world.attached = report.attach_scoped;
            const std::vector<std::uint8_t> *scene_bytes = nullptr;
            for (const auto &[name, payload] : blobs) {
                if (lowercase(name) == lowercase(report.scene)) {
                    scene_bytes = &payload;
                    break;
                }
            }
            if (scene_bytes == nullptr) {
                world.detail = "payload missing";
            } else {
                const JCResult<BloFile> blo = jc_parse_blo(*scene_bytes, report.scene);
                if (!blo.has_value()) {
                    world.detail = "parse failed: " + blo.error().format();
                } else if (blo.value().top_level_count == 0) {
                    world.detail = "no top-level records";
                } else {
                    world.assembled = true;
                    world.top_level_records = blo.value().top_level_count;
                }
            }
        } else {
            world.detail = mapped.error().format(); // empty mission id is the only error
        }
        const MissionActivityEvidence activity = jc_mission_activity_evidence(definitions[index]);
        sweep.push_back(jc_mission_sweep_record(runs[index], world,
                                                jc_shipped_missions()[index].category, activity));
    }
    for (const MissionSweepRecord &record : sweep) {
        std::printf("sweep %s\n", jc_mission_sweep_line(record).c_str());
        for (const std::string &token : record.missing_tokens) {
            std::printf("  missing %s %s %s\n", record.id.c_str(),
                        jc_mission_token_class(record.id, token).c_str(), token.c_str());
        }
    }
    const MissionSweepCensus sweep_census = jc_mission_sweep_census(sweep);
    std::printf("sweep: missions=%zu playable=%zu blocked=%zu not_applicable=%zu vm_complete=%zu "
                "world_mapped=%zu world_resolved=%zu fallback_worlds=%zu renderable=%zu "
                "report=%016llx\n",
                sweep_census.missions, sweep_census.playable, sweep_census.blocked,
                sweep_census.not_applicable, sweep_census.vm_complete, sweep_census.world_mapped,
                sweep_census.world_resolved, sweep_census.fallback_worlds, sweep_census.renderable,
                static_cast<unsigned long long>(sweep_census.report_hash));
    const auto category_count = [](const std::map<std::string, std::size_t> &counts,
                                   const std::string &category) {
        const auto found = counts.find(category);
        return found == counts.end() ? std::size_t{0} : found->second;
    };
    for (const auto &[category, entries] : sweep_census.entries_by_category) {
        std::printf("sweep category %-8s entries=%zu playable=%zu blocked=%zu "
                    "not_applicable=%zu activity_complete=%zu\n",
                    category.c_str(), entries,
                    category_count(sweep_census.playable_by_category, category),
                    category_count(sweep_census.blocked_by_category, category),
                    category_count(sweep_census.not_applicable_by_category, category),
                    category_count(sweep_census.activity_complete_by_category, category));
    }
    for (const auto &[mechanic, count] : sweep_census.activity_mechanic_counts) {
        std::printf("sweep activity mechanic %-24s entries=%zu decoded=%zu\n", mechanic.c_str(),
                    count, category_count(sweep_census.activity_mechanic_decoded_counts, mechanic));
    }
    for (const auto &[reason, count] : sweep_census.blocked_by_reason) {
        std::printf("sweep blocked reason %-20s %zu\n", reason.c_str(), count);
    }
    for (const auto &[token_class, count] : sweep_census.blocked_by_class) {
        std::printf("sweep blocked class  %-20s %zu\n", token_class.c_str(), count);
    }
    for (const auto &[token, count] : census.unhandled_token_counts) {
        std::printf("missing token %-40s %zu\n", token.c_str(), count);
    }

    // Pinned census (W12.2; deliberate update only). The route is the
    // harness's documented deterministic walk, so these values are exact on
    // the reference install; `unhandled` is a monotone ceiling (lowering rows
    // only decreases it). W12.3 lowered trigger-disable and relay-extra
    // inputs plus the corpus MemorySave spelling: unhandled 1504 -> 832,
    // commands 5494 -> 5278 (the trigger event list is no longer fired on
    // entry); every other census value is unchanged and A1M1 still completes
    // 5/5. W14.B1 (ASCII case-insensitive decoded token matching) lowered
    // unhandled 832 -> 828 (the only newly matched variants are
    // a2m07_objective02_activate x2 and a2m08_objectivetrain_activate x2);
    // commands, objectives, walk tokens and A1M1 are unchanged. W14.B2
    // (relay enable state) lowered unhandled 828 -> 811 and commands
    // 5278 -> 5274: disabled relays no longer fire their out lists, so the
    // unhandled out-token occurrences disappear (A1M1 acceptance 68 -> 63).
    // Walk tokens, objectives and the mission status split are unchanged.
    // W14.19 (D2 class set) lowered unhandled 811 -> 763 and moved the walk
    // pins: walk_tokens 13444 -> 17250 and commands 5274 -> 2658 (the actor
    // visibility latch stops duplicate enable_actor commands). The new
    // decoded consumers (CGroupSpawner enable, CCounter, CGuiTimerWindow,
    // CSplineAnimation, CTrain, CItemPickup, CSimpleRigidObject show,
    // split CActionIcon action tokens) are fed by the walk, and the newly
    // typed roots also feed their producer lists (CGuiTimerWindow fire,
    // CTimerObject alt start, ...); every added token is either consumed or
    // deliberately retained. A1M1 still completes 5/5 with 63 unhandled.
    // W14.20 (D3 walk mode) stopped feeding authored terminal failure tokens:
    // a static producer-list walk is not the mission's state machine asking
    // for `gameover`. complete 123 -> 132, playing 67 -> 69, failed 11 -> 0,
    // walk_tokens 17250 -> 17228 (22 skipped gameover feeds); the two new
    // playing entries are objective-less (airstrike activity and the worldsim
    // table). Unhandled, objectives, commands and A1M1 are unchanged.
    CHECK(census.missions == 201);
    CHECK(census.complete == 132);
    CHECK(census.outro == 0);
    CHECK(census.playing == 69);
    CHECK(census.failed == 0);
    CHECK(census.no_objectives == 66);
    CHECK(census.objectives_added == 349);
    CHECK(census.objectives_satisfied == 338);
    CHECK(census.walk_tokens == 17228);
    CHECK(census.commands == 2658);
    CHECK(census.unhandled <= 763);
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

    // W12.4 sweep pins (deliberate update only). "Playable" is the documented
    // per-category definition: for mission/activity entries the VM completes
    // under the scripted route AND the world assembles headlessly; area,
    // briefing and global entries are not missions and report
    // not_applicable. The labelled W1.2 fallback does not block (it is a
    // loadable world and the plan names it the normal unresolved outcome); it
    // is counted separately so it is never hidden. Rendering is frontend.
    std::printf("class census:\n");
    std::map<std::string, std::size_t> class_census;
    for (const MissionDefinition &definition : definitions) {
        for (const MissionClassCount &row : definition.class_census) {
            class_census[row.class_name] += row.count;
        }
    }
    for (const auto &[class_name, count] : class_census) {
        std::printf("class %-32s %zu\n", class_name.c_str(), count);
    }

    CHECK(sweep_census.missions == 201);
    CHECK(sweep_census.playable == 129);
    CHECK(sweep_census.blocked == 15);
    CHECK(sweep_census.not_applicable == 57);
    CHECK(sweep_census.vm_complete == 132);
    CHECK(sweep_census.world_mapped == 201);
    // W14.20: per-category verdicts. The 129 playable entries are exactly the
    // reference `--mission-list=verbose` "has objectives" set (21 story
    // missions + 108 activities; its playable=129 is objectives>0). The 15
    // blocked activities are the reference's objective-less activities: their
    // completion is a world/session mechanic, not the mission VM.
    CHECK(sweep_census.entries_by_category.at("mission") == 21);
    CHECK(sweep_census.playable_by_category.at("mission") == 21);
    CHECK(sweep_census.entries_by_category.at("activity") == 123);
    CHECK(sweep_census.playable_by_category.at("activity") == 108);
    CHECK(sweep_census.blocked_by_category.at("activity") == 15);
    // W14.20 follow-up: the 15 blocked activities keep their own named
    // mechanic. No activity manager is decoded in the reference, so no
    // record qualifies for activity_complete (a decoded mechanic plus an
    // authored complete request, no fail request, no retained token and an
    // assembled world). The mechanic table counts blocked activity entries
    // only: 6 group-spawner, 6 named-point-finder+group-spawner,
    // 1 side-mission type table, 1 dropoff manager, 1 garage logic.
    CHECK(sweep_census.activity_complete == 0);
    CHECK(sweep_census.activity_complete_by_category.empty());
    CHECK(sweep_census.activity_mechanic_decoded_counts.empty());
    CHECK(sweep_census.activity_mechanic_counts.at("group_spawner") == 6);
    CHECK(sweep_census.activity_mechanic_counts.at("named_point_finder,group_spawner") == 6);
    CHECK(sweep_census.activity_mechanic_counts.at("side_mission_type") == 1);
    CHECK(sweep_census.activity_mechanic_counts.at("dropoff_manager") == 1);
    CHECK(sweep_census.activity_mechanic_counts.at("garage") == 1);
    {
        std::size_t mechanic_total = 0;
        for (const auto &[mechanic, count] : sweep_census.activity_mechanic_counts) {
            (void)mechanic;
            mechanic_total += count;
        }
        CHECK(mechanic_total == 15);
    }
    // The three activities with retained tokens: authored complete and fail
    // requests are balanced, so the static walk cannot pick a completing
    // branch even if a mechanic were decoded, and every token keeps its exact
    // text.
    for (const MissionSweepRecord &record : sweep) {
        INFO(record.id);
        if (record.id == "BENITOSIDEMAIRSTRIKE6") {
            CHECK(record.activity.complete_requests == 0);
            CHECK(record.activity.fail_requests == 0);
            CHECK(record.missing_tokens ==
                  std::vector<std::string>{"enable_teleport_button", "teleport_here",
                                           "enable_teleport_button", "teleport_here"});
        } else if (record.id == "SIDEMISSIONDROPOFF") {
            CHECK(record.activity.complete_requests == 3);
            CHECK(record.activity.fail_requests == 2);
            CHECK(record.missing_tokens ==
                  std::vector<std::string>{"waiting_for_mission_complete", "police_seize_dropoff",
                                           "guerilla_exchange_dropoff", "guerilla_steal_dropoff",
                                           "rioja_exchange_dropoff", "rioja_steal_dropoff",
                                           "disable_emp_obj", "disable_emp_obj"});
        } else if (record.id == "SIDEMISSIONHIJACKDROPOFFLOGIC") {
            CHECK(record.activity.complete_requests == 6);
            CHECK(record.activity.fail_requests == 6);
            CHECK(record.missing_tokens ==
                  std::vector<std::string>{"disable_sm_outcar_nag", "disable_sm_outcar_nag"});
        }
    }
    for (const char *category : {"area", "briefing", "global"}) {
        CHECK(sweep_census.not_applicable_by_category.at(category) ==
              sweep_census.entries_by_category.at(category));
    }
    // W14.18: the position collection now skips a CObjective root without a
    // string key exactly like the reference (`continue` before the marker is
    // read), so A1M25 takes the labelled fallback like the reference instead
    // of resolving against the full inventory: 43/158 -> 42/159.
    CHECK(sweep_census.world_resolved == 42);
    CHECK(sweep_census.fallback_worlds == 159);
    CHECK(sweep_census.renderable == 201);
    // W14.B1 moved the sweep hash deliberately (per-mission missing-token
    // rows lost the four case-variant tokens above); every aggregate count is
    // unchanged. W14.B2 moved it again: the relay enable state removes 17
    // unhandled occurrences from the per-mission rows (A1M1 68 -> 63); every
    // sweep aggregate count (playable/blocked/world) is unchanged. W14.18
    // moved it again with the world split above (A1M25 fallback); the
    // playable/blocked counts are unchanged. W14.19 moved it again with the
    // lowered per-mission missing-token rows (unhandled 811 -> 763, camera
    // sequences typed as sequencers); every sweep aggregate count is
    // unchanged. W14.20 moved it with the terminal-token walk mode and the
    // per-category verdicts (playable 123 -> 129, blocked 78 -> 15,
    // not_applicable 57). W14.20 follow-up moved it again by mixing each
    // record's activity evidence (owner list, decoded flag, complete/fail
    // request counts) into the hash; every aggregate count is unchanged
    // because no activity manager is decoded.
    CHECK(sweep_census.report_hash == 0x43461e3906797f61ull);
    // The sweep census is deterministic over the same records.
    CHECK(jc_mission_sweep_census(sweep).report_hash == sweep_census.report_hash);
    // Every blocked entry carries at least one reason, every playable one
    // none, and every not-applicable one only the category label: never a
    // silent skip.
    for (const MissionSweepRecord &record : sweep) {
        INFO(record.id);
        if (record.verdict == MissionSweepVerdict::blocked) {
            CHECK_FALSE(record.reasons.empty());
        } else if (record.verdict == MissionSweepVerdict::playable) {
            CHECK(record.reasons.empty());
        } else {
            CHECK(record.reasons == std::vector<std::string>{"not_a_mission"});
        }
    }
    // A blocked mission names its exact missing class: the first mission that
    // retains a mission-local token reports that class.
    for (const MissionSweepRecord &record : sweep) {
        if (record.missing_tokens.empty()) {
            continue;
        }
        const std::string token_class =
            jc_mission_token_class(record.id, record.missing_tokens.front());
        INFO(record.id << " " << record.missing_tokens.front());
        CHECK(record.missing_by_class.count(token_class) == 1);
        break;
    }
}
