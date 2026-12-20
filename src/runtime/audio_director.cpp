// AudioDirector — STEP 6 of docs/next-steps.md (M7 centralized audio mixer /
// director). Implementation of the pure-C++ seam declared in
// runtime/audio_director.hpp; see that header for the full contract, the
// provenance labels (NATIVE REIMPLEMENTATION for the director behavior,
// decoded for bank-backed sound metadata) and the deferred list (FMV audio,
// actual playback, the Godot bus/AudioStreamPlayer layer).
//
// Determinism (plan section 9.3): no wall clock, no randomness, no hidden
// globals; all state lives in vectors in allocation/emission order; the
// state hash is a canonical FNV-1a hash in fixed field order (the
// mission_runtime.cpp helper pattern, copied here file-locally).

#include "runtime/audio_director.hpp"

#include "mission/mission_runtime.hpp" // kMissionTicksPerSecond (fixed 120 Hz clock, plan 6.1)

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3; mission_runtime.cpp pattern) ---

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Stable section names; the order is part of the canonical state encoding.
constexpr const char *kHashSections[] = {
    "clock", "counters", "voices", "chains", "pending",
};
constexpr std::size_t kHashSectionCount = sizeof(kHashSections) / sizeof(kHashSections[0]);

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_bool(std::uint64_t &hash, bool value) noexcept {
    mix_byte(hash, value ? 1 : 0);
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// Floats hash their exact stored bits (deterministic inputs give identical
// bits; no canonicalization is invented).
void mix_float_bits(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "float bits must be 32-bit");
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

// Signed ints hash their C++20 two's-complement u32 pattern (bijective for
// the full int32 range; deterministic).
void mix_int(std::uint64_t &hash, std::int32_t value) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(value));
}

void mix_optional_attenuation(std::uint64_t &hash, const std::optional<JCAudioAttenuation> &value) {
    mix_bool(hash, value.has_value());
    if (value.has_value()) {
        mix_float_bits(hash, value->min_distance);
        mix_float_bits(hash, value->max_distance);
        mix_float_bits(hash, value->rolloff);
    }
}

// Structured error builder for director-level failures (provider errors are
// propagated unchanged by the callers).
JCError director_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "audio_director";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// Hashes one play request's fields; used by the chains section of
// state_hash().
void mix_request(std::uint64_t &hash, const JCAudioPlayRequest &request) {
    mix_text(hash, request.name);
    mix_u32(hash, request.bank_slot);
    mix_u32(hash, request.sample_index);
    mix_byte(hash, static_cast<std::uint8_t>(request.bus));
    mix_bool(hash, request.dimension.has_value());
    if (request.dimension.has_value()) {
        mix_byte(hash, static_cast<std::uint8_t>(*request.dimension));
    }
    mix_optional_attenuation(hash, request.attenuation);
    mix_int(hash, request.priority);
    mix_bool(hash, request.loop);
}

// Reclaim victim order (native interpretation, documented on JCAudioDirector
// and on JCAudioPlayRequest::priority): lowest priority first; ties earliest
// start tick; ties lowest voice id. A total order — no ties remain.
bool is_reclaim_victim(const JCAudioVoice &candidate, const JCAudioVoice &current) noexcept {
    if (candidate.priority != current.priority) {
        return candidate.priority < current.priority;
    }
    if (candidate.start_tick != current.start_tick) {
        return candidate.start_tick < current.start_tick;
    }
    return candidate.voice_id < current.voice_id;
}

} // namespace

// --- names ----------------------------------------------------------------------

const char *jc_audio_bus_name(JCAudioBus bus) noexcept {
    switch (bus) {
    case JCAudioBus::master:
        return "master";
    case JCAudioBus::sfx:
        return "sfx";
    case JCAudioBus::music:
        return "music";
    case JCAudioBus::dialogue:
        return "dialogue";
    }
    return "unknown";
}

const char *jc_audio_dimension_name(JCAudioDimension dimension) noexcept {
    switch (dimension) {
    case JCAudioDimension::world_3d:
        return "world_3d";
    case JCAudioDimension::ui_2d:
        return "ui_2d";
    }
    return "unknown";
}

const char *jc_audio_event_kind_name(JCAudioEventKind kind) noexcept {
    switch (kind) {
    case JCAudioEventKind::voice_started:
        return "voice_started";
    case JCAudioEventKind::voice_completed:
        return "voice_completed";
    case JCAudioEventKind::voice_reclaimed:
        return "voice_reclaimed";
    case JCAudioEventKind::voice_stopped:
        return "voice_stopped";
    case JCAudioEventKind::cue_started:
        return "cue_started";
    case JCAudioEventKind::cue_fired:
        return "cue_fired";
    case JCAudioEventKind::cue_error:
        return "cue_error";
    }
    return "unknown";
}

// --- duration / routing / mission-input helpers ------------------------------------

std::uint64_t jc_audio_duration_ticks(std::uint64_t frames, std::uint32_t rate) noexcept {
    if (rate == 0) {
        return 0; // defensive; play rejects a zero-rate descriptor
    }
    // llround — the same conversion the mission VM applies to timer delays
    // (mission_runtime.hpp: llround(seconds * kMissionTicksPerSecond)).
    // frames * 120 stays exact in IEEE double for every reachable frame
    // count (u32-scale banks).
    const double ticks =
        std::llround(static_cast<double>(frames) * static_cast<double>(kMissionTicksPerSecond) /
                     static_cast<double>(rate));
    if (ticks <= 0.0) {
        return 0;
    }
    return static_cast<std::uint64_t>(ticks);
}

JCAudioDimension jc_audio_default_dimension(JCAudioBus bus) noexcept {
    // Native interpretation (documented on jc_audio_default_dimension): sfx
    // are world sounds -> world_3d; music and UI are 2D; dialogue defaults
    // to ui_2d (player-centric radio reference chain), overridable per
    // request or via the descriptor's 3D block.
    switch (bus) {
    case JCAudioBus::sfx:
        return JCAudioDimension::world_3d;
    case JCAudioBus::master:
    case JCAudioBus::music:
    case JCAudioBus::dialogue:
        return JCAudioDimension::ui_2d;
    }
    return JCAudioDimension::ui_2d; // defensive: out-of-range bus
}

JCAudioRoute jc_audio_resolve_route(const JCAudioPlayRequest &request,
                                    const JCSoundDescriptor &sound) noexcept {
    JCAudioRoute route;
    route.bus = request.bus;
    route.dimension = request.dimension.has_value() ? *request.dimension
                                                    : jc_audio_default_dimension(request.bus);
    // Attenuation chain: request override, else the descriptor's 3D block,
    // else the docs' common authored case 10/100/1 (JCAudioAttenuation
    // defaults).
    if (request.attenuation.has_value()) {
        route.attenuation = *request.attenuation;
    } else if (sound.attenuation.has_value()) {
        route.attenuation = *sound.attenuation;
    } else {
        route.attenuation = JCAudioAttenuation{};
    }
    return route;
}

bool jc_audio_is_mission_input(JCAudioBus bus) noexcept {
    // Plan sections 6.1/8.1 + step 6: dialogue/music completion is mission
    // input, not cosmetic.
    return bus == JCAudioBus::dialogue || bus == JCAudioBus::music;
}

MissionToken jc_audio_completion_token(const JCAudioEvent &event) {
    MissionToken token;
    token.text = event.sound_name;
    token.origin = "audio_director";
    token.sequence = event.sequence;
    token.tick = event.tick;
    return token;
}

// --- bank-backed provider ------------------------------------------------------------

JCBankSoundProvider::JCBankSoundProvider(std::span<const SabBank> banks,
                                         std::span<const SobFile> sobs) noexcept
    : banks_(banks), sobs_(sobs) {}

namespace {

// Shared slot resolution for JCBankSoundProvider: the first bank (input
// order) whose header.bank_slot matches AND whose descriptor table holds the
// sample index (the same candidate rule as jc_resolve_sob_sounds). Returns
// the descriptor + matched bank, or an out_of_range JCError when no bank
// matches.
JCResult<std::pair<const SabDescriptor *, const SabBank *>>
bank_descriptor_for(std::span<const SabBank> banks, std::uint32_t bank_slot,
                    std::uint32_t sample_index) {
    for (const SabBank &bank : banks) {
        if (bank.header.bank_slot != bank_slot) {
            continue;
        }
        if (sample_index >= bank.descriptors.size()) {
            continue;
        }
        return JCResult<std::pair<const SabDescriptor *, const SabBank *>>::ok(
            {&bank.descriptors[sample_index], &bank});
    }
    JCError error;
    error.code = JCErrorCode::out_of_range;
    error.source = "CSW2";
    error.reason = "no bank with slot " + std::to_string(bank_slot) + " holds sample index " +
                   std::to_string(sample_index);
    return JCResult<std::pair<const SabDescriptor *, const SabBank *>>::err(std::move(error));
}

} // namespace

JCResult<JCSoundDescriptor> JCBankSoundProvider::resolve(std::uint32_t bank_slot,
                                                         std::uint32_t sample_index) {
    JCResult<std::pair<const SabDescriptor *, const SabBank *>> matched =
        bank_descriptor_for(banks_, bank_slot, sample_index);
    if (!matched) {
        return JCResult<JCSoundDescriptor>::err(std::move(matched.error()));
    }
    const SabDescriptor &sab = *matched.value().first;
    JCSoundDescriptor sound;
    // Banks carry no names (docs/decoding-reference.md section 9): the
    // deterministic key labels the slot-resolved sound for events/hashes.
    sound.name = "sab:" + std::to_string(bank_slot) + ":" + std::to_string(sample_index);
    sound.channels = sab.channels;
    sound.rate = sab.rate;
    sound.frames = sab.frame_count();
    // Shipped banks never store a loop point (docs section 9); a non-zero
    // stored loop point is the bank's own loop signal.
    sound.loops = sab.loop_start != 0 || sab.loop_end != 0;
    sound.attenuation = std::nullopt; // banks carry no 3D block
    sound.bank_slot = bank_slot;
    sound.sample_index = sample_index;
    sound.provenance = matched.value().second->provenance;
    return JCResult<JCSoundDescriptor>::ok(std::move(sound));
}

JCResult<JCSoundDescriptor> JCBankSoundProvider::resolve(std::string_view name) {
    for (const SobFile &sob : sobs_) {
        for (std::size_t index = 0; index < sob.objects.size(); ++index) {
            if (index >= sob.names.size() || sob.names[index] != name) {
                continue;
            }
            const SobObject &object = sob.objects[index];
            if (!object.is_playable() || object.sounds.empty()) {
                JCError error;
                error.code = JCErrorCode::out_of_range;
                error.source = "CTF2";
                error.reason = "sound object '" + std::string(name) + "' carries no sound item";
                return JCResult<JCSoundDescriptor>::err(std::move(error));
            }
            const SobSoundItem &item = object.sounds.front();
            JCResult<std::pair<const SabDescriptor *, const SabBank *>> matched =
                bank_descriptor_for(banks_, item.bank_slot, item.sample_index);
            if (!matched) {
                return JCResult<JCSoundDescriptor>::err(std::move(matched.error()));
            }
            const SabDescriptor &sab = *matched.value().first;
            JCSoundDescriptor sound;
            sound.name = std::string(name);
            sound.channels = sab.channels;
            sound.rate = sab.rate;
            sound.frames = sab.frame_count();
            sound.loops = item.loop_flag != 0;
            sound.bank_slot = item.bank_slot;
            sound.sample_index = item.sample_index;
            if (object.three_d.has_value()) {
                JCAudioAttenuation attenuation;
                attenuation.min_distance = object.three_d->min_distance;
                attenuation.max_distance = object.three_d->max_distance;
                attenuation.rolloff = object.three_d->rolloff;
                sound.attenuation = attenuation;
            }
            sound.provenance = matched.value().second->provenance;
            return JCResult<JCSoundDescriptor>::ok(std::move(sound));
        }
    }
    JCError error;
    error.code = JCErrorCode::out_of_range;
    error.source = "CTF2";
    error.reason = "no sound object named '" + std::string(name) + "'";
    return JCResult<JCSoundDescriptor>::err(std::move(error));
}

JCResult<std::span<const std::uint8_t>> JCBankSoundProvider::pcm(std::uint32_t bank_slot,
                                                                 std::uint32_t sample_index) {
    JCResult<std::pair<const SabDescriptor *, const SabBank *>> matched =
        bank_descriptor_for(banks_, bank_slot, sample_index);
    if (!matched) {
        return JCResult<std::span<const std::uint8_t>>::err(std::move(matched.error()));
    }
    const SabBank &bank = *matched.value().second;
    // The matched bank is the same bank the descriptor resolution picked, so
    // the descriptor index is sample_index by construction.
    const std::span<const std::uint8_t> payload = bank.payload(sample_index);
    if (payload.size() != matched.value().first->data_bytes) {
        JCError error;
        error.code = JCErrorCode::malformed;
        error.source = "CSW2";
        error.reason = "sample " + std::to_string(sample_index) + " of slot " +
                       std::to_string(bank_slot) +
                       " has a payload span shorter than its descriptor";
        return JCResult<std::span<const std::uint8_t>>::err(std::move(error));
    }
    return JCResult<std::span<const std::uint8_t>>::ok(payload);
}

// --- PCM clips and the clip cache (W10.1) ---------------------------------------------

std::uint64_t JCAudioClip::pcm_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (const std::uint8_t byte : pcm) {
        mix_byte(hash, byte);
    }
    return hash;
}

std::string JCAudioClipCache::key_for(const JCSoundDescriptor &sound) {
    if (sound.bank_slot != kJcNoBankSlot) {
        return "slot:" + std::to_string(sound.bank_slot) + ":" + std::to_string(sound.sample_index);
    }
    return "name:" + sound.name;
}

namespace {

JCError clip_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "audio_clip";
    error.reason = std::move(reason);
    return error;
}

} // namespace

JCResult<JCAudioClip> jc_build_audio_clip(JCSoundProvider &provider, JCAudioPcmSource &pcm_source,
                                          const JCAudioPlayRequest &request) {
    const bool name_set = !request.name.empty();
    const bool slot_set = request.bank_slot != kJcNoBankSlot;
    if (name_set == slot_set) {
        return JCResult<JCAudioClip>::err(clip_error(
            JCErrorCode::invalid_argument,
            name_set ? "play request sets both a name and a bank slot; exactly one key required"
                     : "play request sets neither a name nor a bank slot"));
    }

    JCResult<JCSoundDescriptor> resolved =
        name_set ? provider.resolve(std::string_view(request.name))
                 : provider.resolve(request.bank_slot, request.sample_index);
    if (!resolved) {
        return JCResult<JCAudioClip>::err(std::move(resolved.error()));
    }
    const JCSoundDescriptor &sound = resolved.value();
    if (sound.rate == 0) {
        return JCResult<JCAudioClip>::err(clip_error(
            JCErrorCode::malformed, "sound '" + sound.name + "' has a zero sample rate"));
    }
    if (sound.channels != 1 && sound.channels != 2) {
        return JCResult<JCAudioClip>::err(
            clip_error(JCErrorCode::unsupported,
                       "sound '" + sound.name + "' has " + std::to_string(sound.channels) +
                           " channels; the stream bridge supports mono/stereo only"));
    }
    if (sound.bank_slot == kJcNoBankSlot) {
        return JCResult<JCAudioClip>::err(
            clip_error(JCErrorCode::out_of_range,
                       "sound '" + sound.name + "' carries no bank reference; no PCM source key"));
    }

    JCResult<std::span<const std::uint8_t>> payload =
        pcm_source.pcm(sound.bank_slot, sound.sample_index);
    if (!payload) {
        return JCResult<JCAudioClip>::err(std::move(payload.error()));
    }
    const std::span<const std::uint8_t> bytes = payload.value();
    const std::uint64_t frame_bytes = 2ull * sound.channels;
    if (bytes.size() % frame_bytes != 0) {
        return JCResult<JCAudioClip>::err(
            clip_error(JCErrorCode::malformed, "sound '" + sound.name + "' payload size " +
                                                   std::to_string(bytes.size()) +
                                                   " is not a whole number of S16LE frames"));
    }
    const std::uint64_t frames = bytes.size() / frame_bytes;
    if (frames != sound.frames) {
        return JCResult<JCAudioClip>::err(clip_error(
            JCErrorCode::malformed, "sound '" + sound.name + "' descriptor frames " +
                                        std::to_string(sound.frames) +
                                        " disagree with payload frames " + std::to_string(frames)));
    }

    JCAudioClip clip;
    clip.name = sound.name;
    clip.channels = sound.channels;
    clip.rate = sound.rate;
    clip.frames = frames;
    clip.loops = request.loop || sound.loops;
    clip.pcm.assign(bytes.begin(), bytes.end());
    clip.provenance = sound.provenance;
    return JCResult<JCAudioClip>::ok(std::move(clip));
}

JCResult<const JCAudioClip *> JCAudioClipCache::get(JCSoundProvider &provider,
                                                    JCAudioPcmSource &pcm_source,
                                                    const JCAudioPlayRequest &request) {
    const bool name_set = !request.name.empty();
    const bool slot_set = request.bank_slot != kJcNoBankSlot;
    if (name_set == slot_set) {
        ++misses_;
        return JCResult<const JCAudioClip *>::err(clip_error(
            JCErrorCode::invalid_argument,
            name_set ? "play request sets both a name and a bank slot; exactly one key required"
                     : "play request sets neither a name nor a bank slot"));
    }
    JCResult<JCSoundDescriptor> resolved =
        name_set ? provider.resolve(std::string_view(request.name))
                 : provider.resolve(request.bank_slot, request.sample_index);
    if (!resolved) {
        ++misses_;
        return JCResult<const JCAudioClip *>::err(std::move(resolved.error()));
    }
    const std::string key = key_for(resolved.value());
    const auto existing = clips_.find(key);
    if (existing != clips_.end()) {
        ++hits_;
        return JCResult<const JCAudioClip *>::ok(&existing->second);
    }
    JCResult<JCAudioClip> built = jc_build_audio_clip(provider, pcm_source, request);
    if (!built) {
        ++misses_;
        return JCResult<const JCAudioClip *>::err(std::move(built.error()));
    }
    ++misses_;
    const auto inserted = clips_.emplace(key, std::move(built.value()));
    return JCResult<const JCAudioClip *>::ok(&inserted.first->second);
}

const JCAudioClip *JCAudioClipCache::find(std::string_view key) const noexcept {
    const auto it = clips_.find(std::string(key));
    return it == clips_.end() ? nullptr : &it->second;
}

// --- the director ---------------------------------------------------------------------

JCAudioDirector::JCAudioDirector(JCSoundProvider &provider, std::size_t voice_capacity)
    : provider_(provider), voice_capacity_(voice_capacity) {}

bool JCAudioDirector::valid_resolution_key(const JCAudioPlayRequest &request,
                                           std::string *error_out) {
    const bool name_set = !request.name.empty();
    const bool slot_set = request.bank_slot != kJcNoBankSlot;
    if (name_set && slot_set) {
        *error_out = "play request sets both a name and a bank slot; exactly one key required";
        return false;
    }
    if (!name_set && !slot_set) {
        *error_out = "play request sets no resolution key (name or bank slot)";
        return false;
    }
    return true;
}

void JCAudioDirector::emit(JCAudioEventKind kind, std::uint64_t tick,
                           std::vector<JCAudioEvent> &events, std::uint64_t voice_id,
                           std::string_view sound_name, std::string_view chain_name, JCAudioBus bus,
                           std::string_view detail) {
    JCAudioEvent event;
    event.kind = kind;
    event.tick = tick;
    event.sequence = event_sequence_++;
    event.voice_id = voice_id;
    event.sound_name = sound_name;
    event.chain_name = chain_name;
    event.bus = bus;
    event.detail = detail;
    events.push_back(event);
    append_to_log(event);
}

void JCAudioDirector::append_to_log(const JCAudioEvent &event) {
    event_log_.push_back(event);
    // Bounded inspection window: compact (drop the oldest half) past the cap.
    if (event_log_.size() > kJcAudioEventLogCapacity) {
        event_log_.erase(event_log_.begin(),
                         event_log_.begin() + static_cast<ptrdiff_t>(event_log_.size() / 2));
    }
}

std::optional<JCSoundDescriptor> JCAudioDirector::resolve_request(const JCAudioPlayRequest &request,
                                                                  JCError *error_out) {
    std::string key_error;
    if (!valid_resolution_key(request, &key_error)) {
        *error_out = director_error(JCErrorCode::invalid_argument, key_error);
        return std::nullopt;
    }
    // Resolve through the provider (errors propagate unchanged).
    JCResult<JCSoundDescriptor> resolved =
        request.name.empty() ? provider_.resolve(request.bank_slot, request.sample_index)
                             : provider_.resolve(request.name);
    if (!resolved) {
        *error_out = std::move(resolved.error());
        return std::nullopt;
    }
    JCSoundDescriptor sound = std::move(resolved.value());
    // Descriptor validation (a zero rate/channel descriptor cannot be timed
    // or played; malformed provider data is a director-level error).
    if (sound.rate == 0) {
        *error_out = director_error(JCErrorCode::invalid_argument,
                                    "sound descriptor '" + sound.name + "' has zero sample rate");
        return std::nullopt;
    }
    if (sound.channels == 0) {
        *error_out = director_error(JCErrorCode::invalid_argument,
                                    "sound descriptor '" + sound.name + "' has zero channels");
        return std::nullopt;
    }
    return sound;
}

JCAudioVoice JCAudioDirector::allocate_voice(const JCAudioPlayRequest &request,
                                             const JCSoundDescriptor &sound,
                                             std::uint64_t start_tick,
                                             std::vector<JCAudioEvent> &events) {
    // Route (bus id, 3D/2D, attenuation params — exposed as data).
    const JCAudioRoute route = jc_audio_resolve_route(request, sound);

    // Bounded allocation: when full, reclaim the lowest-priority voice (the
    // documented deterministic reclaim order: lowest priority, ties earliest
    // start tick, ties lowest voice id). The reclaim event precedes the
    // voice_started event.
    const std::uint64_t new_voice_id = next_voice_id_;
    if (voices_.size() >= voice_capacity_) {
        std::size_t victim = 0;
        for (std::size_t index = 1; index < voices_.size(); ++index) {
            if (is_reclaim_victim(voices_[index], voices_[victim])) {
                victim = index;
            }
        }
        const std::uint64_t victim_id = voices_[victim].voice_id;
        const std::string victim_sound = voices_[victim].sound_name;
        voices_.erase(voices_.begin() + static_cast<ptrdiff_t>(victim));
        reclaimed_count_++;
        emit(JCAudioEventKind::voice_reclaimed, start_tick, events, victim_id, victim_sound, {},
             route.bus,
             "reclaimed voice " + std::to_string(victim_id) + " to allocate voice " +
                 std::to_string(new_voice_id));
    }

    // Allocate the voice row and emit voice_started.
    const bool loops = request.loop || sound.loops;
    const std::uint64_t duration_ticks = jc_audio_duration_ticks(sound.frames, sound.rate);
    JCAudioVoice voice;
    voice.voice_id = new_voice_id;
    voice.sound_name = sound.name;
    voice.bus = route.bus;
    voice.dimension = route.dimension;
    voice.attenuation = route.attenuation;
    voice.priority = request.priority;
    voice.start_tick = start_tick;
    // Looped voices never complete on their own: end_tick == start_tick and
    // only stop/reclaim retire them (documented on JCAudioVoice).
    voice.end_tick = loops ? start_tick : start_tick + duration_ticks;
    voice.loops = loops;
    voice.channels = sound.channels;
    voice.rate = sound.rate;
    voice.frames = sound.frames;
    voice.duration_ticks = duration_ticks;
    voice.bank_slot = sound.bank_slot;
    voice.sample_index = sound.sample_index;
    voices_.push_back(voice);
    next_voice_id_++;
    play_count_++;
    emit(JCAudioEventKind::voice_started, start_tick, events, voice.voice_id, voice.sound_name, {},
         voice.bus);
    return voice;
}

std::optional<JCAudioVoice> JCAudioDirector::play_at(const JCAudioPlayRequest &request,
                                                     std::uint64_t start_tick,
                                                     std::vector<JCAudioEvent> &events,
                                                     JCError *error_out) {
    std::optional<JCSoundDescriptor> sound = resolve_request(request, error_out);
    if (!sound.has_value()) {
        return std::nullopt;
    }
    return allocate_voice(request, *sound, start_tick, events);
}

JCResult<JCAudioVoice> JCAudioDirector::play(const JCAudioPlayRequest &request) {
    if (voice_capacity_ == 0) {
        return JCResult<JCAudioVoice>::err(
            director_error(JCErrorCode::invalid_argument, "director voice capacity is zero"));
    }
    std::vector<JCAudioEvent> events;
    JCError error;
    std::optional<JCAudioVoice> voice = play_at(request, tick_, events, &error);
    if (!voice.has_value()) {
        return JCResult<JCAudioVoice>::err(std::move(error));
    }
    return JCResult<JCAudioVoice>::ok(std::move(*voice));
}

std::vector<JCAudioEvent> JCAudioDirector::stop_voice(std::uint64_t voice_id) {
    std::vector<JCAudioEvent> events;
    for (std::size_t index = 0; index < voices_.size(); ++index) {
        if (voices_[index].voice_id != voice_id) {
            continue;
        }
        const JCAudioVoice voice = voices_[index];
        voices_.erase(voices_.begin() + static_cast<ptrdiff_t>(index));
        stopped_count_++;
        emit(JCAudioEventKind::voice_stopped, tick_, events, voice.voice_id, voice.sound_name, {},
             voice.bus);
        return events;
    }
    return events; // unknown or already retired: idempotent-total, never an error
}

std::vector<JCAudioEvent> JCAudioDirector::stop_bus(JCAudioBus bus) {
    std::vector<JCAudioEvent> events;
    for (std::size_t index = 0; index < voices_.size();) {
        if (voices_[index].bus != bus) {
            ++index;
            continue;
        }
        const JCAudioVoice voice = voices_[index];
        voices_.erase(voices_.begin() + static_cast<ptrdiff_t>(index));
        stopped_count_++;
        emit(JCAudioEventKind::voice_stopped, tick_, events, voice.voice_id, voice.sound_name, {},
             voice.bus);
    }
    return events;
}

JCResult<std::vector<JCAudioEvent>> JCAudioDirector::advance_to_tick(std::uint64_t target) {
    if (target < tick_) {
        return JCResult<std::vector<JCAudioEvent>>::err(
            director_error(JCErrorCode::invalid_argument,
                           "advance_to_tick: target tick " + std::to_string(target) +
                               " is before the current tick " + std::to_string(tick_)));
    }
    tick_ = target;
    std::vector<JCAudioEvent> events;

    // 1. Due cue steps fire FIRST, in (deadline, insertion) order — a total,
    //    deterministic order. Each fires at its exact deadline tick (an
    //    overshooting advance does not shift the deadline), and a fired
    //    step whose sound ends at or before the target is reaped in this
    //    same pass (step 2 runs after the fires).
    std::vector<std::size_t> due;
    for (std::size_t index = 0; index < pending_cues_.size(); ++index) {
        if (pending_cues_[index].deadline_tick <= tick_) {
            due.push_back(index);
        }
    }
    std::sort(due.begin(), due.end(), [this](std::size_t lhs, std::size_t rhs) {
        if (pending_cues_[lhs].deadline_tick != pending_cues_[rhs].deadline_tick) {
            return pending_cues_[lhs].deadline_tick < pending_cues_[rhs].deadline_tick;
        }
        return lhs < rhs;
    });
    std::vector<bool> fired(pending_cues_.size(), false);
    for (const std::size_t index : due) {
        const JCAudioCueChain &chain = chains_[pending_cues_[index].chain_index];
        const std::uint64_t deadline = pending_cues_[index].deadline_tick;
        fired[index] = true;
        // Resolve B first so cue_fired is emitted only when B actually
        // plays; the play events (voice_reclaimed?/voice_started) follow
        // cue_fired in both the returned stream and the retained log.
        JCError error;
        std::optional<JCSoundDescriptor> sound = resolve_request(chain.second, &error);
        if (!sound.has_value()) {
            emit(JCAudioEventKind::cue_error, deadline, events, 0, {}, chain.name, chain.first.bus,
                 "second sound failed to play: " + error.reason);
            continue;
        }
        emit(JCAudioEventKind::cue_fired, deadline, events, 0, {}, chain.name, chain.second.bus);
        allocate_voice(chain.second, *sound, deadline, events);
    }
    if (!due.empty()) {
        std::vector<PendingCue> remaining;
        for (std::size_t index = 0; index < pending_cues_.size(); ++index) {
            if (!fired[index]) {
                remaining.push_back(pending_cues_[index]);
            }
        }
        pending_cues_.swap(remaining);
    }

    // 2. Reap finished one-shot voices in voice_id order. The completion
    //    event carries the EXACT end tick (start + duration), even when this
    //    advance overshoots it.
    for (std::size_t index = 0; index < voices_.size();) {
        const JCAudioVoice &voice = voices_[index];
        if (!voice.loops && voice.end_tick <= tick_) {
            emit(JCAudioEventKind::voice_completed, voice.end_tick, events, voice.voice_id,
                 voice.sound_name, {}, voice.bus);
            completed_count_++;
            voices_.erase(voices_.begin() + static_cast<ptrdiff_t>(index));
            continue;
        }
        ++index;
    }

    return JCResult<std::vector<JCAudioEvent>>::ok(std::move(events));
}

JCResult<JCAudioCueChain> JCAudioDirector::register_cue_chain(JCAudioCueChain chain) {
    if (chain.name.empty()) {
        return JCResult<JCAudioCueChain>::err(
            director_error(JCErrorCode::invalid_argument, "cue chain name is empty"));
    }
    for (const JCAudioCueChain &existing : chains_) {
        if (existing.name == chain.name) {
            return JCResult<JCAudioCueChain>::err(
                director_error(JCErrorCode::invalid_argument,
                               "cue chain name '" + chain.name + "' is already registered"));
        }
    }
    if (chain.trigger.empty()) {
        return JCResult<JCAudioCueChain>::err(director_error(
            JCErrorCode::invalid_argument, "cue chain '" + chain.name + "' has an empty trigger"));
    }
    std::string key_error;
    if (!valid_resolution_key(chain.first, &key_error)) {
        return JCResult<JCAudioCueChain>::err(
            director_error(JCErrorCode::invalid_argument,
                           "cue chain '" + chain.name + "' first sound: " + key_error));
    }
    if (!valid_resolution_key(chain.second, &key_error)) {
        return JCResult<JCAudioCueChain>::err(
            director_error(JCErrorCode::invalid_argument,
                           "cue chain '" + chain.name + "' second sound: " + key_error));
    }
    chains_.push_back(std::move(chain));
    return JCResult<JCAudioCueChain>::ok(chains_.back());
}

std::vector<JCAudioEvent> JCAudioDirector::fire_cue_trigger(std::string_view trigger) {
    std::vector<JCAudioEvent> events;
    for (std::size_t index = 0; index < chains_.size(); ++index) {
        const JCAudioCueChain &chain = chains_[index];
        if (chain.trigger != trigger) {
            continue;
        }
        emit(JCAudioEventKind::cue_started, tick_, events, 0, {}, chain.name, chain.first.bus);
        JCError error;
        std::optional<JCAudioVoice> voice = play_at(chain.first, tick_, events, &error);
        if (voice.has_value()) {
            pending_cues_.push_back(PendingCue{index, tick_ + chain.wait_ticks});
        } else {
            // Unresolvable A: abort this chain with cue_error; B never plays.
            emit(JCAudioEventKind::cue_error, tick_, events, 0, {}, chain.name, chain.first.bus,
                 "first sound failed to play: " + error.reason);
        }
    }
    return events;
}

std::uint64_t JCAudioDirector::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (std::size_t section = 0; section < kHashSectionCount; ++section) {
        mix_text(hash, kHashSections[section]);
        switch (section) {
        case 0: { // clock
            mix_u64(hash, tick_);
            mix_u64(hash, next_voice_id_);
            mix_u64(hash, event_sequence_);
            mix_u64(hash, voice_capacity_);
            break;
        }
        case 1: { // counters
            mix_u64(hash, play_count_);
            mix_u64(hash, completed_count_);
            mix_u64(hash, reclaimed_count_);
            mix_u64(hash, stopped_count_);
            break;
        }
        case 2: { // voices (allocation order)
            mix_u64(hash, voices_.size());
            for (const JCAudioVoice &voice : voices_) {
                mix_u64(hash, voice.voice_id);
                mix_text(hash, voice.sound_name);
                mix_byte(hash, static_cast<std::uint8_t>(voice.bus));
                mix_byte(hash, static_cast<std::uint8_t>(voice.dimension));
                mix_int(hash, voice.priority);
                mix_u64(hash, voice.start_tick);
                mix_u64(hash, voice.end_tick);
                mix_bool(hash, voice.loops);
                mix_u32(hash, voice.channels);
                mix_u32(hash, voice.rate);
                mix_u64(hash, voice.frames);
                mix_u64(hash, voice.duration_ticks);
                mix_u32(hash, voice.bank_slot);
                mix_u32(hash, voice.sample_index);
                mix_float_bits(hash, voice.attenuation.min_distance);
                mix_float_bits(hash, voice.attenuation.max_distance);
                mix_float_bits(hash, voice.attenuation.rolloff);
            }
            break;
        }
        case 3: { // chains (registration order)
            mix_u64(hash, chains_.size());
            for (const JCAudioCueChain &chain : chains_) {
                mix_text(hash, chain.name);
                mix_text(hash, chain.trigger);
                mix_u64(hash, chain.wait_ticks);
                mix_request(hash, chain.first);
                mix_request(hash, chain.second);
            }
            break;
        }
        case 4: { // pending cue steps (trigger order)
            mix_u64(hash, pending_cues_.size());
            for (const PendingCue &pending : pending_cues_) {
                mix_u64(hash, pending.chain_index);
                mix_u64(hash, pending.deadline_tick);
            }
            break;
        }
        default:
            break;
        }
    }
    return hash;
}

} // namespace just_godot
