#pragma once

#include "mission/mission_catalog.hpp"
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
// playing FMV so a movie-gated outro can complete. The walk is a static feed,
// not an event source: by default it does not feed terminal failure tokens
// (`gameover`) that a mission's own state machine would only produce on
// request (MissionAcceptanceOptions::feed_terminal_tokens keeps the legacy
// exhaustive feed). It records the objective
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
    // Feed terminal failure tokens during the authored walk. The walk is a
    // static producer-list feed, not an event: a shipped `gameover` token in a
    // list is not a request from the mission's own state machine. The default
    // mode skips it (and the post-route unhandled scan); set true to reproduce
    // the legacy exhaustive-walk evidence (every authored token fed).
    bool feed_terminal_tokens = false;
};

// One canonical stage capture: a fixed boundary of the acceptance route with
// the running hashes at that point (the headless equivalent of the reference's
// per-stage captures). The route captures, in order: "start" (after
// start_level), "walk" (after the authored token walk), "positions" (after the
// scripted player positions), "settle" (after the mission clock settles),
// "outro" (after movie-gated outro ends) and "final" (after the outcome scan).
// Two runs are byte-identical when every stage's hashes are.
struct MissionAcceptanceStage {
    std::string name;
    std::uint64_t tick = 0;         // mission clock at the boundary
    std::uint64_t token_hash = 0;   // running fed-token stream hash
    std::uint64_t command_hash = 0; // running emitted-command stream hash
    std::uint64_t state_hash = 0;   // MissionRuntime::state_hash() at the boundary
    std::size_t commands = 0;       // emitted commands so far

    friend bool operator==(const MissionAcceptanceStage &lhs,
                           const MissionAcceptanceStage &rhs) = default;
};

// Deterministic one-line stage capture for test output:
// "<name> tick=<n> token=<hex> command=<hex> state=<hex> commands=<n>".
std::string jc_mission_acceptance_stage_line(const MissionAcceptanceStage &stage);

// FNV-1a over every stage (name, tick, hashes, command count) in order: the
// stage-sequence identity. Equal for two identical runs.
std::uint64_t
jc_mission_acceptance_stage_sequence_hash(std::span<const MissionAcceptanceStage> stages);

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
    // Terminal failure tokens (gameover) skipped by the default walk mode.
    // They are still authored data; the count is evidence, not a hidden drop.
    std::size_t terminal_tokens_skipped = 0;
    std::size_t positions_sampled = 0;
    std::size_t movies_finished = 0;
    std::size_t commands = 0;
    std::uint64_t token_hash = 0;   // FNV-1a over the fed token stream
    std::uint64_t command_hash = 0; // FNV-1a over the emitted command stream
    std::uint64_t state_hash = 0;   // MissionRuntime::state_hash() at the end
    // Per-stage canonical captures (fixed route boundaries, in order) and
    // their sequence identity. stages.back() holds the final hashes.
    std::vector<MissionAcceptanceStage> stages;
    std::uint64_t stage_sequence_hash = 0;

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
    // Every retained token with its total count, token text ascending. Report
    // data only: it is not mixed into aggregate_hash (the hash identity stays
    // the W12.2 formula).
    std::map<std::string, std::size_t> unhandled_token_counts;
    // "ID: completion stop" for every mission that did not complete, in input
    // order (never a silent skip).
    std::vector<std::string> stops;
    // FNV-1a over each run's id, status, hashes and headline counts, in input
    // order: the deterministic aggregate evidence.
    std::uint64_t aggregate_hash = 0;
};

MissionAcceptanceCensus jc_mission_acceptance_census(std::span<const MissionAcceptanceRun> runs);

// --- W12.4 playability sweep -------------------------------------------------
//
// Honest definition, documented and not guessed, decided per catalog category
// (the full rule is on jc_mission_sweep_record below): a mission or activity
// entry is PLAYABLE when its VM reaches the completion definition under the
// scripted acceptance route (MissionAcceptanceStatus::complete) AND its world
// assembles headlessly. The world half is what a pure C++ check can decide:
// the W1.2 mapping produced a scene report, the mapped scene payload is
// present in the archive inventory and parses with at least one top-level
// record. RENDERING stays frontend: the Godot scene loads the assembled world;
// this report never claims a picture.
//
// Area, briefing and global entries are not missions (`not_applicable`), and
// an objective-less activity is blocked on its own world/session mechanic, not
// on the mission VM - never on a faked objective.
//
// The labelled W1.2 fallback is reported (`fallback`) but does not by itself
// make a mission unplayable: the fallback scene is a real, loadable world and
// the plan names it the normal outcome for an unresolved mapping. It is
// counted separately so a fallback is never hidden. A mission that does not
// complete, or whose world does not assemble, is BLOCKED and every reason is
// listed with the exact missing token/class - never silently skipped.

// The world half of one sweep record, filled by the caller (corpus test) from
// the W1.2 mapping report and a headless payload check.
struct MissionSweepWorld {
    bool mapped = false;    // the W1.2 mapping produced a report
    bool resolved = false;  // cover rule resolved a scene
    bool fallback = false;  // labelled deterministic fallback taken
    bool attached = false;  // W1.4b mission-scoped attach plan present
    std::string scene;      // resolved `.blo` base or the fallback scene
    bool assembled = false; // scene payload found and headless-parseable
    std::size_t top_level_records = 0;
    std::string detail; // exact reason when not assembled ("" when assembled)

    friend bool operator==(const MissionSweepWorld &lhs, const MissionSweepWorld &rhs) = default;
};

// One mission's sweep evidence: the acceptance run joined with its world.
enum class MissionSweepVerdict : std::uint8_t {
    playable = 0,          // applicable, VM complete and the world assembles
    blocked = 1,           // applicable, but a completion/assembly cause is listed
    not_applicable = 2,    // not a mission (area/briefing/global table)
    activity_complete = 3, // activity finished through its own decoded mechanic
};

// Stable lowercase name ("playable", "blocked", "not_applicable",
// "activity_complete").
const char *jc_mission_sweep_verdict_name(MissionSweepVerdict verdict) noexcept;

// Decoded activity-completion evidence (D3 follow-up, W14.20). An activity is
// a side mission/race, not an objective mission: the reference has no objective
// VM for a zero-objective activity either (jcause/remaster/gameplay/mission.cpp
// refresh_current: `all_complete = !states_.empty()`), so completion belongs to
// the activity's own world/session manager. This records which manager classes
// the mission ships, whether any of their completion rules is decoded in the
// reference, and how many complete/fail requests its decoded token lists
// author. `mechanic` is a comma-joined class list in fixed table order
// ("none" when no manager object ships).
struct MissionActivityEvidence {
    std::string mechanic = "none";
    bool decoded = false;
    std::size_t managers = 0;
    std::size_t complete_requests = 0;
    std::size_t fail_requests = 0;

    friend bool operator==(const MissionActivityEvidence &lhs,
                           const MissionActivityEvidence &rhs) = default;
};

// Scans one parsed mission for activity-completion evidence. Pure and
// deterministic: the typed object list keeps authored order, the manager table
// is fixed, and token lists keep authored order. A mission with no activity
// manager object yields mechanic "none", decoded false, zero counts.
MissionActivityEvidence jc_mission_activity_evidence(const MissionDefinition &definition);

struct MissionSweepRecord {
    std::string id;
    // Catalog category (mission_catalog.hpp): decides whether the mission
    // completion definition applies at all (see below).
    MissionCategory category = MissionCategory::global;
    MissionAcceptanceStatus status = MissionAcceptanceStatus::playing;
    std::string stop; // the acceptance completion string
    bool vm_complete = false;
    MissionSweepWorld world;
    MissionSweepVerdict verdict = MissionSweepVerdict::not_applicable;
    // Activity entries only (neutral otherwise): the owning manager class
    // list, whether its completion rule is decoded, and the authored
    // complete/fail request counts. Reported even when blocked.
    MissionActivityEvidence activity;
    // Every blocked reason, in fixed order (empty for a playable mission):
    // activity_mechanic / vm_failed / vm_outro / vm_no_objectives /
    // vm_objectives_active / vm_missing_tokens / world_unmapped /
    // world_not_assembled. `not_a_mission` names the not-applicable verdict.
    std::vector<std::string> reasons;
    // Exact retained tokens (retention order, never collapsed) and their
    // report classes (jc_mission_token_class).
    std::vector<std::string> missing_tokens;
    std::map<std::string, std::size_t> missing_by_class;

    friend bool operator==(const MissionSweepRecord &lhs, const MissionSweepRecord &rhs) = default;
};

// Joins one acceptance run with its world and catalog category. Pure.
//
// Per-category completion definition (documented, never faked):
//  - mission (story chapter): the MissionFlow completion definition applies -
//    every ADDED objective satisfied and no FMV playing.
//  - activity: the same definition when the mission has objectives (the
//    reference's "has objectives" set); with none, the reference has no
//    objective VM either and completion belongs to the activity's own
//    world/session mechanic (safehouse capture, race finish, item pickup,
//    checkpoint, airstrike/dropoff manager). `activity_complete` is reported
//    only when the evidence's owning mechanic is decoded AND its authored
//    complete requests are present with no fail request; no shipped activity
//    manager is decoded in the reference, so every shipped one stays blocked
//    with `activity_mechanic` - never a faked objective.
//  - area/briefing/global: not missions (location logic, briefing screens,
//    global tables). The reference counts them as not playable (objectives=0
//    for all 57), so they are `not_applicable`, never blocked. Their VM
//    outcome and exact missing tokens are still reported.
MissionSweepRecord jc_mission_sweep_record(const MissionAcceptanceRun &run,
                                           const MissionSweepWorld &world, MissionCategory category,
                                           const MissionActivityEvidence &activity = {});

// Aggregate over records in the caller's order (catalog order for the shipped
// sweep: order is part of the report hash identity).
struct MissionSweepCensus {
    std::size_t missions = 0;
    std::size_t playable = 0;
    std::size_t blocked = 0;
    std::size_t not_applicable = 0;
    std::size_t activity_complete = 0;
    std::size_t vm_complete = 0;
    std::size_t world_mapped = 0;
    std::size_t world_resolved = 0;
    std::size_t fallback_worlds = 0;
    std::size_t renderable = 0; // assembled worlds
    // Per catalog category (jc_mission_category_name): entries and verdicts.
    std::map<std::string, std::size_t> entries_by_category;
    std::map<std::string, std::size_t> playable_by_category;
    std::map<std::string, std::size_t> blocked_by_category;
    std::map<std::string, std::size_t> not_applicable_by_category;
    std::map<std::string, std::size_t> activity_complete_by_category;
    // Activity entries per owning mechanic list (e.g. "dropoff_manager") and
    // whether the list is decoded; every shipped one is undecoded.
    std::map<std::string, std::size_t> activity_mechanic_counts;
    std::map<std::string, std::size_t> activity_mechanic_decoded_counts;
    // Missing token counts by report class over the blocked missions.
    std::map<std::string, std::size_t> blocked_by_class;
    // Blocked missions per reason (a mission counts once per reason it lists).
    std::map<std::string, std::size_t> blocked_by_reason;
    // Every missing token with its total count over the blocked missions.
    std::map<std::string, std::size_t> missing_token_counts;
    // FNV-1a over each record's id, category, status, world fields, verdict,
    // activity evidence and exact missing tokens/classes, in input order: the
    // deterministic report hash.
    std::uint64_t report_hash = 0;
};

MissionSweepCensus jc_mission_sweep_census(std::span<const MissionSweepRecord> records);

// Deterministic one-line summary of a record (the sweep report line): id,
// category, verdict, VM status, world scene/fallback/assembly, activity
// evidence and missing counts.
std::string jc_mission_sweep_line(const MissionSweepRecord &record);

} // namespace just_godot::test
