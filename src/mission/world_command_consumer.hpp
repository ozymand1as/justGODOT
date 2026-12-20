#pragma once

#include "mission/mission_tokens.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// World command consumer — the deterministic dispatch/effect seam over the
// mission VM's WorldCommand output (docs/implementation-plan.md sections 6.3
// and 9.3).
//
// Provenance (docs/implementation-plan.md section 1.3): NATIVE
// REIMPLEMENTATION seam. MissionRuntime (mission_runtime.hpp) is the producer
// side of the WorldCommand contract defined in mission_tokens.hpp; this seam
// is the consumption side. It classifies commands by kind into typed effect
// records, preserves consumption order, invokes optional realization sinks
// and retains anything it cannot classify. It makes no claim of
// original-engine parity: the effect records are a native interpretation of
// the command payload, documented per field below.
//
// Layering:
//
//  - JCWorldCommandConsumer (this file, pure C++, no Godot): consumes
//    WorldCommands one at a time (consume) or as a batch (consume_all),
//    records every command in exactly one typed list, and exposes counts(),
//    the effect lists and a canonical state_hash() for inspection and
//    deterministic replay checks. Engine-independent like the rest of
//    jc_mission, so CTest runs it without Godot or assets.
//  - The Godot realization (DEFERRED to a later increment): wiring the sinks
//    to JCActorBridge (spawn mesh resolution), audio playback, HUD updates
//    and the movie queue; mission-runtime-in-Godot integration; the
//    checkpoint save codec. This increment is the dispatch/effect layer and
//    the sink interface only.
//
// Determinism (plan 9.3): no wall clock, no randomness, no hidden globals,
// no scene-tree access. All state lives in vectors in consumption order; no
// hash-container iteration order feeds any output. state_hash() is a
// canonical FNV-1a hash over the whole consumer state in fixed field order
// (strings length-prefixed, never truncated): identical command sequences
// produce identical effect lists, identical sink-call sequences and identical
// hashes. Sink registration does not affect the hash — sinks are a
// realization seam, not part of the recorded state.
//
// Total: consume()/consume_all() never fail and never crash — there is no
// error path on valid or garbage input, so no JCResult is returned (same
// contract as MissionRuntime). A command whose kind is outside the known
// WorldCommandKind range is retained VERBATIM in unhandled() and counted;
// nothing is dropped silently (plan 6.3: unhandled tokens/commands retained
// in full). Every consumed command lands in exactly one list, so the sum of
// all list sizes always equals consumed.
//
// Sinks are optional: a command with no registered sink is still recorded in
// the effect lists. The matching sink is invoked after the record is appended
// and before the next command is consumed, so sink calls and list order are
// the same sequence. Sinks must not call back into the consumer: the
// consumer is single-threaded and not reentrant (one public call at a time),
// the same contract MissionRuntime documents.
// ---------------------------------------------------------------------------

// Which kind of spawn a spawn command names (plan 6.3: spawn agent/vehicle/
// object). Derived from the WorldCommandKind of the spawn command; the
// consumer never invents a spawn kind the command does not carry.
enum class JCSpawnKind : std::uint8_t {
    agent,
    vehicle,
    object,
};

// One consumed spawn command (spawn_agent / spawn_vehicle / spawn_object).
// `subject` is the `.ee` template reference verbatim (empty when the spawn
// point carries none); `source_object` is the producing MissionObject root
// index (WorldCommand::source_object, mission_tokens.hpp). `sequence` is the
// command's runtime-global emission sequence, kept on every record so each
// effect stays replayable and diagnosable (mission_tokens.hpp).
struct JCSpawnEffect {
    JCSpawnKind spawn_kind = JCSpawnKind::agent;
    std::string subject;
    std::uint64_t source_object = 0;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    // W5.3 additive payload: object-spawn transform translation when present.
    bool has_position = false;
    float position_x = 0.0f;
    float position_y = 0.0f;
    float position_z = 0.0f;
};

// Value equality on all fields; used by tests and deterministic replay checks
// (same pattern as MissionToken/WorldCommand in mission_tokens.hpp).
inline bool operator==(const JCSpawnEffect &lhs, const JCSpawnEffect &rhs) {
    return lhs.spawn_kind == rhs.spawn_kind && lhs.subject == rhs.subject &&
           lhs.source_object == rhs.source_object && lhs.tick == rhs.tick &&
           lhs.sequence == rhs.sequence && lhs.has_position == rhs.has_position &&
           lhs.position_x == rhs.position_x && lhs.position_y == rhs.position_y &&
           lhs.position_z == rhs.position_z;
}

// One consumed play_audio command: `subject` is the `.sob` sound-object name
// of the CDialog that emitted it (mission_tokens.hpp).
struct JCAudioEffect {
    std::string subject;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
};

inline bool operator==(const JCAudioEffect &lhs, const JCAudioEffect &rhs) {
    return lhs.subject == rhs.subject && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence;
}

// Music cue action. `switch_` is RESERVED: no WorldCommandKind maps to it
// today — the VM expresses a music switch as stop_music followed by
// start_music (mission_runtime.hpp) — and exists so the seam is ready when a
// direct switch kind lands. The current command set produces only start/stop.
enum class JCMusicAction : std::uint8_t {
    start,
    stop,
    switch_,
};

// One consumed start_music / stop_music command: `subject` is the Sfx asset
// name (mission_tokens.hpp).
struct JCMusicEffect {
    JCMusicAction action = JCMusicAction::start;
    std::string subject;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
};

inline bool operator==(const JCMusicEffect &lhs, const JCMusicEffect &rhs) {
    return lhs.action == rhs.action && lhs.subject == rhs.subject && lhs.tick == rhs.tick &&
           lhs.sequence == rhs.sequence;
}

// One consumed show_hud command: `subject` carries the HUD message or action
// icon identifier; `enabled` is the asserted visibility (W5.3: hide_hud and a
// hidden action icon carry false).
struct JCHudEffect {
    std::string subject;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    bool enabled = true;
};

inline bool operator==(const JCHudEffect &lhs, const JCHudEffect &rhs) {
    return lhs.subject == rhs.subject && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.enabled == rhs.enabled;
}

// One consumed teleport command (plan 6.3). W5.3: the CTeleport producer sets
// the decoded position; `has_position` is false only for commands from other
// or future producers.
struct JCTeleportEffect {
    std::string subject;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    bool has_position = false;
    float position_x = 0.0f;
    float position_y = 0.0f;
    float position_z = 0.0f;
};

inline bool operator==(const JCTeleportEffect &lhs, const JCTeleportEffect &rhs) {
    return lhs.subject == rhs.subject && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.has_position == rhs.has_position && lhs.position_x == rhs.position_x &&
           lhs.position_y == rhs.position_y && lhs.position_z == rhs.position_z;
}

// One consumed capture_checkpoint command: `subject` is the request token
// verbatim (W5.3: memorysave/delayedmemorysave); the tick is the captured
// moment (plan 6.3; the checkpoint save codec is deferred).
struct JCCheckpointEffect {
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    std::string subject;
};

inline bool operator==(const JCCheckpointEffect &lhs, const JCCheckpointEffect &rhs) {
    return lhs.tick == rhs.tick && lhs.sequence == rhs.sequence && lhs.subject == rhs.subject;
}

// One consumed queue_movie command: `subject` is the movie identifier;
// `enabled` true queues playback, false requests a stop (W5.3).
struct JCMovieEffect {
    std::string subject;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    bool enabled = true;
};

inline bool operator==(const JCMovieEffect &lhs, const JCMovieEffect &rhs) {
    return lhs.subject == rhs.subject && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.enabled == rhs.enabled;
}

// Which status the set_invulnerability / set_blindness command concerns.
enum class JCStatusEffectKind : std::uint8_t {
    invulnerability,
    blindness,
};

// One consumed set_invulnerability / set_blindness command. `enabled` is the
// state the command asserts (W5.3: the payload flag; invulnerable_rico ->
// true, vulnerable_rico -> false, ai_blind_all -> true, ai_unblind_all ->
// false).
struct JCStatusEffect {
    JCStatusEffectKind effect = JCStatusEffectKind::invulnerability;
    bool enabled = true;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
};

inline bool operator==(const JCStatusEffect &lhs, const JCStatusEffect &rhs) {
    return lhs.effect == rhs.effect && lhs.enabled == rhs.enabled && lhs.tick == rhs.tick &&
           lhs.sequence == rhs.sequence;
}

// One consumed enable_actor command: `subject` names the actor and `enabled`
// is the asserted state (W5.3: spawn destroy/killed -> false, actor
// visibility show -> true / hide -> false). W5.6 adds `source_object` (the
// producing MissionObject root index) so the runtime can resolve the actor by
// its spawn identity first, then by subject.
struct JCEnableActorEffect {
    std::string subject;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    bool enabled = true;
    std::uint64_t source_object = 0;
};

inline bool operator==(const JCEnableActorEffect &lhs, const JCEnableActorEffect &rhs) {
    return lhs.subject == rhs.subject && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.enabled == rhs.enabled && lhs.source_object == rhs.source_object;
}

// Optional realization callbacks, one per effect family — the seam the Godot
// layer will later wire to the actor bridge / audio / HUD / movie queue. An
// empty std::function means "not registered": the command is still recorded
// in the effect lists (sinks are optional). on_invulnerability also receives
// blindness effects — the record's `effect` field distinguishes them.
//
// Call contract: a sink is invoked after its record is appended and before
// the next command is consumed; sinks must not call back into the consumer
// (single-threaded, not reentrant). Sinks must not block or read a wall
// clock when determinism matters (the consumer itself never does).
struct JCWorldCommandSinks {
    std::function<void(const JCSpawnEffect &)> on_spawn;
    std::function<void(const JCAudioEffect &)> on_audio;
    std::function<void(const JCMusicEffect &)> on_music;
    std::function<void(const JCHudEffect &)> on_hud;
    std::function<void(const JCTeleportEffect &)> on_teleport;
    std::function<void(const JCCheckpointEffect &)> on_checkpoint;
    std::function<void(const JCMovieEffect &)> on_movie;
    std::function<void(const JCStatusEffect &)> on_invulnerability;
    std::function<void(const JCEnableActorEffect &)> on_enable_actor;
};

// Per-family consumption counts (list sizes plus the consumed total). The
// sum of all family counts plus unhandled always equals `consumed`: every
// consumed command lands in exactly one list.
struct JCWorldCommandCounts {
    std::size_t consumed = 0;
    std::size_t spawns = 0;
    std::size_t audio = 0;
    std::size_t music = 0;
    std::size_t hud = 0;
    std::size_t teleport = 0;
    std::size_t checkpoint = 0;
    std::size_t movie = 0;
    std::size_t status_effects = 0; // invulnerability + blindness
    std::size_t enable_actor = 0;
    std::size_t unhandled = 0;
};

inline bool operator==(const JCWorldCommandCounts &lhs, const JCWorldCommandCounts &rhs) {
    return lhs.consumed == rhs.consumed && lhs.spawns == rhs.spawns && lhs.audio == rhs.audio &&
           lhs.music == rhs.music && lhs.hud == rhs.hud && lhs.teleport == rhs.teleport &&
           lhs.checkpoint == rhs.checkpoint && lhs.movie == rhs.movie &&
           lhs.status_effects == rhs.status_effects && lhs.enable_actor == rhs.enable_actor &&
           lhs.unhandled == rhs.unhandled;
}

// The deterministic world command consumer (plan 6.3). Built once with its
// optional sinks; advanced by explicit consume()/consume_all() calls only.
// All public methods are total (they do not fail): classification has no
// error path — an unknown kind is retained verbatim, never rejected.
class JCWorldCommandConsumer {
public:
    // Builds a consumer with optional realization sinks (copied; empty
    // callbacks stay unregistered).
    explicit JCWorldCommandConsumer(JCWorldCommandSinks sinks = {});

    // Consumes one command: classifies it by kind into the matching typed
    // effect list (consumption order preserved within every list), invokes
    // the matching sink when registered, and — for a kind outside the known
    // WorldCommandKind range — retains the command verbatim in unhandled().
    // Total: never fails, never crashes, never drops.
    void consume(const WorldCommand &command);

    // Consumes `commands` in vector order, exactly as repeated consume()
    // calls would: same records, same sink-call sequence, same counts and
    // same state hash.
    void consume_all(const std::vector<WorldCommand> &commands);

    // --- inspection ---------------------------------------------------------

    // Per-family consumption counts (see JCWorldCommandCounts).
    JCWorldCommandCounts counts() const noexcept;

    const std::vector<JCSpawnEffect> &spawns() const noexcept { return spawns_; }
    const std::vector<JCAudioEffect> &audio() const noexcept { return audio_; }
    const std::vector<JCMusicEffect> &music() const noexcept { return music_; }
    const std::vector<JCHudEffect> &hud() const noexcept { return hud_; }
    const std::vector<JCTeleportEffect> &teleport() const noexcept { return teleport_; }
    const std::vector<JCCheckpointEffect> &checkpoints() const noexcept { return checkpoints_; }
    const std::vector<JCMovieEffect> &movies() const noexcept { return movies_; }
    const std::vector<JCStatusEffect> &status_effects() const noexcept { return status_; }
    const std::vector<JCEnableActorEffect> &enable_actor() const noexcept { return enable_actor_; }

    // Commands whose kind is outside the known WorldCommandKind range, in
    // consumption order, retained verbatim and complete (plan 6.3: never
    // truncated, never dropped silently).
    const std::vector<WorldCommand> &unhandled() const noexcept { return unhandled_; }

    // Canonical 64-bit FNV-1a hash over the whole consumer state in fixed
    // field order: consumed count, every effect list (size then all record
    // fields), unhandled list. Strings are hashed whole (length-prefixed,
    // never truncated). Two identical command sequences produce identical
    // hashes; no hash-container iteration order feeds it. Sink registration
    // does not affect the hash.
    std::uint64_t state_hash() const noexcept;

private:
    // FNV-1a section writer for state_hash (section index into the stable
    // section-name table in world_command_consumer.cpp).
    void hash_section_into(std::size_t section, std::uint64_t &hash) const;

    JCWorldCommandSinks sinks_;
    std::size_t consumed_ = 0;

    std::vector<JCSpawnEffect> spawns_;
    std::vector<JCAudioEffect> audio_;
    std::vector<JCMusicEffect> music_;
    std::vector<JCHudEffect> hud_;
    std::vector<JCTeleportEffect> teleport_;
    std::vector<JCCheckpointEffect> checkpoints_;
    std::vector<JCMovieEffect> movies_;
    std::vector<JCStatusEffect> status_;
    std::vector<JCEnableActorEffect> enable_actor_;
    std::vector<WorldCommand> unhandled_;
};

} // namespace just_godot
