#pragma once

#include "mission/mission_checkpoint.hpp"
#include "mission/mission_csv.hpp"
#include "mission/mission_reader.hpp"
#include "mission/mission_runtime.hpp"
#include "mission/mission_tokens.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Mission flow: objectives -> HUD text/markers/counters -> outcome
// (docs/playability-plan.md W5.5).
//
// Provenance (plan 1.3 evidence vocabulary):
//  - DECODED inputs: the objective rows (key/marker/icon/status) come from the
//    mission `.bl` through MissionRuntime; the HUD text is the mission CSV
//    English column (decoding-reference 8.1); counters are
//    `CGuiCounterObject` rows (8.2.1); the outro movie is a `CGuiFMVObject`
//    play command (8.2/8.3). The A1M1 graph proves the complete path: the
//    safehouse `mission_complete` trigger starts `A1M1_fmvoutro_play`, the
//    movie's end list carries `A1M1_mission_complete`, and that token
//    force-completes objectives 3 and 4 (jcause mission graph dump).
//  - NATIVE interpretations (labelled, never promoted to decoded):
//    * Outcome rules: the mission completes when every added objective is
//      satisfied (the jcause `refresh_current` all-complete rule) AND no
//      movie is playing; a movie playing at that moment keeps the outcome at
//      `outro` until it ends. `request_complete()` is the explicit input for
//      callers that own a decoded completion event.
//    * Failure: the shipped `.bl` has no objective fail list. `gameover` is
//      an engine-produced token (A1M1 consumes it in dialogs/timers/relay
//      extra-disable, and ships `MUSIC_MISSION_FAILED_01`), so the flow treats
//      an observed `gameover` token and an explicit fail() call as failure.
//      Player death (W6) and mission-fail UI (W11) call fail().
//    * `outro` is the movie row that was playing when completion was
//      requested (or the last one queued before it); the flag is diagnostic.
//
// Guarantees: deterministic (no wall clock, no randomness, no hidden
// globals, fixed row order), pure C++ (no Godot, no engine state). The HUD is
// derived from the VM; the flow owns only the outcome/movie bookkeeping and
// the checkpoint serialization.
// ---------------------------------------------------------------------------

// Mission outcome state (Playing -> Complete | Failed). `outro` is the
// waiting state: completion was requested while a movie was still playing.
enum class MissionOutcome : std::uint8_t {
    playing = 0,
    outro = 1,
    complete = 2,
    failed = 3,
};

// Stable lowercase name ("playing", "outro", "complete", "failed"); any
// out-of-range value returns "unknown". Allocation-free.
const char *jc_mission_outcome_name(MissionOutcome outcome) noexcept;

// Stable lowercase name ("active", "completed", "force_completed"); any
// out-of-range value returns "unknown". Allocation-free.
const char *jc_mission_objective_status_name(MissionObjectiveStatus status) noexcept;

// One objective HUD row (derived from a MissionRuntime objective row).
struct MissionObjectiveHud {
    std::size_t objective_row = 0; // index into MissionRuntime::objectives()
    std::size_t object_index = 0;  // MissionObject root index
    std::string key;               // CObjective key, "" when authored without one
    std::string text;              // mission CSV English, "" when unresolved
    bool text_localized = false;   // true when the CSV resolved the key
    MissionObjectiveStatus status = MissionObjectiveStatus::active;
    bool current = false;    // the VM's current objective
    bool has_marker = false; // CObjective ships a marker Vector3
    MissionVec3 marker{};
    std::string icon; // common icon field, "" when absent
    std::uint64_t added_tick = 0;
    std::optional<std::uint64_t> completed_tick;

    friend bool operator==(const MissionObjectiveHud &lhs, const MissionObjectiveHud &rhs) {
        return lhs.objective_row == rhs.objective_row && lhs.object_index == rhs.object_index &&
               lhs.key == rhs.key && lhs.text == rhs.text &&
               lhs.text_localized == rhs.text_localized && lhs.status == rhs.status &&
               lhs.current == rhs.current && lhs.has_marker == rhs.has_marker &&
               lhs.marker.x == rhs.marker.x && lhs.marker.y == rhs.marker.y &&
               lhs.marker.z == rhs.marker.z && lhs.icon == rhs.icon &&
               lhs.added_tick == rhs.added_tick && lhs.completed_tick == rhs.completed_tick;
    }
};

// One map/marker datum: an added objective's world marker. `active` is false
// once the objective is satisfied (the map keeps the record for ordering).
struct MissionMarkerHud {
    std::string key;
    MissionVec3 position{};
    bool active = true;
    std::string icon;

    friend bool operator==(const MissionMarkerHud &lhs, const MissionMarkerHud &rhs) {
        return lhs.key == rhs.key && lhs.position.x == rhs.position.x &&
               lhs.position.y == rhs.position.y && lhs.position.z == rhs.position.z &&
               lhs.active == rhs.active && lhs.icon == rhs.icon;
    }
};

// One counter HUD row (CGuiCounterObject progress).
struct MissionCounterHud {
    std::size_t object_index = 0;
    std::string name; // decoded display name, "" when absent
    std::int64_t count = 0;
    std::optional<std::int32_t> target;
    bool completed = false;
    bool enabled = false;

    friend bool operator==(const MissionCounterHud &lhs, const MissionCounterHud &rhs) = default;
};

// The complete objective HUD read-out for one snapshot.
struct MissionHudState {
    bool mission_active = false;
    MissionOutcome outcome = MissionOutcome::playing;
    bool complete_requested = false;
    bool mission_complete = false;
    std::string failure_reason;
    std::string active_objective_key;
    std::string active_objective_text;
    std::size_t objectives_active = 0;
    std::size_t objectives_satisfied = 0;
    std::vector<MissionObjectiveHud> objectives;
    std::vector<MissionMarkerHud> markers;
    std::vector<MissionCounterHud> counters;
    std::size_t movies_queued = 0;
    std::size_t movies_finished = 0;
    std::optional<std::size_t> outro_movie;

    friend bool operator==(const MissionHudState &lhs, const MissionHudState &rhs) = default;
};

// Fixed capacity of the mission-flow checkpoint blob carried by one save
// record (save_system.hpp mission_flow kind): kJCMissionCheckpointBlobBytes
// (mission_checkpoint.hpp). The blob is self-describing (magic, version,
// payload size, FNV hash) and carries the flow bookkeeping plus the full
// MissionRuntimeSnapshot; a state larger than this is rejected at capture
// (checkpoint_blob returns empty) instead of truncated.

// The mission-flow state machine. Built once per mission over the decoded
// definition (referenced, not copied: it must outlive the flow), advanced by
// observe() after every VM call and by explicit observe_token/request/fail.
class MissionFlow {
public:
    explicit MissionFlow(const MissionDefinition &definition);

    // Reads the VM's current rows and advances the outcome. Idempotent:
    // calling it twice without VM changes changes nothing. Terminal
    // (complete/failed) outcomes are never left.
    void observe(const MissionRuntime &runtime);

    // Observes one token that was fed to the VM. Native reading (documented
    // above): `gameover` fails the mission. Every other token is ignored.
    void observe_token(const MissionToken &token);

    // Explicit completion request (decoded completion event owners call
    // this). The mission completes when no movie is playing.
    void request_complete();

    // Explicit failure (player death, fail UI, engine token). Terminal; the
    // reason is kept verbatim for the HUD/checkpoint.
    void fail(std::string reason);

    MissionOutcome outcome() const noexcept { return outcome_; }
    bool complete_requested() const noexcept { return complete_requested_; }
    bool mission_complete() const noexcept { return mission_complete_; }
    const std::string &failure_reason() const noexcept { return failure_reason_; }

    // True before any outcome/movie state changed (a fresh mission): the
    // session appends the flow hash to its tail only when this is false, so
    // pre-W5.5 hashes are preserved while nothing has happened.
    bool pristine() const noexcept;

    // Builds the HUD read-out: objective rows with CSV text and markers,
    // counters and the outcome fields. Pure; no state changes.
    MissionHudState hud(const MissionRuntime &runtime, const MissionCsvTable &text) const;

    // Canonical FNV-1a hash of the owned flow state (outcome, completion
    // flags, failure reason, movie lifecycle). Deterministic, fixed order.
    std::uint64_t state_hash() const noexcept;

    // Checkpoint: serializes the flow state and the FULL VM snapshot into one
    // versioned blob (empty vector when the state exceeds the fixed capacity).
    // restore_checkpoint_blob validates magic/version/size/hash, restores the
    // VM snapshot (MissionRuntime::restore_state, which validates first) and
    // only then the flow state; on any failure nothing changes and false is
    // returned.
    std::vector<std::uint8_t> checkpoint_blob(const MissionRuntime &runtime) const;
    bool restore_checkpoint_blob(std::span<const std::uint8_t> bytes, MissionRuntime &runtime);

private:
    // Per CGuiFMVObject row: observed playback lifecycle.
    struct MovieProgress {
        bool playing = false;
        std::uint64_t play_count = 0;
        std::uint64_t finished = 0;
    };

    const MissionDefinition *definition_ = nullptr; // borrowed, must outlive
    MissionOutcome outcome_ = MissionOutcome::playing;
    bool complete_requested_ = false;
    bool mission_complete_ = false;
    std::string failure_reason_;
    std::vector<MovieProgress> movies_; // parallel to the definition's movie rows
    std::size_t movies_queued_ = 0;
    std::size_t movies_finished_ = 0;
    std::optional<std::size_t> outro_movie_;
};

} // namespace just_godot
