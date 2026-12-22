#include "mission_acceptance_harness.hpp"

#include <algorithm>
#include <bit>
#include <cctype>

namespace just_godot::test {
namespace {

// --- canonical hashing (FNV-1a, same constants as the VM) ---------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_u64(std::uint64_t &hash, std::uint64_t value) {
    for (int byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xFFull;
        hash *= kFnvPrime;
    }
}

void mix_string(std::uint64_t &hash, std::string_view text) {
    mix_u64(hash, text.size());
    for (const char character : text) {
        hash ^= static_cast<unsigned char>(character);
        hash *= kFnvPrime;
    }
}

void mix_float(std::uint64_t &hash, float value) {
    mix_u64(hash, std::bit_cast<std::uint32_t>(value));
}

void mix_command(std::uint64_t &hash, const WorldCommand &command) {
    mix_u64(hash, static_cast<std::uint64_t>(command.kind));
    mix_u64(hash, command.tick);
    mix_u64(hash, command.sequence);
    mix_string(hash, command.subject);
    mix_u64(hash, command.source_object);
    mix_u64(hash, command.enabled ? 1 : 0);
    mix_u64(hash, command.has_position ? 1 : 0);
    mix_float(hash, command.position_x);
    mix_float(hash, command.position_y);
    mix_float(hash, command.position_z);
}

std::string lowercase(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char character : text) {
        result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    }
    return result;
}

// Tokens the mission flow treats as terminal failure inputs. The authored walk
// feeds producer lists statically, so a terminal token in a list is not a
// request from the mission's own state machine: the default walk mode skips
// it (MissionAcceptanceOptions::feed_terminal_tokens keeps the legacy feed).
bool is_terminal_failure_token(std::string_view text) {
    return text == "gameover";
}

// The player position the route walks to for one object, if any: an
// objective marker, a trigger volume centre, or a distance-trigger range
// script (target position, outside the range, back inside). Root order.
MissionVec3 transform_position(const MissionTransform &transform) {
    return transform.position;
}

// Resolves the CDistanceTrigger target the same way the runtime does: the
// linked object's display name against another object's transform/marker.
std::optional<MissionVec3> find_object_position(const MissionDefinition &definition,
                                                const std::string &name) {
    for (const MissionObject &object : definition.objects) {
        if (!object.display.has_value() || *object.display != name) {
            continue;
        }
        if (object.transform.has_value()) {
            return transform_position(*object.transform);
        }
        if (object.marker.has_value()) {
            return *object.marker;
        }
    }
    return std::nullopt;
}

} // namespace

const char *jc_mission_acceptance_status_name(MissionAcceptanceStatus status) noexcept {
    switch (status) {
    case MissionAcceptanceStatus::complete:
        return "complete";
    case MissionAcceptanceStatus::outro:
        return "outro";
    case MissionAcceptanceStatus::playing:
        return "playing";
    case MissionAcceptanceStatus::failed:
        return "failed";
    }
    return "unknown";
}

namespace {

std::string hex_u64(std::uint64_t value) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(16);
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(kDigits[(value >> shift) & 0xFu]);
    }
    return out;
}

} // namespace

std::string jc_mission_acceptance_stage_line(const MissionAcceptanceStage &stage) {
    return stage.name + " tick=" + std::to_string(stage.tick) +
           " token=" + hex_u64(stage.token_hash) + " command=" + hex_u64(stage.command_hash) +
           " state=" + hex_u64(stage.state_hash) + " commands=" + std::to_string(stage.commands);
}

std::uint64_t
jc_mission_acceptance_stage_sequence_hash(std::span<const MissionAcceptanceStage> stages) {
    std::uint64_t hash = kFnvOffsetBasis;
    for (const MissionAcceptanceStage &stage : stages) {
        mix_string(hash, stage.name);
        mix_u64(hash, stage.tick);
        mix_u64(hash, stage.token_hash);
        mix_u64(hash, stage.command_hash);
        mix_u64(hash, stage.state_hash);
        mix_u64(hash, stage.commands);
    }
    return hash;
}

std::string jc_mission_token_class(std::string_view mission_id, std::string_view token) {
    const std::string_view engine = jc_global_mission_event_system(token);
    if (!engine.empty()) {
        return std::string(engine);
    }
    if (!mission_id.empty()) {
        const std::string lowered_token = lowercase(token);
        const std::string lowered_id = lowercase(mission_id);
        if (lowered_token.find(lowered_id) != std::string::npos) {
            return "mission_local";
        }
    }
    return "unknown";
}

MissionAcceptanceRun run_mission_acceptance(std::string_view id,
                                            const MissionDefinition &definition,
                                            const MissionAcceptanceOptions &options) {
    MissionAcceptanceRun result;
    result.id = std::string(id);
    MissionRuntime runtime(definition);
    MissionFlow flow(definition);

    std::uint64_t token_hash = kFnvOffsetBasis;
    std::uint64_t command_hash = kFnvOffsetBasis;
    std::uint64_t sequence = 0;

    auto append = [&](const std::vector<WorldCommand> &commands) {
        result.commands += commands.size();
        for (const WorldCommand &command : commands) {
            mix_command(command_hash, command);
        }
    };
    auto feed = [&](const std::string &text, std::string_view origin) {
        if (!options.feed_terminal_tokens && is_terminal_failure_token(text)) {
            // Authored but not a request: count the skip, feed nothing.
            ++result.terminal_tokens_skipped;
            return;
        }
        MissionToken token;
        token.text = text;
        token.origin = std::string(origin);
        token.sequence = sequence++;
        token.tick = runtime.tick();
        mix_string(token_hash, token.text);
        mix_string(token_hash, token.origin);
        mix_u64(token_hash, token.sequence);
        mix_u64(token_hash, token.tick);
        const std::string_view system = jc_global_mission_event_system(text);
        if (!system.empty()) {
            ++result.routed_engine_events[std::string(system)];
        }
        ++result.walk_tokens;
        append(runtime.process(token));
        flow.observe_token(token);
        flow.observe(runtime);
    };
    auto feed_list = [&](const std::vector<std::string> &list, const std::string &origin) {
        for (const std::string &text : list) {
            feed(text, origin);
        }
    };
    // Fixed-boundary stage capture: the running hashes at this point of the
    // route, appended in route order (see the header's stage list).
    auto capture = [&](std::string_view name) {
        MissionAcceptanceStage stage;
        stage.name = std::string(name);
        stage.tick = runtime.tick();
        stage.token_hash = token_hash;
        stage.command_hash = command_hash;
        stage.state_hash = runtime.state_hash();
        stage.commands = result.commands;
        result.stages.push_back(std::move(stage));
    };

    append(runtime.start_level());
    flow.observe(runtime);
    capture("start");

    // Authored token walk: every decoded list the reader exposes, in root
    // order and the W5.3 fixed field order. Origins name the owning class and
    // field so the census can attribute a token.
    for (const MissionObject &object : definition.objects) {
        const std::string cls = object.class_name.value_or("untyped");
        auto field = [&](const char *name, const std::vector<std::string> &list) {
            feed_list(list, cls + "." + name);
        };
        if (object.objective.has_value()) {
            field("add", object.objective->add_tokens);
            field("complete", object.objective->complete_tokens);
            field("force", object.objective->force_tokens);
            field("next", object.objective->next_tokens);
        }
        if (object.trigger.has_value()) {
            field("enable", object.trigger->enable_tokens);
            field("action", object.trigger->action_tokens);
            field("event", object.trigger->event_tokens);
        }
        if (object.spawn.has_value()) {
            field("spawn_trigger", object.spawn->spawn_trigger_tokens);
            field("spawned", object.spawn->spawned_tokens);
            field("destroy", object.spawn->destroy_tokens);
            field("killed", object.spawn->killed_tokens);
        }
        if (object.dialog.has_value()) {
            field("start", object.dialog->start_tokens);
            field("finish", object.dialog->finish_tokens);
            field("stop", object.dialog->stop_tokens);
            field("abort", object.dialog->abort_tokens);
            field("action", object.dialog->action_tokens);
        }
        if (object.timer.has_value()) {
            field("listen", object.timer->listen_tokens);
            field("fire", object.timer->fire_tokens);
            field("start_by_name", object.timer->start_by_name_tokens);
            field("stop", object.timer->stop_tokens);
        }
        if (object.music.has_value()) {
            field("start", object.music->start_tokens);
            field("stop_switch", object.music->stop_switch_tokens);
        }
        if (object.relay.has_value()) {
            field("in", object.relay->in_tokens);
            field("out", object.relay->out_tokens);
            field("extra_enable", object.relay->extra_enable_tokens);
            field("extra_disable", object.relay->extra_disable_tokens);
        }
        if (object.counter.has_value()) {
            field("enable_events", object.counter->enable_events);
            field("add_events", object.counter->add_events);
            field("remove_events", object.counter->remove_events);
            field("complete_events", object.counter->complete_events);
            field("reset_events", object.counter->reset_events);
        }
        if (object.teleport.has_value()) {
            field("event", object.teleport->event_tokens);
        }
        if (object.movie.has_value()) {
            field("play", object.movie->play_tokens);
            field("stop", object.movie->stop_tokens);
            field("skip", object.movie->skip_event_tokens);
        }
        if (object.sequencer.has_value()) {
            field("start", object.sequencer->start_tokens);
        }
        if (object.cyclical.has_value()) {
            field("next", object.cyclical->next_tokens);
            field("stop", object.cyclical->stop_tokens);
        }
        if (object.action_icon.has_value()) {
            field("show", object.action_icon->show_tokens);
            field("hide", object.action_icon->hide_tokens);
            field("action", object.action_icon->action_tokens);
        }
        if (object.distance_trigger.has_value()) {
            field("enable", object.distance_trigger->enable_tokens);
            field("disable", object.distance_trigger->disable_tokens);
            field("action", object.distance_trigger->action_tokens);
            field("reset", object.distance_trigger->reset_tokens);
        }
        if (object.actor_visibility.has_value()) {
            field("hide", object.actor_visibility->hide_tokens);
            field("visibility", object.actor_visibility->visibility_tokens);
            field("show", object.actor_visibility->show_tokens);
        }
        auto event_fields = [&](const char *name,
                                const std::optional<MissionEventListFields> &fields) {
            if (fields.has_value()) {
                field(name, fields->tokens);
            }
        };
        event_fields("day_cycle", object.day_cycle);
        event_fields("force_pulse", object.force_pulse);
        event_fields("group_spawner", object.group_spawner);
        event_fields("grenade_manager", object.grenade_manager);
        event_fields("creation_msg", object.creation_msg);
        event_fields("map_icon", object.map_icon);
        event_fields("item_drop", object.item_drop);
        event_fields("particle", object.particle);
        auto relation_fields = [&](const char *name,
                                   const std::optional<MissionRelationFields> &fields) {
            if (fields.has_value()) {
                field((std::string(name) + ".start").c_str(), fields->start_tokens);
                field((std::string(name) + ".assure").c_str(), fields->assure_tokens);
            }
        };
        relation_fields("relation_control", object.relation_control);
        relation_fields("faction_relation_setter", object.faction_relation_setter);
        if (object.item_pickup.has_value()) {
            field("pickup", object.item_pickup->send_on_pickup);
        }
        if (object.train.has_value()) {
            // Consumed commands only: stopped is fired by the motion.
            field("speed0", object.train->speed0_tokens);
            field("speed1", object.train->speed1_tokens);
            field("speed2", object.train->speed2_tokens);
            field("forward", object.train->forward_tokens);
            field("backward", object.train->backward_tokens);
            field("stop", object.train->stop_tokens);
            field("reset", object.train->reset_tokens);
        }
        if (object.spline_animation.has_value()) {
            // Consumed commands only: end is fired on completion.
            if (object.spline_animation->start_token.has_value()) {
                feed(*object.spline_animation->start_token, cls + ".start");
            }
            field("speed0", object.spline_animation->speed0_tokens);
            if (object.spline_animation->speed1_token.has_value()) {
                feed(*object.spline_animation->speed1_token, cls + ".speed1");
            }
            field("speed2", object.spline_animation->speed2_tokens);
            field("abort", object.spline_animation->abort_tokens);
        }
    }
    capture("walk");

    // Scripted player route: authored positions in root order, fixed settle
    // ticks after each. sample_triggers drives the trigger geometry (volume
    // entry, distance range exits) exactly as the session does.
    auto sample = [&](MissionVec3 position) {
        append(runtime.sample_triggers(position));
        ++result.positions_sampled;
        for (std::uint64_t tick = 0; tick < options.sample_ticks; ++tick) {
            append(runtime.advance(1));
        }
        flow.observe(runtime);
    };
    if (options.scripted_positions) {
        for (const MissionObject &object : definition.objects) {
            if (object.objective.has_value() && object.marker.has_value()) {
                sample(*object.marker);
            }
            if (object.trigger.has_value() && object.trigger->volume.has_value()) {
                sample(object.trigger->volume->centre);
            }
            if (object.distance_trigger.has_value() && object.distance_trigger->range.has_value()) {
                std::optional<MissionVec3> at;
                if (object.distance_trigger->linked_object.has_value()) {
                    at = find_object_position(definition, *object.distance_trigger->linked_object);
                }
                if (!at.has_value() && object.transform.has_value()) {
                    at = transform_position(*object.transform);
                }
                if (at.has_value()) {
                    sample(*at);
                    const MissionVec3 outside{at->x + *object.distance_trigger->range + 10.0f,
                                              at->y, at->z};
                    sample(outside);
                    sample(*at);
                }
            }
        }
    }
    capture("positions");

    // Settle the fixed mission clock, then end a movie-gated outro.
    while (runtime.tick() < options.settle_ticks) {
        append(runtime.advance(1));
    }
    flow.observe(runtime);
    capture("settle");
    while (options.finish_outro_movies && flow.outcome() == MissionOutcome::outro &&
           result.movies_finished < options.max_outro_movies) {
        const MissionMovieFinish finish = runtime.finish_movie(false);
        if (finish.token.text.empty()) {
            break; // no authored end token: the movie cannot be ended here
        }
        append(finish.commands);
        flow.observe(runtime);
        ++result.movies_finished;
    }
    capture("outro");

    // A shipped gameover token can be chained from a trigger/timer/relay and
    // never pass through observe_token; the unhandled report retains it, so
    // scan it before reading the outcome (a terminal complete is preserved by
    // MissionFlow::fail). Only the legacy exhaustive feed can have fed one; the
    // default walk mode skipped every terminal token instead.
    if (options.feed_terminal_tokens && flow.outcome() != MissionOutcome::failed) {
        bool gameover = false;
        for (const MissionUnhandledToken &record : runtime.unhandled_report().tokens) {
            if (record.token.text == "gameover") {
                gameover = true;
                break;
            }
        }
        if (gameover) {
            flow.fail("gameover");
        }
    }

    capture("final");
    result.stage_sequence_hash = jc_mission_acceptance_stage_sequence_hash(result.stages);
    result.token_hash = token_hash;
    result.command_hash = command_hash;
    result.state_hash = runtime.state_hash();
    switch (flow.outcome()) {
    case MissionOutcome::complete:
        result.status = MissionAcceptanceStatus::complete;
        result.completion =
            "complete: MissionFlow - all added objectives satisfied, no FMV playing";
        break;
    case MissionOutcome::outro:
        result.status = MissionAcceptanceStatus::outro;
        result.completion = "stop: outro - completion requested, FMV still playing";
        break;
    case MissionOutcome::failed:
        result.status = MissionAcceptanceStatus::failed;
        result.completion = "stop: failed - " + flow.failure_reason();
        break;
    case MissionOutcome::playing: {
        result.status = MissionAcceptanceStatus::playing;
        std::size_t active = 0;
        for (const MissionObjectiveState &row : runtime.objectives()) {
            if (row.status == MissionObjectiveStatus::active) {
                ++active;
            }
        }
        if (runtime.objectives().empty()) {
            result.completion = "stop: playing - no objectives added (an objective-less mission "
                                "never auto-completes)";
        } else {
            result.completion =
                "stop: playing - " + std::to_string(active) + " objective(s) still active";
        }
        break;
    }
    }

    for (const MissionObjectiveState &row : runtime.objectives()) {
        result.objectives.push_back(
            MissionAcceptanceObjective{row.object_index, row.key, row.status});
        if (row.status != MissionObjectiveStatus::active) {
            ++result.objectives_satisfied;
        }
    }

    const MissionUnhandledReport &report = runtime.unhandled_report();
    result.unhandled = report.tokens.size();
    result.unhandled_by_system = report.counts_by_system;
    for (const MissionUnhandledToken &record : report.tokens) {
        result.unhandled_tokens.push_back(record.token.text);
        ++result.unhandled_token_counts[record.token.text];
        ++result.unhandled_by_class[jc_mission_token_class(result.id, record.token.text)];
    }
    return result;
}

MissionAcceptanceEvidence run_mission_acceptance_twice(std::string_view id,
                                                       const MissionDefinition &definition,
                                                       const MissionAcceptanceOptions &options) {
    MissionAcceptanceEvidence evidence;
    evidence.run = run_mission_acceptance(id, definition, options);
    const MissionAcceptanceRun second = run_mission_acceptance(id, definition, options);
    evidence.deterministic = evidence.run == second;
    return evidence;
}

MissionAcceptanceCensus jc_mission_acceptance_census(std::span<const MissionAcceptanceRun> runs) {
    MissionAcceptanceCensus census;
    std::uint64_t hash = kFnvOffsetBasis;
    for (const MissionAcceptanceRun &run : runs) {
        ++census.missions;
        switch (run.status) {
        case MissionAcceptanceStatus::complete:
            ++census.complete;
            break;
        case MissionAcceptanceStatus::outro:
            ++census.outro;
            break;
        case MissionAcceptanceStatus::playing:
            ++census.playing;
            break;
        case MissionAcceptanceStatus::failed:
            ++census.failed;
            break;
        }
        if (run.objectives.empty()) {
            ++census.no_objectives;
        }
        census.objectives_added += run.objectives.size();
        census.objectives_satisfied += run.objectives_satisfied;
        census.walk_tokens += run.walk_tokens;
        census.commands += run.commands;
        census.unhandled += run.unhandled;
        for (const auto &[token_class, count] : run.unhandled_by_class) {
            census.unhandled_by_class[token_class] += count;
        }
        for (const auto &[text, count] : run.unhandled_token_counts) {
            census.unhandled_token_counts[text] += count;
        }
        for (const auto &[system, count] : run.routed_engine_events) {
            census.routed_engine_events[system] += count;
        }
        if (run.status != MissionAcceptanceStatus::complete) {
            census.stops.push_back(run.id + ": " + run.completion);
        }
        mix_string(hash, run.id);
        mix_u64(hash, static_cast<std::uint64_t>(run.status));
        mix_u64(hash, run.token_hash);
        mix_u64(hash, run.command_hash);
        mix_u64(hash, run.state_hash);
        mix_u64(hash, run.unhandled);
        mix_u64(hash, run.objectives.size());
        mix_u64(hash, run.objectives_satisfied);
    }
    census.aggregate_hash = hash;
    return census;
}

// --- W12.4 playability sweep -------------------------------------------------

namespace {

// Activity-completion owners shipped by the activities, in fixed report
// order. `decoded` records whether the reference decodes the class's
// completion rule. Evidence: jcause/docs/asset-coverage.md lists
// CSideMissionType (111 roots), CItemDropHandler (2) and CDropoffManager (1)
// as unhandled classes; jcause/remaster/gameplay/mission.cpp decodes none of
// them and has no airstrike/dropoff/side-mission completion path - its
// refresh_current only completes a non-empty objective set
// (`all_complete = !states_.empty()`). CGarage, CSafeHouse, CCheckPoint and
// CNamedPointFinder have no decoded completion rule either. CGroupSpawner is
// decoded as a token class but has no completion rule.
struct ActivityMechanicClass {
    std::string_view class_name;
    std::string_view label;
    bool decoded;
};

constexpr ActivityMechanicClass kActivityMechanicClasses[] = {
    {"CDropoffManager", "dropoff_manager", false},
    {"CSideMissionType", "side_mission_type", false},
    {"CGarage", "garage", false},
    {"CItemDropHandler", "item_drop_handler", false},
    {"CSafeHouse", "safehouse", false},
    {"CCheckPoint", "checkpoint", false},
    {"CNamedPointFinder", "named_point_finder", false},
    {"CGroupSpawner", "group_spawner", false},
};

// Counts authored side-mission lifecycle requests in one decoded token list.
void count_activity_requests(const std::vector<std::string> &tokens, std::size_t &complete,
                             std::size_t &fail) {
    for (const std::string &token : tokens) {
        if (jc_token_equals_ascii_ci(token, "complete_sidemission")) {
            ++complete;
        } else if (jc_token_equals_ascii_ci(token, "fail_sidemission")) {
            ++fail;
        }
    }
}

} // namespace

MissionActivityEvidence jc_mission_activity_evidence(const MissionDefinition &definition) {
    MissionActivityEvidence evidence;
    // Count the typed root classes (the object list is the same source the
    // class census is built from during parsing, and also works for a
    // hand-built definition).
    std::map<std::string, std::size_t> class_counts;
    for (const MissionObject &object : definition.objects) {
        if (object.class_name.has_value()) {
            ++class_counts[*object.class_name];
        }
    }
    std::string mechanics;
    for (const ActivityMechanicClass &row : kActivityMechanicClasses) {
        const auto found = class_counts.find(std::string(row.class_name));
        if (found == class_counts.end()) {
            continue;
        }
        if (!mechanics.empty()) {
            mechanics += ",";
        }
        mechanics += row.label;
        evidence.managers += found->second;
        evidence.decoded = evidence.decoded || row.decoded;
    }
    evidence.mechanic = mechanics.empty() ? "none" : mechanics;

    // The decoded lists that can carry a side-mission lifecycle request. World
    // producers (spawn/pickup/train motion lists) are not lifecycle requests
    // and stay out of this count; every list here is one the mission reader
    // types and the acceptance walk feeds.
    auto scan = [&](const std::vector<std::string> &tokens) {
        count_activity_requests(tokens, evidence.complete_requests, evidence.fail_requests);
    };
    for (const MissionObject &object : definition.objects) {
        if (object.objective.has_value()) {
            scan(object.objective->complete_tokens);
            scan(object.objective->force_tokens);
            scan(object.objective->next_tokens);
        }
        if (object.trigger.has_value()) {
            scan(object.trigger->action_tokens);
            scan(object.trigger->event_tokens);
        }
        if (object.timer.has_value()) {
            scan(object.timer->listen_tokens);
            scan(object.timer->fire_tokens);
            scan(object.timer->start_by_name_tokens);
        }
        if (object.relay.has_value()) {
            scan(object.relay->out_tokens);
        }
        if (object.music.has_value()) {
            scan(object.music->stop_switch_tokens);
        }
        if (object.relation_control.has_value()) {
            scan(object.relation_control->start_tokens);
            scan(object.relation_control->assure_tokens);
        }
        if (object.faction_relation_setter.has_value()) {
            scan(object.faction_relation_setter->start_tokens);
            scan(object.faction_relation_setter->assure_tokens);
        }
        if (object.group_spawner.has_value()) {
            scan(object.group_spawner->tokens);
        }
        if (object.item_drop.has_value()) {
            scan(object.item_drop->tokens);
        }
        if (object.dialog.has_value()) {
            scan(object.dialog->finish_tokens);
            scan(object.dialog->stop_tokens);
            scan(object.dialog->abort_tokens);
            scan(object.dialog->action_tokens);
        }
        if (object.counter.has_value()) {
            scan(object.counter->complete_events);
        }
        if (object.distance_trigger.has_value()) {
            scan(object.distance_trigger->action_tokens);
            scan(object.distance_trigger->reset_tokens);
        }
        if (object.action_icon.has_value()) {
            scan(object.action_icon->action_tokens);
        }
    }
    return evidence;
}

const char *jc_mission_sweep_verdict_name(MissionSweepVerdict verdict) noexcept {
    switch (verdict) {
    case MissionSweepVerdict::playable:
        return "playable";
    case MissionSweepVerdict::blocked:
        return "blocked";
    case MissionSweepVerdict::not_applicable:
        return "not_applicable";
    case MissionSweepVerdict::activity_complete:
        return "activity_complete";
    }
    return "unknown";
}

MissionSweepRecord jc_mission_sweep_record(const MissionAcceptanceRun &run,
                                           const MissionSweepWorld &world, MissionCategory category,
                                           const MissionActivityEvidence &activity) {
    MissionSweepRecord record;
    record.id = run.id;
    record.category = category;
    record.status = run.status;
    record.stop = run.completion;
    record.vm_complete = run.status == MissionAcceptanceStatus::complete;
    record.world = world;
    record.missing_tokens = run.unhandled_tokens;
    record.missing_by_class = run.unhandled_by_class;
    if (category == MissionCategory::activity) {
        record.activity = activity;
    }

    const bool applicable =
        category == MissionCategory::mission || category == MissionCategory::activity;
    if (!applicable) {
        // Location logic, briefing screens and global tables are not missions:
        // the reference lists objectives=0 for every one of them and its
        // "playable" counter never includes them. Report the VM outcome and
        // tokens, but never call the entry blocked.
        record.verdict = MissionSweepVerdict::not_applicable;
        record.reasons.emplace_back("not_a_mission");
        return record;
    }

    const bool complete = run.status == MissionAcceptanceStatus::complete && world.assembled;
    // An activity finishes through its own decoded mechanic, never through a
    // faked objective: the mechanic must be decoded, the script must request
    // completion, it must not also request failure, the world must assemble
    // and every fed token must be understood. No shipped activity manager is
    // decoded in the reference, so this stays false for the shipped set.
    const bool activity_done = !complete && category == MissionCategory::activity &&
                               world.assembled && run.objectives.empty() &&
                               run.unhandled_tokens.empty() && activity.decoded &&
                               activity.complete_requests > 0 && activity.fail_requests == 0;
    record.verdict = complete ? MissionSweepVerdict::playable
                              : (activity_done ? MissionSweepVerdict::activity_complete
                                               : MissionSweepVerdict::blocked);
    if (!complete && !activity_done) {
        switch (run.status) {
        case MissionAcceptanceStatus::failed:
            record.reasons.emplace_back("vm_failed");
            break;
        case MissionAcceptanceStatus::outro:
            record.reasons.emplace_back("vm_outro");
            break;
        case MissionAcceptanceStatus::playing:
            if (run.objectives.empty()) {
                // An objective-less activity is not an objective mission: the
                // reference has no objectives for it either and its completion
                // is a world/session mechanic. Never fake an objective.
                record.reasons.emplace_back(category == MissionCategory::activity
                                                ? "activity_mechanic"
                                                : "vm_no_objectives");
            } else {
                record.reasons.emplace_back("vm_objectives_active");
            }
            break;
        case MissionAcceptanceStatus::complete:
            break;
        }
        if (!run.unhandled_tokens.empty()) {
            record.reasons.emplace_back("vm_missing_tokens");
        }
        if (!world.mapped) {
            record.reasons.emplace_back("world_unmapped");
        } else if (!world.assembled) {
            record.reasons.emplace_back("world_not_assembled");
        }
    }
    return record;
}

MissionSweepCensus jc_mission_sweep_census(std::span<const MissionSweepRecord> records) {
    MissionSweepCensus census;
    std::uint64_t hash = kFnvOffsetBasis;
    for (const MissionSweepRecord &record : records) {
        ++census.missions;
        const std::string category = jc_mission_category_name(record.category);
        ++census.entries_by_category[category];
        switch (record.verdict) {
        case MissionSweepVerdict::playable:
            ++census.playable;
            ++census.playable_by_category[category];
            break;
        case MissionSweepVerdict::blocked:
            ++census.blocked;
            ++census.blocked_by_category[category];
            for (const auto &[token_class, count] : record.missing_by_class) {
                census.blocked_by_class[token_class] += count;
            }
            for (const std::string &reason : record.reasons) {
                ++census.blocked_by_reason[reason];
            }
            for (const std::string &token : record.missing_tokens) {
                ++census.missing_token_counts[token];
            }
            break;
        case MissionSweepVerdict::not_applicable:
            ++census.not_applicable;
            ++census.not_applicable_by_category[category];
            break;
        case MissionSweepVerdict::activity_complete:
            ++census.activity_complete;
            ++census.activity_complete_by_category[category];
            break;
        }
        if (record.verdict == MissionSweepVerdict::blocked &&
            record.category == MissionCategory::activity) {
            ++census.activity_mechanic_counts[record.activity.mechanic];
            if (record.activity.decoded) {
                ++census.activity_mechanic_decoded_counts[record.activity.mechanic];
            }
        }
        if (record.vm_complete) {
            ++census.vm_complete;
        }
        if (record.world.mapped) {
            ++census.world_mapped;
        }
        if (record.world.resolved) {
            ++census.world_resolved;
        }
        if (record.world.fallback) {
            ++census.fallback_worlds;
        }
        if (record.world.assembled) {
            ++census.renderable;
        }
        mix_string(hash, record.id);
        mix_string(hash, category);
        mix_u64(hash, static_cast<std::uint64_t>(record.status));
        mix_string(hash, record.stop);
        mix_u64(hash, static_cast<std::uint64_t>(record.verdict));
        mix_string(hash, record.activity.mechanic);
        mix_u64(hash, record.activity.decoded ? 1 : 0);
        mix_u64(hash, record.activity.managers);
        mix_u64(hash, record.activity.complete_requests);
        mix_u64(hash, record.activity.fail_requests);
        mix_u64(hash, record.world.mapped ? 1 : 0);
        mix_u64(hash, record.world.resolved ? 1 : 0);
        mix_u64(hash, record.world.fallback ? 1 : 0);
        mix_u64(hash, record.world.assembled ? 1 : 0);
        mix_string(hash, record.world.scene);
        mix_string(hash, record.world.detail);
        mix_u64(hash, record.world.top_level_records);
        for (const std::string &token : record.missing_tokens) {
            mix_string(hash, token);
        }
        for (const auto &[token_class, count] : record.missing_by_class) {
            mix_string(hash, token_class);
            mix_u64(hash, count);
        }
    }
    census.report_hash = hash;
    return census;
}

std::string jc_mission_sweep_line(const MissionSweepRecord &record) {
    std::string line = record.id;
    line += " ";
    line += jc_mission_category_name(record.category);
    line += " ";
    line += jc_mission_sweep_verdict_name(record.verdict);
    line += " vm=";
    line += jc_mission_acceptance_status_name(record.status);
    line += " world=";
    if (!record.world.mapped) {
        line += "unmapped";
    } else if (record.world.fallback) {
        line += "fallback";
    } else {
        line += "resolved";
    }
    if (!record.world.scene.empty()) {
        line += "(" + record.world.scene + ")";
    }
    line += record.world.assembled ? " assembled=1" : " assembled=0";
    if (record.category == MissionCategory::activity) {
        line += " activity=" + record.activity.mechanic;
        line += record.activity.decoded ? " decoded=1" : " decoded=0";
        line += " managers=" + std::to_string(record.activity.managers);
        line += " complete_req=" + std::to_string(record.activity.complete_requests);
        line += " fail_req=" + std::to_string(record.activity.fail_requests);
    }
    line += " missing=" + std::to_string(record.missing_tokens.size());
    for (const auto &[token_class, count] : record.missing_by_class) {
        line += " " + token_class + "=" + std::to_string(count);
    }
    if (!record.reasons.empty()) {
        line += " reasons=";
        for (std::size_t index = 0; index < record.reasons.size(); ++index) {
            line += (index == 0 ? "" : ",") + record.reasons[index];
        }
    }
    return line;
}

} // namespace just_godot::test
