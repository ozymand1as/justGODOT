#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace just_godot {

// Typed mission events and world commands (docs/implementation-plan.md 6.3;
// docs/decoding-reference.md 8.3).
//
// Provenance: native reimplementation seam. These shapes follow the plan's
// Mission VM design; they are not a copy of the original engine's memory
// layout. Both types are plain value types: no Godot types, no engine state,
// no hidden globals, deterministic field order, stable identifiers.

// ASCII case-insensitive token equality (the reference contains_token rule).
// Allocation-free: bytes 'A'..'Z' fold to 'a'..'z', every other byte compares
// verbatim, and unequal lengths are never equal. Provenance: decoded reference
// rule (docs/known-gaps-plan.md B1; jcause remaster/gameplay/mission.cpp
// MissionRuntime::contains_token uses std::tolower per byte; restricting the
// fold to ASCII keeps it locale-independent and deterministic).
[[nodiscard]] inline bool jc_token_equals_ascii_ci(std::string_view lhs,
                                                   std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t index = 0; index < lhs.size(); ++index) {
        auto fold = [](char character) noexcept -> unsigned char {
            const unsigned char byte = static_cast<unsigned char>(character);
            return byte >= 'A' && byte <= 'Z' ? static_cast<unsigned char>(byte - 'A' + 'a') : byte;
        };
        if (fold(lhs[index]) != fold(rhs[index])) {
            return false;
        }
    }
    return true;
}

// ASCII-folded copy of a token (`'A'..'Z'` -> `'a'..'z'`, other bytes kept).
// Used as the canonical lookup key for the VM's decoded token lists so every
// case variant reaches the same handlers.
[[nodiscard]] inline std::string jc_token_fold_ascii_ci(std::string_view text) {
    std::string folded(text);
    for (char &character : folded) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return folded;
}

// One typed mission event (plan 6.3): the only event input MissionRuntime
// consumes.
//
// `text` is the token string verbatim as authored/decoded. Matching is ASCII
// case-insensitive, mirroring the reference MissionRuntime::contains_token
// rule (jcause remaster/gameplay/mission.cpp:3515): bytes 'A'..'Z' fold to
// 'a'..'z', every other byte compares verbatim. Locale-independent and
// deterministic. The one deliberate exception is the native global state
// table (see mission_runtime.cpp): its rows, notably the MemorySave spelling,
// match exact case. `origin` names the emitting object — its decoded
// display name, empty for external callers and for producers without a
// display. `sequence` is the emission order: runtime-synthesized tokens get
// a strictly increasing runtime-internal counter; external callers may keep
// their own counter for diagnostics. `tick` is the fixed-clock tick at
// emission (plan 6.1: 120 Hz integer clock).
//
// W5.3: the VM now matches every decoded token list the mission reader
// exposes (handled_) instead of only the original core systems; a token no
// list matches is still the retention path (MissionUnhandledReport).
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
// VM emits every kind below: spawn_agent/spawn_vehicle/spawn_object from
// decoded spawn points, play_audio from CDialog start, start_music/
// stop_music from CMusicObject, teleport from CTeleport, queue_movie from
// CGuiFMVObject, capture_checkpoint from decoded checkpoint request tokens,
// show_hud / set_invulnerability / set_blindness from the decoded global
// state tokens (show_hud/hide_hud, invulnerable_rico/vulnerable_rico,
// ai_blind_all/ai_unblind_all) and enable_actor from actor show/hide and
// spawn destroy/killed lifecycle tokens. Adding a kind is the extension
// point; the runtime never invents one silently.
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

// Sentinel `WorldCommand::source_object` for commands produced by a globally
// authored token with no owning MissionObject (the W5.3 global state table:
// show_hud/hide_hud, invulnerable_rico/vulnerable_rico, ai_blind_all/
// ai_unblind_all, memorysave). Every other producer sets the root index.
inline constexpr std::uint64_t kJcNoSourceObject = ~std::uint64_t{0};

// One typed side effect (plan 6.3): the only output MissionRuntime produces.
// Commands are emitted in a stable order and carry a strictly increasing
// runtime-global `sequence` so consumers can replay or diagnose them.
//
// Payload fields are interpreted per kind:
//  - spawn_agent / spawn_vehicle: `subject` is the `.ee` template reference
//    verbatim (empty when the spawn point carries none); `source_object` is
//    the producing MissionObject root index.
//  - spawn_object: as above (CObjectSpawnPoint shares the spawn field ids) and
//    `has_position`/`position_*` carry the spawn transform translation when
//    the object ships one.
//  - play_audio: `subject` is the `.sob` sound-object name of a CDialog.
//  - start_music / stop_music: `subject` is the Sfx asset name.
//  - teleport: `subject` is the matching CTeleport event token; `has_position`
//    is true and `position_*` is the decoded CTeleport Matrix4x3 translation
//    (docs N10.5). A CTeleport without a transform never emits.
//  - queue_movie: `subject` is the movie identifier (the matched play/stop
//    command token); `enabled` true queues playback, false requests a stop
//    (stop/skip token while playing).
//  - capture_checkpoint: `subject` is the request token verbatim (memorysave
//    family); the tick is the request moment.
//  - show_hud / set_invulnerability / set_blindness / enable_actor:
//    `subject` names the matched token or actor; `enabled` is the asserted
//    on/off state (hide_hud -> false, vulnerable_rico -> false,
//    ai_unblind_all -> false).
//  - default-constructed payload fields are the neutral values (no position,
//    enabled true); value equality covers all of them.
struct WorldCommand {
    WorldCommandKind kind = WorldCommandKind::spawn_agent;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    std::string subject;
    std::uint64_t source_object = 0; // MissionObject::root_index of the producer

    // Additive structured payload (W5.3). Interpreted per kind (see above);
    // neutral defaults keep every pre-W5.3 command byte-identical in meaning.
    bool has_position = false;
    float position_x = 0.0f;
    float position_y = 0.0f;
    float position_z = 0.0f;
    bool enabled = true;
};

// Value equality on all fields; the runtime never emits two commands with the
// same sequence within one run.
inline bool operator==(const WorldCommand &lhs, const WorldCommand &rhs) {
    return lhs.kind == rhs.kind && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.subject == rhs.subject && lhs.source_object == rhs.source_object &&
           lhs.has_position == rhs.has_position && lhs.position_x == rhs.position_x &&
           lhs.position_y == rhs.position_y && lhs.position_z == rhs.position_z &&
           lhs.enabled == rhs.enabled;
}

} // namespace just_godot
