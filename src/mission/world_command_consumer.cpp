#include "mission/world_command_consumer.hpp"

#include <cstring>
#include <utility>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as mission_runtime.cpp: length-prefixed complete strings,
// fixed section order, no hash-container iteration order. The helpers are
// file-local by design — the mission seams do not share a hash utility.

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Stable section names; the order is part of the canonical state encoding.
constexpr const char *kHashSections[] = {
    "consumed",    "spawns", "audio",  "music",        "hud",       "teleport",
    "checkpoints", "movies", "status", "enable_actor", "unhandled",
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

// Floats by IEEE-754 bit pattern (deterministic for identical inputs).
void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

// Maps a spawn WorldCommandKind to its spawn kind. Only the three spawn
// enumerators are routed here by consume(); the default arm keeps the helper
// total (agent is the documented fallback and is unreachable from consume()).
JCSpawnKind spawn_kind_of(WorldCommandKind kind) noexcept {
    switch (kind) {
    case WorldCommandKind::spawn_vehicle:
        return JCSpawnKind::vehicle;
    case WorldCommandKind::spawn_object:
        return JCSpawnKind::object;
    case WorldCommandKind::spawn_agent:
        break;
    default:
        break;
    }
    return JCSpawnKind::agent;
}

} // namespace

JCWorldCommandConsumer::JCWorldCommandConsumer(JCWorldCommandSinks sinks)
    : sinks_(std::move(sinks)) {}

void JCWorldCommandConsumer::consume(const WorldCommand &command) {
    ++consumed_;
    switch (command.kind) {
    case WorldCommandKind::spawn_agent:
    case WorldCommandKind::spawn_vehicle:
    case WorldCommandKind::spawn_object: {
        JCSpawnEffect effect;
        effect.spawn_kind = spawn_kind_of(command.kind);
        effect.subject = command.subject;
        effect.source_object = command.source_object;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        effect.has_position = command.has_position;
        effect.position_x = command.position_x;
        effect.position_y = command.position_y;
        effect.position_z = command.position_z;
        spawns_.push_back(effect);
        if (sinks_.on_spawn) {
            sinks_.on_spawn(effect);
        }
        break;
    }
    case WorldCommandKind::play_audio: {
        JCAudioEffect effect;
        effect.subject = command.subject;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        audio_.push_back(effect);
        if (sinks_.on_audio) {
            sinks_.on_audio(effect);
        }
        break;
    }
    case WorldCommandKind::start_music:
    case WorldCommandKind::stop_music: {
        JCMusicEffect effect;
        effect.action = command.kind == WorldCommandKind::start_music ? JCMusicAction::start
                                                                      : JCMusicAction::stop;
        effect.subject = command.subject;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        music_.push_back(effect);
        if (sinks_.on_music) {
            sinks_.on_music(effect);
        }
        break;
    }
    case WorldCommandKind::show_hud: {
        JCHudEffect effect;
        effect.subject = command.subject;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        effect.enabled = command.enabled;
        hud_.push_back(effect);
        if (sinks_.on_hud) {
            sinks_.on_hud(effect);
        }
        break;
    }
    case WorldCommandKind::teleport: {
        JCTeleportEffect effect;
        effect.subject = command.subject;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        effect.has_position = command.has_position;
        effect.position_x = command.position_x;
        effect.position_y = command.position_y;
        effect.position_z = command.position_z;
        teleport_.push_back(effect);
        if (sinks_.on_teleport) {
            sinks_.on_teleport(effect);
        }
        break;
    }
    case WorldCommandKind::capture_checkpoint: {
        JCCheckpointEffect effect;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        effect.subject = command.subject;
        checkpoints_.push_back(effect);
        if (sinks_.on_checkpoint) {
            sinks_.on_checkpoint(effect);
        }
        break;
    }
    case WorldCommandKind::queue_movie: {
        JCMovieEffect effect;
        effect.subject = command.subject;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        effect.enabled = command.enabled;
        movies_.push_back(effect);
        if (sinks_.on_movie) {
            sinks_.on_movie(effect);
        }
        break;
    }
    case WorldCommandKind::set_invulnerability:
    case WorldCommandKind::set_blindness: {
        // The command carries the asserted state (W5.3): on/off variants are
        // the same kind with `enabled` false.
        JCStatusEffect effect;
        effect.effect = command.kind == WorldCommandKind::set_invulnerability
                            ? JCStatusEffectKind::invulnerability
                            : JCStatusEffectKind::blindness;
        effect.enabled = command.enabled;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        status_.push_back(effect);
        if (sinks_.on_invulnerability) {
            sinks_.on_invulnerability(effect);
        }
        break;
    }
    case WorldCommandKind::enable_actor: {
        JCEnableActorEffect effect;
        effect.subject = command.subject;
        effect.tick = command.tick;
        effect.sequence = command.sequence;
        effect.enabled = command.enabled;
        effect.source_object = command.source_object;
        enable_actor_.push_back(effect);
        if (sinks_.on_enable_actor) {
            sinks_.on_enable_actor(effect);
        }
        break;
    }
    default:
        // Unknown kind (outside the known WorldCommandKind range): retained
        // verbatim and complete, never dropped silently (plan 6.3).
        unhandled_.push_back(command);
        break;
    }
}

void JCWorldCommandConsumer::consume_all(const std::vector<WorldCommand> &commands) {
    for (const WorldCommand &command : commands) {
        consume(command);
    }
}

JCWorldCommandCounts JCWorldCommandConsumer::counts() const noexcept {
    JCWorldCommandCounts counts;
    counts.consumed = consumed_;
    counts.spawns = spawns_.size();
    counts.audio = audio_.size();
    counts.music = music_.size();
    counts.hud = hud_.size();
    counts.teleport = teleport_.size();
    counts.checkpoint = checkpoints_.size();
    counts.movie = movies_.size();
    counts.status_effects = status_.size();
    counts.enable_actor = enable_actor_.size();
    counts.unhandled = unhandled_.size();
    return counts;
}

// --- determinism (plan 9.3) ------------------------------------------------

void JCWorldCommandConsumer::hash_section_into(std::size_t section, std::uint64_t &hash) const {
    switch (section) {
    case 0: { // consumed count
        mix_u64(hash, consumed_);
        break;
    }
    case 1: { // spawns
        mix_u64(hash, spawns_.size());
        for (const JCSpawnEffect &effect : spawns_) {
            mix_u32(hash, static_cast<std::uint32_t>(effect.spawn_kind));
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.source_object);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
            mix_bool(hash, effect.has_position);
            mix_f32(hash, effect.position_x);
            mix_f32(hash, effect.position_y);
            mix_f32(hash, effect.position_z);
        }
        break;
    }
    case 2: { // audio
        mix_u64(hash, audio_.size());
        for (const JCAudioEffect &effect : audio_) {
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
        }
        break;
    }
    case 3: { // music
        mix_u64(hash, music_.size());
        for (const JCMusicEffect &effect : music_) {
            mix_u32(hash, static_cast<std::uint32_t>(effect.action));
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
        }
        break;
    }
    case 4: { // hud
        mix_u64(hash, hud_.size());
        for (const JCHudEffect &effect : hud_) {
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
            mix_bool(hash, effect.enabled);
        }
        break;
    }
    case 5: { // teleport
        mix_u64(hash, teleport_.size());
        for (const JCTeleportEffect &effect : teleport_) {
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
            mix_bool(hash, effect.has_position);
            mix_f32(hash, effect.position_x);
            mix_f32(hash, effect.position_y);
            mix_f32(hash, effect.position_z);
        }
        break;
    }
    case 6: { // checkpoints
        mix_u64(hash, checkpoints_.size());
        for (const JCCheckpointEffect &effect : checkpoints_) {
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
            mix_text(hash, effect.subject);
        }
        break;
    }
    case 7: { // movies
        mix_u64(hash, movies_.size());
        for (const JCMovieEffect &effect : movies_) {
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
            mix_bool(hash, effect.enabled);
        }
        break;
    }
    case 8: { // status effects (invulnerability + blindness)
        mix_u64(hash, status_.size());
        for (const JCStatusEffect &effect : status_) {
            mix_u32(hash, static_cast<std::uint32_t>(effect.effect));
            mix_bool(hash, effect.enabled);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
        }
        break;
    }
    case 9: { // enable_actor
        mix_u64(hash, enable_actor_.size());
        for (const JCEnableActorEffect &effect : enable_actor_) {
            mix_text(hash, effect.subject);
            mix_u64(hash, effect.tick);
            mix_u64(hash, effect.sequence);
            mix_bool(hash, effect.enabled);
            mix_u64(hash, effect.source_object);
        }
        break;
    }
    case 10: { // unhandled commands (verbatim, complete)
        mix_u64(hash, unhandled_.size());
        for (const WorldCommand &command : unhandled_) {
            mix_u32(hash, static_cast<std::uint32_t>(command.kind));
            mix_u64(hash, command.tick);
            mix_u64(hash, command.sequence);
            mix_text(hash, command.subject);
            mix_u64(hash, command.source_object);
        }
        break;
    }
    default:
        break; // unknown section: hashes as empty
    }
}

std::uint64_t JCWorldCommandConsumer::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (std::size_t section = 0; section < kHashSectionCount; ++section) {
        mix_text(hash, kHashSections[section]);
        hash_section_into(section, hash);
    }
    return hash;
}

} // namespace just_godot
