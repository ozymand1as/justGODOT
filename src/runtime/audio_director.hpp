#pragma once

#include "assets/audio_bank_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"
#include "mission/mission_tokens.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// AudioDirector — STEP 6 of docs/next-steps.md (M7 centralized audio mixer /
// director; docs/implementation-plan.md section 8.1 audio architecture): the
// single pure-C++ seam every subsystem routes audio through. NO subsystem
// opens its own device or mixer — voice allocation, priorities, routing and
// completion are centralized here (plan section 8.1: "Voice allocation and
// priorities are centralized in AudioDirector; no subsystem opens its own
// device or mixer").
//
// Provenance (docs/implementation-plan.md section 1.3): NATIVE
// REIMPLEMENTATION. The director's behavior — voice-allocation and reclaim
// policy, bus routing defaults, the 2D dialogue default, cue-chain mechanics
// and completion-event shapes — is a documented native interpretation, not a
// claim of original-engine parity (the original runtime path is CODA decode
// -> winmm waveOut, docs/decoding-reference.md section 9; the remaster
// mixer's internal semantics are not decoded). Sound metadata resolved
// through JCBankSoundProvider from parsed CSW2/CTF2 banks is labeled decoded
// (the shipped bytes establish the layout; assets/audio_bank_reader.hpp).
// Each native interpretation is labeled at its own declaration below and
// covered by a test in tests/cpp/test_audio_director.cpp.
//
// Substrate: pure C++20, engine-independent — NO Godot types, no wall clock,
// no randomness, no hidden globals, no scene-tree access. The only clock is
// the fixed mission clock tick (plan section 6.1: 120 Hz integer clock,
// kMissionTicksPerSecond in mission/mission_runtime.hpp); the director's
// tick and MissionRuntime's tick are the same clock, advanced by the same
// fixed deltas. Placement: src/runtime (jc_runtime) — a simulation seam like
// the player controller and the spawn sink; it composes the audio bank
// reader (jc_assets) with the mission token contract (jc_mission), and
// jc_runtime already depends on both, so this adds no dependency edge.
//
// Responsibilities (plan section 8.1; docs/next-steps.md step 6):
//  - Resolution: JCSoundProvider resolves a sound by bank slot + sample
//    index or by name into a JCSoundDescriptor (channels/rate/frames/loop/
//    attenuation). Tests inject synthetic descriptors without real
//    `.sab`/`.sob` bytes; JCBankSoundProvider adapts parsed SabBank/SobFile
//    data (decoded).
//  - Voice allocation: bounded concurrent voices with integer priorities;
//    when full, the lowest-priority voice is reclaimed (ties: earliest
//    start tick, then lowest voice id) — deterministic, centralized.
//  - Routing: every sound is categorized into a bus channel (Master / SFX /
//    Music / Dialogue) and a dimension (world 3D / UI 2D) with attenuation
//    parameters, exposed as data (JCAudioRoute, JCAudioVoice). World SFX
//    default to 3D with the docs' common authored attenuation 10/100/1;
//    music/UI/dialogue default to 2D (native interpretation, overridable
//    per request).
//  - Completion feeds the mission clock (plan sections 6.1/6.3/8.1; step 6:
//    "CODA-equivalent completion feeds the mission clock (dialogue/music
//    completion is mission input, not cosmetic)"): every voice carries a
//    duration in fixed-clock ticks; advance_to_tick reaps finished voices
//    and emits completion events at their exact end tick.
//    jc_audio_completion_token converts a completion into a MissionToken
//    consumable by MissionRuntime::process; jc_audio_is_mission_input marks
//    the mission-input classes (dialogue/music). SFX completions are emitted
//    too (uniform data) but are not mission input.
//  - Radio cue chains (step 6 verify): a chain is [trigger event] -> play A
//    -> wait N ticks (timer) -> play B. The reference chain
//    (docs/decoding-reference.md section 8.2) is `50m (Trigger)` ->
//    mission_sheldon_m01_39 -> 1.0 s timer -> mission_sheldon_m01_38
//    (1.0 s = 120 ticks at the fixed 120 Hz clock). fire_cue_trigger +
//    advance_to_tick drive it deterministically.
//
// Deferred (documented, not invented):
//  - FMV audio: multi-track Bink -> per-track WAV needs the FMV/Bink reader
//    (docs/next-steps.md step 10, plan section 8.2); not built here.
//  - Actual playback: headless verification has no audio device. The Godot
//    AudioStreamPlayer3D/AudioStreamPlayer + bus layer (plan section 8.1)
//    is the deferred engine-side consumer of the routing data this seam
//    exposes (bus id, 3D/2D, attenuation params, PCM format metadata).
//  - Per-object attenuation tuning beyond the request/descriptor/default
//    chain below, and loop crossfade/fade semantics (unknown until decoded;
//    immediate stop/start is the labeled behavior, plan section 8.1).
//
// Determinism (plan section 9.3): identical play/advance sequences produce
// identical voice states, identical event streams and identical
// state_hash(). All state lives in vectors in allocation/emission order; no
// hash-container iteration order feeds any output; state_hash() is a
// canonical FNV-1a hash in fixed field order (the mission_runtime.cpp
// helper pattern).
//
// Total and single-threaded: one public call at a time, not reentrant (the
// same contract as MissionRuntime, JCWorldCommandConsumer and JCSpawnSink).
// fire_cue_trigger never fails: an unknown trigger yields no events, and an
// unresolvable chain sound yields a cue_error event. play, register_cue_chain
// and advance_to_tick report structured JCError failures; nothing crashes on
// bad input. The provider reference must outlive the director.
// ---------------------------------------------------------------------------

// Sentinel bank_slot meaning "no slot key set" on a play request. Shipped
// bank slots are far below this value (docs/decoding-reference.md section
// 9 census), so the sentinel cannot collide with an authored slot.
inline constexpr std::uint32_t kJcNoBankSlot = 0xffffffffu;

// Default bound on concurrent voices (native interpretation: a bounded mixer
// window; the shipped engine's voice count is not decoded). Capacity must be
// >= 1; a zero-capacity director rejects every play with invalid_argument.
inline constexpr std::size_t kJcAudioDefaultVoiceCapacity = 32;

// Bound on the retained event log: the log keeps the most recent events and
// compacts (drops the oldest half) when it exceeds this many entries. The
// log is an inspection window; the authoritative event stream is what the
// mutating calls return, and events_emitted() counts every event ever
// emitted.
inline constexpr std::size_t kJcAudioEventLogCapacity = 4096;

// --- Bus channels, dimensions and attenuation ---------------------------------

// Bus channel of the plan section 8.1 mixer diagram: the Master root plus
// the SFX / Music / Dialogue category buses. The category of a play request
// IS its bus assignment (one enum, one term); the Godot-side bus names are
// the deferred engine layer's mapping ("Master", "SFX", "Music",
// "Dialogue").
enum class JCAudioBus : std::uint8_t {
    master,
    sfx,
    music,
    dialogue,
};

// Returns the stable lowercase name of a bus ("master", "sfx", "music",
// "dialogue"); any out-of-range value returns "unknown". Deterministic and
// allocation-free.
const char *jc_audio_bus_name(JCAudioBus bus) noexcept;

// Spatial classification of a voice (plan section 8.1): world_3d maps to
// the deferred AudioStreamPlayer3D layer with attenuation distances; ui_2d
// maps to the deferred 2D AudioStreamPlayer layer.
enum class JCAudioDimension : std::uint8_t {
    world_3d,
    ui_2d,
};

// Returns the stable lowercase name of a dimension ("world_3d", "ui_2d");
// any out-of-range value returns "unknown". Deterministic.
const char *jc_audio_dimension_name(JCAudioDimension dimension) noexcept;

// Distance attenuation parameters of a world_3d voice. The defaults are the
// docs' common authored case (docs/decoding-reference.md section 9: "3D
// block min/max/rolloff is 10/100/1"); shipped per-object blocks (10/50/1
// vehicle doors, min 1..500 / max 25..2500) flow through the descriptor /
// request override chain below — decoded data, never guessed.
struct JCAudioAttenuation {
    float min_distance = 10.0f;
    float max_distance = 100.0f;
    float rolloff = 1.0f;
};

// Value equality on all fields; used by tests and deterministic replay
// checks (same pattern as MissionToken/WorldCommand).
inline bool operator==(const JCAudioAttenuation &lhs, const JCAudioAttenuation &rhs) {
    return lhs.min_distance == rhs.min_distance && lhs.max_distance == rhs.max_distance &&
           lhs.rolloff == rhs.rolloff;
}

// --- Sound descriptors and the provider seam ------------------------------------

// One resolved sound: the metadata the director needs to allocate, route and
// time a voice. PCM is NOT carried here — the bank reader exposes payload
// spans on demand (assets/audio_bank_reader.hpp) and the deferred engine
// layer builds the stream from them; the descriptor carries format +
// duration inputs only.
struct JCSoundDescriptor {
    // Canonical sound name: the `.sob` object name for name resolution, or
    // the deterministic "sab:<slot>:<sample_index>" key for slot resolution
    // (banks carry no names; the key is a label, not an authored name).
    std::string name;
    // Channel count: 1 (mono) or 2 (stereo, interleaved) in the shipped
    // banks (docs/decoding-reference.md section 9). Must be >= 1.
    std::uint32_t channels = 1;
    // Sample rate in Hz; must be > 0 (a zero rate is a malformed descriptor
    // and play rejects it). Shipped values are 8,000..44,100.
    std::uint32_t rate = 0;
    // Whole PCM frames (data_bytes / (2 * channels)); 0 frames means a
    // zero-duration sound (it completes at its start tick).
    std::uint64_t frames = 0;
    // Authored loop flag: from the CTF2 sound item loop_flag when the sound
    // was resolved through a `.sob`, or a non-zero stored loop point on the
    // CSW2 descriptor (shipped loop points are always zero). A looped voice
    // never completes on its own; it runs until stopped or reclaimed.
    bool loops = false;
    // Attenuation from a CTF2 3D block when the source object carries one
    // (type & 1); nullopt otherwise. Request overrides win over this value,
    // which wins over the 10/100/1 default (jc_audio_resolve_route).
    std::optional<JCAudioAttenuation> attenuation;
    // Resolved source reference (W10.1): the bank slot and sample index this
    // sound resolved to, or kJcNoBankSlot when the provider is not
    // bank-backed (synthetic test injections). The PCM clip builder fetches
    // payload bytes through this key, and the director copies it onto the
    // voice row so the engine-side stream bridge can rebuild the clip from an
    // event without re-resolving the original request.
    std::uint32_t bank_slot = kJcNoBankSlot;
    std::uint32_t sample_index = 0;
    // Evidence label: decoded for bank-backed resolution (shipped bytes
    // establish the layout); synthetic providers label their own injections.
    JCProvenance provenance = JCProvenance::decoded;
};

// The resolution seam (docs/next-steps.md step 6): resolves a sound by bank
// slot + sample index or by name into a JCSoundDescriptor. Tests inject
// synthetic sounds without real `.sab`/`.sob` bytes; JCBankSoundProvider is
// the shipped-bytes adapter below. Implementations must be deterministic
// (no wall clock, no randomness) and total (a missing sound is a JCError,
// never a crash).
class JCSoundProvider {
public:
    virtual ~JCSoundProvider() = default;

    // Resolves by bank slot + sample index (the CSW2/CTF2 resolution rule:
    // resolution is by bank slot, never filename — docs/decoding-reference.md
    // section 9). Errors (out_of_range): no bank carries the slot, or the
    // sample index is out of range for the matched bank.
    [[nodiscard]] virtual JCResult<JCSoundDescriptor> resolve(std::uint32_t bank_slot,
                                                              std::uint32_t sample_index) = 0;

    // Resolves by sound name (the `.sob` object name). Errors (out_of_range):
    // no object carries the name, or the named object references an
    // unresolvable bank slot.
    [[nodiscard]] virtual JCResult<JCSoundDescriptor> resolve(std::string_view name) = 0;
};

// PCM payload source (W10.1): the second half of sound resolution. A
// descriptor carries format metadata; the actual S16LE bytes live in the bank
// payload and are fetched through this seam on demand (the bank reader
// deliberately does not decode PCM). JCBankSoundProvider implements it over
// parsed CSW2 banks; tests inject synthetic payloads. Implementations must be
// deterministic and total (a missing sample is a JCError, never a crash), and
// the returned span must stay valid as long as the source's backing bytes.
class JCAudioPcmSource {
public:
    virtual ~JCAudioPcmSource() = default;

    // S16LE PCM for one bank slot + sample index: mono contiguous, stereo
    // sample-interleaved (docs/decoding-reference.md section 9). Errors
    // (out_of_range): no bank carries the slot, or the sample index is out
    // of range for the matched bank.
    [[nodiscard]] virtual JCResult<std::span<const std::uint8_t>>
    pcm(std::uint32_t bank_slot, std::uint32_t sample_index) = 0;
};

// Bank-backed provider: resolves against parsed CSW2 `.sab` banks and CTF2
// `.sob` files (assets/audio_bank_reader.hpp; decoded provenance).
//
// Deterministic candidate policy (native interpretation, documented): a
// bank slot may match several banks (shipped slots span languages — slot 266
// spans five banks, docs/decoding-reference.md section 9); the bank reader
// reports every candidate and leaves the pick to the runtime's language/
// proximity policy. This adapter picks the FIRST bank in input order whose
// header.bank_slot matches — a stable, documented stand-in until the
// language policy lands. Name resolution picks the first object, in
// (file, object) input order, whose name matches, and uses its FIRST sound
// item (multi-item objects keep their remaining items undirected here).
class JCBankSoundProvider final : public JCSoundProvider, public JCAudioPcmSource {
public:
    // Both spans are views: the banks/files (and the byte payloads the
    // SabBanks alias) must outlive the provider.
    JCBankSoundProvider(std::span<const SabBank> banks, std::span<const SobFile> sobs) noexcept;

    // Resolves by bank slot + sample index against the first matching bank
    // (input order). The descriptor name is the deterministic
    // "sab:<slot>:<sample_index>" key (banks carry no names); loops comes
    // from a non-zero stored loop point (shipped banks: never). Errors:
    // out_of_range for a missing slot or an out-of-range sample index.
    [[nodiscard]] JCResult<JCSoundDescriptor> resolve(std::uint32_t bank_slot,
                                                      std::uint32_t sample_index) override;

    // Resolves by `.sob` object name (first match, file then object order);
    // the descriptor carries the sob name, the first sound item's loop flag
    // and the object's 3D block attenuation when present. Errors:
    // out_of_range for an unknown name or an unresolvable referenced slot.
    [[nodiscard]] JCResult<JCSoundDescriptor> resolve(std::string_view name) override;

    // S16LE payload of one descriptor, aliasing the source bank bytes
    // (SabBank::payload). Errors: out_of_range for a missing slot or an
    // out-of-range sample index (the same candidate rule as resolve).
    [[nodiscard]] JCResult<std::span<const std::uint8_t>> pcm(std::uint32_t bank_slot,
                                                              std::uint32_t sample_index) override;

private:
    std::span<const SabBank> banks_;
    std::span<const SobFile> sobs_;
};

// Converts PCM frames at `rate` Hz into fixed-clock ticks (plan section
// 6.1: the 120 Hz mission clock, kMissionTicksPerSecond). Rounding is
// llround — the same conversion the mission VM applies to timer delays
// (mission_runtime.hpp) — and rate 0 maps to 0 (defensive; play rejects a
// zero-rate descriptor). frames * ticks_per_second stays exact in IEEE
// double for every reachable frame count (u32-scale banks).
[[nodiscard]] std::uint64_t jc_audio_duration_ticks(std::uint64_t frames,
                                                    std::uint32_t rate) noexcept;

// --- Play requests, voices, routing ---------------------------------------------

// One play request. The resolution key is exactly one of: `name` (by sound
// name) or `bank_slot`/`sample_index` (by bank slot; bank_slot ==
// kJcNoBankSlot means unset). Setting both or neither is invalid_argument.
struct JCAudioPlayRequest {
    // Resolution key A: the sound name ("" = unset).
    std::string name;
    // Resolution key B: the bank slot (kJcNoBankSlot = unset) and the
    // sample index into that bank's descriptor table.
    std::uint32_t bank_slot = kJcNoBankSlot;
    std::uint32_t sample_index = 0;
    // Category == bus assignment (Master / SFX / Music / Dialogue).
    JCAudioBus bus = JCAudioBus::sfx;
    // Dimension override; nullopt takes the per-bus default
    // (jc_audio_default_dimension: sfx -> world_3d, the rest -> ui_2d).
    std::optional<JCAudioDimension> dimension;
    // Attenuation override (world_3d voices only); nullopt takes the
    // descriptor's 3D block value, else the 10/100/1 default.
    std::optional<JCAudioAttenuation> attenuation;
    // Voice priority: higher wins. Reclaim order when the mixer is full:
    // lowest priority first, ties earliest start tick, ties lowest voice id
    // (native interpretation, documented on JCAudioDirector).
    int priority = 0;
    // Loop override: true forces a looped voice (never completes on its
    // own); nullopt-like false takes the descriptor's authored loop flag.
    // (A plain bool: the descriptor flag only adds loops, the request can
    // always force one; forcing off an authored loop is not a use case —
    // stopping is.)
    bool loop = false;
};

// The routing decision as data (plan section 8.1; step 6: "Expose the
// routing decision as data (bus id, 3D/2D, attenuation params)"). The
// deferred Godot layer maps this onto buses and AudioStreamPlayer3D/2D.
struct JCAudioRoute {
    JCAudioBus bus = JCAudioBus::sfx;
    JCAudioDimension dimension = JCAudioDimension::world_3d;
    // Meaningful when dimension == world_3d; the ui_2d voice keeps the
    // resolved values (harmless, deterministic).
    JCAudioAttenuation attenuation;
};

// Per-bus default dimension (native interpretation, documented; overridable
// per request): sfx are world sounds -> world_3d; music and UI are 2D;
// dialogue defaults to ui_2d (the radio/player-centric reference chain is
// player-centric; world-attached dialogue overrides per request or via the
// descriptor's 3D block).
[[nodiscard]] JCAudioDimension jc_audio_default_dimension(JCAudioBus bus) noexcept;

// Pure routing decision (no state): bus from the request category; dimension
// from the request override else the per-bus default; attenuation from the
// request override, else the descriptor's 3D block, else the 10/100/1
// default. Testable without a director.
[[nodiscard]] JCAudioRoute jc_audio_resolve_route(const JCAudioPlayRequest &request,
                                                  const JCSoundDescriptor &sound) noexcept;

// One allocated voice: the director's complete state row for a playing
// sound, in allocation order. end_tick is start_tick + duration_ticks for
// one-shot voices (loops: end_tick == start_tick and the voice never
// completes on its own). voice_id is monotonic and never reused (0 is the
// "no voice" sentinel on events).
struct JCAudioVoice {
    std::uint64_t voice_id = 0;
    std::string sound_name; // the resolved descriptor name
    JCAudioBus bus = JCAudioBus::sfx;
    JCAudioDimension dimension = JCAudioDimension::world_3d;
    JCAudioAttenuation attenuation;
    int priority = 0;
    std::uint64_t start_tick = 0;
    std::uint64_t end_tick = 0;
    bool loops = false;
    // Resolved format + timing inputs (the descriptor's fields, kept on the
    // row so a voice is self-describing for the deferred engine layer).
    std::uint32_t channels = 1;
    std::uint32_t rate = 0;
    std::uint64_t frames = 0;
    std::uint64_t duration_ticks = 0;
    // Resolved source reference copied from the descriptor (W10.1):
    // kJcNoBankSlot when the provider was not bank-backed. The engine-side
    // stream bridge rebuilds the PCM clip from this key.
    std::uint32_t bank_slot = kJcNoBankSlot;
    std::uint32_t sample_index = 0;
};

// Value equality on all fields; used by the determinism tests (identical
// sequences -> identical voice rows). Float fields compare bitwise through
// operator== on the same values; deterministic inputs give identical bits.
inline bool operator==(const JCAudioVoice &lhs, const JCAudioVoice &rhs) {
    return lhs.voice_id == rhs.voice_id && lhs.sound_name == rhs.sound_name && lhs.bus == rhs.bus &&
           lhs.dimension == rhs.dimension && lhs.attenuation == rhs.attenuation &&
           lhs.priority == rhs.priority && lhs.start_tick == rhs.start_tick &&
           lhs.end_tick == rhs.end_tick && lhs.loops == rhs.loops && lhs.channels == rhs.channels &&
           lhs.rate == rhs.rate && lhs.frames == rhs.frames &&
           lhs.duration_ticks == rhs.duration_ticks && lhs.bank_slot == rhs.bank_slot &&
           lhs.sample_index == rhs.sample_index;
}

// --- Events ----------------------------------------------------------------------

// Event kinds. voice_completed is the mission-clock feed (plan section 6.1/
// 8.1): dialogue/music completions are mission input; the event carries the
// sound's bus so the consumer can classify. Cue events drive the radio cue
// chain (step 6 verify).
enum class JCAudioEventKind : std::uint8_t {
    voice_started,   // a voice began playing (tick = start_tick)
    voice_completed, // a one-shot voice reached end_tick (tick = end_tick)
    voice_reclaimed, // a voice was reclaimed to allocate another (tick = now)
    voice_stopped,   // a voice was stopped explicitly (tick = now)
    cue_started,     // a cue trigger was accepted (tick = now)
    cue_fired,       // a cue chain's timed step played sound B (tick = deadline)
    cue_error,       // a cue chain sound failed to resolve; the chain aborts
};

// Returns the stable lowercase name of an event kind ("voice_started", ...);
// any out-of-range value returns "unknown". Deterministic and
// allocation-free.
const char *jc_audio_event_kind_name(JCAudioEventKind kind) noexcept;

// One director event. `sequence` is the director-global emission order
// (strictly increasing, starting at 0). `tick` is the exact fixed-clock tick
// the event belongs to: voice_completed carries end_tick even when the reap
// happens on a later, overshooting advance; cue_fired carries the chain's
// deadline tick even when the advance overshoots it.
struct JCAudioEvent {
    JCAudioEventKind kind = JCAudioEventKind::voice_started;
    std::uint64_t tick = 0;
    std::uint64_t sequence = 0;
    std::uint64_t voice_id = 0; // 0 when the event carries no voice
    std::string sound_name;     // resolved sound name, "" when none
    std::string chain_name;     // cue chain name, "" when no chain
    JCAudioBus bus = JCAudioBus::master;
    // Free-form detail: the reclaim victim note, or the cue_error reason.
    // "" otherwise.
    std::string detail;
};

// Value equality on all fields; used by the determinism tests.
inline bool operator==(const JCAudioEvent &lhs, const JCAudioEvent &rhs) {
    return lhs.kind == rhs.kind && lhs.tick == rhs.tick && lhs.sequence == rhs.sequence &&
           lhs.voice_id == rhs.voice_id && lhs.sound_name == rhs.sound_name &&
           lhs.chain_name == rhs.chain_name && lhs.bus == rhs.bus && lhs.detail == rhs.detail;
}

// True when a completion on this bus is MISSION INPUT (plan sections 6.1/
// 8.1; step 6: "dialogue/music completion is mission input, not
// cosmetic"): dialogue and music. SFX/master completions are emitted too
// (uniform data) but are decorative.
[[nodiscard]] bool jc_audio_is_mission_input(JCAudioBus bus) noexcept;

// Converts a voice_completed event into the MissionToken (mission_tokens.hpp)
// the mission runtime consumes: text is the sound name verbatim (the same
// subject a play_audio WorldCommand carries), origin is "audio_director",
// tick/sequence come from the event. MissionRuntime::process matches text
// exactly against the authored token lists, so a mission that lists the
// sound name as a dialog finish token (or a music stop/switch token) consumes
// the completion natively. Meaningful for voice_completed events; the
// function does not validate the kind (the caller classifies via
// jc_audio_is_mission_input / the event kind).
[[nodiscard]] MissionToken jc_audio_completion_token(const JCAudioEvent &event);

// --- Radio cue chains -------------------------------------------------------------

// One radio cue chain (docs/next-steps.md step 6 verify;
// docs/decoding-reference.md section 8.2): [trigger event] -> play A ->
// wait N ticks (timer) -> play B. The reference chain is `50m (Trigger)` ->
// mission_sheldon_m01_39 -> 1.0 s timer -> mission_sheldon_m01_38, and
// 1.0 s = 120 ticks at the fixed 120 Hz clock (kMissionTicksPerSecond).
//
// Timing semantics (native interpretation, documented): the timer runs from
// the TRIGGER tick, not from A's completion — B plays at trigger_tick +
// wait_ticks even while A is still playing (the reference chain's 1.0 s
// timer is a fixed delay). wait_ticks = 0 makes B due at the trigger tick
// itself (it fires on the first advance at or after it).
struct JCAudioCueChain {
    // Unique chain id (non-empty; duplicates are rejected).
    std::string name;
    // The trigger event name that starts the chain (non-empty, matched
    // exactly — the same case-sensitive rule as mission tokens).
    std::string trigger;
    // Sound A: played at the trigger tick with this request verbatim.
    JCAudioPlayRequest first;
    // Timer delay in fixed-clock ticks.
    std::uint64_t wait_ticks = 0;
    // Sound B: played at trigger_tick + wait_ticks with this request
    // verbatim (start_tick = the deadline, even on an overshooting advance).
    JCAudioPlayRequest second;
};

// --- PCM clips and the deterministic clip cache (W10.1) ---------------------------

// One resolved PCM clip: the S16LE bytes an engine stream (the Godot
// AudioStreamWAV bridge) is built from, plus the format fields the stream
// needs. Frames are whole sample frames; pcm.size() == frames * 2 * channels.
// Provenance: decoded when the bytes come from a parsed shipped bank;
// synthetic injections label themselves.
struct JCAudioClip {
    std::string name; // the descriptor name (sob name or "sab:<slot>:<sample>")
    std::uint32_t channels = 1;
    std::uint32_t rate = 0;
    std::uint64_t frames = 0;
    bool loops = false;
    std::vector<std::uint8_t> pcm; // S16LE, mono contiguous / stereo interleaved
    JCProvenance provenance = JCProvenance::decoded;

    [[nodiscard]] std::uint64_t data_bytes() const noexcept { return pcm.size(); }
    // Canonical FNV-1a 64-bit hash of the PCM bytes (same helper family as the
    // director's state hash): identical requests against identical banks give
    // identical hashes, and the hash addresses the bytes a stream carries.
    [[nodiscard]] std::uint64_t pcm_hash() const noexcept;
};

// Builds one clip from a play request: resolves the descriptor through
// `provider`, then fetches the S16LE payload through `pcm_source` (both must
// outlive the call; the clip owns a copy of the bytes).
// Errors (invalid_argument): an invalid resolution key (both/neither set), or
// a malformed descriptor (zero rate, channel count outside 1..2, or a
// descriptor frame count that disagrees with the payload size). Propagates
// the provider's and the PCM source's errors unchanged (out_of_range for a
// missing sound/sample, which is the structured miss callers report).
[[nodiscard]] JCResult<JCAudioClip> jc_build_audio_clip(JCSoundProvider &provider,
                                                        JCAudioPcmSource &pcm_source,
                                                        const JCAudioPlayRequest &request);

// Deterministic clip cache: one entry per resolved source, keyed by
// "slot:<bank_slot>:<sample_index>" when the provider resolved a bank
// reference, else "name:<sound name>" (the canonical key format is
// key_for()). Entries live in a std::map (ordered iteration, stable nodes):
// returned pointers stay valid for the cache's lifetime, and identical
// requests against identical provider state return the identical clip bytes.
// Failed requests are never cached, so a later retry re-resolves.
class JCAudioClipCache {
public:
    // Resolves `request`, then returns the cached clip or builds and stores
    // it. Counts one hit or one miss per call (failures count as misses).
    [[nodiscard]] JCResult<const JCAudioClip *>
    get(JCSoundProvider &provider, JCAudioPcmSource &pcm_source, const JCAudioPlayRequest &request);

    std::size_t size() const noexcept { return clips_.size(); }
    std::uint64_t hits() const noexcept { return hits_; }
    std::uint64_t misses() const noexcept { return misses_; }

    // Cached clip by canonical key, or nullptr.
    [[nodiscard]] const JCAudioClip *find(std::string_view key) const noexcept;

    // Canonical cache key for one resolved descriptor.
    [[nodiscard]] static std::string key_for(const JCSoundDescriptor &sound);

private:
    std::map<std::string, JCAudioClip> clips_; // ordered; stable node addresses
    std::uint64_t hits_ = 0;
    std::uint64_t misses_ = 0;
};

// --- The director -------------------------------------------------------------------

// The deterministic centralized mixer/director. Built once around a sound
// provider and a voice capacity; advanced by explicit calls only. All public
// methods are total (they do not crash on bad input): failures are
// structured JCError values or events.
class JCAudioDirector {
public:
    // Builds a director around `provider` (must outlive the director) and a
    // bounded voice capacity (>= 1; kJcAudioDefaultVoiceCapacity by
    // default). A zero capacity is accepted here and every play is rejected
    // with invalid_argument (the constructor cannot fail; play can).
    explicit JCAudioDirector(JCSoundProvider &provider,
                             std::size_t voice_capacity = kJcAudioDefaultVoiceCapacity);

    // --- clock -----------------------------------------------------------------

    // Current fixed-clock tick; starts at 0. Never reads a wall clock. The
    // mission runtime's tick is the same clock (plan section 6.1).
    std::uint64_t tick() const noexcept { return tick_; }

    // Bounded voice capacity and the current number of active voices.
    std::size_t voice_capacity() const noexcept { return voice_capacity_; }
    std::size_t voice_count() const noexcept { return voices_.size(); }

    // Active voices in allocation order (voice_id order; ids are monotonic
    // and never reused).
    const std::vector<JCAudioVoice> &voices() const noexcept { return voices_; }

    // --- playing -----------------------------------------------------------------

    // Resolves `request` through the provider, routes it (jc_audio_resolve_route),
    // allocates a voice at the current tick and emits voice_started (plus
    // voice_reclaimed first when the mixer was full); the emitted events are
    // retained in event_log() (play returns the voice row, not the events).
    // Inputs: the request (exactly one resolution key; see
    // JCAudioPlayRequest). Outputs: the started voice row.
    // Errors (invalid_argument): no resolution key or both keys set; a
    // zero-capacity director; a descriptor with zero sample rate or zero
    // channels. Propagates: the provider's resolution error unchanged.
    // A loops voice (request.loop or the descriptor's flag) never completes
    // on its own: end_tick == start_tick and only stop/reclaim retire it.
    [[nodiscard]] JCResult<JCAudioVoice> play(const JCAudioPlayRequest &request);

    // Stops one active voice and emits voice_stopped. Returns the emitted
    // events (one event on success; empty when the id is unknown or already
    // retired — stopping is idempotent-total, never an error).
    std::vector<JCAudioEvent> stop_voice(std::uint64_t voice_id);

    // Stops every active voice on `bus` (music switch/stop; plan section
    // 8.1: CMusicObject start/stop/switch cues are honored), in voice_id
    // order, emitting one voice_stopped per voice. Returns the emitted
    // events (empty when the bus has no active voice).
    std::vector<JCAudioEvent> stop_bus(JCAudioBus bus);

    // --- clock advance --------------------------------------------------------------

    // Advances the fixed clock to `t` and returns every event emitted, in
    // emission order: due cue steps fire first (at their exact deadline
    // ticks), then finished voices are reaped. A one-shot voice is reaped on
    // the first advance with t >= end_tick and its voice_completed carries
    // tick == end_tick — exactly at start + duration, never before and never
    // late-stamped (an overshooting advance still reports the exact end
    // tick). Looping voices are never reaped here.
    // Inputs: `t` >= tick(). Errors (invalid_argument): t < tick() — the
    // clock never runs backwards.
    [[nodiscard]] JCResult<std::vector<JCAudioEvent>> advance_to_tick(std::uint64_t t);

    // --- radio cue chains --------------------------------------------------------------

    // Registers a cue chain. Inputs: the chain (name/trigger non-empty and
    // unique; first/second carry exactly one resolution key each). Outputs:
    // the stored chain. Errors (invalid_argument): empty/duplicate name,
    // empty trigger, or an invalid first/second resolution key. Chains are
    // never unregistered (bounded by mission authoring; deferred).
    [[nodiscard]] JCResult<JCAudioCueChain> register_cue_chain(JCAudioCueChain chain);

    // Registered chains in registration order.
    const std::vector<JCAudioCueChain> &cue_chains() const noexcept { return chains_; }

    // Fires every chain whose trigger equals `trigger` (registration order;
    // several chains may share a trigger). For each match: cue_started is
    // emitted, A plays at the current tick (voice_started, or voice_reclaimed
    // first when full) and a timed step (deadline = current tick +
    // wait_ticks) is queued for advance_to_tick. An unresolvable A aborts
    // that chain with cue_error (B never plays); an unknown trigger emits
    // nothing. Never fails — outcomes are events. Returns the emitted
    // events, in emission order.
    std::vector<JCAudioEvent> fire_cue_trigger(std::string_view trigger);

    // --- introspection ----------------------------------------------------------------

    // The retained event log: the most recent events (compacted at
    // kJcAudioEventLogCapacity, oldest dropped). events_emitted() counts
    // every event ever emitted, retained or not.
    const std::vector<JCAudioEvent> &event_log() const noexcept { return event_log_; }
    std::uint64_t events_emitted() const noexcept { return event_sequence_; }

    // Lifetime counters (successful plays, completions, reclamations,
    // explicit stops).
    std::uint64_t play_count() const noexcept { return play_count_; }
    std::uint64_t completed_count() const noexcept { return completed_count_; }
    std::uint64_t reclaimed_count() const noexcept { return reclaimed_count_; }
    std::uint64_t stopped_count() const noexcept { return stopped_count_; }

    // Canonical 64-bit FNV-1a hash over the whole director state in fixed
    // field order (clock, counters, voices, chains, pending cue steps):
    // identical play/advance sequences against identical provider state
    // produce identical hashes; no hash-container iteration order feeds it.
    [[nodiscard]] std::uint64_t state_hash() const noexcept;

private:
    struct PendingCue {
        std::size_t chain_index = 0;     // index into chains_
        std::uint64_t deadline_tick = 0; // trigger tick + wait_ticks
    };

    // Validate the resolution key, resolve through the provider and validate
    // the descriptor. On failure returns nullopt and sets *error_out (the
    // provider's error is propagated unchanged; key/descriptor validation
    // errors are invalid_argument).
    std::optional<JCSoundDescriptor> resolve_request(const JCAudioPlayRequest &request,
                                                     JCError *error_out);

    // Route + bounded allocate + emit voice_reclaimed (when full) and
    // voice_started at `start_tick`. Caller must have resolved the descriptor
    // and checked capacity. Returns the new voice row.
    JCAudioVoice allocate_voice(const JCAudioPlayRequest &request, const JCSoundDescriptor &sound,
                                std::uint64_t start_tick, std::vector<JCAudioEvent> &events);

    // Internal play at an explicit start tick (cue steps fire at their
    // exact deadline, which may precede the current tick after an overshoot).
    // Emits into `events` and the retained log. On failure returns nullopt
    // and sets *error_out; the cue path reports it as cue_error, the public
    // play path as JCResult.
    std::optional<JCAudioVoice> play_at(const JCAudioPlayRequest &request, std::uint64_t start_tick,
                                        std::vector<JCAudioEvent> &events, JCError *error_out);

    void emit(JCAudioEventKind kind, std::uint64_t tick, std::vector<JCAudioEvent> &events,
              std::uint64_t voice_id, std::string_view sound_name, std::string_view chain_name,
              JCAudioBus bus, std::string_view detail = {});

    void append_to_log(const JCAudioEvent &event);

    static bool valid_resolution_key(const JCAudioPlayRequest &request, std::string *error_out);

    JCSoundProvider &provider_;
    std::size_t voice_capacity_ = kJcAudioDefaultVoiceCapacity;
    std::uint64_t tick_ = 0;
    std::uint64_t next_voice_id_ = 1; // 0 is the "no voice" sentinel
    std::uint64_t event_sequence_ = 0;
    std::uint64_t play_count_ = 0;
    std::uint64_t completed_count_ = 0;
    std::uint64_t reclaimed_count_ = 0;
    std::uint64_t stopped_count_ = 0;
    std::vector<JCAudioVoice> voices_; // allocation order (voice_id order)
    std::vector<JCAudioCueChain> chains_;
    std::vector<PendingCue> pending_cues_; // trigger order
    std::vector<JCAudioEvent> event_log_;  // bounded recent window
};

} // namespace just_godot
