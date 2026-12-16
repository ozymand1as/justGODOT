#pragma once

#include <cstdint>
#include <string>

namespace just_godot {

// Typed mission events and world commands (docs/implementation-plan.md 6.3;
// docs/decoding-reference.md 8.3).
//
// Provenance: native reimplementation seam. These shapes follow the plan's
// Mission VM design; they are not a copy of the original engine's memory
// layout. Both types are plain value types: no Godot types, no engine state,
// no hidden globals, deterministic field order, stable identifiers.

// One typed mission event (plan 6.3): the only event input MissionRuntime
// consumes.
//
// `text` is the token string verbatim as authored/decoded. Matching is exact
// and case-sensitive (no case folding is invented, mirroring the reader's
// objective-key rule). `origin` names the emitting object — its decoded
// display name, empty for external callers and for producers without a
// display. `sequence` is the emission order: runtime-synthesized tokens get
// a strictly increasing runtime-internal counter; external callers may keep
// their own counter for diagnostics. `tick` is the fixed-clock tick at
// emission (plan 6.1: 120 Hz integer clock).
struct MissionToken {
    std::string text;
    std::string origin;
    std::uint64_t sequence = 0;
    std::uint64_t tick = 0;
};

// Value equality on all fields; used by tests and deterministic replay checks.
inline bool operator==(const MissionToken &lhs, const MissionToken &rhs) {
    return lhs.text == rhs.text && lhs.origin == rhs.origin && lhs.sequence == rhs.sequence &&
           lhs.tick == rhs.tick;
}

// Side-effect kinds (plan 6.3). This enum is the extensible command set. The
// current VM emits only spawn_agent, spawn_vehicle, play_audio, start_music
// and stop_music; spawn_object, enable_actor, show_hud, set_invulnerability,
// set_blindness, teleport, queue_movie and capture_checkpoint are defined per
// plan 6.3 but not yet emitted, because their producers are deferred: object
// spawn points carry no decoded fields yet (docs section 2.8), and the
// HUD/teleport/movie/checkpoint token categories are not implemented in this
// seam (docs section 8.3). Adding a kind is the extension point; the runtime
// never invents one silently.
enum class WorldCommandKind : std::uint8_t {
    spawn_agent,
    spawn_vehicle,
    spawn_object,
    enable_actor,
    play_audio,
    show_hud,
    set_invulnerability,
    set_blindness,
    teleport,
    queue_movie,
    capture_checkpoint,
    start_music,
    stop_music,
};

// Returns the stable lowercase name of a command kind ("spawn_agent", ...);
// valid for every enumerator. Deterministic and allocation-free.
inline const char *jc_world_command_kind_name(WorldCommandKind kind) noexcept {
    switch (kind) {
    case WorldCommandKind::spawn_agent:
        return "spawn_agent";
    case WorldCommandKind::spawn_vehicle:
        return "spawn_vehicle";
    case WorldCommandKind::spawn_object:
        return "spawn_object";
    case WorldCommandKind::enable_actor:
        return "enable_actor";
    case WorldCommandKind::play_audio:
        return "play_audio";
    case WorldCommandKind::show_hud:
        return "show_hud";
    case WorldCommandKind::set_invulnerability:
        return "set_invulnerability";
    case WorldCommandKind::set_blindness:
        return "set_blindness";
    case WorldCommandKind::teleport:
        return "teleport";
    case WorldCommandKind::queue_movie:
        return "queue_movie";
    case WorldCommandKind::capture_checkpoint:
        return "capture_checkpoint";
    case WorldCommandKind::start_music:
        return "start_music";
    case WorldCommandKind::stop_music:
        return "stop_music";
    }
    return "unknown";
}

// One typed side effect (plan 6.3): the only output MissionRuntime produces.
// Commands are emitted in a stable order and carry a strictly increasing
// runtime-global `sequence` so consumers can replay or diagnose them.
//
// Payload fields are interpreted per kind:
//  - spawn_agent / spawn_vehicle: `subject` is the `.ee` template reference
//    verbatim (empty when the spawn point carries none); `source_object` is
//    the producing MissionObject root index.
//  - play_audio: `subject` is the `.sob` sound-object name of a CDialog.
//  - start_music / stop_music: `subject` is the Sfx asset name.
//  - kinds not yet emitted (see WorldCommandKind): payload is undefined
//    until their producers land; do not read it.
struct WorldCommand {
    WorldCommandKind kind = WorldCommandKind::spawn_agent;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    std::string subject;
    std::uint64_t source_object = 0; // MissionObject::root_index of the producer
};

// Value equality on all fields; the runtime never emits two commands with the
// same sequence within one run.
inline bool operator==(const WorldCommand &lhs, const WorldCommand &rhs) {
    return lhs.kind == rhs.kind && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.subject == rhs.subject && lhs.source_object == rhs.source_object;
}

} // namespace just_godot
