#include "mission/mission_runtime.hpp"

#include <cmath>
#include <utility>

namespace just_godot {
namespace {

// --- class names (docs/decoding-reference.md 8.1; identical to the reader) --

constexpr std::string_view kClassObjective = "CObjective";
constexpr std::string_view kClassTrigger = "CTrigger";
constexpr std::string_view kClassAgentSpawnPoint = "CAgentSpawnPoint";
constexpr std::string_view kClassVehicleSpawnPoint = "CVehicleSpawnPoint";
constexpr std::string_view kClassDialog = "CDialog";
constexpr std::string_view kClassTimerObject = "CTimerObject";
constexpr std::string_view kClassMusicObject = "CMusicObject";
constexpr std::string_view kClassRelay = "CRelay";
constexpr std::string_view kClassGuiCounterObject = "CGuiCounterObject";

// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

// Stable section names; the order is part of the canonical state encoding.
constexpr const char *kHashSections[] = {
    "clock",   "objectives", "triggers", "timers",  "relays",  "counters",
    "dialogs", "music",      "spawns",   "spawned", "pending", "unhandled",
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

void mix_optional_u64(std::uint64_t &hash, const std::optional<std::uint64_t> &value) noexcept {
    mix_bool(hash, value.has_value());
    if (value.has_value()) {
        mix_u64(hash, *value);
    }
}

// --- token list helper -------------------------------------------------------

bool list_contains(const std::vector<std::string> &tokens, std::string_view text) {
    for (const std::string &token : tokens) {
        if (token == text) {
            return true;
        }
    }
    return false;
}

// Converts a timer delay in seconds to fixed-clock ticks (plan 6.1):
// llround(seconds * 120), clamped at zero. IEEE double arithmetic keeps the
// conversion deterministic across replays of the same decoded data.
std::uint64_t seconds_to_ticks(float seconds) noexcept {
    const double ticks = std::llround(static_cast<double>(seconds) * 120.0);
    return ticks > 0 ? static_cast<std::uint64_t>(ticks) : 0;
}

// OBB point test for a trigger volume (docs/decoding-reference.md 2.8):
// half-extent per axis = matrix row length * 0.5; a point is inside when its
// projection onto every row axis fits the half-extent. With a NON-unit row,
// |dot(d, unit)| <= len/2  <=>  |dot(d, row)| <= len^2/2  <=>
// 4*dot^2 <= len^4, so the test avoids sqrt. The boundary counts as inside.
// A degenerate row (length at or below kMissionForwardMinLength) never
// contains.
bool trigger_volume_contains(const MissionTransform &transform, MissionVec3 point) {
    const MissionVec3 delta{point.x - transform.position.x, point.y - transform.position.y,
                            point.z - transform.position.z};
    constexpr float kMinLength = MissionTransform::kMissionForwardMinLength;
    for (int row = 0; row < 3; ++row) {
        const float axis_x = transform.values[3 * row + 0];
        const float axis_y = transform.values[3 * row + 1];
        const float axis_z = transform.values[3 * row + 2];
        const float length_squared = axis_x * axis_x + axis_y * axis_y + axis_z * axis_z;
        if (length_squared <= kMinLength * kMinLength) {
            return false; // degenerate axis: never inside
        }
        const float projection = delta.x * axis_x + delta.y * axis_y + delta.z * axis_z;
        if (4.0f * projection * projection > length_squared * length_squared) {
            return false; // outside this axis
        }
    }
    return true;
}

} // namespace

// --- construction -------------------------------------------------------------

MissionRuntime::MissionRuntime(const MissionDefinition &definition) : definition_(definition) {
    for (std::size_t index = 0; index < definition_.objects.size(); ++index) {
        const MissionObject &object = definition_.objects[index];
        const std::string class_name = object.class_name.value_or(std::string());
        if (class_name == kClassObjective) {
            index_object_lists(object);
        } else if (class_name == kClassTrigger) {
            const MissionTriggerFields &fields = *object.trigger;
            trigger_rows_[index] = triggers_.size();
            triggers_.push_back(
                MissionTriggerState{index, fields.starts_enabled.value_or(false), false});
            index_trigger_lists(object);
        } else if (class_name == kClassAgentSpawnPoint || class_name == kClassVehicleSpawnPoint) {
            const MissionSpawnFields &fields = *object.spawn;
            spawn_rows_[index] = spawns_.size();
            spawns_.push_back(MissionSpawnState{index,
                                                class_name == kClassAgentSpawnPoint
                                                    ? WorldCommandKind::spawn_agent
                                                    : WorldCommandKind::spawn_vehicle,
                                                fields.deferred, false});
            index_spawn_lists(object);
        } else if (class_name == kClassTimerObject) {
            timer_rows_[index] = timers_.size();
            timers_.push_back(MissionTimerState{index, false, false, 0});
            index_timer_lists(object);
        } else if (class_name == kClassRelay) {
            relay_rows_[index] = relays_.size();
            relays_.push_back(MissionRelayState{index, false});
            index_relay_lists(object);
        } else if (class_name == kClassGuiCounterObject) {
            counter_rows_[index] = counters_.size();
            counters_.push_back(MissionCounterState{index, false, 0, false});
            index_counter_lists(object);
        } else if (class_name == kClassDialog) {
            dialog_rows_[index] = dialogs_.size();
            dialogs_.push_back(
                MissionDialogState{index, MissionDialogStatus::idle, std::nullopt, std::nullopt});
            index_dialog_lists(object);
        } else if (class_name == kClassMusicObject) {
            index_music_lists(object);
        }
        // CObjectSpawnPoint and every other class carry no decoded VM fields
        // in this seam: their tokens stay unhandled (docs section 8.3 defer
        // list: "tokens whose decoded fields do not exist yet").
    }

    // Deduplicate each match bucket by (system, object_index): a token listed
    // twice by one object is applied once (the handlers scan all of the
    // object's lists anyway). Buckets are tiny; the scan keeps the order of
    // first occurrence, so application order stays deterministic.
    for (auto &bucket : handled_) {
        std::vector<TokenMatch> unique;
        for (const TokenMatch &match : bucket.second) {
            bool seen = false;
            for (const TokenMatch &kept : unique) {
                if (kept.system == match.system && kept.object_index == match.object_index) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                unique.push_back(match);
            }
        }
        bucket.second = std::move(unique);
    }
}

// --- token indexing ------------------------------------------------------------

void MissionRuntime::index_object_lists(const MissionObject &object) {
    const MissionObjectiveFields &fields = *object.objective;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.add_tokens) {
        handled_[token].push_back(TokenMatch{System::objective, index});
    }
    for (const std::string &token : fields.complete_tokens) {
        handled_[token].push_back(TokenMatch{System::objective, index});
    }
    for (const std::string &token : fields.force_tokens) {
        handled_[token].push_back(TokenMatch{System::objective, index});
    }
    for (const std::string &token : fields.next_tokens) {
        handled_[token].push_back(TokenMatch{System::objective, index});
    }
}

void MissionRuntime::index_trigger_lists(const MissionObject &object) {
    for (const std::string &token : object.trigger->enable_tokens) {
        handled_[token].push_back(TokenMatch{System::trigger, object.root_index});
    }
}

void MissionRuntime::index_timer_lists(const MissionObject &object) {
    for (const std::string &token : object.timer->listen_tokens) {
        handled_[token].push_back(TokenMatch{System::timer, object.root_index});
    }
    // start-by-name is decoded but deferred (8.2): attribute unhandled tokens.
    for (const std::string &token : object.timer->start_by_name_tokens) {
        deferred_[token].push_back(TokenMatch{System::timer, object.root_index});
    }
}

void MissionRuntime::index_relay_lists(const MissionObject &object) {
    // Only in_tokens are matched; out/extra lists are produced or applied by
    // the relay itself when it fires.
    for (const std::string &token : object.relay->in_tokens) {
        handled_[token].push_back(TokenMatch{System::relay, object.root_index});
    }
}

void MissionRuntime::index_counter_lists(const MissionObject &object) {
    const MissionCounterFields &fields = *object.counter;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.enable_events) {
        handled_[token].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.add_events) {
        handled_[token].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.remove_events) {
        handled_[token].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.complete_events) {
        handled_[token].push_back(TokenMatch{System::counter, index});
    }
    for (const std::string &token : fields.reset_events) {
        handled_[token].push_back(TokenMatch{System::counter, index});
    }
}

void MissionRuntime::index_dialog_lists(const MissionObject &object) {
    const MissionDialogFields &fields = *object.dialog;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.start_tokens) {
        handled_[token].push_back(TokenMatch{System::dialog, index});
    }
    for (const std::string &token : fields.finish_tokens) {
        handled_[token].push_back(TokenMatch{System::dialog, index});
    }
    // stop/abort/action are decoded and kept for the report (8.2): they are
    // deferred behavior, so attribute unhandled tokens to "dialog".
    for (const std::string &token : fields.stop_tokens) {
        deferred_[token].push_back(TokenMatch{System::dialog, index});
    }
    for (const std::string &token : fields.abort_tokens) {
        deferred_[token].push_back(TokenMatch{System::dialog, index});
    }
    for (const std::string &token : fields.action_tokens) {
        deferred_[token].push_back(TokenMatch{System::dialog, index});
    }
}

void MissionRuntime::index_music_lists(const MissionObject &object) {
    const MissionMusicFields &fields = *object.music;
    const std::size_t index = object.root_index;
    for (const std::string &token : fields.start_tokens) {
        handled_[token].push_back(TokenMatch{System::music, index});
    }
    for (const std::string &token : fields.stop_switch_tokens) {
        handled_[token].push_back(TokenMatch{System::music, index});
    }
}

void MissionRuntime::index_spawn_lists(const MissionObject &object) {
    for (const std::string &token : object.spawn->spawn_trigger_tokens) {
        handled_[token].push_back(TokenMatch{System::spawn, object.root_index});
    }
}

// --- public entry points ---------------------------------------------------------

std::vector<WorldCommand> MissionRuntime::start_level() {
    command_sink_.clear();
    for (MissionSpawnState &spawn : spawns_) {
        if (!spawn.deferred && !spawn.spawned) {
            spawn.spawned = true;
            emit_spawns(spawn);
        }
    }
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::advance(std::uint64_t ticks) {
    command_sink_.clear();
    tick_ += ticks; // integer clock; u64 wrap-around is not a semantic event
    // Fire-and-drain until no new timer becomes due: a chain whose drained
    // tokens start another timer (delay 0 => deadline already reached) fires
    // within the same call. Each iteration with a firing consumes at least
    // one one-shot timer, so the loop is bounded by timers_.size() + 1.
    for (;;) {
        std::size_t fired = 0;
        for (std::size_t index = 0; index < timers_.size(); ++index) {
            const MissionTimerState &state = timers_[index];
            if (state.started && !state.fired && tick_ >= state.deadline_tick) {
                fire_timer(index);
                ++fired;
            }
        }
        drain_pending();
        if (fired == 0) {
            break;
        }
    }
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::process(const MissionToken &token) {
    command_sink_.clear();
    apply_token(token);
    drain_pending();
    return std::move(command_sink_);
}

std::vector<WorldCommand> MissionRuntime::sample_triggers(MissionVec3 position) {
    command_sink_.clear();
    for (MissionTriggerState &state : triggers_) {
        const MissionObject &object = definition_.objects[state.object_index];
        if (!state.enabled || !object.transform.has_value()) {
            continue; // disabled or volume-less triggers never fire
        }
        const bool inside = trigger_volume_contains(*object.transform, position);
        if (inside && !state.inside) {
            // Entering an enabled trigger fires it once per entry transition.
            state.inside = true;
            fire_trigger(state.object_index);
        } else if (!inside && state.inside) {
            state.inside = false;
        }
    }
    drain_pending();
    return std::move(command_sink_);
}

// --- token application -------------------------------------------------------------

bool MissionRuntime::apply_token(const MissionToken &token) {
    const auto matches = handled_.find(token.text);
    if (matches == handled_.end()) {
        record_unhandled(token);
        return false;
    }
    // Fixed application order: bucket order is the constructor's first-seen
    // order (root order, list order), which is deterministic.
    for (const TokenMatch &match : matches->second) {
        switch (match.system) {
        case System::objective:
            apply_objective(token, match.object_index);
            break;
        case System::trigger:
            apply_trigger_enable(token, match.object_index);
            break;
        case System::timer:
            apply_timer_listen(token, match.object_index);
            break;
        case System::relay:
            apply_relay_in(token, match.object_index);
            break;
        case System::counter:
            apply_counter(token, match.object_index);
            break;
        case System::dialog:
            apply_dialog(token, match.object_index);
            break;
        case System::music:
            apply_music(token, match.object_index);
            break;
        case System::spawn:
            apply_spawn_trigger(token, match.object_index);
            break;
        }
    }
    return true;
}

bool MissionRuntime::apply_objective(const MissionToken &token, std::size_t object_index) {
    const MissionObjectiveFields &fields = *definition_.objects[object_index].objective;
    bool matched = false;

    if (list_contains(fields.add_tokens, token.text)) {
        matched = true;
        if (!objective_row(object_index).has_value()) {
            objectives_.push_back(
                MissionObjectiveState{object_index, fields.objective_key.value_or(std::string()),
                                      MissionObjectiveStatus::active, tick_, std::nullopt});
            current_objective_ = objectives_.size() - 1;
        }
        // Re-add of an existing objective: idempotent, no duplicate row.
    }

    if (list_contains(fields.complete_tokens, token.text)) {
        matched = true;
        if (const std::optional<std::size_t> row = objective_row(object_index);
            row.has_value() && objectives_[*row].status == MissionObjectiveStatus::active) {
            MissionObjectiveState &state = objectives_[*row];
            state.status = MissionObjectiveStatus::completed;
            state.completed_tick = tick_;
            last_completed_ = *row;
            current_objective_ = std::nullopt;
            for (std::size_t index = objectives_.size(); index > 0; --index) {
                if (objectives_[index - 1].status == MissionObjectiveStatus::active) {
                    current_objective_ = index - 1;
                    break;
                }
            }
        }
        // Absent or already-satisfied: handled-rejected / idempotent (8.3).
    }

    if (list_contains(fields.force_tokens, token.text)) {
        matched = true;
        if (const std::optional<std::size_t> row = objective_row(object_index);
            row.has_value() && objectives_[*row].status == MissionObjectiveStatus::active) {
            // Only an ACTIVE objective can be force-completed (8.3).
            MissionObjectiveState &state = objectives_[*row];
            state.status = MissionObjectiveStatus::force_completed;
            state.completed_tick = tick_;
            last_completed_ = *row;
            current_objective_ = std::nullopt;
            for (std::size_t index = objectives_.size(); index > 0; --index) {
                if (objectives_[index - 1].status == MissionObjectiveStatus::active) {
                    current_objective_ = index - 1;
                    break;
                }
            }
        }
        // Absent or non-active: handled-rejected; already-satisfied: idempotent.
    }

    if (list_contains(fields.next_tokens, token.text)) {
        matched = true;
        if (const std::optional<std::size_t> row = objective_row(object_index);
            row.has_value() && objectives_[*row].status == MissionObjectiveStatus::active) {
            // Native interpretation: `next` advances the current objective to
            // the first active objective added after this one; it does not
            // complete it.
            std::optional<std::size_t> next;
            for (std::size_t index = *row + 1; index < objectives_.size(); ++index) {
                if (objectives_[index].status == MissionObjectiveStatus::active) {
                    next = index;
                    break;
                }
            }
            current_objective_ = next;
        }
        // Absent or non-active: handled-rejected.
    }

    return matched;
}

bool MissionRuntime::apply_trigger_enable(const MissionToken &token, std::size_t object_index) {
    if (!list_contains(definition_.objects[object_index].trigger->enable_tokens, token.text)) {
        return false;
    }
    triggers_[trigger_rows_.at(object_index)].enabled = true;
    return true; // enabling an enabled trigger is idempotent
}

bool MissionRuntime::apply_timer_listen(const MissionToken &token, std::size_t object_index) {
    const MissionTimerFields &fields = *definition_.objects[object_index].timer;
    if (!list_contains(fields.listen_tokens, token.text)) {
        return false;
    }
    MissionTimerState &state = timers_[timer_rows_.at(object_index)];
    if (!state.started && !state.fired) {
        state.started = true;
        state.deadline_tick =
            tick_ +
            (fields.delay_seconds.has_value() ? seconds_to_ticks(*fields.delay_seconds) : 0);
    }
    // Started-but-undue or already fired: one-shot, idempotent (8.2/8.3:
    // repeat is decoded but treated one-shot).
    return true;
}

bool MissionRuntime::apply_relay_in(const MissionToken &token, std::size_t object_index) {
    const MissionRelayFields &fields = *definition_.objects[object_index].relay;
    if (!list_contains(fields.in_tokens, token.text)) {
        return false;
    }
    MissionRelayState &state = relays_[relay_rows_.at(object_index)];
    if (state.fired) {
        return true; // already-satisfied relay: handled, never re-applied (8.3)
    }
    state.fired = true;

    const std::string origin = definition_.objects[object_index].display.value_or(std::string());

    // Native interpretation of the extra lists (8.2.1): each listed event
    // enables or disables the triggers whose enable_tokens name it. A token
    // matching no trigger is a documented no-op, not an error.
    auto toggle_triggers = [&](const std::vector<std::string> &events, bool enabled) {
        for (const std::string &event : events) {
            for (const MissionTriggerState &trigger : triggers_) {
                if (list_contains(definition_.objects[trigger.object_index].trigger->enable_tokens,
                                  event)) {
                    triggers_[trigger_rows_.at(trigger.object_index)].enabled = enabled;
                }
            }
        }
    };
    toggle_triggers(fields.extra_enable_tokens, true);
    toggle_triggers(fields.extra_disable_tokens, false);

    for (const std::string &event : fields.out_tokens) {
        queue_token(event, origin);
    }
    return true;
}

bool MissionRuntime::apply_counter(const MissionToken &token, std::size_t object_index) {
    const MissionCounterFields &fields = *definition_.objects[object_index].counter;
    MissionCounterState &state = counters_[counter_rows_.at(object_index)];
    bool matched = false;

    if (list_contains(fields.enable_events, token.text)) {
        matched = true;
        state.enabled = true; // arming; idempotent
    }
    if (list_contains(fields.add_events, token.text)) {
        matched = true;
        if (state.enabled) {
            ++state.count;
            if (fields.target.has_value() && state.count >= *fields.target && !state.completed) {
                state.completed = true;
            }
        }
        // A disarmed counter ignores counting: documented, handled, not
        // unhandled (native: counters start disarmed until an enable event).
    }
    if (list_contains(fields.remove_events, token.text)) {
        matched = true;
        if (state.enabled && state.count > 0) {
            --state.count; // remove floors at zero
        }
    }
    if (list_contains(fields.complete_events, token.text)) {
        matched = true;
        if (state.enabled) {
            state.completed = true; // direct completion while armed
        }
        // Disarmed: handled-rejected.
    }
    if (list_contains(fields.reset_events, token.text)) {
        matched = true;
        state.count = 0;         // reset applies armed or not
        state.completed = false; // and re-arms completion
    }
    return matched;
}

bool MissionRuntime::apply_dialog(const MissionToken &token, std::size_t object_index) {
    const MissionDialogFields &fields = *definition_.objects[object_index].dialog;
    MissionDialogState &state = dialogs_[dialog_rows_.at(object_index)];
    bool matched = false;

    if (list_contains(fields.start_tokens, token.text)) {
        matched = true;
        if (state.status == MissionDialogStatus::idle) {
            state.status = MissionDialogStatus::active;
            state.started_tick = tick_;
            if (fields.sound.has_value()) {
                emit(WorldCommandKind::play_audio, *fields.sound, object_index);
            }
            // A dialog without a sound asset still transitions state; there
            // is no audio to play (documented, not silent).
        }
        // active/finished: idempotent, no re-emit.
    }
    if (list_contains(fields.finish_tokens, token.text)) {
        matched = true;
        if (state.status == MissionDialogStatus::active) {
            state.status = MissionDialogStatus::finished;
            state.finished_tick = tick_;
        }
        // idle/finished: handled-rejected / idempotent.
    }
    return matched;
}

bool MissionRuntime::apply_music(const MissionToken &token, std::size_t object_index) {
    const MissionMusicFields &fields = *definition_.objects[object_index].music;
    bool matched = false;

    if (list_contains(fields.start_tokens, token.text)) {
        matched = true;
        if (fields.asset.has_value()) {
            if (!music_.has_value() || music_->second != *fields.asset) {
                emit(WorldCommandKind::start_music, *fields.asset, object_index);
                music_ = std::pair<std::size_t, std::string>{object_index, *fields.asset};
            }
            // Already current: idempotent, no re-emit.
        }
        // A music object without an asset: documented no-op (nothing to play).
    }
    if (list_contains(fields.stop_switch_tokens, token.text)) {
        matched = true;
        if (music_.has_value() && music_->second == token.text) {
            // Stop clears only when the token names the active asset (8.2).
            emit(WorldCommandKind::stop_music, music_->second, music_->first);
            music_.reset();
        }
        // Not the active asset: recognized, no effect.
    }
    return matched;
}

bool MissionRuntime::apply_spawn_trigger(const MissionToken &token, std::size_t object_index) {
    const MissionSpawnFields &fields = *definition_.objects[object_index].spawn;
    if (!list_contains(fields.spawn_trigger_tokens, token.text)) {
        return false;
    }
    MissionSpawnState &state = spawns_[spawn_rows_.at(object_index)];
    if (!state.spawned) {
        state.spawned = true;
        emit_spawns(state);
    }
    // Re-trigger of a spawned point: idempotent, no duplicate actor (8.3).
    return true;
}

// --- effects ------------------------------------------------------------------------

void MissionRuntime::fire_timer(std::size_t timer_index) {
    MissionTimerState &state = timers_[timer_index];
    state.fired = true; // one-shot even when repeat is authored
    const std::string origin =
        definition_.objects[state.object_index].display.value_or(std::string());
    for (const std::string &event : definition_.objects[state.object_index].timer->fire_tokens) {
        queue_token(event, origin);
    }
}

void MissionRuntime::fire_trigger(std::size_t trigger_index) {
    const MissionTriggerFields &fields = *definition_.objects[trigger_index].trigger;
    const std::string origin = definition_.objects[trigger_index].display.value_or(std::string());
    // Fire produces the event list first, then the action list (native
    // interpretation; both are authored command strings, 8.2.1).
    for (const std::string &event : fields.event_tokens) {
        queue_token(event, origin);
    }
    for (const std::string &event : fields.action_tokens) {
        queue_token(event, origin);
    }
}

void MissionRuntime::emit_spawns(const MissionSpawnState &spawn) {
    const MissionSpawnFields &fields = *definition_.objects[spawn.object_index].spawn;
    const std::string template_reference = fields.template_reference.value_or(std::string());
    emit(spawn.kind, template_reference, spawn.object_index);
    spawned_.push_back(
        MissionSpawnedActor{spawn.kind, template_reference, spawn.object_index, tick_});
}

void MissionRuntime::record_unhandled(const MissionToken &token) {
    std::string system = "unknown";
    const auto matches = deferred_.find(token.text);
    if (matches != deferred_.end() && !matches->second.empty()) {
        system = matches->second.front().system == System::dialog ? "dialog" : "timer";
    }
    unhandled_.tokens.push_back(MissionUnhandledToken{token, system});
    ++unhandled_.counts_by_system[system];
}

void MissionRuntime::drain_pending() {
    std::size_t drained = 0;
    while (!pending_.empty() && drained < kMaxPendingTokensPerDrain) {
        MissionToken token = std::move(pending_.front());
        pending_.pop_front();
        apply_token(token);
        ++drained;
    }
    // Overflow stays pending for the next call; the cap only bounds runaway
    // chains (decoded one-shot rules make chains terminate on their own).
}

void MissionRuntime::queue_token(std::string_view text, const std::string &origin) {
    MissionToken token;
    token.text = text;
    token.origin = origin;
    token.sequence = token_sequence_++;
    token.tick = tick_;
    pending_.push_back(std::move(token));
}

void MissionRuntime::emit(WorldCommandKind kind, std::string_view subject, std::uint64_t source) {
    WorldCommand command;
    command.kind = kind;
    command.tick = tick_;
    command.sequence = command_sequence_++;
    command.subject = subject;
    command.source_object = source;
    command_sink_.push_back(std::move(command));
}

std::optional<std::size_t> MissionRuntime::objective_row(std::size_t object_index) const {
    for (std::size_t index = 0; index < objectives_.size(); ++index) {
        if (objectives_[index].object_index == object_index) {
            return index;
        }
    }
    return std::nullopt;
}

// --- determinism (plan 9.3) -----------------------------------------------------------

void MissionRuntime::hash_section_into(std::size_t section, std::uint64_t &hash) const {
    switch (section) {
    case 0: { // clock
        mix_u64(hash, tick_);
        mix_u64(hash, token_sequence_);
        mix_u64(hash, command_sequence_);
        break;
    }
    case 1: { // objectives
        mix_u64(hash, objectives_.size());
        mix_optional_u64(hash, current_objective_);
        mix_optional_u64(hash, last_completed_);
        for (const MissionObjectiveState &state : objectives_) {
            mix_u64(hash, state.object_index);
            mix_u32(hash, static_cast<std::uint32_t>(state.status));
            mix_text(hash, state.key);
            mix_u64(hash, state.added_tick);
            mix_optional_u64(hash, state.completed_tick);
        }
        break;
    }
    case 2: { // triggers
        mix_u64(hash, triggers_.size());
        for (const MissionTriggerState &state : triggers_) {
            mix_bool(hash, state.enabled);
            mix_bool(hash, state.inside);
        }
        break;
    }
    case 3: { // timers
        mix_u64(hash, timers_.size());
        for (const MissionTimerState &state : timers_) {
            mix_bool(hash, state.started);
            mix_bool(hash, state.fired);
            mix_u64(hash, state.deadline_tick);
        }
        break;
    }
    case 4: { // relays
        mix_u64(hash, relays_.size());
        for (const MissionRelayState &state : relays_) {
            mix_bool(hash, state.fired);
        }
        break;
    }
    case 5: { // counters
        mix_u64(hash, counters_.size());
        for (const MissionCounterState &state : counters_) {
            mix_bool(hash, state.enabled);
            mix_u64(hash, static_cast<std::uint64_t>(state.count));
            mix_bool(hash, state.completed);
        }
        break;
    }
    case 6: { // dialogs
        mix_u64(hash, dialogs_.size());
        for (const MissionDialogState &state : dialogs_) {
            mix_u32(hash, static_cast<std::uint32_t>(state.status));
            mix_optional_u64(hash, state.started_tick);
            mix_optional_u64(hash, state.finished_tick);
        }
        break;
    }
    case 7: { // music
        mix_bool(hash, music_.has_value());
        if (music_.has_value()) {
            mix_u64(hash, music_->first);
            mix_text(hash, music_->second);
        }
        break;
    }
    case 8: { // spawns
        mix_u64(hash, spawns_.size());
        for (const MissionSpawnState &state : spawns_) {
            mix_u32(hash, static_cast<std::uint32_t>(state.kind));
            mix_bool(hash, state.deferred);
            mix_bool(hash, state.spawned);
        }
        break;
    }
    case 9: { // spawned-actor bookkeeping
        mix_u64(hash, spawned_.size());
        for (const MissionSpawnedActor &actor : spawned_) {
            mix_u32(hash, static_cast<std::uint32_t>(actor.kind));
            mix_text(hash, actor.template_reference);
            mix_u64(hash, actor.source_object);
            mix_u64(hash, actor.tick);
        }
        break;
    }
    case 10: { // pending queue
        mix_u64(hash, pending_.size());
        for (const MissionToken &token : pending_) {
            mix_text(hash, token.text);
            mix_text(hash, token.origin);
            mix_u64(hash, token.sequence);
            mix_u64(hash, token.tick);
        }
        break;
    }
    case 11: { // unhandled report (full text, per-system counts)
        mix_u64(hash, unhandled_.tokens.size());
        for (const MissionUnhandledToken &record : unhandled_.tokens) {
            mix_text(hash, record.system);
            mix_text(hash, record.token.text);
            mix_text(hash, record.token.origin);
            mix_u64(hash, record.token.sequence);
            mix_u64(hash, record.token.tick);
        }
        mix_u64(hash, unhandled_.counts_by_system.size());
        // std::map iteration is ordered by key: stable by construction.
        for (const auto &[system, count] : unhandled_.counts_by_system) {
            mix_text(hash, system);
            mix_u64(hash, count);
        }
        break;
    }
    default:
        break; // unknown section: hashes as empty
    }
}

std::uint64_t MissionRuntime::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (std::size_t section = 0; section < kHashSectionCount; ++section) {
        mix_text(hash, kHashSections[section]);
        hash_section_into(section, hash);
    }
    return hash;
}

std::vector<std::pair<std::string, std::uint64_t>> MissionRuntime::subsystem_hashes() const {
    std::vector<std::pair<std::string, std::uint64_t>> result;
    result.reserve(kHashSectionCount);
    for (std::size_t section = 0; section < kHashSectionCount; ++section) {
        std::uint64_t hash = kFnvOffsetBasis;
        mix_text(hash, kHashSections[section]);
        hash_section_into(section, hash);
        result.emplace_back(std::string(kHashSections[section]), hash);
    }
    return result;
}

} // namespace just_godot
