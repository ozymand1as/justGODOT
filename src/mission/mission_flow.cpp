#include "mission/mission_flow.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {
namespace {

// --- canonical hash helpers (same FNV-1a encoding rule as the other seams) ---

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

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
    mix_byte(hash, value ? 1u : 0u);
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u32(hash, static_cast<std::uint32_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

void mix_optional_u64(std::uint64_t &hash, const std::optional<std::uint64_t> &value) noexcept {
    mix_bool(hash, value.has_value());
    if (value.has_value()) {
        mix_u64(hash, *value);
    }
}

// --- blob writer/reader (little-endian, bounds-checked) -----------------------

constexpr std::uint32_t kBlobMagic = 0x464D434Au; // "JCMF"
// Version history of the VM snapshot payload:
//   1 = the W5.5 flow + runtime snapshot
//   2 = W5.2 appends the CDistanceTrigger rows
//   3 = W14.8 appends the relay enable state (v2 blobs read it as true)
constexpr std::uint16_t kBlobVersion = 3;
constexpr std::uint16_t kOldestBlobVersion = 2;
constexpr std::uint16_t kBlobHeaderSize = 20; // magic, version, header, size, hash
constexpr std::uint32_t kNoIndex = 0xFFFFFFFFu;
// Defensive allocation caps for restored row lists: a blob is at most
// kJCMissionCheckpointBlobBytes, so a larger count is malformed anyway.
constexpr std::uint32_t kMaxRows = 65535;

class BlobWriter {
public:
    void u8(std::uint8_t value) { bytes_.push_back(value); }
    void u16(std::uint16_t value) {
        for (int shift = 0; shift < 16; shift += 8) {
            bytes_.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }
    void u32(std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            bytes_.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }
    void u64(std::uint64_t value) {
        for (int shift = 0; shift < 64; shift += 8) {
            bytes_.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }
    void i64(std::int64_t value) { u64(static_cast<std::uint64_t>(value)); }
    void boolean(bool value) { u8(value ? 1u : 0u); }
    void text(std::string_view value) {
        u32(static_cast<std::uint32_t>(value.size()));
        bytes_.insert(bytes_.end(), value.begin(), value.end());
    }
    void optional_u64(const std::optional<std::uint64_t> &value) {
        boolean(value.has_value());
        if (value.has_value()) {
            u64(*value);
        }
    }

    std::vector<std::uint8_t> &bytes() noexcept { return bytes_; }
    const std::vector<std::uint8_t> &bytes() const noexcept { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
};

class BlobReader {
public:
    explicit BlobReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

    bool u8(std::uint8_t &out) {
        if (offset_ + 1 > bytes_.size()) {
            return false;
        }
        out = bytes_[offset_++];
        return true;
    }
    bool u16(std::uint16_t &out) {
        out = 0;
        for (int shift = 0; shift < 16; shift += 8) {
            std::uint8_t byte = 0;
            if (!u8(byte)) {
                return false;
            }
            out |= static_cast<std::uint16_t>(byte) << shift;
        }
        return true;
    }
    bool u32(std::uint32_t &out) {
        out = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            std::uint8_t byte = 0;
            if (!u8(byte)) {
                return false;
            }
            out |= static_cast<std::uint32_t>(byte) << shift;
        }
        return true;
    }
    bool u64(std::uint64_t &out) {
        out = 0;
        for (int shift = 0; shift < 64; shift += 8) {
            std::uint8_t byte = 0;
            if (!u8(byte)) {
                return false;
            }
            out |= static_cast<std::uint64_t>(byte) << shift;
        }
        return true;
    }
    bool i64(std::int64_t &out) {
        std::uint64_t raw = 0;
        if (!u64(raw)) {
            return false;
        }
        out = static_cast<std::int64_t>(raw);
        return true;
    }
    bool boolean(bool &out) {
        std::uint8_t byte = 0;
        if (!u8(byte)) {
            return false;
        }
        out = byte != 0;
        return true;
    }
    bool text(std::string &out) {
        std::uint32_t size = 0;
        if (!u32(size)) {
            return false;
        }
        if (size > bytes_.size() - offset_) {
            return false;
        }
        out.assign(reinterpret_cast<const char *>(bytes_.data() + offset_), size);
        offset_ += size;
        return true;
    }
    bool optional_u64(std::optional<std::uint64_t> &out) {
        bool present = false;
        if (!boolean(present)) {
            return false;
        }
        if (!present) {
            out.reset();
            return true;
        }
        std::uint64_t value = 0;
        if (!u64(value)) {
            return false;
        }
        out = value;
        return true;
    }
    bool count(std::uint32_t &out) {
        if (!u32(out) || out > kMaxRows) {
            return false;
        }
        return true;
    }

    std::size_t remaining() const noexcept { return bytes_.size() - offset_; }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t offset_ = 0;
};

// --- VM snapshot serialization ------------------------------------------------

void write_runtime_snapshot(BlobWriter &writer, const MissionRuntimeSnapshot &snapshot) {
    writer.u64(snapshot.tick);
    writer.u64(snapshot.token_sequence);
    writer.u64(snapshot.command_sequence);
    writer.u32(static_cast<std::uint32_t>(snapshot.objectives.size()));
    for (const MissionObjectiveState &row : snapshot.objectives) {
        writer.u64(row.object_index);
        writer.text(row.key);
        writer.u8(static_cast<std::uint8_t>(row.status));
        writer.u64(row.added_tick);
        writer.optional_u64(row.completed_tick);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.triggers.size()));
    for (const MissionTriggerState &row : snapshot.triggers) {
        writer.boolean(row.enabled);
        writer.boolean(row.inside);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.distance_triggers.size()));
    for (const MissionDistanceTriggerState &row : snapshot.distance_triggers) {
        writer.boolean(row.enabled);
        writer.boolean(row.outside);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.timers.size()));
    for (const MissionTimerState &row : snapshot.timers) {
        writer.boolean(row.started);
        writer.boolean(row.fired);
        writer.u64(row.deadline_tick);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.relays.size()));
    for (const MissionRelayState &row : snapshot.relays) {
        // v3 (W14.8): relay enable state joins the one-shot out bookkeeping.
        writer.boolean(row.enabled);
        writer.boolean(row.out_fired);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.counters.size()));
    for (const MissionCounterState &row : snapshot.counters) {
        writer.boolean(row.enabled);
        writer.i64(row.count);
        writer.boolean(row.completed);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.dialogs.size()));
    for (const MissionDialogState &row : snapshot.dialogs) {
        writer.u8(static_cast<std::uint8_t>(row.status));
        writer.optional_u64(row.started_tick);
        writer.optional_u64(row.finished_tick);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.spawns.size()));
    for (const MissionSpawnState &row : snapshot.spawns) {
        writer.u8(static_cast<std::uint8_t>(row.kind));
        writer.boolean(row.deferred);
        writer.boolean(row.spawned);
        writer.boolean(row.spawned_events_fired);
        writer.boolean(row.destroyed);
        writer.boolean(row.killed);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.spawned.size()));
    for (const MissionSpawnedActor &row : snapshot.spawned) {
        writer.u8(static_cast<std::uint8_t>(row.kind));
        writer.text(row.template_reference);
        writer.u64(row.source_object);
        writer.u64(row.tick);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.teleports.size()));
    for (const MissionTeleportState &row : snapshot.teleports) {
        writer.boolean(row.fired);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.movies.size()));
    for (const MissionMovieState &row : snapshot.movies) {
        writer.boolean(row.playing);
        writer.u64(row.play_count);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.sequencers.size()));
    for (const MissionSequencerState &row : snapshot.sequencers) {
        writer.boolean(row.started);
        writer.boolean(row.finished);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.cyclicals.size()));
    for (const MissionCyclicalState &row : snapshot.cyclicals) {
        writer.boolean(row.enabled);
        writer.u64(row.cursor);
        writer.u64(row.fired);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.class_tokens.size()));
    for (const MissionClassTokenState &row : snapshot.class_tokens) {
        writer.u64(row.accepted);
        writer.text(row.last_text);
    }
    writer.optional_u64(snapshot.current_objective.has_value()
                            ? std::optional<std::uint64_t>(*snapshot.current_objective)
                            : std::nullopt);
    writer.optional_u64(snapshot.last_completed.has_value()
                            ? std::optional<std::uint64_t>(*snapshot.last_completed)
                            : std::nullopt);
    writer.boolean(snapshot.music.has_value());
    if (snapshot.music.has_value()) {
        writer.u64(snapshot.music->first);
        writer.text(snapshot.music->second);
    }
    writer.boolean(snapshot.globals.hud_visible);
    writer.boolean(snapshot.globals.rico_invulnerable);
    writer.boolean(snapshot.globals.ai_blind);
    writer.u32(static_cast<std::uint32_t>(snapshot.pending.size()));
    for (const MissionToken &token : snapshot.pending) {
        writer.text(token.text);
        writer.text(token.origin);
        writer.u64(token.sequence);
        writer.u64(token.tick);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.unhandled.tokens.size()));
    for (const MissionUnhandledToken &record : snapshot.unhandled.tokens) {
        writer.text(record.system);
        writer.text(record.token.text);
        writer.text(record.token.origin);
        writer.u64(record.token.sequence);
        writer.u64(record.token.tick);
    }
    writer.u32(static_cast<std::uint32_t>(snapshot.unhandled.counts_by_system.size()));
    for (const auto &[system, count] : snapshot.unhandled.counts_by_system) {
        writer.text(system);
        writer.u64(count);
    }
}

bool read_runtime_snapshot(BlobReader &reader, MissionRuntimeSnapshot &snapshot,
                           std::uint16_t version) {
    if (!reader.u64(snapshot.tick) || !reader.u64(snapshot.token_sequence) ||
        !reader.u64(snapshot.command_sequence)) {
        return false;
    }
    std::uint32_t count = 0;
    if (!reader.count(count)) {
        return false;
    }
    snapshot.objectives.resize(count);
    for (MissionObjectiveState &row : snapshot.objectives) {
        std::uint8_t status = 0;
        std::uint64_t object_index = 0;
        if (!reader.u64(object_index) || !reader.text(row.key) || !reader.u8(status) ||
            !reader.u64(row.added_tick) || !reader.optional_u64(row.completed_tick)) {
            return false;
        }
        row.object_index = static_cast<std::size_t>(object_index);
        row.status = static_cast<MissionObjectiveStatus>(status);
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.triggers.resize(count);
    for (MissionTriggerState &row : snapshot.triggers) {
        if (!reader.boolean(row.enabled) || !reader.boolean(row.inside)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.distance_triggers.resize(count);
    for (MissionDistanceTriggerState &row : snapshot.distance_triggers) {
        if (!reader.boolean(row.enabled) || !reader.boolean(row.outside)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.timers.resize(count);
    for (MissionTimerState &row : snapshot.timers) {
        if (!reader.boolean(row.started) || !reader.boolean(row.fired) ||
            !reader.u64(row.deadline_tick)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.relays.resize(count);
    for (MissionRelayState &row : snapshot.relays) {
        // v2 predates the relay enable state: restore it enabled, the
        // pre-W14.8 behaviour. v3 stores enabled then out_fired.
        row.enabled = true;
        if (version >= 3 && !reader.boolean(row.enabled)) {
            return false;
        }
        if (!reader.boolean(row.out_fired)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.counters.resize(count);
    for (MissionCounterState &row : snapshot.counters) {
        if (!reader.boolean(row.enabled) || !reader.i64(row.count) ||
            !reader.boolean(row.completed)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.dialogs.resize(count);
    for (MissionDialogState &row : snapshot.dialogs) {
        std::uint8_t status = 0;
        if (!reader.u8(status) || !reader.optional_u64(row.started_tick) ||
            !reader.optional_u64(row.finished_tick)) {
            return false;
        }
        row.status = static_cast<MissionDialogStatus>(status);
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.spawns.resize(count);
    for (MissionSpawnState &row : snapshot.spawns) {
        std::uint8_t kind = 0;
        if (!reader.u8(kind) || !reader.boolean(row.deferred) || !reader.boolean(row.spawned) ||
            !reader.boolean(row.spawned_events_fired) || !reader.boolean(row.destroyed) ||
            !reader.boolean(row.killed)) {
            return false;
        }
        row.kind = static_cast<WorldCommandKind>(kind);
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.spawned.resize(count);
    for (MissionSpawnedActor &row : snapshot.spawned) {
        std::uint8_t kind = 0;
        std::uint64_t source_object = 0;
        if (!reader.u8(kind) || !reader.text(row.template_reference) ||
            !reader.u64(source_object) || !reader.u64(row.tick)) {
            return false;
        }
        row.kind = static_cast<WorldCommandKind>(kind);
        row.source_object = static_cast<std::size_t>(source_object);
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.teleports.resize(count);
    for (MissionTeleportState &row : snapshot.teleports) {
        if (!reader.boolean(row.fired)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.movies.resize(count);
    for (MissionMovieState &row : snapshot.movies) {
        if (!reader.boolean(row.playing) || !reader.u64(row.play_count)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.sequencers.resize(count);
    for (MissionSequencerState &row : snapshot.sequencers) {
        if (!reader.boolean(row.started) || !reader.boolean(row.finished)) {
            return false;
        }
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.cyclicals.resize(count);
    for (MissionCyclicalState &row : snapshot.cyclicals) {
        std::uint64_t cursor = 0;
        if (!reader.boolean(row.enabled) || !reader.u64(cursor) || !reader.u64(row.fired)) {
            return false;
        }
        row.cursor = static_cast<std::size_t>(cursor);
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.class_tokens.resize(count);
    for (MissionClassTokenState &row : snapshot.class_tokens) {
        if (!reader.u64(row.accepted) || !reader.text(row.last_text)) {
            return false;
        }
    }
    std::optional<std::uint64_t> current_objective;
    if (!reader.optional_u64(current_objective)) {
        return false;
    }
    snapshot.current_objective = current_objective.has_value()
                                     ? std::optional<std::size_t>(*current_objective)
                                     : std::nullopt;
    std::optional<std::uint64_t> last_completed;
    if (!reader.optional_u64(last_completed)) {
        return false;
    }
    snapshot.last_completed =
        last_completed.has_value() ? std::optional<std::size_t>(*last_completed) : std::nullopt;
    bool has_music = false;
    if (!reader.boolean(has_music)) {
        return false;
    }
    if (has_music) {
        std::pair<std::size_t, std::string> music;
        std::uint64_t source = 0;
        if (!reader.u64(source) || !reader.text(music.second)) {
            return false;
        }
        music.first = static_cast<std::size_t>(source);
        snapshot.music = std::move(music);
    } else {
        snapshot.music.reset();
    }
    if (!reader.boolean(snapshot.globals.hud_visible) ||
        !reader.boolean(snapshot.globals.rico_invulnerable) ||
        !reader.boolean(snapshot.globals.ai_blind)) {
        return false;
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.pending.clear();
    for (std::uint32_t index = 0; index < count; ++index) {
        MissionToken token;
        if (!reader.text(token.text) || !reader.text(token.origin) || !reader.u64(token.sequence) ||
            !reader.u64(token.tick)) {
            return false;
        }
        snapshot.pending.push_back(std::move(token));
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.unhandled.tokens.clear();
    for (std::uint32_t index = 0; index < count; ++index) {
        MissionUnhandledToken record;
        if (!reader.text(record.system) || !reader.text(record.token.text) ||
            !reader.text(record.token.origin) || !reader.u64(record.token.sequence) ||
            !reader.u64(record.token.tick)) {
            return false;
        }
        snapshot.unhandled.tokens.push_back(std::move(record));
    }
    if (!reader.count(count)) {
        return false;
    }
    snapshot.unhandled.counts_by_system.clear();
    for (std::uint32_t index = 0; index < count; ++index) {
        std::string system;
        std::uint64_t value = 0;
        if (!reader.text(system) || !reader.u64(value)) {
            return false;
        }
        snapshot.unhandled.counts_by_system.emplace(std::move(system),
                                                    static_cast<std::size_t>(value));
    }
    return true;
}

// --- flow serialization --------------------------------------------------------

void write_flow(BlobWriter &writer, std::uint8_t outcome, bool complete_requested,
                bool mission_complete, std::string_view failure_reason,
                const std::vector<std::pair<std::uint64_t, std::uint64_t>> &movie_progress,
                const std::vector<bool> &movie_playing, std::size_t queued, std::size_t finished,
                std::optional<std::size_t> outro) {
    writer.u8(outcome);
    writer.boolean(complete_requested);
    writer.boolean(mission_complete);
    writer.text(failure_reason);
    writer.u32(static_cast<std::uint32_t>(movie_playing.size()));
    for (std::size_t index = 0; index < movie_playing.size(); ++index) {
        writer.boolean(movie_playing[index]);
        writer.u64(movie_progress[index].first);
        writer.u64(movie_progress[index].second);
    }
    writer.u32(static_cast<std::uint32_t>(queued));
    writer.u32(static_cast<std::uint32_t>(finished));
    writer.u32(outro.has_value() ? static_cast<std::uint32_t>(*outro) : kNoIndex);
}

bool read_flow(BlobReader &reader, MissionOutcome &outcome, bool &complete_requested,
               bool &mission_complete, std::string &failure_reason,
               std::vector<std::pair<std::uint64_t, std::uint64_t>> &movie_progress,
               std::vector<bool> &movie_playing, std::size_t &queued, std::size_t &finished,
               std::optional<std::size_t> &outro) {
    std::uint8_t raw_outcome = 0;
    if (!reader.u8(raw_outcome) || !reader.boolean(complete_requested) ||
        !reader.boolean(mission_complete) || !reader.text(failure_reason)) {
        return false;
    }
    outcome = static_cast<MissionOutcome>(raw_outcome);
    std::uint32_t count = 0;
    if (!reader.count(count)) {
        return false;
    }
    movie_playing.resize(count);
    movie_progress.resize(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        bool playing = false;
        if (!reader.boolean(playing) || !reader.u64(movie_progress[index].first) ||
            !reader.u64(movie_progress[index].second)) {
            return false;
        }
        movie_playing[index] = playing;
    }
    std::uint32_t raw_queued = 0;
    std::uint32_t raw_finished = 0;
    std::uint32_t raw_outro = 0;
    if (!reader.u32(raw_queued) || !reader.u32(raw_finished) || !reader.u32(raw_outro)) {
        return false;
    }
    queued = raw_queued;
    finished = raw_finished;
    if (raw_outro == kNoIndex) {
        outro.reset();
    } else {
        outro = raw_outro;
    }
    return true;
}

std::uint64_t flow_hash(std::uint8_t outcome, bool complete_requested, bool mission_complete,
                        std::string_view failure_reason,
                        const std::vector<std::pair<std::uint64_t, std::uint64_t>> &movie_progress,
                        const std::vector<bool> &movie_playing, std::size_t queued,
                        std::size_t finished, std::optional<std::size_t> outro) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_byte(hash, outcome);
    mix_bool(hash, complete_requested);
    mix_bool(hash, mission_complete);
    mix_text(hash, failure_reason);
    mix_u32(hash, static_cast<std::uint32_t>(movie_playing.size()));
    for (std::size_t index = 0; index < movie_playing.size(); ++index) {
        mix_bool(hash, movie_playing[index]);
        mix_u64(hash, movie_progress[index].first);
        mix_u64(hash, movie_progress[index].second);
    }
    mix_u64(hash, queued);
    mix_u64(hash, finished);
    mix_u32(hash, outro.has_value() ? static_cast<std::uint32_t>(*outro) : kNoIndex);
    return hash;
}

std::uint64_t payload_hash(std::span<const std::uint8_t> payload) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (const std::uint8_t byte : payload) {
        mix_byte(hash, byte);
    }
    return hash;
}

} // namespace

const char *jc_mission_outcome_name(MissionOutcome outcome) noexcept {
    switch (outcome) {
    case MissionOutcome::playing:
        return "playing";
    case MissionOutcome::outro:
        return "outro";
    case MissionOutcome::complete:
        return "complete";
    case MissionOutcome::failed:
        return "failed";
    }
    return "unknown";
}

const char *jc_mission_objective_status_name(MissionObjectiveStatus status) noexcept {
    switch (status) {
    case MissionObjectiveStatus::active:
        return "active";
    case MissionObjectiveStatus::completed:
        return "completed";
    case MissionObjectiveStatus::force_completed:
        return "force_completed";
    }
    return "unknown";
}

MissionFlow::MissionFlow(const MissionDefinition &definition) : definition_(&definition) {
    for (const MissionObject &object : definition.objects) {
        if (object.movie.has_value()) {
            movies_.push_back(MovieProgress{});
        }
    }
}

void MissionFlow::observe(const MissionRuntime &runtime) {
    if (outcome_ == MissionOutcome::complete || outcome_ == MissionOutcome::failed) {
        return; // terminal outcomes never change
    }
    // Movie lifecycle: a play_count increase is a queued movie, a
    // playing -> stopped edge is a finished one. Row order is the definition
    // order, so the scan is deterministic.
    bool any_playing = false;
    const std::vector<MissionMovieState> &rows = runtime.movies();
    for (std::size_t index = 0; index < movies_.size() && index < rows.size(); ++index) {
        MovieProgress &progress = movies_[index];
        if (rows[index].play_count > progress.play_count) {
            progress.play_count = rows[index].play_count;
        }
        if (rows[index].playing && !progress.playing) {
            progress.playing = true;
            ++movies_queued_;
        } else if (!rows[index].playing && progress.playing) {
            progress.playing = false;
            ++progress.finished;
            ++movies_finished_;
        }
        if (rows[index].playing) {
            any_playing = true;
        }
    }
    // Completion request: every added objective is satisfied (the jcause
    // refresh_current all-complete rule; an objective-less mission never
    // auto-completes).
    if (!complete_requested_ && !runtime.objectives().empty()) {
        bool all_satisfied = true;
        for (const MissionObjectiveState &row : runtime.objectives()) {
            if (row.status == MissionObjectiveStatus::active) {
                all_satisfied = false;
                break;
            }
        }
        if (all_satisfied) {
            complete_requested_ = true;
        }
    }
    if (!complete_requested_) {
        return;
    }
    if (any_playing) {
        outcome_ = MissionOutcome::outro;
        if (!outro_movie_.has_value()) {
            for (std::size_t index = movies_.size(); index > 0; --index) {
                if (movies_[index - 1].playing) {
                    outro_movie_ = index - 1;
                    break;
                }
            }
        }
        return;
    }
    outcome_ = MissionOutcome::complete;
    mission_complete_ = true;
}

void MissionFlow::observe_token(const MissionToken &token) {
    // Native reading (documented in the header): `gameover` is the shipped
    // engine-produced failure token; no decoded CObjective fail list exists.
    if (token.text == "gameover") {
        fail("gameover");
    }
}

void MissionFlow::request_complete() {
    if (outcome_ == MissionOutcome::failed) {
        return;
    }
    complete_requested_ = true;
    if (outcome_ == MissionOutcome::playing) {
        outcome_ = MissionOutcome::outro; // observe() completes it when no movie plays
    }
}

void MissionFlow::fail(std::string reason) {
    if (outcome_ == MissionOutcome::failed || outcome_ == MissionOutcome::complete) {
        return; // terminal outcomes never change
    }
    outcome_ = MissionOutcome::failed;
    complete_requested_ = false;
    mission_complete_ = false;
    failure_reason_ = std::move(reason);
}

bool MissionFlow::pristine() const noexcept {
    if (outcome_ != MissionOutcome::playing || complete_requested_ || mission_complete_ ||
        !failure_reason_.empty() || movies_queued_ != 0 || movies_finished_ != 0 ||
        outro_movie_.has_value()) {
        return false;
    }
    for (const MovieProgress &progress : movies_) {
        if (progress.playing || progress.play_count != 0 || progress.finished != 0) {
            return false;
        }
    }
    return true;
}

MissionHudState MissionFlow::hud(const MissionRuntime &runtime, const MissionCsvTable &text) const {
    MissionHudState hud;
    hud.mission_active = true;
    hud.outcome = outcome_;
    hud.complete_requested = complete_requested_;
    hud.mission_complete = mission_complete_;
    hud.failure_reason = failure_reason_;
    hud.movies_queued = movies_queued_;
    hud.movies_finished = movies_finished_;
    hud.outro_movie = outro_movie_;

    const std::vector<MissionObjectiveState> &objectives = runtime.objectives();
    const std::optional<std::size_t> current = runtime.current_objective();
    for (std::size_t index = 0; index < objectives.size(); ++index) {
        const MissionObjectiveState &row = objectives[index];
        MissionObjectiveHud entry;
        entry.objective_row = index;
        entry.object_index = row.object_index;
        entry.key = row.key;
        entry.status = row.status;
        entry.added_tick = row.added_tick;
        entry.completed_tick = row.completed_tick;
        entry.current = current.has_value() && *current == index;
        if (const std::string *resolved = text.find(row.key); resolved != nullptr) {
            entry.text = *resolved;
            entry.text_localized = true;
        }
        if (row.object_index < definition_->objects.size()) {
            const MissionObject &object = definition_->objects[row.object_index];
            if (object.marker.has_value()) {
                entry.has_marker = true;
                entry.marker = *object.marker;
                MissionMarkerHud marker;
                marker.key = row.key;
                marker.position = *object.marker;
                marker.active = row.status == MissionObjectiveStatus::active;
                marker.icon = object.icon.value_or(std::string());
                hud.markers.push_back(std::move(marker));
            }
            entry.icon = object.icon.value_or(std::string());
        }
        if (entry.current) {
            hud.active_objective_key = entry.key;
            hud.active_objective_text = entry.text;
        }
        if (row.status == MissionObjectiveStatus::active) {
            ++hud.objectives_active;
        } else {
            ++hud.objectives_satisfied;
        }
        hud.objectives.push_back(std::move(entry));
    }

    for (const MissionCounterState &row : runtime.counters()) {
        MissionCounterHud counter;
        counter.object_index = row.object_index;
        counter.count = row.count;
        counter.completed = row.completed;
        counter.enabled = row.enabled;
        if (row.object_index < definition_->objects.size()) {
            const MissionObject &object = definition_->objects[row.object_index];
            counter.name = object.display.value_or(std::string());
            if (object.counter.has_value()) {
                counter.target = object.counter->target;
            }
        }
        hud.counters.push_back(std::move(counter));
    }
    return hud;
}

std::uint64_t MissionFlow::state_hash() const noexcept {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> progress;
    std::vector<bool> playing;
    progress.reserve(movies_.size());
    playing.reserve(movies_.size());
    for (const MovieProgress &row : movies_) {
        progress.emplace_back(row.play_count, row.finished);
        playing.push_back(row.playing);
    }
    return flow_hash(static_cast<std::uint8_t>(outcome_), complete_requested_, mission_complete_,
                     failure_reason_, progress, playing, movies_queued_, movies_finished_,
                     outro_movie_);
}

std::vector<std::uint8_t> MissionFlow::checkpoint_blob(const MissionRuntime &runtime) const {
    const MissionRuntimeSnapshot snapshot = runtime.capture_state();

    BlobWriter payload;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> progress;
    std::vector<bool> playing;
    progress.reserve(movies_.size());
    playing.reserve(movies_.size());
    for (const MovieProgress &row : movies_) {
        progress.emplace_back(row.play_count, row.finished);
        playing.push_back(row.playing);
    }
    write_flow(payload, static_cast<std::uint8_t>(outcome_), complete_requested_, mission_complete_,
               failure_reason_, progress, playing, movies_queued_, movies_finished_, outro_movie_);
    write_runtime_snapshot(payload, snapshot);

    BlobWriter blob;
    blob.u32(kBlobMagic);
    blob.u16(kBlobVersion);
    blob.u16(kBlobHeaderSize);
    blob.u32(static_cast<std::uint32_t>(payload.bytes().size()));
    blob.u64(payload_hash(payload.bytes()));
    blob.bytes().insert(blob.bytes().end(), payload.bytes().begin(), payload.bytes().end());
    if (blob.bytes().size() > kJCMissionCheckpointBlobBytes) {
        return {}; // documented bound: never truncated
    }
    return std::move(blob.bytes());
}

bool MissionFlow::restore_checkpoint_blob(std::span<const std::uint8_t> bytes,
                                          MissionRuntime &runtime) {
    BlobReader header(bytes);
    std::uint32_t magic = 0;
    std::uint16_t version = 0;
    std::uint16_t header_size = 0;
    std::uint32_t payload_size = 0;
    std::uint64_t stored_hash = 0;
    if (!header.u32(magic) || !header.u16(version) || !header.u16(header_size) ||
        !header.u32(payload_size) || !header.u64(stored_hash)) {
        return false;
    }
    if (magic != kBlobMagic || version < kOldestBlobVersion || version > kBlobVersion ||
        header_size != kBlobHeaderSize) {
        return false;
    }
    // The blob rides a fixed-capacity record payload: everything after the
    // declared payload must be zero padding (the save record's unused tail).
    if (payload_size > header.remaining()) {
        return false;
    }
    const std::span<const std::uint8_t> padding = bytes.subspan(kBlobHeaderSize + payload_size);
    for (const std::uint8_t byte : padding) {
        if (byte != 0) {
            return false;
        }
    }
    const std::span<const std::uint8_t> payload = bytes.subspan(kBlobHeaderSize, payload_size);
    if (payload_hash(payload) != stored_hash) {
        return false;
    }
    BlobReader reader(payload);

    // Parse everything first: on any malformed byte nothing changes.
    MissionOutcome outcome = MissionOutcome::playing;
    bool complete_requested = false;
    bool mission_complete = false;
    std::string failure_reason;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> progress;
    std::vector<bool> playing;
    std::size_t queued = 0;
    std::size_t finished = 0;
    std::optional<std::size_t> outro;
    if (!read_flow(reader, outcome, complete_requested, mission_complete, failure_reason, progress,
                   playing, queued, finished, outro)) {
        return false;
    }
    MissionRuntimeSnapshot snapshot;
    if (!read_runtime_snapshot(reader, snapshot, version) || reader.remaining() != 0) {
        return false;
    }
    if (progress.size() != movies_.size() || playing.size() != movies_.size()) {
        return false; // built over a different mission/definition
    }
    if (!runtime.restore_state(snapshot)) {
        return false; // validated against the current definition; nothing changed
    }
    outcome_ = outcome;
    complete_requested_ = complete_requested;
    mission_complete_ = mission_complete;
    failure_reason_ = std::move(failure_reason);
    movies_queued_ = queued;
    movies_finished_ = finished;
    outro_movie_ = outro;
    for (std::size_t index = 0; index < movies_.size(); ++index) {
        MovieProgress &row = movies_[index];
        row.playing = playing[index];
        row.play_count = progress[index].first;
        row.finished = progress[index].second;
    }
    return true;
}

} // namespace just_godot
