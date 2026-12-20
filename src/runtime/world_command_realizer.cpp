#include "runtime/world_command_realizer.hpp"

#include <cstring>
#include <string>
#include <utility>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as world_command_consumer.cpp and spawn_sink.cpp:
// length-prefixed complete strings, fixed field order, floats hashed by
// IEEE-754 bit pattern, no hash-container iteration order. The helpers are
// file-local by design — the seams do not share a hash utility.

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Canonical section names (mixed first; the order is part of the encoding).
constexpr const char *kReportSection = "jc_world_command_realizer_report";
constexpr const char *kRealizerSection = "jc_world_command_realizer";

// Structured-error source label (the seam name, not a file path).
constexpr const char *kErrorSource = "world_command_realizer";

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

void mix_i32(std::uint64_t &hash, std::int32_t value) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(value));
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

// Floats hash by IEEE-754 bit pattern (plan 9.3): no rounding, no epsilon,
// identical inputs identical bits.
void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

void mix_error(std::uint64_t &hash, const JCError &error) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(error.code));
    mix_text(hash, error.source);
    mix_u64(hash, error.offset);
    mix_text(hash, error.reason);
}

// The routed request section (present flag then the full request fields;
// fixed field order).
void mix_request(std::uint64_t &hash, const std::optional<JCAudioPlayRequest> &request) noexcept {
    mix_bool(hash, request.has_value());
    if (!request.has_value()) {
        return;
    }
    const JCAudioPlayRequest &value = *request;
    mix_text(hash, value.name);
    mix_u32(hash, value.bank_slot);
    mix_u32(hash, value.sample_index);
    mix_u32(hash, static_cast<std::uint32_t>(value.bus));
    mix_bool(hash, value.dimension.has_value());
    if (value.dimension.has_value()) {
        mix_u32(hash, static_cast<std::uint32_t>(*value.dimension));
    }
    mix_bool(hash, value.attenuation.has_value());
    if (value.attenuation.has_value()) {
        mix_f32(hash, value.attenuation->min_distance);
        mix_f32(hash, value.attenuation->max_distance);
        mix_f32(hash, value.attenuation->rolloff);
    }
    mix_i32(hash, value.priority);
    mix_bool(hash, value.loop);
}

void mix_voice_id(std::uint64_t &hash, const std::optional<std::uint64_t> &voice_id) noexcept {
    mix_bool(hash, voice_id.has_value());
    if (voice_id.has_value()) {
        mix_u64(hash, *voice_id);
    }
}

// Builds a structured invalid_argument error for the register_* setters.
JCError invalid_argument_error(std::string reason) {
    JCError error;
    error.code = JCErrorCode::invalid_argument;
    error.source = kErrorSource;
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

} // namespace

const char *jc_world_command_sink_name(JCWorldCommandSinkId sink) noexcept {
    switch (sink) {
    case JCWorldCommandSinkId::audio:
        return "audio";
    case JCWorldCommandSinkId::music:
        return "music";
    case JCWorldCommandSinkId::hud:
        return "hud";
    case JCWorldCommandSinkId::teleport:
        return "teleport";
    case JCWorldCommandSinkId::checkpoint:
        return "checkpoint";
    case JCWorldCommandSinkId::movie:
        return "movie";
    case JCWorldCommandSinkId::status:
        return "status";
    case JCWorldCommandSinkId::enable_actor:
        return "enable_actor";
    }
    return "unknown";
}

const char *jc_world_command_audio_status_name(JCWorldCommandAudioStatus status) noexcept {
    switch (status) {
    case JCWorldCommandAudioStatus::played:
        return "played";
    case JCWorldCommandAudioStatus::unmapped:
        return "unmapped";
    case JCWorldCommandAudioStatus::error:
        return "error";
    }
    return "unknown";
}

const char *jc_world_command_music_status_name(JCWorldCommandMusicStatus status) noexcept {
    switch (status) {
    case JCWorldCommandMusicStatus::started:
        return "started";
    case JCWorldCommandMusicStatus::stopped:
        return "stopped";
    case JCWorldCommandMusicStatus::unmapped:
        return "unmapped";
    case JCWorldCommandMusicStatus::skipped:
        return "skipped";
    case JCWorldCommandMusicStatus::error:
        return "error";
    }
    return "unknown";
}

const char *jc_world_command_teleport_target_name(JCWorldCommandTeleportTarget target) noexcept {
    switch (target) {
    case JCWorldCommandTeleportTarget::player:
        return "player";
    case JCWorldCommandTeleportTarget::vehicle:
        return "vehicle";
    }
    return "unknown";
}

std::uint64_t JCWorldCommandRealizationReport::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kReportSection);

    // Call log: invocation order.
    mix_u64(hash, calls.size());
    for (const JCWorldCommandSinkCall &call : calls) {
        mix_u32(hash, static_cast<std::uint32_t>(call.sink));
        mix_u64(hash, call.effect_sequence);
        mix_u64(hash, call.tick);
    }

    // Audio entries.
    mix_u64(hash, audio.size());
    for (const JCWorldCommandAudioEntry &entry : audio) {
        mix_text(hash, entry.effect.subject);
        mix_u64(hash, entry.effect.tick);
        mix_u64(hash, entry.effect.sequence);
        mix_u32(hash, static_cast<std::uint32_t>(entry.status));
        mix_request(hash, entry.request);
        mix_voice_id(hash, entry.voice_id);
        mix_bool(hash, entry.error.has_value());
        if (entry.error.has_value()) {
            mix_error(hash, *entry.error);
        }
    }

    // Music entries.
    mix_u64(hash, music.size());
    for (const JCWorldCommandMusicEntry &entry : music) {
        mix_u32(hash, static_cast<std::uint32_t>(entry.effect.action));
        mix_text(hash, entry.effect.subject);
        mix_u64(hash, entry.effect.tick);
        mix_u64(hash, entry.effect.sequence);
        mix_u32(hash, static_cast<std::uint32_t>(entry.status));
        mix_request(hash, entry.request);
        mix_voice_id(hash, entry.voice_id);
        mix_bool(hash, entry.error.has_value());
        if (entry.error.has_value()) {
            mix_error(hash, *entry.error);
        }
    }

    // HUD entries.
    mix_u64(hash, hud.size());
    for (const JCWorldCommandHudEntry &entry : hud) {
        mix_text(hash, entry.effect.subject);
        mix_u64(hash, entry.effect.tick);
        mix_u64(hash, entry.effect.sequence);
        mix_bool(hash, entry.effect.enabled);
        mix_bool(hash, entry.hud_visible_after);
    }

    // Status entries.
    mix_u64(hash, status.size());
    for (const JCWorldCommandStatusEntry &entry : status) {
        mix_u32(hash, static_cast<std::uint32_t>(entry.effect.effect));
        mix_bool(hash, entry.effect.enabled);
        mix_u64(hash, entry.effect.tick);
        mix_u64(hash, entry.effect.sequence);
        mix_bool(hash, entry.rico_vulnerable_after);
        mix_bool(hash, entry.ai_sighted_after);
    }

    // Teleport entries.
    mix_u64(hash, teleport.size());
    for (const JCWorldCommandTeleportEntry &entry : teleport) {
        mix_text(hash, entry.effect.subject);
        mix_u64(hash, entry.effect.tick);
        mix_u64(hash, entry.effect.sequence);
        mix_bool(hash, entry.effect.has_position);
        mix_f32(hash, entry.effect.position_x);
        mix_f32(hash, entry.effect.position_y);
        mix_f32(hash, entry.effect.position_z);
        mix_bool(hash, entry.point.has_value());
        if (entry.point.has_value()) {
            mix_f32(hash, entry.point->x);
            mix_f32(hash, entry.point->y);
            mix_f32(hash, entry.point->z);
            mix_u32(hash, static_cast<std::uint32_t>(entry.point->target));
            mix_u64(hash, entry.point->spawn_index);
        }
    }

    // Checkpoint request records.
    mix_u64(hash, checkpoints.size());
    for (const JCCheckpointEffect &effect : checkpoints) {
        mix_u64(hash, effect.tick);
        mix_u64(hash, effect.sequence);
        mix_text(hash, effect.subject);
    }

    // Movie queue records.
    mix_u64(hash, movies.size());
    for (const JCMovieEffect &effect : movies) {
        mix_text(hash, effect.subject);
        mix_u64(hash, effect.tick);
        mix_u64(hash, effect.sequence);
        mix_bool(hash, effect.enabled);
    }

    // enable_actor request records.
    mix_u64(hash, enable_actor.size());
    for (const JCEnableActorEffect &effect : enable_actor) {
        mix_text(hash, effect.subject);
        mix_u64(hash, effect.tick);
        mix_u64(hash, effect.sequence);
        mix_bool(hash, effect.enabled);
    }

    return hash;
}

JCWorldCommandSinks jc_compose_world_command_sinks(JCWorldCommandSinks base,
                                                   JCWorldCommandSinks overlay) {
    // Overlay wins where non-empty; empty overlay callbacks leave the base
    // registration untouched (the documented composition rule).
    if (overlay.on_spawn) {
        base.on_spawn = std::move(overlay.on_spawn);
    }
    if (overlay.on_audio) {
        base.on_audio = std::move(overlay.on_audio);
    }
    if (overlay.on_music) {
        base.on_music = std::move(overlay.on_music);
    }
    if (overlay.on_hud) {
        base.on_hud = std::move(overlay.on_hud);
    }
    if (overlay.on_teleport) {
        base.on_teleport = std::move(overlay.on_teleport);
    }
    if (overlay.on_checkpoint) {
        base.on_checkpoint = std::move(overlay.on_checkpoint);
    }
    if (overlay.on_movie) {
        base.on_movie = std::move(overlay.on_movie);
    }
    if (overlay.on_invulnerability) {
        base.on_invulnerability = std::move(overlay.on_invulnerability);
    }
    if (overlay.on_enable_actor) {
        base.on_enable_actor = std::move(overlay.on_enable_actor);
    }
    return base;
}

JCWorldCommandRealizer::JCWorldCommandRealizer(JCAudioDirector &audio) noexcept : audio_(audio) {}

JCResult<std::size_t>
JCWorldCommandRealizer::register_audio_mapping(JCWorldCommandAudioMapping mapping) {
    if (mapping.sound.empty()) {
        return JCResult<std::size_t>::err(
            invalid_argument_error("audio mapping carries an empty sound name"));
    }
    if (!mapping.resolve_by_name && mapping.bank_slot == kJcNoBankSlot) {
        return JCResult<std::size_t>::err(invalid_argument_error(
            "audio mapping for '" + mapping.sound +
            "' carries no bank slot: resolution is by bank slot, never filename "
            "(decoding-reference section 9); set resolve_by_name for a name key"));
    }
    for (std::size_t i = 0; i < audio_mappings_.size(); ++i) {
        if (audio_mappings_[i].sound == mapping.sound) {
            return JCResult<std::size_t>::err(invalid_argument_error(
                "audio mapping for '" + mapping.sound + "' is already registered"));
        }
    }
    audio_mappings_.push_back(std::move(mapping));
    return JCResult<std::size_t>::ok(audio_mappings_.size() - 1);
}

JCResult<std::size_t>
JCWorldCommandRealizer::register_teleport_point(JCWorldCommandTeleportPoint point) {
    if (point.subject.empty()) {
        return JCResult<std::size_t>::err(
            invalid_argument_error("teleport point carries an empty subject"));
    }
    if (point.target == JCWorldCommandTeleportTarget::vehicle) {
        if (point.spawn_index == kInvalidSpawnIndex) {
            return JCResult<std::size_t>::err(invalid_argument_error(
                "vehicle teleport point '" + point.subject +
                "' names no spawn index: the registry is the identity authority"));
        }
    } else if (point.spawn_index != kInvalidSpawnIndex) {
        return JCResult<std::size_t>::err(invalid_argument_error(
            "player teleport point '" + point.subject +
            "' names a spawn index: only a vehicle target moves a registry actor"));
    }
    for (std::size_t i = 0; i < teleport_points_.size(); ++i) {
        if (teleport_points_[i].subject == point.subject) {
            return JCResult<std::size_t>::err(invalid_argument_error(
                "teleport point for '" + point.subject + "' is already registered"));
        }
    }
    teleport_points_.push_back(std::move(point));
    return JCResult<std::size_t>::ok(teleport_points_.size() - 1);
}

JCWorldCommandSinks JCWorldCommandRealizer::sinks() {
    JCWorldCommandSinks sinks;
    // The eight remaining sinks are wired; on_spawn stays unregistered — the
    // spawn sink's job (spawn_sink.hpp). Compose both with
    // jc_compose_world_command_sinks.
    sinks.on_audio = [this](const JCAudioEffect &effect) {
        on_audio(effect);
    };
    sinks.on_music = [this](const JCMusicEffect &effect) {
        on_music(effect);
    };
    sinks.on_hud = [this](const JCHudEffect &effect) {
        on_hud(effect);
    };
    sinks.on_teleport = [this](const JCTeleportEffect &effect) {
        on_teleport(effect);
    };
    sinks.on_checkpoint = [this](const JCCheckpointEffect &effect) {
        on_checkpoint(effect);
    };
    sinks.on_movie = [this](const JCMovieEffect &effect) {
        on_movie(effect);
    };
    sinks.on_invulnerability = [this](const JCStatusEffect &effect) {
        on_status(effect);
    };
    sinks.on_enable_actor = [this](const JCEnableActorEffect &effect) {
        on_enable_actor(effect);
    };
    return sinks;
}

std::optional<JCWorldCommandTeleportPoint>
JCWorldCommandRealizer::latest_teleport_destination() const noexcept {
    // The LAST consumed teleport request wins (it supersedes earlier ones):
    // its resolved position, or nullopt when it matched no registered point.
    if (report_.teleport.empty()) {
        return std::nullopt;
    }
    return report_.teleport.back().point;
}

std::vector<MissionToken>
JCWorldCommandRealizer::audio_mission_input_tokens(std::span<const JCAudioEvent> events) const {
    std::vector<MissionToken> tokens;
    for (const JCAudioEvent &event : events) {
        if (event.kind != JCAudioEventKind::voice_completed) {
            continue;
        }
        if (!jc_audio_is_mission_input(event.bus)) {
            continue; // SFX/master completions are decorative, not mission input
        }
        tokens.push_back(jc_audio_completion_token(event));
    }
    return tokens;
}

std::uint64_t JCWorldCommandRealizer::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kRealizerSection);
    mix_u64(hash, report_.state_hash());
    // Transient flags after the report (fixed order; current state, not
    // report content).
    mix_bool(hash, flags_.hud_visible);
    mix_bool(hash, flags_.rico_vulnerable);
    mix_bool(hash, flags_.ai_sighted);
    return hash;
}

const JCWorldCommandAudioMapping *
JCWorldCommandRealizer::find_audio_mapping(std::string_view sound) const noexcept {
    for (const JCWorldCommandAudioMapping &mapping : audio_mappings_) {
        if (mapping.sound == sound) {
            return &mapping;
        }
    }
    return nullptr;
}

const JCWorldCommandTeleportPoint *
JCWorldCommandRealizer::find_teleport_point(std::string_view subject) const noexcept {
    for (const JCWorldCommandTeleportPoint &point : teleport_points_) {
        if (point.subject == subject) {
            return &point;
        }
    }
    return nullptr;
}

bool JCWorldCommandRealizer::director_holds_voice(std::uint64_t voice_id) const noexcept {
    for (const JCAudioVoice &voice : audio_.voices()) {
        if (voice.voice_id == voice_id) {
            return true;
        }
    }
    return false;
}

JCAudioPlayRequest JCWorldCommandRealizer::build_request(const JCWorldCommandAudioMapping &mapping,
                                                         JCAudioBus bus) const {
    JCAudioPlayRequest request;
    if (mapping.resolve_by_name) {
        // W10.4: key A, the `.sob` object name. The provider resolves it to its
        // first sound item (carrying the 3D block and loop flag).
        request.name = mapping.sound;
        request.bank_slot = kJcNoBankSlot;
        request.sample_index = 0;
    } else {
        // Resolution key A stays empty: the key is exactly B (bank slot +
        // sample index — resolution is by bank slot, never filename).
        request.name.clear();
        request.bank_slot = mapping.bank_slot;
        request.sample_index = mapping.sample_index;
    }
    request.bus = bus;
    request.priority = mapping.priority;
    request.loop = mapping.loop;
    // dimension/attenuation stay nullopt: the director's per-bus default
    // dimension and the request/descriptor/default attenuation chain apply.
    return request;
}

void JCWorldCommandRealizer::on_audio(const JCAudioEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::audio;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    JCWorldCommandAudioEntry entry;
    entry.effect = effect;
    const JCWorldCommandAudioMapping *mapping = find_audio_mapping(effect.subject);
    if (mapping == nullptr) {
        // No mapping for the subject: a labelled configuration gap. The
        // director is NOT touched (resolution is by bank slot, never by a
        // guessed name), and the effect stays recorded — nothing is dropped.
        entry.status = JCWorldCommandAudioStatus::unmapped;
        report_.audio.push_back(std::move(entry));
        return;
    }
    entry.request = build_request(*mapping, mapping->bus);
    const JCResult<JCAudioVoice> played = audio_.play(*entry.request);
    if (played.has_value()) {
        entry.status = JCWorldCommandAudioStatus::played;
        entry.voice_id = played.value().voice_id;
    } else {
        // The director's structured failure is carried unchanged (an invalid
        // request shape, a zero-capacity director, or the provider's
        // resolution error).
        entry.status = JCWorldCommandAudioStatus::error;
        entry.error = played.error();
    }
    report_.audio.push_back(std::move(entry));
}

void JCWorldCommandRealizer::on_music(const JCMusicEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::music;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    JCWorldCommandMusicEntry entry;
    entry.effect = effect;

    if (effect.action == JCMusicAction::start) {
        const JCWorldCommandAudioMapping *mapping = find_audio_mapping(effect.subject);
        if (mapping == nullptr) {
            entry.status = JCWorldCommandMusicStatus::unmapped;
            report_.music.push_back(std::move(entry));
            return;
        }
        // Replace semantics: the mission VM's music start replaces the
        // current track (mission_runtime.cpp apply_music), so a still-active
        // tracked music voice is stopped before the new one plays — the
        // director must not layer two music voices.
        if (music_voice_id_.has_value() && director_holds_voice(*music_voice_id_)) {
            audio_.stop_voice(*music_voice_id_);
        }
        music_voice_id_.reset();
        music_subject_.clear();

        entry.request = build_request(*mapping, JCAudioBus::music); // music bus forced
        const JCResult<JCAudioVoice> played = audio_.play(*entry.request);
        if (played.has_value()) {
            entry.status = JCWorldCommandMusicStatus::started;
            entry.voice_id = played.value().voice_id;
            music_voice_id_ = played.value().voice_id;
            music_subject_ = effect.subject;
        } else {
            entry.status = JCWorldCommandMusicStatus::error;
            entry.error = played.error();
        }
        report_.music.push_back(std::move(entry));
        return;
    }

    // Stop (and the reserved switch_ action, treated as a stop of the tracked
    // voice — the current VM expresses a switch as stop+start; the 8.2
    // named-asset rule: a stop clears only the asset it names).
    if (!music_voice_id_.has_value() || music_subject_ != effect.subject ||
        !director_holds_voice(*music_voice_id_)) {
        // No tracked music, the subject does not name the active asset, or
        // the tracked voice already retired (completed/reclaimed/stopped):
        // a documented skip, never an error and never a wrong-track stop.
        entry.status = JCWorldCommandMusicStatus::skipped;
        report_.music.push_back(std::move(entry));
        return;
    }
    audio_.stop_voice(*music_voice_id_);
    entry.status = JCWorldCommandMusicStatus::stopped;
    entry.voice_id = *music_voice_id_;
    music_voice_id_.reset();
    music_subject_.clear();
    report_.music.push_back(std::move(entry));
}

void JCWorldCommandRealizer::on_hud(const JCHudEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::hud;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    // The effect asserts the HUD state (W5.3: show_hud true, hide_hud false).
    // The subject (the HUD message/action identifier) is recorded verbatim for
    // the deferred HUD root.
    flags_.hud_visible = effect.enabled;
    hud_subject_ = effect.subject;
    JCWorldCommandHudEntry entry;
    entry.effect = effect;
    entry.hud_visible_after = flags_.hud_visible;
    report_.hud.push_back(std::move(entry));
}

void JCWorldCommandRealizer::on_teleport(const JCTeleportEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::teleport;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    // Resolve the position: the command's own decoded payload wins (W5.3
    // CTeleport); otherwise an injected teleport point matching the subject
    // (the pre-W5.3 configuration seam). Never fabricated. The target and the
    // vehicle spawn index always come from the registered point when one
    // matches (W5.6): the command payload carries no target kind.
    JCWorldCommandTeleportEntry entry;
    entry.effect = effect;
    const JCWorldCommandTeleportPoint *registered = find_teleport_point(effect.subject);
    if (effect.has_position) {
        JCWorldCommandTeleportPoint point;
        point.subject = effect.subject;
        point.x = effect.position_x;
        point.y = effect.position_y;
        point.z = effect.position_z;
        if (registered != nullptr) {
            point.target = registered->target;
            point.spawn_index = registered->spawn_index;
        }
        entry.point = point;
    } else if (registered != nullptr) {
        entry.point = *registered;
    }
    report_.teleport.push_back(std::move(entry));
}

void JCWorldCommandRealizer::on_checkpoint(const JCCheckpointEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::checkpoint;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    // Record the request at its command tick for the deferred step-11
    // save/restore service (fixed-step boundary); never saved/restored here.
    report_.checkpoints.push_back(effect);
}

void JCWorldCommandRealizer::on_movie(const JCMovieEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::movie;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    // Append to the movie queue (tick + movie id) for the deferred step-10
    // FMV playback; never played here. The seam state records the last
    // request: a play names the movie, a stop clears the play flag but keeps
    // the subject for the label (W11 consumes the queue).
    if (effect.enabled) {
        movie_state_.play_requested = true;
        movie_state_.subject = effect.subject;
        ++movie_state_.queued;
    } else {
        movie_state_.play_requested = false;
        ++movie_state_.stopped;
    }
    report_.movies.push_back(effect);
}

void JCWorldCommandRealizer::on_status(const JCStatusEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::status;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    // Native mapping (documented on JCWorldCommandStatusEntry): the command
    // kinds assert the state (enabled true from the consumer); the
    // enabled=false arm is the off variant the future kinds will carry.
    if (effect.effect == JCStatusEffectKind::invulnerability) {
        flags_.rico_vulnerable = !effect.enabled; // invulnerable_rico
    } else {
        flags_.ai_sighted = !effect.enabled; // ai_blind_all
    }
    JCWorldCommandStatusEntry entry;
    entry.effect = effect;
    entry.rico_vulnerable_after = flags_.rico_vulnerable;
    entry.ai_sighted_after = flags_.ai_sighted;
    report_.status.push_back(std::move(entry));
}

void JCWorldCommandRealizer::on_enable_actor(const JCEnableActorEffect &effect) {
    JCWorldCommandSinkCall call;
    call.sink = JCWorldCommandSinkId::enable_actor;
    call.effect_sequence = effect.sequence;
    call.tick = effect.tick;
    report_.calls.push_back(call);

    // Retain/forward: the request is recorded for the future registry/actor
    // wiring; nothing is dropped and nothing is realized early (the consumer
    // keeps the effect in its own list regardless).
    report_.enable_actor.push_back(effect);
}

} // namespace just_godot
