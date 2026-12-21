// W5.3 mission VM handler tests (docs/playability-plan.md W5.3;
// docs/implementation-plan.md 6.3/9.3; docs/decoding-reference.md 8.3).
// All synthetic: in-memory MissionDefinitions, no corpus, no wall clock, no
// randomness. Provenance note: these tests pin the NATIVE reimplementation's
// documented semantics (mission_runtime.hpp), not original-engine parity.

#include "mission/mission_runtime.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// --- synthetic mission builders (same idiom as test_mission_runtime.cpp) -----

MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic_w53.bl";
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

MissionToken make_token(std::string_view text) {
    MissionToken token;
    token.text = std::string(text);
    return token;
}

MissionTransform make_position(MissionVec3 position) {
    MissionTransform transform;
    transform.values[0] = 1.0f;
    transform.values[4] = 1.0f;
    transform.values[8] = 1.0f;
    transform.values[9] = position.x;
    transform.values[10] = position.y;
    transform.values[11] = position.z;
    transform.position = position;
    return transform;
}

MissionObject make_teleport(std::size_t index, std::vector<std::string> events,
                            bool has_transform = true, MissionVec3 position = {},
                            bool enabled = true) {
    MissionObject object = make_object(index, "CTeleport", "TP" + std::to_string(index));
    MissionTeleportFields fields;
    fields.event_tokens = std::move(events);
    fields.enabled = enabled;
    if (has_transform) {
        object.transform = make_position(position);
        fields.has_transform = true;
        fields.position = position;
    }
    object.teleport = std::move(fields);
    return object;
}

MissionObject make_movie(std::size_t index, std::vector<std::string> play,
                         std::vector<std::string> stop, std::vector<std::string> skip,
                         std::vector<std::string> start_events, std::vector<std::string> end_events,
                         bool starts_enabled = true) {
    MissionObject object = make_object(index, "CGuiFMVObject", "FMV" + std::to_string(index));
    MissionMovieFields fields;
    fields.play_tokens = std::move(play);
    fields.stop_tokens = std::move(stop);
    fields.skip_event_tokens = std::move(skip);
    fields.start_event_tokens = std::move(start_events);
    fields.end_event_tokens = std::move(end_events);
    fields.starts_enabled = starts_enabled;
    object.movie = std::move(fields);
    return object;
}

MissionObject make_sequencer(std::size_t index, std::vector<std::string> start,
                             std::vector<std::string> start_events,
                             std::vector<std::string> end_events) {
    MissionObject object = make_object(index, "CSequencerObject", "SEQ" + std::to_string(index));
    MissionSequencerFields fields;
    fields.start_tokens = std::move(start);
    fields.start_event_tokens = std::move(start_events);
    fields.end_event_tokens = std::move(end_events);
    fields.sequence_file = "synthetic.seq";
    object.sequencer = std::move(fields);
    return object;
}

MissionObject make_cyclical(std::size_t index, std::vector<std::vector<std::string>> entries,
                            std::vector<std::string> next, std::vector<std::string> stop,
                            bool starts_enabled, std::int32_t start_index, std::int32_t loop_flag) {
    MissionObject object = make_object(index, "CCyclical", "CYC" + std::to_string(index));
    MissionCyclicalFields fields;
    fields.entries = std::move(entries);
    fields.next_tokens = std::move(next);
    fields.stop_tokens = std::move(stop);
    fields.starts_enabled = starts_enabled;
    fields.start_index = start_index;
    fields.loop_flag = loop_flag;
    object.cyclical = std::move(fields);
    return object;
}

MissionObject make_action_icon(std::size_t index, std::vector<std::string> show,
                               std::vector<std::string> hide, std::optional<std::string> action) {
    MissionObject object = make_object(index, "CActionIcon", "ICON" + std::to_string(index));
    MissionActionIconFields fields;
    fields.show_tokens = std::move(show);
    fields.hide_tokens = std::move(hide);
    fields.action_token = std::move(action);
    object.action_icon = std::move(fields);
    return object;
}

MissionObject make_actor_visibility(std::size_t index, std::string_view class_name,
                                    std::vector<std::string> hide,
                                    std::vector<std::string> visibility) {
    MissionObject object = make_object(index, class_name, "ACTOR" + std::to_string(index));
    MissionActorVisibilityFields fields;
    fields.hide_tokens = std::move(hide);
    fields.visibility_tokens = std::move(visibility);
    object.actor_visibility = std::move(fields);
    return object;
}

MissionObject make_object_spawn(std::size_t index, std::string template_reference,
                                std::vector<std::string> trigger, std::vector<std::string> spawned,
                                std::vector<std::string> destroy, std::vector<std::string> killed,
                                std::optional<MissionVec3> position = std::nullopt) {
    MissionObject object =
        make_object(index, "CObjectSpawnPoint", "OBJSPAWN" + std::to_string(index));
    MissionSpawnFields fields;
    fields.template_reference = std::move(template_reference);
    fields.spawn_trigger_tokens = std::move(trigger);
    fields.deferred = !fields.spawn_trigger_tokens.empty();
    fields.spawned_tokens = std::move(spawned);
    fields.destroy_tokens = std::move(destroy);
    fields.killed_tokens = std::move(killed);
    object.spawn = std::move(fields);
    if (position.has_value()) {
        object.transform = make_position(*position);
    }
    return object;
}

MissionObject make_event_class(std::size_t index, std::string_view class_name,
                               std::vector<std::string> tokens) {
    MissionObject object = make_object(index, class_name);
    MissionEventListFields fields;
    fields.tokens = std::move(tokens);
    const std::string_view name = class_name;
    if (name == "CDayCycle") {
        object.day_cycle = std::move(fields);
    } else if (name == "CForcePulse") {
        object.force_pulse = std::move(fields);
    } else if (name == "CGroupSpawner") {
        object.group_spawner = std::move(fields);
    } else if (name == "CGrenadeManager") {
        object.grenade_manager = std::move(fields);
    } else if (name == "CCreationMsg") {
        object.creation_msg = std::move(fields);
    } else if (name == "CGuiMapIcon") {
        object.map_icon = std::move(fields);
    } else if (name == "CItemDropHandler") {
        object.item_drop = std::move(fields);
    } else if (name == "CParticleObject") {
        object.particle = std::move(fields);
    }
    return object;
}

MissionObject make_relation(std::size_t index, std::string_view class_name,
                            std::vector<std::string> start, std::vector<std::string> assure) {
    MissionObject object = make_object(index, class_name);
    MissionRelationFields fields;
    fields.start_tokens = std::move(start);
    fields.assure_tokens = std::move(assure);
    if (class_name == "CRelationControl") {
        object.relation_control = std::move(fields);
    } else {
        object.faction_relation_setter = std::move(fields);
    }
    return object;
}

// Counts commands of one kind in a batch.
std::size_t count_kind(const std::vector<WorldCommand> &commands, WorldCommandKind kind) {
    std::size_t count = 0;
    for (const WorldCommand &command : commands) {
        if (command.kind == kind) {
            ++count;
        }
    }
    return count;
}

} // namespace

// --- teleport ------------------------------------------------------------------

TEST_CASE("W5.3 teleport: an event emits the decoded position once", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_teleport(0, {"tp_fire"}, true, MissionVec3{12.5f, 34.0f, -56.25f}, true),
        make_teleport(1, {"tp_fire"}, false, MissionVec3{}, true), // no transform
        make_teleport(2, {"tp_disabled"}, true, MissionVec3{1, 2, 3}, false),
    });
    MissionRuntime runtime(definition);

    const std::vector<WorldCommand> fired = runtime.process(make_token("tp_fire"));
    // Only the enabled, transform-carrying teleport emits.
    REQUIRE(fired.size() == 1);
    REQUIRE(fired[0].kind == WorldCommandKind::teleport);
    REQUIRE(fired[0].subject == "tp_fire");
    REQUIRE(fired[0].source_object == 0);
    REQUIRE(fired[0].has_position);
    REQUIRE(fired[0].position_x == 12.5f);
    REQUIRE(fired[0].position_y == 34.0f);
    REQUIRE(fired[0].position_z == -56.25f);
    REQUIRE(runtime.teleports()[0].fired);
    REQUIRE_FALSE(runtime.teleports()[1].fired); // transform-less never fires
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // One-shot: the repeated event is handled, never re-applied.
    REQUIRE(runtime.process(make_token("tp_fire")).empty());
    // A disabled teleport is recognized and never emits.
    REQUIRE(runtime.process(make_token("tp_disabled")).empty());
    REQUIRE_FALSE(runtime.teleports()[2].fired);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

// --- movie ---------------------------------------------------------------------

TEST_CASE("W5.3 movie: play queues and chains events; stop/skip end it", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_movie(0, {"movie_play"}, {"movie_stop"}, {"movie_skip"}, {"hide_hud"}, {"show_hud"},
                   true),
    });
    MissionRuntime runtime(definition);

    // Play: queue_movie first, then the start event list drains (hide_hud
    // toggles the global HUD flag and emits show_hud(enabled=false)).
    const std::vector<WorldCommand> played = runtime.process(make_token("movie_play"));
    REQUIRE(played.size() == 2);
    REQUIRE(played[0].kind == WorldCommandKind::queue_movie);
    REQUIRE(played[0].subject == "movie_play");
    REQUIRE(played[0].enabled);
    REQUIRE(played[1].kind == WorldCommandKind::show_hud);
    REQUIRE_FALSE(played[1].enabled);
    REQUIRE(runtime.movies()[0].playing);
    REQUIRE(runtime.movies()[0].play_count == 1);

    // Re-play while playing: idempotent.
    REQUIRE(runtime.process(make_token("movie_play")).empty());
    REQUIRE(runtime.movies()[0].play_count == 1);

    // Skip while playing: queue_movie(false) + end events (show_hud true).
    const std::vector<WorldCommand> skipped = runtime.process(make_token("movie_skip"));
    REQUIRE(skipped.size() == 2);
    REQUIRE(skipped[0].kind == WorldCommandKind::queue_movie);
    REQUIRE_FALSE(skipped[0].enabled);
    REQUIRE(skipped[1].kind == WorldCommandKind::show_hud);
    REQUIRE(skipped[1].enabled);
    REQUIRE_FALSE(runtime.movies()[0].playing);

    // Stop while not playing: handled-rejected.
    REQUIRE(runtime.process(make_token("movie_stop")).empty());
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("W14.B1 movie play/skip/stop match ASCII case-insensitively", "[mission][vm][w14b1]") {
    const MissionDefinition definition = make_definition({
        make_movie(0, {"movie_play"}, {"movie_stop"}, {"movie_skip"}, {"hide_hud"}, {"show_hud"},
                   true),
    });
    MissionRuntime runtime(definition);

    const std::vector<WorldCommand> played = runtime.process(make_token("MOVIE_PLAY"));
    REQUIRE(played.size() == 2);
    REQUIRE(played[0].kind == WorldCommandKind::queue_movie);
    REQUIRE(played[0].enabled);
    REQUIRE(runtime.movies()[0].playing);

    const std::vector<WorldCommand> skipped = runtime.process(make_token("Movie_Skip"));
    REQUIRE(skipped.size() == 2);
    REQUIRE(skipped[0].kind == WorldCommandKind::queue_movie);
    REQUIRE_FALSE(skipped[0].enabled);
    REQUIRE_FALSE(runtime.movies()[0].playing);

    REQUIRE(runtime.process(make_token("movie_play")).size() == 2);
    REQUIRE(runtime.movies()[0].playing);
    const std::vector<WorldCommand> stopped = runtime.process(make_token("MOVIE_STOP"));
    REQUIRE(stopped.size() == 2);
    REQUIRE(stopped[0].kind == WorldCommandKind::queue_movie);
    REQUIRE_FALSE(stopped[0].enabled);
    REQUIRE_FALSE(runtime.movies()[0].playing);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

// --- checkpoint request ----------------------------------------------------------

TEST_CASE("W5.3 checkpoint: request tokens emit every time", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({});
    MissionRuntime runtime(definition);

    const std::vector<WorldCommand> first = runtime.process(make_token("memorysave"));
    REQUIRE(first.size() == 1);
    REQUIRE(first[0].kind == WorldCommandKind::capture_checkpoint);
    REQUIRE(first[0].subject == "memorysave");
    REQUIRE(first[0].source_object == kJcNoSourceObject);

    // A request is an action, not a flag: a repeat emits again.
    REQUIRE(runtime.process(make_token("memorysave")).size() == 1);
    // delayedmemorysave is the same request (the decoded delay is not modelled).
    const std::vector<WorldCommand> delayed = runtime.process(make_token("delayedmemorysave"));
    REQUIRE(delayed.size() == 1);
    REQUIRE(delayed[0].kind == WorldCommandKind::capture_checkpoint);
    REQUIRE(delayed[0].subject == "delayedmemorysave");
    // W14.B1: the corpus spelling MemorySave is its own exact row; the
    // native global-state table is the deliberate exact-case exception.
    const std::vector<WorldCommand> corpus = runtime.process(make_token("MemorySave"));
    REQUIRE(corpus.size() == 1);
    REQUIRE(corpus[0].kind == WorldCommandKind::capture_checkpoint);
    REQUIRE(corpus[0].subject == "MemorySave");
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

// --- global HUD / status ---------------------------------------------------------

TEST_CASE("W5.3 globals: hud and status tokens assert state on change", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({});
    MissionRuntime runtime(definition);
    REQUIRE(runtime.globals().hud_visible);
    REQUIRE_FALSE(runtime.globals().rico_invulnerable);
    REQUIRE_FALSE(runtime.globals().ai_blind);

    // show_hud is already the default: idempotent, no command.
    REQUIRE(runtime.process(make_token("show_hud")).empty());
    const std::vector<WorldCommand> hidden = runtime.process(make_token("hide_hud"));
    REQUIRE(hidden.size() == 1);
    REQUIRE(hidden[0].kind == WorldCommandKind::show_hud);
    REQUIRE_FALSE(hidden[0].enabled);
    REQUIRE_FALSE(runtime.globals().hud_visible);
    REQUIRE(runtime.process(make_token("hide_hud")).empty());
    REQUIRE(runtime.process(make_token("show_hud")).size() == 1);

    const std::vector<WorldCommand> invulnerable = runtime.process(make_token("invulnerable_rico"));
    REQUIRE(invulnerable.size() == 1);
    REQUIRE(invulnerable[0].kind == WorldCommandKind::set_invulnerability);
    REQUIRE(invulnerable[0].enabled);
    REQUIRE(runtime.globals().rico_invulnerable);
    REQUIRE(runtime.process(make_token("invulnerable_rico")).empty());
    const std::vector<WorldCommand> vulnerable = runtime.process(make_token("vulnerable_rico"));
    REQUIRE(vulnerable.size() == 1);
    REQUIRE_FALSE(vulnerable[0].enabled);
    REQUIRE_FALSE(runtime.globals().rico_invulnerable);

    const std::vector<WorldCommand> blind = runtime.process(make_token("ai_blind_all"));
    REQUIRE(blind.size() == 1);
    REQUIRE(blind[0].kind == WorldCommandKind::set_blindness);
    REQUIRE(blind[0].enabled);
    REQUIRE(runtime.globals().ai_blind);
    REQUIRE(runtime.process(make_token("ai_unblind_all")).size() == 1);
    REQUIRE_FALSE(runtime.globals().ai_blind);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

// --- spawn object + lifecycle ----------------------------------------------------

TEST_CASE("W5.3 spawn object: position payload and lifecycle events", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_object_spawn(0, "exported\\props\\barrel.ee", {"obj_go"}, {"obj_spawned"},
                          {"obj_destroyed"}, {"obj_killed"}, MissionVec3{100.0f, 5.5f, -200.0f}),
    });
    MissionRuntime runtime(definition);

    const std::vector<WorldCommand> spawned = runtime.process(make_token("obj_go"));
    // Spawn command with the decoded position; the spawned event token chains
    // through the pending queue and is acknowledged (no command, no unhandled).
    REQUIRE(spawned.size() == 1);
    REQUIRE(spawned[0].kind == WorldCommandKind::spawn_object);
    REQUIRE(spawned[0].subject == "exported\\props\\barrel.ee");
    REQUIRE(spawned[0].has_position);
    REQUIRE(spawned[0].position_x == 100.0f);
    REQUIRE(spawned[0].position_y == 5.5f);
    REQUIRE(spawned[0].position_z == -200.0f);
    REQUIRE(runtime.spawns()[0].spawned);
    REQUIRE(runtime.spawns()[0].spawned_events_fired);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // Re-trigger: idempotent.
    REQUIRE(runtime.process(make_token("obj_go")).empty());

    // Destroy: marks the row and disables the actor once.
    const std::vector<WorldCommand> destroyed = runtime.process(make_token("obj_destroyed"));
    REQUIRE(destroyed.size() == 1);
    REQUIRE(destroyed[0].kind == WorldCommandKind::enable_actor);
    REQUIRE_FALSE(destroyed[0].enabled);
    REQUIRE(runtime.spawns()[0].destroyed);
    REQUIRE(runtime.process(make_token("obj_destroyed")).empty());

    // Killed: same lifecycle, separate flag.
    const std::vector<WorldCommand> killed = runtime.process(make_token("obj_killed"));
    REQUIRE(killed.size() == 1);
    REQUIRE(killed[0].kind == WorldCommandKind::enable_actor);
    REQUIRE(runtime.spawns()[0].killed);
    REQUIRE(runtime.process(make_token("obj_killed")).empty());
}

TEST_CASE("W5.3 spawn object: present spawn fires at level start", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_object_spawn(0, "barrel.ee", {}, {}, {}, {}, MissionVec3{1.0f, 2.0f, 3.0f}),
    });
    MissionRuntime runtime(definition);
    const std::vector<WorldCommand> level = runtime.start_level();
    REQUIRE(level.size() == 1);
    REQUIRE(level[0].kind == WorldCommandKind::spawn_object);
    REQUIRE(level[0].has_position);
    REQUIRE(level[0].position_y == 2.0f);
    REQUIRE(runtime.start_level().empty());
}

// --- timer start by name ---------------------------------------------------------

TEST_CASE("W5.3 timer: start-by-name starts the one-shot deadline", "[mission][vm][w53]") {
    MissionObject timer = make_object(0, "CTimerObject", "Timer");
    MissionTimerFields timer_fields;
    timer_fields.start_by_name_tokens = {"t_start"};
    timer_fields.fire_tokens = {"t_fired"};
    timer_fields.delay_seconds = 1.0f;
    timer.timer = std::move(timer_fields);
    MissionObject objective = make_object(1, "CObjective", "Objective");
    MissionObjectiveFields objective_fields;
    objective_fields.objective_key = "OBJ_T";
    objective_fields.add_tokens = {"t_add"};
    objective_fields.complete_tokens = {"t_fired"};
    objective.objective = std::move(objective_fields);
    const MissionDefinition definition = make_definition({std::move(timer), std::move(objective)});
    MissionRuntime runtime(definition);

    runtime.process(make_token("t_add"));
    REQUIRE(runtime.process(make_token("t_start")).empty());
    REQUIRE(runtime.timers()[0].started);
    REQUIRE(runtime.timers()[0].deadline_tick == 120);
    // Re-start while started: idempotent, deadline unchanged.
    runtime.advance(50);
    REQUIRE(runtime.process(make_token("t_start")).empty());
    REQUIRE(runtime.timers()[0].deadline_tick == 120);

    REQUIRE(runtime.advance(69).empty());
    REQUIRE(runtime.advance(1).empty()); // fires t_fired => completes objective
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.timers()[0].fired);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

// --- cyclical --------------------------------------------------------------------

TEST_CASE("W5.3 cyclical: advance fires entries, loops or stops", "[mission][vm][w53]") {
    const MissionDefinition looping = make_definition({
        make_cyclical(0, {{"entry_a"}, {"entry_b"}}, {"cyc_next"}, {"cyc_stop"}, true, 0, 1),
    });
    MissionRuntime runtime(looping);
    REQUIRE(runtime.cyclicals()[0].enabled);

    (void)runtime.process(make_token("cyc_next"));
    REQUIRE(runtime.cyclicals()[0].cursor == 1);
    REQUIRE(runtime.cyclicals()[0].fired == 1);
    (void)runtime.process(make_token("cyc_next"));
    REQUIRE(runtime.cyclicals()[0].cursor == 0); // wrapped
    REQUIRE(runtime.cyclicals()[0].fired == 2);

    // Stop disables; a further advance is handled with no effect.
    runtime.process(make_token("cyc_stop"));
    REQUIRE_FALSE(runtime.cyclicals()[0].enabled);
    REQUIRE(runtime.process(make_token("cyc_next")).empty());
    REQUIRE(runtime.cyclicals()[0].fired == 2);

    // Non-looping: stops at the end.
    const MissionDefinition one_shot = make_definition({
        make_cyclical(0, {{"only"}}, {"n"}, {}, true, 0, 0),
    });
    MissionRuntime second(one_shot);
    (void)second.process(make_token("n"));
    REQUIRE_FALSE(second.cyclicals()[0].enabled); // last entry consumed
    REQUIRE(second.cyclicals()[0].fired == 1);

    // Start index selects the first entry (modulo the authored count).
    const MissionDefinition offset = make_definition({
        make_cyclical(0, {{"first"}, {"second"}}, {"n"}, {}, true, 1, 1),
    });
    MissionRuntime third(offset);
    REQUIRE(third.cyclicals()[0].cursor == 1);
}

// --- sequencer -------------------------------------------------------------------

TEST_CASE("W5.5 sequencer: start/end events and the end hook", "[mission][vm][w55]") {
    const MissionDefinition definition = make_definition({
        make_sequencer(0, {"seq_play"}, {"seq_start_event"}, {"seq_end_event"}),
    });
    MissionRuntime runtime(definition);
    REQUIRE(runtime.process(make_token("seq_play")).empty());
    REQUIRE(runtime.sequencers()[0].started);
    REQUIRE_FALSE(runtime.sequencers()[0].finished);
    // W5.5: the decoded start-event list fires once; the token has no other
    // consumer here so it is retained as unhandled (never dropped).
    REQUIRE(runtime.unhandled_report().tokens.size() == 1);
    REQUIRE(runtime.unhandled_report().tokens[0].token.text == "seq_start_event");
    // Idempotent: a repeated start neither re-fires the start list nor the
    // unhandled report grows.
    REQUIRE(runtime.process(make_token("seq_play")).empty());
    REQUIRE(runtime.unhandled_report().tokens.size() == 1);
    // The session reports the timeline end: the row latches finished, the
    // decoded end-event list fires, and a repeated report is a no-op.
    REQUIRE(runtime.finish_sequence(0).empty());
    REQUIRE_FALSE(runtime.sequencers()[0].started);
    REQUIRE(runtime.sequencers()[0].finished);
    REQUIRE(runtime.unhandled_report().tokens.size() == 2);
    REQUIRE(runtime.unhandled_report().tokens[1].token.text == "seq_end_event");
    REQUIRE(runtime.finish_sequence(0).empty());
    REQUIRE(runtime.unhandled_report().tokens.size() == 2);
}

// --- action icon / class token rows ---------------------------------------------

TEST_CASE("W5.3 action icon: show/hide emit show_hud with the action token", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_action_icon(0, {"icon_show"}, {"icon_hide"}, std::string("icon_action")),
    });
    MissionRuntime runtime(definition);

    const std::vector<WorldCommand> shown = runtime.process(make_token("icon_show"));
    REQUIRE(shown.size() == 1);
    REQUIRE(shown[0].kind == WorldCommandKind::show_hud);
    REQUIRE(shown[0].subject == "icon_action");
    REQUIRE(shown[0].enabled);

    const std::vector<WorldCommand> hidden = runtime.process(make_token("icon_hide"));
    REQUIRE(hidden.size() == 1);
    REQUIRE(hidden[0].kind == WorldCommandKind::show_hud);
    REQUIRE_FALSE(hidden[0].enabled);

    // The action token itself is recognized and recorded, no command.
    REQUIRE(runtime.process(make_token("icon_action")).empty());
    REQUIRE(runtime.class_tokens()[0].accepted == 3);
    REQUIRE(runtime.class_tokens()[0].last_text == "icon_action");
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("W5.3 actor visibility: hide/show emit enable_actor", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_actor_visibility(0, "CDamageableObject", {"barrel_hide"}, {"barrel_show"}),
        make_actor_visibility(1, "CSimpleRigidObject", {"rigid_both"}, {"rigid_both"}),
    });
    MissionRuntime runtime(definition);

    const std::vector<WorldCommand> hidden = runtime.process(make_token("barrel_hide"));
    REQUIRE(hidden.size() == 1);
    REQUIRE(hidden[0].kind == WorldCommandKind::enable_actor);
    REQUIRE_FALSE(hidden[0].enabled);
    REQUIRE(hidden[0].subject == "ACTOR0");

    const std::vector<WorldCommand> shown = runtime.process(make_token("barrel_show"));
    REQUIRE(shown.size() == 1);
    REQUIRE(shown[0].kind == WorldCommandKind::enable_actor);
    REQUIRE(shown[0].enabled);

    // A token in both lists is treated as hide (documented conservative rule).
    const std::vector<WorldCommand> both = runtime.process(make_token("rigid_both"));
    REQUIRE(both.size() == 1);
    REQUIRE_FALSE(both[0].enabled);
}

TEST_CASE("W5.3 class rows: inert dispositions are handled and recorded", "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_event_class(0, "CDayCycle", {"day_event"}),
        make_event_class(1, "CForcePulse", {"force_event"}),
        make_event_class(2, "CGroupSpawner", {"group_event"}),
        make_event_class(3, "CGrenadeManager", {"grenade_enable", "grenade_disable"}),
        make_event_class(4, "CCreationMsg", {"creation_event"}),
        make_event_class(5, "CGuiMapIcon", {"map_event"}),
        make_event_class(6, "CItemDropHandler", {"item_event"}),
        make_event_class(7, "CParticleObject", {"particle_event"}),
        make_relation(8, "CRelationControl", {"relation_start"}, {"relation_assure"}),
        make_relation(9, "CFactionRelationSetter", {"faction_start"}, {}),
    });
    MissionRuntime runtime(definition);

    const std::vector<std::string> tokens = {
        "day_event",       "force_event",    "group_event",     "grenade_enable",
        "grenade_disable", "creation_event", "map_event",       "item_event",
        "particle_event",  "relation_start", "relation_assure", "faction_start",
    };
    for (const std::string &token : tokens) {
        INFO("token: " << token);
        REQUIRE(runtime.process(make_token(token)).empty());
    }
    REQUIRE(runtime.unhandled_report().tokens.empty());
    REQUIRE(runtime.class_tokens().size() == 10);
    for (const MissionClassTokenState &state : runtime.class_tokens()) {
        REQUIRE(state.accepted >= 1);
    }
}

TEST_CASE("W5.3 distance trigger: token lists are handled by the VM", "[mission][vm][w53]") {
    MissionObject object = make_object(0, "CDistanceTrigger", "DTrigger");
    MissionDistanceTriggerFields fields;
    fields.enable_tokens = {"dt_enable"};
    fields.disable_tokens = {"dt_disable"};
    fields.action_tokens = {"dt_action"};
    fields.linked_object = "linked_actor";
    fields.starts_enabled = true;
    object.distance_trigger = std::move(fields);
    const MissionDefinition definition = make_definition({std::move(object)});
    MissionRuntime runtime(definition);

    for (const char *token : {"dt_enable", "dt_disable", "dt_action"}) {
        INFO("token: " << token);
        REQUIRE(runtime.process(make_token(token)).empty());
    }
    REQUIRE(runtime.unhandled_report().tokens.empty());
    REQUIRE(runtime.class_tokens()[0].accepted == 3);
}

// --- W14.19 class field set ---------------------------------------------------------

TEST_CASE("W14.19 CCounter is typed and its reset list is consumed", "[mission][vm][w1419]") {
    MissionObject object = make_object(0, "CCounter", "CTR");
    MissionCounterFields fields;
    fields.target = 2;
    fields.enable_events = {"ctr_enable"};
    fields.add_events = {"ctr_add"};
    fields.reset_events = {"ctr_reset"};
    fields.complete_events = {"ctr_done"};
    object.counter = std::move(fields);
    const MissionDefinition definition = make_definition({std::move(object)});
    MissionRuntime runtime(definition);

    REQUIRE(runtime.process(make_token("ctr_enable")).empty());
    REQUIRE(runtime.process(make_token("ctr_add")).empty());
    REQUIRE(runtime.counters()[0].count == 1);
    REQUIRE(runtime.process(make_token("ctr_reset")).empty());
    REQUIRE(runtime.counters()[0].count == 0);
    REQUIRE_FALSE(runtime.counters()[0].completed);
    REQUIRE(runtime.process(make_token("ctr_done")).empty());
    REQUIRE(runtime.counters()[0].completed);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("W14.19 GUI timer window: command starts, stop list latches", "[mission][vm][w1419]") {
    MissionObject object = make_object(0, "CGuiTimerWindow", "GUI_TIMER");
    MissionTimerFields fields;
    fields.gui_window = true;
    fields.start_by_name_tokens = {"gui_go"};
    fields.stop_tokens = {"gui_halt"};
    fields.fire_tokens = {"gui_fired"};
    object.timer = std::move(fields);
    const MissionDefinition definition = make_definition({std::move(object)});
    MissionRuntime runtime(definition);

    REQUIRE(runtime.process(make_token("gui_go")).empty());
    REQUIRE(runtime.timers()[0].started);
    REQUIRE(runtime.process(make_token("gui_halt")).empty());
    REQUIRE(runtime.timers()[0].stopped);
    REQUIRE_FALSE(runtime.timers()[0].started);
    // Latched stopped: a later start token is handled but never re-arms.
    REQUIRE(runtime.process(make_token("gui_go")).empty());
    REQUIRE_FALSE(runtime.timers()[0].started);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("W14.19 group spawner enable and disable are consumed", "[mission][vm][w1419]") {
    MissionObject object = make_object(0, "CGroupSpawner", "GROUP");
    MissionEventListFields fields;
    fields.tokens = {"group_enable", "group_disable"};
    object.group_spawner = std::move(fields);
    const MissionDefinition definition = make_definition({std::move(object)});
    MissionRuntime runtime(definition);

    REQUIRE(runtime.process(make_token("group_enable")).empty());
    REQUIRE(runtime.process(make_token("group_disable")).empty());
    REQUIRE(runtime.class_tokens()[0].accepted == 2);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("W14.19 train and spline animation commands are recognized", "[mission][vm][w1419]") {
    MissionObject train = make_object(0, "CTrain", "TRAIN");
    MissionTrainFields train_fields;
    train_fields.speed2_tokens = {"train_speed2"};
    train_fields.forward_tokens = {"train_forward"};
    train_fields.stopped_tokens = {"train_stopped"};
    train.train = std::move(train_fields);

    MissionObject spline = make_object(1, "CSplineAnimation", "SPLINE");
    MissionSplineAnimationFields spline_fields;
    spline_fields.start_token = std::string("spline_start");
    spline_fields.speed0_tokens = {"spline_slow"};
    spline_fields.end_tokens = {"spline_end"};
    spline.spline_animation = std::move(spline_fields);

    const MissionDefinition definition = make_definition({std::move(train), std::move(spline)});
    MissionRuntime runtime(definition);
    for (const char *token : {"train_speed2", "train_forward", "spline_start", "spline_slow"}) {
        INFO("token: " << token);
        REQUIRE(runtime.process(make_token(token)).empty());
    }
    REQUIRE(runtime.unhandled_report().tokens.empty());
    REQUIRE(runtime.class_tokens().size() == 2);
}

TEST_CASE("W14.19 item pickup event is a recognized class token", "[mission][vm][w1419]") {
    MissionObject object = make_object(0, "CItemPickup", "PICKUP");
    MissionItemPickupFields fields;
    fields.send_on_pickup = {"pickup_event"};
    object.item_pickup = std::move(fields);
    const MissionDefinition definition = make_definition({std::move(object)});
    MissionRuntime runtime(definition);

    REQUIRE(runtime.process(make_token("pickup_event")).empty());
    REQUIRE(runtime.class_tokens()[0].accepted == 1);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

// --- determinism ------------------------------------------------------------------

TEST_CASE("W5.3 determinism: identical sequences produce identical commands and hashes",
          "[mission][vm][w53]") {
    const MissionDefinition definition = make_definition({
        make_teleport(0, {"tp"}, true, MissionVec3{10.0f, 20.0f, 30.0f}),
        make_movie(1, {"mv_play"}, {"mv_stop"}, {}, {"hide_hud"}, {"show_hud"}),
        make_cyclical(2, {{"hide_hud"}, {"show_hud"}}, {"cyc"}, {}, true, 0, 1),
        make_action_icon(3, {"ic_show"}, {"ic_hide"}, std::string("ic_action")),
        make_object_spawn(4, "barrel.ee", {"spawn"}, {}, {}, {}, MissionVec3{1, 2, 3}),
    });
    const std::vector<std::string> sequence = {
        "tp", "mv_play", "cyc", "ic_show", "spawn", "mv_stop", "cyc", "ic_hide", "unknown_token"};

    auto run = [&](MissionRuntime &runtime) {
        std::vector<WorldCommand> log;
        for (const std::string &token : sequence) {
            const std::vector<WorldCommand> commands = runtime.process(make_token(token));
            log.insert(log.end(), commands.begin(), commands.end());
        }
        return std::make_pair(log, runtime.state_hash());
    };

    MissionRuntime first_runtime(definition);
    MissionRuntime second_runtime(definition);
    const auto first = run(first_runtime);
    const auto second = run(second_runtime);
    REQUIRE(first.first == second.first);
    REQUIRE(first.second == second.second);
    // The unknown token is the only unhandled one.
    REQUIRE(first_runtime.unhandled_report().tokens.size() == 1);
}
