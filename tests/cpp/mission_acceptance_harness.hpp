#pragma once

#include "mission/mission_flow.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot::test {

// Per-mission acceptance harness (docs/playability-plan.md W12.2).
//
// What it is: one deterministic, data-driven route per mission. For a decoded
// MissionDefinition it loads the level (start_level), walks the authored token
// stream in root order (the W5.3 corpus surface walk: every decoded token list
// the mission reader exposes, fixed field order), then plays a scripted player
// route - sample_triggers at authored positions (objective markers, CTrigger
// volume centres, CDistanceTrigger range edges) with fixed settle ticks after
// each - and finally settles the mission clock to a fixed total, ending any
// playing FMV so a movie-gated outro can complete. It records the objective
// rows reached, the completion definition applied, the unhandled-token census
// by system and class, the exact retained token list, and canonical hashes of
// the fed token stream, the emitted command stream and the final VM state.
//
// Completion definition (documented, not guessed): MissionFlow's rule - the
// mission completes when every ADDED objective is satisfied and no FMV is
// playing (the jcause refresh_current all-complete rule; an objective-less
// mission never auto-completes). A mission that does not complete is reported
// with its stop: `outro` (completion requested, FMV still playing), `playing`
// (objectives still active / none added), `failed` (a shipped gameover token
// reached the VM). Nothing is completed by name matching or by faking a
// mission.complete event: only VM state drives the outcome.
//
// Determinism (plan 9.3): no wall clock, no randomness, no hidden globals.
// Two runs over the same definition and options produce field-identical
// evidence (operator==), including the command-stream hash.

// Outcome of one acceptance route.
enum class MissionAcceptanceStatus : std::uint8_t {
    complete = 0, // completion definition met
    outro = 1,    // completion requested, FMV still playing (stop)
    playing = 2,  // objectives still active or none added (stop)
    failed = 3,   // shipped gameover token (stop)
};

// Stable lowercase name ("complete", "outro", "playing", "failed").
const char *jc_mission_acceptance_status_name(MissionAcceptanceStatus status) noexcept;

// Route knobs. Defaults are the documented route; changing them changes the
// evidence, so the census pins the defaults.
struct MissionAcceptanceOptions {
    // Mission clock ticks settled at the end of the route (the W5.3 corpus
    // walk uses 600). The geometry phase may already have advanced past it.
    std::uint64_t settle_ticks = 600;
    // Fixed ticks advanced after each scripted player position.
    std::uint64_t sample_ticks = 30;
    // Sample the authored geometry (objective markers, trigger volumes,
    // distance-trigger range edges).
    bool scripted_positions = true;
    // End a playing FMV when completion was requested (outro -> complete).
    bool finish_outro_movies = true;
    // Bound on FMV ends per mission (a guard, not a semantic limit).
    std::size_t max_outro_movies = 16;
};

// One objective row reached by the route (VM order: add order).
struct MissionAcceptanceObjective {
    std::size_t object_index = 0;
    std::string key;
    MissionObjectiveStatus status = MissionObjectiveStatus::active;

    friend bool operator==(const MissionAcceptanceObjective &lhs,
                           const MissionAcceptanceObjective &rhs) = default;
};

// The deterministic evidence of one route.
struct MissionAcceptanceRun {
    std::string id;
    MissionAcceptanceStatus status = MissionAcceptanceStatus::playing;
    // The completion definition applied and why the route stopped.
    std::string completion;

    std::vector<MissionAcceptanceObjective> objectives;
    std::size_t objectives_satisfied = 0;

    std::size_t walk_tokens = 0; // authored tokens fed through process()
    std::size_t positions_sampled = 0;
    std::size_t movies_finished = 0;
    std::size_t commands = 0;
    std::uint64_t token_hash = 0;   // FNV-1a over the fed token stream
    std::uint64_t command_hash = 0; // FNV-1a over the emitted command stream
    std::uint64_t state_hash = 0;   // MissionRuntime::state_hash() at the end

    std::size_t unhandled = 0;
    std::map<std::string, std::size_t> unhandled_by_system;
    std::map<std::string, std::size_t> unhandled_by_class;
    std::map<std::string, std::size_t> unhandled_token_counts;
    std::vector<std::string> unhandled_tokens; // exact, retention order

    // Engine event classes the route addressed, by class, with the number of
    // authored tokens fed (handled disposition: routed, no VM state effect).
    std::map<std::string, std::size_t> routed_engine_events;

    friend bool operator==(const MissionAcceptanceRun &lhs,
                           const MissionAcceptanceRun &rhs) = default;
};

// Token class for reports: the global engine-event system when the token is a
// recognized engine event ("wanted", "object_event", ...), else
// "mission_local" when the token names the mission id (case-insensitive
// substring), else "unknown". A report label only; it never changes disposal.
std::string jc_mission_token_class(std::string_view mission_id, std::string_view token);

// Runs one acceptance route. Pure: reads the definition, owns all state.
MissionAcceptanceRun run_mission_acceptance(std::string_view id,
                                            const MissionDefinition &definition,
                                            const MissionAcceptanceOptions &options = {});

// Two-run evidence: `run` is the first run, `deterministic` is true when the
// second run is field-identical (operator==).
struct MissionAcceptanceEvidence {
    MissionAcceptanceRun run;
    bool deterministic = false;
};

MissionAcceptanceEvidence
run_mission_acceptance_twice(std::string_view id, const MissionDefinition &definition,
                             const MissionAcceptanceOptions &options = {});

// Aggregate census over runs in the caller's order (catalog order for the
// shipped census: order is part of the aggregate hash identity).
struct MissionAcceptanceCensus {
    std::size_t missions = 0;
    std::size_t complete = 0;
    std::size_t outro = 0;
    std::size_t playing = 0;
    std::size_t failed = 0;
    std::size_t no_objectives = 0;
    std::size_t objectives_added = 0;
    std::size_t objectives_satisfied = 0;
    std::size_t walk_tokens = 0;
    std::size_t commands = 0;
    std::size_t unhandled = 0;
    std::map<std::string, std::size_t> unhandled_by_class;
    std::map<std::string, std::size_t> routed_engine_events;
    // "ID: completion stop" for every mission that did not complete, in input
    // order (never a silent skip).
    std::vector<std::string> stops;
    // FNV-1a over each run's id, status, hashes and headline counts, in input
    // order: the deterministic aggregate evidence.
    std::uint64_t aggregate_hash = 0;
};

MissionAcceptanceCensus jc_mission_acceptance_census(std::span<const MissionAcceptanceRun> runs);

} // namespace just_godot::test
