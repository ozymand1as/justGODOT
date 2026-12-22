// Mission support tests (docs/next-steps.md step 13 / M14; M6;
// docs/decoding-reference.md 8.1-8.3; docs/implementation-plan.md 6.3/9.3).
// All synthetic: in-memory MissionDefinitions plus one opt-in corpus case
// (A1M1 via the catalog) that skips itself when JC_GAME_ROOT is unset.
// CI-safe (no corpus required, no wall clock, no randomness).
//
// Provenance note: the coverage audit pins the NATIVE seam's documented
// token surface (mission_runtime.hpp / mission_tokens.hpp); the catalog pins
// that the mission path is data-driven (no hardcoded A1M1 script).

#include "mission/mission_catalog.hpp"
#include "mission/mission_runtime.hpp"
#include "mission/mission_tokens.hpp"
#include "mission/token_coverage.hpp"

#include "archive/archive_reader.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// --- synthetic mission builders (same idiom as test_mission_runtime.cpp) -----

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
                             std::vector<std::string> complete_tokens = {}) {
    MissionObject object = make_object(index, "CObjective", "Objective" + std::to_string(index));
    MissionObjectiveFields fields;
    fields.objective_key = std::string(key);
    fields.add_tokens = std::move(add_tokens);
    fields.complete_tokens = std::move(complete_tokens);
    object.objective = std::move(fields);
    return object;
}

MissionObject make_dialog(std::size_t index, std::string_view sound,
                          std::vector<std::string> start_tokens,
                          std::vector<std::string> finish_tokens = {}) {
    MissionObject object = make_object(index, "CDialog", "Dialog" + std::to_string(index));
    MissionDialogFields fields;
    fields.sound = std::string(sound);
    fields.start_tokens = std::move(start_tokens);
    fields.finish_tokens = std::move(finish_tokens);
    object.dialog = std::move(fields);
    return object;
}

MissionObject make_music(std::size_t index, std::string_view asset,
                         std::vector<std::string> start_tokens,
                         std::vector<std::string> stop_switch_tokens = {}) {
    MissionObject object = make_object(index, "CMusicObject", "Music" + std::to_string(index));
    MissionMusicFields fields;
    fields.asset = std::string(asset);
    fields.start_tokens = std::move(start_tokens);
    fields.stop_switch_tokens = std::move(stop_switch_tokens);
    object.music = std::move(fields);
    return object;
}

MissionObject make_spawn(std::size_t index, std::string_view class_name,
                         std::string_view template_reference,
                         std::vector<std::string> spawn_trigger_tokens = {}) {
    MissionObject object = make_object(index, class_name, "Spawn" + std::to_string(index));
    MissionSpawnFields fields;
    fields.template_reference = std::string(template_reference);
    fields.spawn_trigger_tokens = std::move(spawn_trigger_tokens);
    fields.deferred = !fields.spawn_trigger_tokens.empty();
    object.spawn = std::move(fields);
    return object;
}

MissionObject make_timer(std::size_t index, std::vector<std::string> listen_tokens,
                         std::vector<std::string> fire_tokens,
                         std::optional<float> delay_seconds = std::nullopt) {
    MissionObject object = make_object(index, "CTimerObject", "Timer" + std::to_string(index));
    MissionTimerFields fields;
    fields.listen_tokens = std::move(listen_tokens);
    fields.fire_tokens = std::move(fire_tokens);
    fields.delay_seconds = delay_seconds;
    object.timer = std::move(fields);
    return object;
}

MissionObject make_relay(std::size_t index, std::vector<std::string> in_tokens,
                         std::vector<std::string> out_tokens) {
    MissionObject object = make_object(index, "CRelay", "Relay" + std::to_string(index));
    MissionRelayFields fields;
    fields.in_tokens = std::move(in_tokens);
    fields.out_tokens = std::move(out_tokens);
    object.relay = std::move(fields);
    return object;
}

MissionObject make_counter(std::size_t index, std::optional<std::int32_t> target,
                           std::vector<std::string> enable_events,
                           std::vector<std::string> add_events) {
    MissionObject object =
        make_object(index, "CGuiCounterObject", "Counter" + std::to_string(index));
    MissionCounterFields fields;
    fields.target = target;
    fields.enable_events = std::move(enable_events);
    fields.add_events = std::move(add_events);
    object.counter = std::move(fields);
    return object;
}

// Axis-aligned box volume: rows of length 10 => half-extent 5 on every axis,
// centred on `centre` (same idiom as the runtime tests).
MissionObject make_trigger(std::size_t index, std::vector<std::string> enable_tokens,
                           std::vector<std::string> action_tokens) {
    MissionObject object = make_object(index, "CTrigger", "Trigger" + std::to_string(index));
    MissionTriggerFields fields;
    fields.enable_tokens = std::move(enable_tokens);
    fields.action_tokens = std::move(action_tokens);
    object.trigger = std::move(fields);
    MissionTransform transform;
    transform.values[0] = 10.0f;
    transform.values[4] = 10.0f;
    transform.values[8] = 10.0f;
    transform.position = MissionVec3{0.0f, 0.0f, 0.0f};
    object.transform = transform;
    return object;
}

MissionToken make_token(std::string_view text) {
    MissionToken token;
    token.text = std::string(text);
    return token;
}

// Every WorldCommandKind MissionRuntime emits after W5.3 (mission_tokens.hpp /
// mission_runtime.hpp): no kind is producer-deferred anymore.
const std::set<std::string> kEmittedCommandKinds = {
    "spawn_agent",        "spawn_vehicle",       "spawn_object",  "enable_actor", "play_audio",
    "show_hud",           "set_invulnerability", "set_blindness", "teleport",     "queue_movie",
    "capture_checkpoint", "start_music",         "stop_music",
};

bool row_is_command(std::string_view token_class) {
    return token_class.rfind("command.", 0) == 0;
}

} // namespace

// --- token coverage audit -----------------------------------------------------

TEST_CASE("coverage: every token class is handled or named-unhandled",
          "[mission][support][coverage]") {
    // The gate: the base map leaves no unhandled token unnamed — the
    // unhandled-token ceiling only decreases as tokens get named (step 13).
    const JCResult<MissionTokenCoverageAudit> audited = jc_audit_token_coverage();
    REQUIRE(audited.has_value());
    const MissionTokenCoverageAudit &audit = audited.value();

    REQUIRE(audit.unhandled_unnamed_count == 0U);
    REQUIRE(!audit.rows.empty());
    REQUIRE(audit.handled_count + audit.unhandled_named_count == audit.rows.size());

    std::set<std::string> seen;
    for (const MissionTokenCoverageRow &row : audit.rows) {
        INFO("row: " << row.token_class);
        REQUIRE_FALSE(row.token_class.empty());
        REQUIRE(seen.insert(row.token_class).second); // unique names
        REQUIRE_FALSE(row.detail.empty());            // every row carries a named disposition
        if (row.disposition == MissionTokenDisposition::unhandled_named) {
            // Unhandled rows must name a reason (the ceiling contract).
            REQUIRE_FALSE(row.detail.empty());
        }
    }

    // Every VM system is represented among handled token rows.
    for (std::string_view system :
         {"objective", "trigger", "timer", "relay", "counter", "dialog", "music", "spawn"}) {
        REQUIRE(std::any_of(audit.rows.begin(), audit.rows.end(),
                            [system](const MissionTokenCoverageRow &row) {
            return row.disposition == MissionTokenDisposition::handled && row.system == system;
        }));
    }
}

TEST_CASE("coverage: the unhandled ceiling is the named no-consumer rows",
          "[mission][support][coverage]") {
    // W5.3 monotone ceiling: every decoded category is handled; the named
    // unhandled rows are the retention catch-all plus the classes the
    // reference mission runtime has no consumer for (W14.19). Each names its
    // reason; the unnamed count stays zero.
    const JCResult<MissionTokenCoverageAudit> audited = jc_audit_token_coverage();
    REQUIRE(audited.has_value());
    const MissionTokenCoverageAudit &audit = audited.value();
    REQUIRE(audit.unhandled_named_count == 10U);
    REQUIRE(audit.unhandled_unnamed_count == 0U);
    REQUIRE(audit.handled_count == audit.rows.size() - 10);
    const std::set<std::string> named_unhandled = {
        "token.unmatched.unknown",        "token.class.info_message",    "token.class.bookmark",
        "token.class.checkpoint",         "token.class.user_input",      "token.class.safehouse",
        "token.class.side_mission_type",  "token.class.dropoff_manager", "token.class.garage",
        "token.class.named_point_finder",
    };
    std::size_t unhandled_rows = 0;
    for (const MissionTokenCoverageRow &row : audit.rows) {
        if (row.disposition == MissionTokenDisposition::unhandled_named) {
            ++unhandled_rows;
            INFO("row: " << row.token_class);
            REQUIRE(named_unhandled.count(row.token_class) == 1);
            REQUIRE_FALSE(row.detail.empty());
        }
    }
    REQUIRE(unhandled_rows == named_unhandled.size());
}

TEST_CASE("coverage: every WorldCommandKind has exactly one command row",
          "[mission][support][coverage]") {
    const JCResult<MissionTokenCoverageAudit> audited = jc_audit_token_coverage();
    REQUIRE(audited.has_value());
    const MissionTokenCoverageAudit &audit = audited.value();

    // The 13 documented kinds (mission_tokens.hpp): each names exactly one
    // "command.<kind>" row; the five emitted kinds are handled, the rest are
    // named-unhandled with a documented producer disposition.
    const std::vector<std::string> kind_names = {
        "spawn_agent",        "spawn_vehicle",       "spawn_object",  "enable_actor", "play_audio",
        "show_hud",           "set_invulnerability", "set_blindness", "teleport",     "queue_movie",
        "capture_checkpoint", "start_music",         "stop_music",
    };
    std::size_t command_rows = 0;
    for (const MissionTokenCoverageRow &row : audit.rows) {
        if (row_is_command(row.token_class)) {
            ++command_rows;
        }
    }
    REQUIRE(command_rows == kind_names.size());

    for (const std::string &kind : kind_names) {
        const std::string token_class = "command." + kind;
        const MissionTokenCoverageRow *row = nullptr;
        for (const MissionTokenCoverageRow &candidate : audit.rows) {
            if (candidate.token_class == token_class) {
                row = &candidate;
                break;
            }
        }
        REQUIRE(row != nullptr);
        const bool emitted = kEmittedCommandKinds.contains(kind);
        if (emitted) {
            REQUIRE(row->disposition == MissionTokenDisposition::handled);
        } else {
            REQUIRE(row->disposition == MissionTokenDisposition::unhandled_named);
            REQUIRE_FALSE(row->detail.empty());
        }
    }

    // The kind names round-trip through the stable name function.
    for (std::size_t index = 0; index < kind_names.size(); ++index) {
        REQUIRE(std::string(jc_world_command_kind_name(static_cast<WorldCommandKind>(index))) ==
                kind_names[index]);
    }
}

TEST_CASE("coverage: the audit is deterministic (same inputs, same rows and hash)",
          "[mission][support][coverage]") {
    const JCResult<MissionTokenCoverageAudit> first = jc_audit_token_coverage();
    const JCResult<MissionTokenCoverageAudit> second = jc_audit_token_coverage();
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    REQUIRE(first.value().canonical_hash == second.value().canonical_hash);
    REQUIRE(first.value().rows.size() == second.value().rows.size());
    for (std::size_t index = 0; index < first.value().rows.size(); ++index) {
        REQUIRE(first.value().rows[index].token_class == second.value().rows[index].token_class);
        REQUIRE(first.value().rows[index].disposition == second.value().rows[index].disposition);
        REQUIRE(first.value().rows[index].system == second.value().rows[index].system);
        REQUIRE(first.value().rows[index].detail == second.value().rows[index].detail);
    }
    // The base table is stable across calls (same span contents).
    REQUIRE(jc_token_coverage_base().data() == jc_token_coverage_base().data());
    REQUIRE(jc_token_coverage_base().size() == first.value().rows.size());
}

TEST_CASE("coverage: naming a previously unnamed token lowers the ceiling and changes the hash",
          "[mission][support][coverage]") {
    // A caller-registered row with an empty disposition is an UNNAMED
    // unhandled token: the audit counts it (ceiling 1).
    const MissionTokenCoverageRow unnamed{"token.class.future_step",
                                          MissionTokenDisposition::unhandled_named, "unknown", ""};
    const std::vector<MissionTokenCoverageRow> unnamed_extras{unnamed};
    const JCResult<MissionTokenCoverageAudit> unnamed_audit =
        jc_audit_token_coverage(unnamed_extras);
    REQUIRE(unnamed_audit.has_value());
    REQUIRE(unnamed_audit.value().unhandled_unnamed_count == 1U);

    // Naming it (a documented disposition) drops the ceiling to zero and
    // changes the canonical hash.
    const MissionTokenCoverageRow named{"token.class.future_step",
                                        MissionTokenDisposition::unhandled_named, "unknown",
                                        "reserved: named by a later step (test)"};
    const std::vector<MissionTokenCoverageRow> named_extras{named};
    const JCResult<MissionTokenCoverageAudit> named_audit = jc_audit_token_coverage(named_extras);
    REQUIRE(named_audit.has_value());
    REQUIRE(named_audit.value().unhandled_unnamed_count == 0U);
    REQUIRE(named_audit.value().unhandled_named_count ==
            unnamed_audit.value().unhandled_named_count + 1);
    REQUIRE(named_audit.value().canonical_hash != unnamed_audit.value().canonical_hash);
    // Base-only audit hashes differ from both (extras feed the hash).
    const JCResult<MissionTokenCoverageAudit> base_audit = jc_audit_token_coverage();
    REQUIRE(base_audit.has_value());
    REQUIRE(base_audit.value().canonical_hash != named_audit.value().canonical_hash);

    // Extras are order-independent: the same set in reverse order produces
    // the same rows and hash (sorted by token_class before hashing).
    const MissionTokenCoverageRow extra_a{"token.class.aaa",
                                          MissionTokenDisposition::unhandled_named, "unknown",
                                          "named by caller (test)"};
    const MissionTokenCoverageRow extra_b{"token.class.zzz",
                                          MissionTokenDisposition::unhandled_named, "unknown",
                                          "named by caller (test)"};
    const std::vector<MissionTokenCoverageRow> forward{extra_a, extra_b};
    const std::vector<MissionTokenCoverageRow> backward{extra_b, extra_a};
    const JCResult<MissionTokenCoverageAudit> forward_audit = jc_audit_token_coverage(forward);
    const JCResult<MissionTokenCoverageAudit> backward_audit = jc_audit_token_coverage(backward);
    REQUIRE(forward_audit.has_value());
    REQUIRE(backward_audit.has_value());
    REQUIRE(forward_audit.value().canonical_hash == backward_audit.value().canonical_hash);
    REQUIRE(forward_audit.value().rows.size() == backward_audit.value().rows.size());
}

TEST_CASE("coverage: invalid extras are structured errors", "[mission][support][coverage]") {
    // Empty token_class.
    const MissionTokenCoverageRow empty_class{"", MissionTokenDisposition::unhandled_named,
                                              "unknown", "reason"};
    const std::vector<MissionTokenCoverageRow> empty_extras{empty_class};
    const JCResult<MissionTokenCoverageAudit> empty_result = jc_audit_token_coverage(empty_extras);
    REQUIRE_FALSE(empty_result.has_value());
    REQUIRE(empty_result.error().code == JCErrorCode::invalid_argument);
    REQUIRE(std::string(empty_result.error().source) == "token_coverage");

    // Duplicate of a base row.
    const MissionTokenCoverageRow duplicate{"command.teleport", MissionTokenDisposition::handled,
                                            "world_command", "re-declared"};
    const std::vector<MissionTokenCoverageRow> duplicate_extras{duplicate};
    const JCResult<MissionTokenCoverageAudit> duplicate_result =
        jc_audit_token_coverage(duplicate_extras);
    REQUIRE_FALSE(duplicate_result.has_value());
    REQUIRE(duplicate_result.error().code == JCErrorCode::invalid_argument);
    REQUIRE(duplicate_result.error().reason.find("command.teleport") != std::string::npos);

    // Duplicate among extras.
    const MissionTokenCoverageRow extra_a{
        "token.class.dup", MissionTokenDisposition::unhandled_named, "unknown", "first"};
    const MissionTokenCoverageRow extra_b{
        "token.class.dup", MissionTokenDisposition::unhandled_named, "unknown", "second"};
    const std::vector<MissionTokenCoverageRow> pair{extra_a, extra_b};
    const JCResult<MissionTokenCoverageAudit> pair_result = jc_audit_token_coverage(pair);
    REQUIRE_FALSE(pair_result.has_value());
    REQUIRE(pair_result.error().code == JCErrorCode::invalid_argument);
}

// --- data-driven mission catalog ----------------------------------------------

TEST_CASE("catalog: register, resolve by id, deterministic ids, structured miss",
          "[mission][support][catalog]") {
    MissionCatalog catalog;
    REQUIRE(catalog.empty());

    // MissionDefinition is move-only (the retained Raw Property tree owns
    // unique_ptr children), so each registration builds a fresh definition.
    auto make_alpha = [] {
        return make_definition({make_objective(0, "OBJ_A", {"a_add"})});
    };
    auto make_beta = [] {
        return make_definition({make_objective(0, "OBJ_B", {"b_add"})});
    };

    const JCResult<std::size_t> alpha_index = catalog.add("ALPHA", make_alpha());
    REQUIRE(alpha_index.has_value());
    REQUIRE(alpha_index.value() == 0U);
    const JCResult<std::size_t> beta_index = catalog.add("BETA", make_beta());
    REQUIRE(beta_index.has_value());
    REQUIRE(beta_index.value() == 1U);
    REQUIRE(catalog.size() == 2U);

    // Resolve by id -> the registered definition.
    const JCResult<const MissionCatalogEntry *> alpha_resolved = catalog.resolve("ALPHA");
    REQUIRE(alpha_resolved.has_value());
    REQUIRE(alpha_resolved.value()->id == "ALPHA");
    REQUIRE(alpha_resolved.value()->definition.source == "synthetic.bl");
    REQUIRE(alpha_resolved.value()->definition.objects.size() == 1U);
    REQUIRE(catalog.find("BETA") == &*catalog.resolve("BETA").value());

    // Deterministic ids: registration order, same sequence -> same order.
    const std::vector<std::string> ids = catalog.ids();
    REQUIRE(ids.size() == 2U);
    REQUIRE(ids[0] == "ALPHA");
    REQUIRE(ids[1] == "BETA");

    // Lookup miss: structured error naming the id.
    const JCResult<const MissionCatalogEntry *> miss = catalog.resolve("GAMMA");
    REQUIRE_FALSE(miss.has_value());
    REQUIRE(miss.error().code == JCErrorCode::out_of_range);
    REQUIRE(std::string(miss.error().source) == "mission_catalog");
    REQUIRE(miss.error().reason.find("GAMMA") != std::string::npos);
    REQUIRE(catalog.find("GAMMA") == nullptr);

    // Empty id and duplicate id: structured errors; nothing partial stored.
    const JCResult<std::size_t> empty_id = catalog.add("", make_beta());
    REQUIRE_FALSE(empty_id.has_value());
    REQUIRE(empty_id.error().code == JCErrorCode::invalid_argument);
    const JCResult<std::size_t> duplicate_id = catalog.add("ALPHA", make_beta());
    REQUIRE_FALSE(duplicate_id.has_value());
    REQUIRE(duplicate_id.error().code == JCErrorCode::invalid_argument);
    REQUIRE(duplicate_id.error().reason.find("ALPHA") != std::string::npos);
    REQUIRE(catalog.size() == 2U);
}

TEST_CASE("catalog: canonical hash is deterministic and order-sensitive",
          "[mission][support][catalog]") {
    // MissionDefinition is move-only: each catalog builds its own fresh
    // definitions (identical content).
    auto make_alpha = [] {
        return make_definition({make_objective(0, "OBJ_A", {"a_add"})});
    };
    auto make_beta = [] {
        return make_definition({make_objective(0, "OBJ_B", {"b_add"})});
    };

    MissionCatalog first;
    REQUIRE(first.add("ALPHA", make_alpha()).has_value());
    REQUIRE(first.add("BETA", make_beta()).has_value());
    MissionCatalog second;
    REQUIRE(second.add("ALPHA", make_alpha()).has_value());
    REQUIRE(second.add("BETA", make_beta()).has_value());
    REQUIRE(first.canonical_hash() == second.canonical_hash());

    // Registration order is part of catalog identity: swapping the order
    // changes the hash (documents the determinism contract).
    MissionCatalog swapped;
    REQUIRE(swapped.add("BETA", make_beta()).has_value());
    REQUIRE(swapped.add("ALPHA", make_alpha()).has_value());
    REQUIRE(swapped.canonical_hash() != first.canonical_hash());
}

// --- catalog -> mission -> VM smoke (A1M1 stays green: reference path) --------

TEST_CASE("catalog -> mission -> VM: a resolved mission runs to completion without silent drops",
          "[mission][support][catalog][runtime]") {
    // A synthetic reference mission exercising all eight VM systems: present
    // agent spawn, deferred vehicle spawn, objective, dialog (play_audio),
    // music (relay chain), timer, relay, trigger + counter chain.
    MissionDefinition reference = make_definition({
        make_objective(0, "OBJ_S", {"s_add"}, {"s_done"}),
        make_dialog(1, "sob_s", {"s_dialog"}, {"s_dialog_done"}),
        // The stop/switch list names the asset it clears (8.2: stop clears
        // only when the token text names the active asset).
        make_music(2, "MUSIC_S", {"s_music"}, {"MUSIC_S"}),
        make_spawn(3, "CAgentSpawnPoint", "agent_s.ee"),
        make_spawn(4, "CVehicleSpawnPoint", "vehicle_s.ee", {"s_spawn_vehicle"}),
        make_timer(5, {"s_timer"}, {"s_done"}, 1.0f),
        make_relay(6, {"s_relay"}, {"s_music"}),
        make_counter(7, std::int32_t{1}, {"s_count_en"}, {"s_trig_fire"}),
        make_trigger(8, {"s_trig_en"}, {"s_trig_fire"}),
    });

    MissionCatalog catalog;
    REQUIRE(catalog.add("SYNTHETIC_REF", std::move(reference)).has_value());
    const JCResult<const MissionCatalogEntry *> resolved = catalog.resolve("SYNTHETIC_REF");
    REQUIRE(resolved.has_value());

    MissionRuntime runtime(resolved.value()->definition);

    // Present spawn fires in start_level; the deferred vehicle does not.
    const std::vector<WorldCommand> started = runtime.start_level();
    REQUIRE(started.size() == 1U);
    REQUIRE(started[0].kind == WorldCommandKind::spawn_agent);
    REQUIRE(started[0].subject == "agent_s.ee");

    // Objective add: no command, row becomes active/current.
    REQUIRE(runtime.process(make_token("s_add")).empty());
    REQUIRE(runtime.current_objective().has_value());

    // Dialog start emits play_audio; finish is state-only.
    const std::vector<WorldCommand> dialog = runtime.process(make_token("s_dialog"));
    REQUIRE(dialog.size() == 1U);
    REQUIRE(dialog[0].kind == WorldCommandKind::play_audio);
    REQUIRE(dialog[0].subject == "sob_s");
    REQUIRE(runtime.process(make_token("s_dialog_done")).empty());

    // Relay in queues its out token: the music starts through the chain.
    const std::vector<WorldCommand> relay = runtime.process(make_token("s_relay"));
    REQUIRE(relay.size() == 1U);
    REQUIRE(relay[0].kind == WorldCommandKind::start_music);
    REQUIRE(relay[0].subject == "MUSIC_S");
    // Direct start of the already-current asset: idempotent, no re-emit.
    REQUIRE(runtime.process(make_token("s_music")).empty());

    // Deferred spawn: the trigger event emits the vehicle.
    const std::vector<WorldCommand> vehicle = runtime.process(make_token("s_spawn_vehicle"));
    REQUIRE(vehicle.size() == 1U);
    REQUIRE(vehicle[0].kind == WorldCommandKind::spawn_vehicle);
    REQUIRE(vehicle[0].subject == "vehicle_s.ee");

    // Counter arming + trigger enable, then a volume sample fires the
    // trigger, whose event token counts the armed counter to its target.
    REQUIRE(runtime.process(make_token("s_count_en")).empty());
    REQUIRE(runtime.process(make_token("s_trig_en")).empty());
    REQUIRE(runtime.sample_triggers(MissionVec3{0.0f, 0.0f, 0.0f}).empty());
    REQUIRE(runtime.counters()[0].enabled);
    REQUIRE(runtime.counters()[0].completed);

    // Timer: listen starts the one-shot; after 120 ticks (1.0 s at
    // kMissionTicksPerSecond) it fires s_done, completing the objective.
    REQUIRE(runtime.process(make_token("s_timer")).empty());
    REQUIRE(runtime.advance(kMissionTicksPerSecond).empty());
    REQUIRE(runtime.objectives().size() == 1U);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.last_completed_objective().has_value());

    // Music stop names the active asset: stop_music, track cleared.
    const std::vector<WorldCommand> stopped = runtime.process(make_token("MUSIC_S"));
    REQUIRE(stopped.size() == 1U);
    REQUIRE(stopped[0].kind == WorldCommandKind::stop_music);
    REQUIRE_FALSE(runtime.current_music().has_value());

    // No silent drops: every authored token matched a handled list; the
    // report stays empty until an unknown token arrives, which is then
    // retained in full (never dropped silently, docs 8.3).
    REQUIRE(runtime.unhandled_report().tokens.empty());
    runtime.process(make_token("s_unknown_garbage"));
    REQUIRE(runtime.unhandled_report().tokens.size() == 1U);
    REQUIRE(runtime.unhandled_report().tokens[0].token.text == "s_unknown_garbage");
    REQUIRE(runtime.unhandled_report().tokens[0].system == "unknown");

    // Determinism: an identical replay from the same catalog entry produces
    // the identical command sequence and state hash. The expected sequence
    // is the scripted run's commands, in order (empty calls contribute
    // nothing).
    std::vector<WorldCommand> collected_commands;
    for (const std::vector<WorldCommand> *batch : {&started, &dialog, &relay, &vehicle, &stopped}) {
        collected_commands.insert(collected_commands.end(), batch->begin(), batch->end());
    }
    std::vector<WorldCommand> replay_commands;
    {
        MissionRuntime replay(resolved.value()->definition);
        auto collect = [&replay_commands](std::vector<WorldCommand> commands) {
            replay_commands.insert(replay_commands.end(), commands.begin(), commands.end());
        };
        collect(replay.start_level());
        collect(replay.process(make_token("s_add")));
        collect(replay.process(make_token("s_dialog")));
        collect(replay.process(make_token("s_dialog_done")));
        collect(replay.process(make_token("s_relay")));
        collect(replay.process(make_token("s_music")));
        collect(replay.process(make_token("s_spawn_vehicle")));
        collect(replay.process(make_token("s_count_en")));
        collect(replay.process(make_token("s_trig_en")));
        collect(replay.sample_triggers(MissionVec3{0.0f, 0.0f, 0.0f}));
        collect(replay.process(make_token("s_timer")));
        collect(replay.advance(kMissionTicksPerSecond));
        collect(replay.process(make_token("MUSIC_S")));
        collect(replay.process(make_token("s_unknown_garbage")));
        REQUIRE(replay.state_hash() == runtime.state_hash());
        REQUIRE(replay_commands == collected_commands);
    }
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: the catalog resolves the shipped A1M1 when JC_GAME_ROOT is set",
          "[mission][corpus][catalog]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10): the A1M1
    // reference mission goes through the catalog like any other mission —
    // parsed data, no hardcoded script. The installation is read-only
    // throughout; nothing is written or committed. Enabled only when
    // JC_GAME_ROOT is set; it skips itself otherwise.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    INFO("game root: " << dir.string());

    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    REQUIRE(matches.front().record.id == 998045223U);
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);

    auto parsed = jc_parse_mission(payload.value(), matches.front().name);
    if (!parsed.has_value()) {
        INFO(parsed.error().format());
    }
    REQUIRE(parsed.has_value());

    MissionCatalog catalog;
    REQUIRE(catalog.add("A1M1", std::move(parsed.value())).has_value());
    const JCResult<const MissionCatalogEntry *> resolved = catalog.resolve("A1M1");
    REQUIRE(resolved.has_value());
    REQUIRE(resolved.value()->id == "A1M1");
    REQUIRE(resolved.value()->definition.source == matches.front().name);
    REQUIRE(resolved.value()->definition.roots.size() == 956U);
    REQUIRE(catalog.ids().size() == 1U);
    REQUIRE(catalog.ids()[0] == "A1M1");

    // The catalog-resolved A1M1 builds a deterministic VM: two runtimes over
    // the same entry hash identically (no route claimed here — the route
    // evidence is a later step).
    MissionRuntime first(resolved.value()->definition);
    MissionRuntime second(resolved.value()->definition);
    REQUIRE(first.state_hash() == second.state_hash());

    // The coverage audit still gates the base map (no unnamed unhandled).
    const JCResult<MissionTokenCoverageAudit> audited = jc_audit_token_coverage();
    REQUIRE(audited.has_value());
    REQUIRE(audited.value().unhandled_unnamed_count == 0U);
}
