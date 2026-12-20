#pragma once

#include "core/jc_error.hpp"
#include "mission/world_command_consumer.hpp"
#include "runtime/audio_director.hpp"
#include "runtime/entity_registry.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// World-command realizer — docs/next-steps.md step 2 (WORLD COMMAND CONSUMER
// -> REAL SIDE EFFECTS, the REMAINING sinks): the pure-C++ wiring seam that
// binds a JCWorldCommandConsumer's on_audio / on_music / on_hud / on_teleport /
// on_checkpoint / on_movie / on_invulnerability / on_enable_actor sinks to
// their realizers: JCAudioDirector for audio, transient runtime flags for HUD
// + status, and deterministic request/queue records for teleport, checkpoint,
// movie and enable_actor. The SPAWN sink is separate (spawn_sink.hpp,
// JCSpawnSink); wire both into one consumer with jc_compose_world_command_sinks.
//
// Provenance (docs/implementation-plan.md section 1.3): NATIVE
// REIMPLEMENTATION seam. The consumer side (jc_mission) and the AudioDirector
// (jc_runtime) are themselves native reimplementations; this layer adds no
// claim of original-engine parity. What it routes is labeled per field:
//  - audio routing resolves by BANK SLOT (decoding-reference section 9:
//    "Resolve by bank slot, not filename"); the name -> slot mapping table is
//    injected configuration (register_audio_mapping), labelled native until
//    the mission decoder provides authored slots. Fade/volume are NOT carried
//    by JCAudioPlayRequest and stay labelled native pass-through labels until
//    decoded; priority/loop ride on the request.
//  - the transient HUD/status flags and their restore semantics are native
//    readings of docs/next-steps.md step 2 ("transient runtime flags (not
//    saved; restore = visible/vulnerable/sighted)").
//  - teleport/checkpoint/movie/enable_actor records are native request
//    records: the seam records what the command carries and nothing more
//    (the teleport position payload is undefined until its producer lands —
//    mission_tokens.hpp — so a recorded teleport carries a position only when
//    an injected teleport point matches its subject).
//
// Layering:
//
//  - JCWorldCommandConsumer (jc_mission, world_command_consumer.hpp) records
//    every consumed command in exactly one typed effect list and invokes the
//    matching optional sink per effect, after the record is appended and
//    before the next command is consumed. Sinks for unhandled (unclassified)
//    kinds do not exist: those commands are retained verbatim in the
//    consumer's unhandled() list — this seam never touches, drops or
//    re-classifies them.
//  - JCWorldCommandRealizer (this file) wires the eight remaining sinks to
//    the JCAudioDirector it borrows, owns the transient flag state and the
//    request/queue records, and collects one report + one canonical hash.
//    It lives in src/runtime (jc_runtime) because it composes the consumer's
//    effect types (jc_mission) with the AudioDirector (jc_runtime): jc_runtime
//    already depends on jc_mission and jc_assets, so this placement adds no
//    dependency edge, while a jc_mission placement would make jc_mission
//    depend on jc_runtime — a cycle. Same placement rationale as JCSpawnSink
//    (spawn_sink.hpp). One file pair for all eight sinks: they share one
//    report, one call log and one state hash; per-family files would split
//    the determinism gate without isolating anything.
//  - The Godot realization (DEFERRED): the AudioStreamPlayer/bus layer over
//    the director's routing data, the HUD root over the transient flags, FMV
//    playback over the movie queue, the checkpoint save codec over the
//    checkpoint requests, and actor enabling over the enable_actor requests
//    are the deferred engine-side consumers of the records this seam exposes.
//
// Deferred (documented, not invented here):
//  - The checkpoint save/restore service (docs/next-steps.md step 11):
//    checkpoint requests are RECORDED at their command tick, never saved or
//    restored here.
//  - FMV playback (step 10): movie queue records only (tick + movie id).
//  - Actual audio playback and the Godot AudioStreamPlayer3D/AudioStreamPlayer
//    + bus layer: the director exposes the routing decision as data (bus id,
//    3D/2D, attenuation); this seam never opens a device or a mixer.
//  - The on/off variants of the HUD/status commands: the WorldCommandKind set
//    is unchanged (mission_tokens.hpp); W5.3 expresses hide_hud /
//    vulnerable_rico / ai_unblind_all as the same kind with `enabled=false`.
//    The transient flags expose set_hud_visible() and
//    restore_transient_flags() too; the status mapping interprets enabled=false
//    (the off variants) without a new kind.
//  - enable_actor realization: requests are recorded and exposed; W5.6 wires
//    them to the EntityRegistry at the session boundary (JCGameSession applies
//    each request to a registry slot and spawn destroy/killed requests disable
//    it). The realizer itself stays registry-free: it records the request
//    verbatim (subject, tick, sequence, enabled, source object). Nothing is
//    dropped: the consumer keeps the effect in its own list regardless.
//  - Completion-token matching against authored mission tokens: jc_audio_completion_token
//    (audio_director.hpp) fixes the token shape and MissionRuntime::process consumes it
//    (tested upstream in tests/cpp/test_audio_director.cpp); this seam's
//    audio_mission_input_tokens() is the filter+conversion the game loop feeds.
//    Note: a slot-resolved sound's completion token carries the descriptor's
//    deterministic name ("sab:<slot>:<sample>" for JCBankSoundProvider); a
//    mission authored to feed completions back names its dialog finish tokens
//    accordingly (a synthetic provider may inject any name — tests do).
//
// Determinism (plan 9.3): no wall clock, no randomness, no hidden globals, no
// scene-tree access. Every record lives in vectors in consumption/invocation
// order; no hash-container iteration order feeds any output. report.state_hash()
// is a canonical FNV-1a hash in fixed field order; state_hash() extends it
// with the transient flags. Identical command sequences against identical
// configuration produce identical reports and identical hashes. The seam never
// touches the director's clock (the game loop owns clock advance); voice
// start ticks are the director's, effect ticks are recorded verbatim.
//
// Total and single-threaded: every sink callback is total — unmapped sounds,
// provider failures, stops without active music and unknown subjects are
// collected as labelled entries, never dropped and never crashing. The
// register_* configuration setters are the only fallible API (structured
// JCError). The callbacks run inside consumer.consume(): sinks must not call
// back into the consumer (the consumer's documented sink contract). Borrowed
// collaborators (the director) and the mapping/teleport tables' contents must
// outlive the realizer and every consumer wired to sinks().
// ---------------------------------------------------------------------------

// Which consumer sink fired; the call log's stable label. `status` covers the
// consumer's on_invulnerability sink, which also carries blindness effects
// (the record's effect field distinguishes the two).
enum class JCWorldCommandSinkId : std::uint8_t {
    audio,
    music,
    hud,
    teleport,
    checkpoint,
    movie,
    status,
    enable_actor,
};

// Returns the stable lowercase name of a sink id ("audio", "music", "hud",
// "teleport", "checkpoint", "movie", "status", "enable_actor"); any
// out-of-range value returns "unknown". Deterministic and allocation-free.
const char *jc_world_command_sink_name(JCWorldCommandSinkId sink) noexcept;

// One sink invocation: the sink that fired plus the consuming command's
// emission identity. The call log holds one entry per sink invocation, in
// invocation order — the sink-call sequence mirrors the command sequence.
struct JCWorldCommandSinkCall {
    JCWorldCommandSinkId sink = JCWorldCommandSinkId::audio;
    std::uint64_t effect_sequence = 0; // the VM emission sequence of the effect
    std::uint64_t tick = 0;            // the command's fixed-clock tick
};

// Value equality on all fields; used by tests and deterministic replay checks.
inline bool operator==(const JCWorldCommandSinkCall &lhs, const JCWorldCommandSinkCall &rhs) {
    return lhs.sink == rhs.sink && lhs.effect_sequence == rhs.effect_sequence &&
           lhs.tick == rhs.tick;
}

// --- audio routing -----------------------------------------------------------

// One audio mapping table entry: how a play_audio / start_music subject
// (the `.sob` sound-object name / Sfx asset name) routes through the
// JCAudioDirector. Resolution is by BANK SLOT by default, never filename
// (decoding-reference section 9): `bank_slot` + `sample_index` form the
// request's resolution key B and are mandatory. W10.4 adds the opt-in
// name-resolution mode (`resolve_by_name`): the subject itself is key A, so a
// mission needs no authored slot table when the sound provider can resolve
// `.sob` names. `bus` is the routed bus for play_audio effects; for
// start_music the Music bus is forced regardless of this field (the music
// family rule). `priority` and `loop` ride on the request (the director's
// bounded allocation + loop semantics). `volume` and `fade_seconds` are
// LABELLED NATIVE until decoded: JCAudioPlayRequest carries no volume/fade
// fields yet, so they pass through on the mapping as labels only (native
// behavior until decoded: immediate start/stop at full request level).
struct JCWorldCommandAudioMapping {
    std::string sound;                       // exact subject name; non-empty; unique in the table
    std::uint32_t bank_slot = kJcNoBankSlot; // key B (required unless resolve_by_name)
    std::uint32_t sample_index = 0;
    // W10.4: resolve the subject BY NAME (key A, the `.sob` object name) instead
    // of by bank slot. The bank slot/sample fields are then ignored, and the
    // sound provider resolves the name to its object (carrying the 3D block,
    // loop flag and sample reference). Default false keeps the W5.6 contract:
    // resolution is by bank slot, never filename.
    bool resolve_by_name = false;
    JCAudioBus bus = JCAudioBus::sfx;
    int priority = 0;          // native label until decoded (carried on the request)
    bool loop = false;         // carried on the request (forces a looped voice)
    float volume = 1.0f;       // labelled native; NOT carried by the request yet
    float fade_seconds = 0.0f; // labelled native; NOT carried by the request yet
};

// Value equality on all fields (floats compare by value; deterministic
// injections give identical bits — the JCAudioAttenuation pattern).
inline bool operator==(const JCWorldCommandAudioMapping &lhs,
                       const JCWorldCommandAudioMapping &rhs) {
    return lhs.sound == rhs.sound && lhs.bank_slot == rhs.bank_slot &&
           lhs.sample_index == rhs.sample_index && lhs.resolve_by_name == rhs.resolve_by_name &&
           lhs.bus == rhs.bus && lhs.priority == rhs.priority && lhs.loop == rhs.loop &&
           lhs.volume == rhs.volume && lhs.fade_seconds == rhs.fade_seconds;
}

// Outcome family of one play_audio realization.
enum class JCWorldCommandAudioStatus : std::uint8_t {
    played,   // the director allocated a voice (voice_id set)
    unmapped, // no mapping for the subject; the director was NOT touched
    error,    // the director's play failed; the JCError is carried
};

// Returns the stable lowercase name of a status ("played", "unmapped",
// "error"); any out-of-range value returns "unknown". Deterministic.
const char *jc_world_command_audio_status_name(JCWorldCommandAudioStatus status) noexcept;

// Field equality on two optional errors (JCError carries no operator== in
// core/jc_error.hpp, and that header is not extended here): presence must
// match; code/source/offset/reason compare by value.
[[nodiscard]] inline bool jc_world_command_error_equal(const std::optional<JCError> &lhs,
                                                       const std::optional<JCError> &rhs) {
    if (lhs.has_value() != rhs.has_value()) {
        return false;
    }
    if (!lhs.has_value()) {
        return true;
    }
    return lhs->code == rhs->code && lhs->source == rhs->source && lhs->offset == rhs->offset &&
           lhs->reason == rhs->reason;
}

// Field equality on two routed play requests (JCAudioPlayRequest carries no
// operator== of its own in audio_director.hpp, and that header is not
// extended here): this seam's records compare it field-by-field. Presence
// must match; every field compares by value (the JCAudioAttenuation pattern).
[[nodiscard]] inline bool
jc_world_command_request_equal(const std::optional<JCAudioPlayRequest> &lhs,
                               const std::optional<JCAudioPlayRequest> &rhs) {
    if (lhs.has_value() != rhs.has_value()) {
        return false;
    }
    if (!lhs.has_value()) {
        return true;
    }
    const JCAudioPlayRequest &a = *lhs;
    const JCAudioPlayRequest &b = *rhs;
    return a.name == b.name && a.bank_slot == b.bank_slot && a.sample_index == b.sample_index &&
           a.bus == b.bus && a.dimension == b.dimension && a.attenuation == b.attenuation &&
           a.priority == b.priority && a.loop == b.loop;
}

// One collected play_audio realization: the consumed effect verbatim plus the
// routed request, the started voice id or the propagated error.
struct JCWorldCommandAudioEntry {
    JCAudioEffect effect; // verbatim (world_command_consumer.hpp)
    JCWorldCommandAudioStatus status = JCWorldCommandAudioStatus::unmapped;

    // Set exactly when a mapping existed for the subject (played or error):
    // the JCAudioPlayRequest the seam built from the mapping — name empty
    // (key A unset), bank_slot/sample_index key B, the mapping's bus,
    // priority and loop. nullopt when unmapped.
    std::optional<JCAudioPlayRequest> request;

    // Set exactly when status == played: the director's voice id.
    std::optional<std::uint64_t> voice_id;

    // Set exactly when status == error: the director's structured failure
    // (invalid request shape, zero-capacity director, or the provider's
    // resolution error propagated unchanged).
    std::optional<JCError> error;
};

// Value equality on all fields (the routed request compares field-by-field
// via jc_world_command_request_equal).
inline bool operator==(const JCWorldCommandAudioEntry &lhs, const JCWorldCommandAudioEntry &rhs) {
    return lhs.effect == rhs.effect && lhs.status == rhs.status &&
           jc_world_command_request_equal(lhs.request, rhs.request) &&
           lhs.voice_id == rhs.voice_id && jc_world_command_error_equal(lhs.error, rhs.error);
}

// Outcome family of one start_music / stop_music realization.
enum class JCWorldCommandMusicStatus : std::uint8_t {
    started,  // start: mapped, played on the Music bus (voice_id set)
    stopped,  // stop: the tracked music voice was stopped (voice_id set)
    unmapped, // start: no mapping for the asset; director NOT touched
    skipped,  // stop: no active tracked music, or the subject does not
              // name the active asset (the 8.2 named-asset rule)
    error,    // start: the director's play failed (JCError carried)
};

// Returns the stable lowercase name of a status ("started", "stopped",
// "unmapped", "skipped", "error"); any out-of-range value returns "unknown".
// Deterministic.
const char *jc_world_command_music_status_name(JCWorldCommandMusicStatus status) noexcept;

// One collected music realization: the consumed effect verbatim plus the
// routed request (start only), the affected voice id and/or error.
struct JCWorldCommandMusicEntry {
    JCMusicEffect effect; // verbatim (action, asset subject, tick, sequence)
    JCWorldCommandMusicStatus status = JCWorldCommandMusicStatus::unmapped;

    // Set exactly when a mapping existed for a start effect: the built
    // JCAudioPlayRequest — name empty, key B from the mapping, bus forced to
    // JCAudioBus::music, priority/loop from the mapping. nullopt otherwise
    // (stops resolve no sound).
    std::optional<JCAudioPlayRequest> request;

    // Set exactly when status == started (the new music voice) or stopped
    // (the stopped voice). nullopt otherwise.
    std::optional<std::uint64_t> voice_id;

    // Set exactly when status == error (the director's structured failure).
    std::optional<JCError> error;
};

// Value equality on all fields (the routed request compares field-by-field
// via jc_world_command_request_equal).
inline bool operator==(const JCWorldCommandMusicEntry &lhs, const JCWorldCommandMusicEntry &rhs) {
    return lhs.effect == rhs.effect && lhs.status == rhs.status &&
           jc_world_command_request_equal(lhs.request, rhs.request) &&
           lhs.voice_id == rhs.voice_id && jc_world_command_error_equal(lhs.error, rhs.error);
}

// --- transient runtime flags ---------------------------------------------------

// Transient runtime flags (docs/next-steps.md step 2): temporary state toggled
// by the HUD sink (show_hud) and the status sink (set_invulnerability /
// set_blindness). Transient means NEVER SAVED: the checkpoint service (step
// 11) does not persist or restore them; restore_transient_flags() returns
// every flag to its default (visible / vulnerable / sighted — the documented
// restore state). The field set is exactly the step-2 trio: hud_visible,
// rico_vulnerable, ai_sighted.
struct JCTransientRuntimeFlags {
    bool hud_visible = true;     // restore = visible
    bool rico_vulnerable = true; // restore = vulnerable
    bool ai_sighted = true;      // restore = sighted
};

// Value equality on all fields.
inline bool operator==(const JCTransientRuntimeFlags &lhs, const JCTransientRuntimeFlags &rhs) {
    return lhs.hud_visible == rhs.hud_visible && lhs.rico_vulnerable == rhs.rico_vulnerable &&
           lhs.ai_sighted == rhs.ai_sighted;
}

// One collected show_hud realization: the effect verbatim plus the flag state
// after applying it. W5.3: the effect's `enabled` asserts the HUD state
// (show_hud true, hide_hud false); the subject is the HUD message/action
// identifier, recorded verbatim for the deferred HUD root.
struct JCWorldCommandHudEntry {
    JCHudEffect effect;            // verbatim (subject = HUD message identifier)
    bool hud_visible_after = true; // flags_.hud_visible after the invocation
};

// Value equality on all fields.
inline bool operator==(const JCWorldCommandHudEntry &lhs, const JCWorldCommandHudEntry &rhs) {
    return lhs.effect == rhs.effect && lhs.hud_visible_after == rhs.hud_visible_after;
}

// One collected status realization: the effect verbatim (kind distinguishes
// invulnerability from blindness; enabled is asserted true by the current
// command kinds) plus the flag state after applying it. Mapping (native
// interpretation, documented): invulnerability -> rico_vulnerable = !enabled,
// blindness -> ai_sighted = !enabled; the enabled=false arm is the off
// variant (vulnerable_rico / ai_unblind_all) the future kinds will carry.
struct JCWorldCommandStatusEntry {
    JCStatusEffect effect;             // verbatim
    bool rico_vulnerable_after = true; // flags_.rico_vulnerable after the invocation
    bool ai_sighted_after = true;      // flags_.ai_sighted after the invocation
};

// Value equality on all fields.
inline bool operator==(const JCWorldCommandStatusEntry &lhs, const JCWorldCommandStatusEntry &rhs) {
    return lhs.effect == rhs.effect && lhs.rico_vulnerable_after == rhs.rico_vulnerable_after &&
           lhs.ai_sighted_after == rhs.ai_sighted_after;
}

// --- teleport / checkpoint / movie / enable_actor records --------------------------

// What a teleport request moves (W5.6, additive extension): the player (the
// W4.3 apply_teleport path) or a vehicle actor in the EntityRegistry. The
// mission VM's CTeleport payload carries no target kind, so the target is
// injected configuration on the teleport point table (register_teleport_point)
// and never inferred: an unconfigured teleport stays a player teleport.
enum class JCWorldCommandTeleportTarget : std::uint8_t {
    player,
    vehicle,
};

// Returns the stable lowercase name of a teleport target ("player",
// "vehicle"); any out-of-range value returns "unknown". Deterministic.
const char *jc_world_command_teleport_target_name(JCWorldCommandTeleportTarget target) noexcept;

// One injected teleport position: the world position a teleport subject maps
// to. Injected configuration (register_teleport_point), labelled native until
// decoded: the teleport command payload is undefined until its producer lands
// (mission_tokens.hpp), so the seam records a position only for subjects with
// a registered point and never fabricates one otherwise.
//
// W5.6: `target` selects what moves (default player). For a vehicle target
// `spawn_index` is the EntityRegistry slot the session moves (required: the
// registry is the identity authority and the seam never guesses a slot). A
// player point requires kInvalidSpawnIndex (nothing else is moved).
struct JCWorldCommandTeleportPoint {
    std::string subject; // exact teleport subject; non-empty; unique
    float x = 0.0f;      // world meters
    float y = 0.0f;
    float z = 0.0f;
    JCWorldCommandTeleportTarget target = JCWorldCommandTeleportTarget::player;
    SpawnIndex spawn_index = kInvalidSpawnIndex; // vehicle target only
};

// Value equality on all fields.
inline bool operator==(const JCWorldCommandTeleportPoint &lhs,
                       const JCWorldCommandTeleportPoint &rhs) {
    return lhs.subject == rhs.subject && lhs.x == rhs.x && lhs.y == rhs.y && lhs.z == rhs.z &&
           lhs.target == rhs.target && lhs.spawn_index == rhs.spawn_index;
}

// One collected teleport realization: the effect verbatim plus the resolved
// position: the command's own decoded payload when it carries one (W5.3
// CTeleport), else a registered teleport point matching the subject, else
// nullopt (the request is still recorded, never dropped).
struct JCWorldCommandTeleportEntry {
    JCTeleportEffect effect; // verbatim (subject, tick, sequence)
    std::optional<JCWorldCommandTeleportPoint> point;
};

// Value equality on all fields.
inline bool operator==(const JCWorldCommandTeleportEntry &lhs,
                       const JCWorldCommandTeleportEntry &rhs) {
    return lhs.effect == rhs.effect && lhs.point == rhs.point;
}

// FMV seam state (W5.6): what the movie queue currently asks for. Derived from
// the consumed queue_movie effects: `play_requested` is the last request's
// enabled flag (true queues playback, false requests a stop), `subject` is the
// last movie identifier queued (kept across a stop so the label still names the
// movie being stopped), and the counts are the requests observed. Actual
// playback is W11: this is state plus label, not a player.
struct JCWorldCommandMovieState {
    bool play_requested = false;
    std::string subject;
    std::size_t queued = 0;
    std::size_t stopped = 0;
};

// Value equality on all fields.
inline bool operator==(const JCWorldCommandMovieState &lhs, const JCWorldCommandMovieState &rhs) {
    return lhs.play_requested == rhs.play_requested && lhs.subject == rhs.subject &&
           lhs.queued == rhs.queued && lhs.stopped == rhs.stopped;
}

// The checkpoint, movie and enable_actor records are the consumer's effect
// records themselves (JCCheckpointEffect = {tick, sequence, subject};
// JCMovieEffect = {subject, tick, sequence, enabled}; JCEnableActorEffect =
// {subject, tick, sequence, enabled, source_object}):
// the seam records them verbatim in consumption order — checkpoint requests
// for the deferred step-11 save service, movie queue entries for the deferred
// step-10 FMV playback, enable_actor requests for the future registry/actor
// wiring. Nothing is dropped and nothing is realized early.

// --- the realization report ---------------------------------------------------------

// The collected realization report: one call-log entry per sink invocation
// and one entry per consumed effect, all in consumption/invocation order.
// Family lists hold exactly the effects whose sink fired, in order.
struct JCWorldCommandRealizationReport {
    std::vector<JCWorldCommandSinkCall> calls; // invocation order
    std::vector<JCWorldCommandAudioEntry> audio;
    std::vector<JCWorldCommandMusicEntry> music;
    std::vector<JCWorldCommandHudEntry> hud;
    std::vector<JCWorldCommandStatusEntry> status;
    std::vector<JCWorldCommandTeleportEntry> teleport;
    std::vector<JCCheckpointEffect> checkpoints;   // request records, in order
    std::vector<JCMovieEffect> movies;             // queue records, in order
    std::vector<JCEnableActorEffect> enable_actor; // requests, in order

    // Canonical 64-bit FNV-1a hash over the whole report in fixed field
    // order: the section name, the call log (size then sink id, effect
    // sequence, tick), then every family list (size then all record fields:
    // effect fields verbatim, status enums, request fields — resolution key,
    // bus, priority, loop, dimension/attenuation overrides when present —
    // voice ids, error code/source/offset/reason, flag after-states and
    // teleport coordinates; strings length-prefixed, floats by IEEE-754 bit
    // pattern, never truncated). Excluded by design: the transient flags
    // (current state, not report content — state_hash() covers them). Two
    // identical command sequences against identical configuration produce
    // identical hashes; no hash-container iteration order feeds it.
    std::uint64_t state_hash() const noexcept;
};

// --- sink composition ----------------------------------------------------------------

// Composes two consumer sink structs: `overlay`'s non-empty callbacks replace
// `base`'s; empty overlay callbacks leave `base`'s registration untouched.
// Use to wire JCSpawnSink::sinks() (on_spawn) together with
// JCWorldCommandRealizer::sinks() (the remaining eight) into one consumer:
//
//   JCWorldCommandSinks sinks =
//       jc_compose_world_command_sinks(spawn_sink.sinks(), realizer.sinks());
//
// Pure and total: no state, no allocation beyond the std::function copies.
[[nodiscard]] JCWorldCommandSinks jc_compose_world_command_sinks(JCWorldCommandSinks base,
                                                                 JCWorldCommandSinks overlay);

// --- the realizer -----------------------------------------------------------------------

// The world-command sink realizer (docs/next-steps.md step 2). Bound to
// exactly one JCAudioDirector for its lifetime; owns the transient flags, the
// audio mapping table, the teleport point table and the report. Not
// copyable or movable: sinks() captures `this`. The director must outlive the
// realizer and every consumer wired to sinks().
class JCWorldCommandRealizer {
public:
    // `audio` is borrowed and must outlive this realizer and every consumer
    // wired to sinks(). The director's clock is NOT touched by this seam: the
    // game loop advances it (plan section 6.1); voice start ticks are the
    // director's, effect ticks are recorded verbatim.
    explicit JCWorldCommandRealizer(JCAudioDirector &audio) noexcept;

    // Non-copyable and non-movable: sinks() captures `this`.
    JCWorldCommandRealizer(const JCWorldCommandRealizer &) = delete;
    JCWorldCommandRealizer &operator=(const JCWorldCommandRealizer &) = delete;
    JCWorldCommandRealizer(JCWorldCommandRealizer &&) = delete;
    JCWorldCommandRealizer &operator=(JCWorldCommandRealizer &&) = delete;

    // Registers one audio mapping. Inputs: the mapping (sound non-empty;
    // bank_slot != kJcNoBankSlot — resolution is by bank slot; sound unique
    // across the table). Outputs: the stored index. Errors (invalid_argument):
    // empty sound, unset bank slot, or a duplicate sound. Lookup is the first
    // exact subject match in registration order (uniqueness makes it total).
    [[nodiscard]] JCResult<std::size_t> register_audio_mapping(JCWorldCommandAudioMapping mapping);

    // Registers one teleport position. Inputs: the point (subject non-empty;
    // subject unique; a vehicle target must name a spawn index, a player
    // target must not). Outputs: the stored index. Errors (invalid_argument):
    // empty subject, a duplicate subject, or the target/spawn-index mismatch.
    [[nodiscard]] JCResult<std::size_t> register_teleport_point(JCWorldCommandTeleportPoint point);

    // The mapping / teleport tables in registration order (inspection).
    const std::vector<JCWorldCommandAudioMapping> &audio_mappings() const noexcept {
        return audio_mappings_;
    }
    const std::vector<JCWorldCommandTeleportPoint> &teleport_points() const noexcept {
        return teleport_points_;
    }

    // Builds the consumer sink struct with the eight remaining sinks wired to
    // this realizer; on_spawn stays UNREGISTERED (the spawn sink's job —
    // spawn_sink.hpp; compose both with jc_compose_world_command_sinks).
    // Lifetime contract: this realizer must outlive the consumer that holds
    // the returned sinks.
    JCWorldCommandSinks sinks();

    // The collected report: one call-log entry per sink invocation and one
    // entry per consumed effect, in consumption order. Valid from
    // construction (empty) and appended by every sink invocation; the
    // realizer never clears it (build a fresh realizer for a fresh batch —
    // the documented usage, same as JCSpawnSink).
    const JCWorldCommandRealizationReport &report() const noexcept { return report_; }

    // The current transient flags. restore_transient_flags() returns them to
    // the documented restore state (visible / vulnerable / sighted); the
    // flags are transient (never saved — step 11 does not persist them).
    const JCTransientRuntimeFlags &flags() const noexcept { return flags_; }
    void restore_transient_flags() noexcept { flags_ = JCTransientRuntimeFlags{}; }

    // Sets hud_visible directly: the toggle for the future hide_hud kind and
    // for direct runtime control until then (show_hud itself asserts true).
    void set_hud_visible(bool visible) noexcept { flags_.hud_visible = visible; }

    // The HUD identifier of the most recent show_hud effect ("" before any):
    // the action-icon/message subject the W9 HUD renders. Derived from the
    // report (not independently hashed).
    const std::string &hud_subject() const noexcept { return hud_subject_; }

    // The FMV seam state: the movie queue's play flag and last subject
    // (W5.6; actual playback is W11). Derived from the report's movie
    // records (not independently hashed).
    const JCWorldCommandMovieState &movie_state() const noexcept { return movie_state_; }

    // The most recent resolved teleport destination: the position of the last
    // consumed teleport request when its subject matched a registered point
    // (nullopt when no teleport was consumed or the last one resolved no
    // position). The point carries its target (W5.6: player or a vehicle
    // spawn index), so the caller applies it to the right thing; the seam
    // never moves actors itself (no player coupling here —
    // player_controller.hpp is the application side).
    [[nodiscard]] std::optional<JCWorldCommandTeleportPoint>
    latest_teleport_destination() const noexcept;

    // Converts director events into the MissionTokens the mission runtime
    // consumes (plan sections 6.1/8.1: "dialogue/music completion is mission
    // input, not cosmetic"): every voice_completed event on a mission-input
    // bus (jc_audio_is_mission_input — dialogue/music) becomes
    // jc_audio_completion_token(event); SFX/master completions and every other
    // event kind are filtered out. Pure filter + conversion: no state, no
    // clock, deterministic. The game loop feeds the result to
    // MissionRuntime::process (the upstream consumption path is pinned in
    // tests/cpp/test_audio_director.cpp).
    [[nodiscard]] std::vector<MissionToken>
    audio_mission_input_tokens(std::span<const JCAudioEvent> events) const;

    // Canonical 64-bit hash over the whole realization state: the report's
    // canonical hash mixed with the three transient flags (fixed order). Two
    // identical command sequences against identical configuration produce
    // identical hashes; report.state_hash() alone excludes the flags by
    // design (current state, not report content).
    [[nodiscard]] std::uint64_t state_hash() const noexcept;

private:
    // The wired sink callbacks: each appends the call-log entry first, then
    // realizes the effect and appends the family entry. All total: never
    // fail, never crash, never call back into the consumer.
    void on_audio(const JCAudioEffect &effect);
    void on_music(const JCMusicEffect &effect);
    void on_hud(const JCHudEffect &effect);
    void on_teleport(const JCTeleportEffect &effect);
    void on_checkpoint(const JCCheckpointEffect &effect);
    void on_movie(const JCMovieEffect &effect);
    void on_status(const JCStatusEffect &effect);
    void on_enable_actor(const JCEnableActorEffect &effect);

    // First exact match in registration order (tables are unique; the scan
    // is linear and deterministic — no hash-container iteration).
    const JCWorldCommandAudioMapping *find_audio_mapping(std::string_view sound) const noexcept;
    const JCWorldCommandTeleportPoint *find_teleport_point(std::string_view subject) const noexcept;

    // True when the director currently holds an active voice with `voice_id`
    // (a linear scan of voices(); deterministic — voice order is allocation
    // order).
    bool director_holds_voice(std::uint64_t voice_id) const noexcept;

    // Builds the play request for a mapping (play_audio: the mapping's bus;
    // music: the bus forced to JCAudioBus::music). Name stays empty: the
    // resolution key is exactly B (bank slot + sample index).
    [[nodiscard]] JCAudioPlayRequest build_request(const JCWorldCommandAudioMapping &mapping,
                                                   JCAudioBus bus) const;

    JCAudioDirector &audio_;
    std::vector<JCWorldCommandAudioMapping> audio_mappings_;
    std::vector<JCWorldCommandTeleportPoint> teleport_points_;
    JCWorldCommandRealizationReport report_;
    JCTransientRuntimeFlags flags_;

    // Music tracking for stop/switch: the voice id of the last started music
    // voice (nullopt = none tracked) and the asset subject it plays. A start
    // REPLACES the tracked voice (stop it when still active first) — the
    // mission VM's music start replaces the current track
    // (mission_runtime.cpp apply_music), so the director must not layer two
    // music voices.
    std::optional<std::uint64_t> music_voice_id_;
    std::string music_subject_;

    // W5.6 presentation labels derived from the report (never independently
    // hashed): the last HUD subject and the FMV movie queue state.
    std::string hud_subject_;
    JCWorldCommandMovieState movie_state_;
};

} // namespace just_godot
