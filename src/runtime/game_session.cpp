#include "runtime/game_session.hpp"
#include "assets/terrain_reader.hpp"
#include "physics/stable_order.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <span>
#include <string_view>
#include <utility>

namespace just_godot {

namespace {

// Structured error factory for this library (same shape as the player
// controller's; source names the failing seam).
JCError session_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "game_session";
    error.offset = 0;
    error.reason = std::move(reason);
    return error;
}

// FNV-1a 64 offset basis / prime — the canonical hash encoding every seam
// in this repository uses (player_controller.hpp phase 11 and the composed
// services all feed the same basis/prime over fixed-order bytes).
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

std::uint64_t fnv_feed(std::uint64_t hash, const void *data, std::size_t size) noexcept {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= bytes[i];
        hash *= kFnvPrime;
    }
    return hash;
}

std::uint64_t fnv_feed_u64(std::uint64_t hash, std::uint64_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_u8(std::uint64_t hash, std::uint8_t value) noexcept {
    return fnv_feed(hash, &value, sizeof(value));
}

std::uint64_t fnv_feed_floats(std::uint64_t hash, const std::array<float, 3> &values) noexcept {
    return fnv_feed(hash, values.data(), values.size() * sizeof(float));
}

// The phase-2 chunk-streaming cell mapping: the 64 m terrain grid (the cell
// size the chunk-streamer header documents for the production adapter) with
// floor division, clamped into the int32 cell range (defensive; the
// simulation never approaches it). Labelled native: the metre -> cell
// mapping is the session's own choice, not a decoded value.
std::int32_t game_cell_coordinate(float metres) noexcept {
    const double cell = std::floor(static_cast<double>(metres) / 64.0);
    const double clamped = std::clamp(cell, -2147483648.0, 2147483647.0);
    return static_cast<std::int32_t>(clamped);
}

// The mission focus cells of the phase-2 streaming view (W1.5; labelled
// native focus policy): the objective + spawn positions of the mission
// definition, in definition order, deduplicated onto the 64 m cell grid (the
// same game_cell_coordinate mapping as the player cell). Position per object:
// the transform (values 9..11) when present, else the marker; only the
// CObjective / CAgentSpawnPoint / CVehicleSpawnPoint classes contribute (the
// classes the reader types with a position — docs sections 2.8/8.1). An
// object without a position is not a focus cell (never fabricated).
// Deterministic: definition order + linear dedup (mission object counts are
// bounded), no container iteration. The streamer's focus policy (focus cells
// always stream, outrank speculative neighbours — chunk_streamer.hpp) is the
// streamer's; this is the session-side cell list that feeds it. Without a
// mission the view stays player-only (the pre-W1.5 behavior, byte-identical).
std::vector<JcChunkCell> mission_focus_cells(const MissionDefinition &definition) {
    std::vector<JcChunkCell> cells;
    std::vector<JcChunkCell> seen;
    for (const MissionObject &object : definition.objects) {
        if (!object.class_name.has_value()) {
            continue;
        }
        const std::string &class_name = *object.class_name;
        if (class_name != "CObjective" && class_name != "CAgentSpawnPoint" &&
            class_name != "CVehicleSpawnPoint") {
            continue;
        }
        std::optional<MissionVec3> position;
        if (object.transform.has_value()) {
            position = object.transform->position;
        } else if (object.marker.has_value()) {
            position = object.marker;
        }
        if (!position.has_value()) {
            continue;
        }
        const JcChunkCell cell{game_cell_coordinate(position->x),
                               game_cell_coordinate(position->z)};
        bool duplicate = false;
        for (const JcChunkCell &other : seen) {
            if (other.x == cell.x && other.z == cell.z) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        seen.push_back(cell);
        cells.push_back(cell);
    }
    return cells;
}

// The player event flags byte (the same encoding as the JCSimulationStep
// phase-11 hash): grounded | stepped_up<<1 | snapped_down<<2 | blocked<<3.
std::uint8_t player_flag_byte(const JCPlayerState &state) noexcept {
    return static_cast<std::uint8_t>((state.grounded ? 1u : 0u) | (state.stepped_up ? 2u : 0u) |
                                     (state.snapped_down ? 4u : 0u) | (state.blocked ? 8u : 0u));
}

// True when every component of the player state is finite (the step()
// pre-validation: a non-finite state rejects BEFORE any phase mutates).
bool player_state_finite(const JCPlayerState &state) noexcept {
    for (float value : state.position) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    for (float value : state.velocity) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return true;
}

// True when every component of a 3-float vector is finite (the W4.4 flight
// input validation: feet position / landing target / water level).
bool vec3_finite(const std::array<float, 3> &values) noexcept {
    for (float value : values) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return true;
}

// Row-major local->world rotation matrix of a (x, y, z, w) quaternion (the
// capsule world's static box form). Normalized here; a zero-length
// quaternion reads identity (the capsule world rejects those at add time,
// this is defensively total).
std::array<float, 9> quaternion_to_rows(const std::array<float, 4> &q) noexcept {
    const float x = q[0];
    const float y = q[1];
    const float z = q[2];
    const float w = q[3];
    const float length = std::sqrt(x * x + y * y + z * z + w * w);
    if (!(length > 0.0f)) {
        return {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    }
    const float nx = x / length;
    const float ny = y / length;
    const float nz = z / length;
    const float nw = w / length;
    return {1.0f - 2.0f * (ny * ny + nz * nz), 2.0f * (nx * ny - nz * nw),
            2.0f * (nx * nz + ny * nw),        2.0f * (nx * ny + nz * nw),
            1.0f - 2.0f * (nx * nx + nz * nz), 2.0f * (ny * nz - nx * nw),
            2.0f * (nx * nz - ny * nw),        2.0f * (ny * nz + nx * nw),
            1.0f - 2.0f * (nx * nx + ny * ny)};
}

// Splits an authored token list on ASCII whitespace (space/tab/CR/LF): the
// same rule blo_reader and prototype_reader use for death-token strings. Empty
// pieces are dropped, order is kept.
std::vector<std::string> split_space_tokens(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t start = std::string_view::npos;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const bool separator = i == text.size() || text[i] == ' ' || text[i] == '\t' ||
                               text[i] == '\r' || text[i] == '\n';
        if (separator) {
            if (start != std::string_view::npos) {
                tokens.emplace_back(text.substr(start, i - start));
                start = std::string_view::npos;
            }
        } else if (start == std::string_view::npos) {
            start = i;
        }
    }
    return tokens;
}

} // namespace

// --- W0.6 state machine ---------------------------------------------------------

const char *jc_game_flow_state_name(JCGameFlowState state) noexcept {
    switch (state) {
    case JCGameFlowState::Boot:
        return "boot";
    case JCGameFlowState::FrontEnd:
        return "front_end";
    case JCGameFlowState::Loading:
        return "loading";
    case JCGameFlowState::Playing:
        return "playing";
    case JCGameFlowState::Complete:
        return "complete";
    case JCGameFlowState::Failed:
        return "failed";
    }
    return "unknown";
}

const char *jc_game_event_name(JCGameEvent event) noexcept {
    switch (event) {
    case JCGameEvent::boot_complete:
        return "boot_complete";
    case JCGameEvent::start_loading:
        return "start_loading";
    case JCGameEvent::loading_complete:
        return "loading_complete";
    case JCGameEvent::mission_complete:
        return "mission_complete";
    case JCGameEvent::mission_failed:
        return "mission_failed";
    case JCGameEvent::to_front_end:
        return "to_front_end";
    }
    return "unknown";
}

JCResult<JCGameFlowState> jc_game_flow_transition(JCGameFlowState state,
                                                  JCGameEvent event) noexcept {
    // The documented transition table (plan W0.6) is exhaustive: every
    // state accepts exactly the events below; every other pair is rejected.
    // Total: an out-of-range enumerator matches no case and is rejected.
    switch (state) {
    case JCGameFlowState::Boot:
        if (event == JCGameEvent::boot_complete) {
            return JCResult<JCGameFlowState>::ok(JCGameFlowState::FrontEnd);
        }
        break;
    case JCGameFlowState::FrontEnd:
        if (event == JCGameEvent::start_loading) {
            return JCResult<JCGameFlowState>::ok(JCGameFlowState::Loading);
        }
        break;
    case JCGameFlowState::Loading:
        if (event == JCGameEvent::loading_complete) {
            return JCResult<JCGameFlowState>::ok(JCGameFlowState::Playing);
        }
        break;
    case JCGameFlowState::Playing:
        if (event == JCGameEvent::mission_complete) {
            return JCResult<JCGameFlowState>::ok(JCGameFlowState::Complete);
        }
        if (event == JCGameEvent::mission_failed) {
            return JCResult<JCGameFlowState>::ok(JCGameFlowState::Failed);
        }
        break;
    case JCGameFlowState::Complete:
    case JCGameFlowState::Failed:
        if (event == JCGameEvent::to_front_end) {
            return JCResult<JCGameFlowState>::ok(JCGameFlowState::FrontEnd);
        }
        break;
    }
    return JCResult<JCGameFlowState>::err(
        session_error(JCErrorCode::invalid_argument,
                      std::string("transition rejected: ") + jc_game_flow_state_name(state) +
                          " does not accept " + jc_game_event_name(event)));
}

std::uint32_t jc_game_allowed_actions(JCGameFlowState state, std::uint8_t substates) noexcept {
    // The allowed-inputs table (W0.6): only Playing with no blocking
    // sub-state lets input reach the simulation; every other state (and any
    // Playing state under fmv/pause/save-load) consumes everything.
    if (state != JCGameFlowState::Playing) {
        return 0;
    }
    if ((substates & kJCGameSubstateAll) != 0) {
        return 0;
    }
    return kJCGameAllInputActions;
}

JCInputFrame jc_game_filter_frame(JCGameFlowState state, std::uint8_t substates,
                                  const JCInputFrame &frame) noexcept {
    const std::uint32_t allowed = jc_game_allowed_actions(state, substates);
    JCInputFrame out = frame;
    out.actions = frame.actions & allowed;
    if (allowed == 0) {
        // No input is consumed in this state: the analog axes are zeroed
        // too (menu/FMV/pause moments never move the simulation).
        out.move_x = 0;
        out.move_z = 0;
        out.look_pitch = 0;
        out.look_yaw = 0;
    }
    return out;
}

// --- the session ------------------------------------------------------------------

JCGameSession::JCGameSession(JCCheckpointServicePolicy policy) : checkpoint_service_(policy) {}

JCResult<std::unique_ptr<JCGameSession>>
JCGameSession::create(float spawn_x, float spawn_z, float feet_y,
                      const JCCheckpointServicePolicy &policy) {
    // Inputs: the spawn point (x, z) with the feet at feet_y and the
    // checkpoint servicing policy. Outputs: a heap session at tick 0 in the
    // Boot flow state with the player standing (grounded) at the spawn.
    // Errors (invalid_argument): a non-finite spawn float, or player
    // controller creation failure (forwarded from JCPlayerController).
    if (!std::isfinite(spawn_x) || !std::isfinite(spawn_z) || !std::isfinite(feet_y)) {
        return JCResult<std::unique_ptr<JCGameSession>>::err(
            session_error(JCErrorCode::invalid_argument, "spawn position component is non-finite"));
    }
    std::unique_ptr<JCGameSession> session(new JCGameSession(policy));
    auto player = JCPlayerController::create(&session->collision_world_);
    if (!player.has_value()) {
        return JCResult<std::unique_ptr<JCGameSession>>::err(player.error());
    }
    JCPlayerState spawn;
    spawn.position = {spawn_x, feet_y + player.value().feet_offset(), spawn_z};
    spawn.grounded = true;
    player.value().set_state(spawn);
    session->player_ = std::move(player.value());
    return JCResult<std::unique_ptr<JCGameSession>>::ok(std::move(session));
}

JCResult<JCGameFlowState> JCGameSession::transition(JCGameEvent event) {
    // Inputs: one flow event. Outputs: the new flow state. Errors
    // (invalid_argument): the state does not accept the event (nothing
    // changes — the pure transition function rejected it).
    auto next = jc_game_flow_transition(flow_, event);
    if (!next.has_value()) {
        return JCResult<JCGameFlowState>::err(next.error());
    }
    flow_ = next.value();
    return JCResult<JCGameFlowState>::ok(flow_);
}

JCResult<JCGameFlowState> JCGameSession::start_mission(MissionDefinition definition) {
    // Inputs: the decoded mission definition (taken by value — the type is
    // move-only; it is MOVED into its home: the spawn realizer when a
    // resolver is attached, otherwise the session's own storage). Outputs:
    // the mission active at tick 0 of its own clock, the present spawns
    // drained through the consumer/sink path, the flow state moved
    // FrontEnd -> Loading (returned). Errors (invalid_argument): a flow
    // state other than FrontEnd (nothing changes).
    if (flow_ != JCGameFlowState::FrontEnd) {
        return JCResult<JCGameFlowState>::err(session_error(
            JCErrorCode::invalid_argument,
            std::string("mission start requires the front_end flow state (current: ") +
                jc_game_flow_state_name(flow_) + ")"));
    }
    // W5.4: a new mission has new sequencer rows; drop the previous mission's
    // players. Registered timelines stay (they are content-keyed by name).
    sequence_players_.clear();
    // W6: a new mission re-arms the combat bookkeeping (the spawn sink is
    // rebuilt below) and restores the player, as on a fresh start. The combat
    // loadout persists (it is equipment, not mission state).
    last_damage_profile_entries_ = 0;
    // W6.4: a new mission re-seeds the agent population. The behaviour
    // caches and the attached navigation graph are content, kept across
    // missions.
    agents_.clear();
    agent_over_budget_ = 0;
    last_agent_scan_entries_ = 0;
    destroyed_actors_ = 0;
    last_destroyed_spawn_index_ = kInvalidSpawnIndex;
    last_destroyed_lod_.clear();
    death_token_sequence_ = 0;
    player_dead_ = false;
    jc_damageable_restore(player_damageable_);
    fall_down_speed_ = 0.0f;
    was_airborne_ = false;

    // Move the definition into its home and build the spawn path when a
    // resolver is attached: the realizer binds the definition, the registry
    // and the resolver (it is bound to exactly one definition for its
    // lifetime, so it is built here, not at attach time); the sink binds the
    // realizer. Without a resolver the definition stays in the session's own
    // storage (the MissionRuntime references it; no spawn path exists).
    if (resolver_ != nullptr) {
        spawn_realizer_.emplace(std::move(definition), registry_, *resolver_);
        spawn_sink_.emplace(*spawn_realizer_);
    } else {
        definition_ = std::move(definition);
    }
    const MissionDefinition &home =
        spawn_realizer_.has_value() ? spawn_realizer_->definition() : definition_;
    mission_.emplace(home);
    // W5.5: the flow state machine observes the VM and owns the outcome/HUD
    // bookkeeping. Declared after mission_ (destroyed first).
    mission_flow_.emplace(home);
    // Build the command realizer when an audio director is attached: it
    // owns the eight non-spawn sinks (audio/music/hud/teleport/checkpoint/
    // movie/status/enable_actor) and the transient flags.
    if (audio_ != nullptr) {
        command_realizer_.emplace(*audio_);
    }
    // Wire the consumer: the spawn sink's on_spawn plus the command
    // realizer's eight remaining sinks (the documented composition; empty
    // structs stay unregistered, so missing services simply record fewer
    // effects — the consumer always records every command regardless).
    JCWorldCommandSinks base =
        spawn_sink_.has_value() ? spawn_sink_->sinks() : JCWorldCommandSinks{};
    JCWorldCommandSinks overlay =
        command_realizer_.has_value() ? command_realizer_->sinks() : JCWorldCommandSinks{};
    consumer_.emplace(jc_compose_world_command_sinks(std::move(base), std::move(overlay)));

    // Drain the present spawns: start_level() emits the spawn points with
    // empty spawn_trigger_tokens (mission_runtime.hpp 2.8) in root order;
    // the consumer classifies them and the spawn sink realizes each through
    // the realizer (labelled skips stay skips — never a crash, never a
    // fabricated actor).
    drain_commands(mission_->start_level());

    // FrontEnd -> Loading (the pure transition accepted it by construction;
    // the result is checked anyway — total contract).
    auto next = jc_game_flow_transition(flow_, JCGameEvent::start_loading);
    if (!next.has_value()) {
        return JCResult<JCGameFlowState>::err(next.error());
    }
    flow_ = next.value();
    return JCResult<JCGameFlowState>::ok(flow_);
}

JCResult<std::size_t> JCGameSession::process_token(const MissionToken &token) {
    // Inputs: one external mission token. Outputs: the VM effects applied,
    // every emitted command drained through the consumer, and the drained
    // command count. Errors (invalid_argument): no mission is active. Total
    // afterwards (the VM has no error path).
    if (!mission_.has_value()) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "no mission is active"));
    }
    const std::vector<WorldCommand> commands = mission_->process(token);
    drain_commands(commands);
    if (mission_flow_.has_value()) {
        mission_flow_->observe_token(token);
        mission_flow_->observe(*mission_);
    }
    return JCResult<std::size_t>::ok(commands.size());
}

JCResult<MissionMovieFinish> JCGameSession::finish_playing_movie(bool skipped) {
    // W11.1: the presentation layer reported the movie end; this is the
    // mission-state owner feeding the VM the authored end token.
    if (!mission_.has_value()) {
        return JCResult<MissionMovieFinish>::err(
            session_error(JCErrorCode::invalid_argument, "no mission is active"));
    }
    MissionMovieFinish finish = mission_->finish_movie(skipped);
    drain_commands(finish.commands);
    if (mission_flow_.has_value()) {
        if (!finish.token.text.empty()) {
            mission_flow_->observe_token(finish.token);
        }
        mission_flow_->observe(*mission_);
    }
    return JCResult<MissionMovieFinish>::ok(std::move(finish));
}

void JCGameSession::request_mission_complete() {
    if (mission_flow_.has_value()) {
        mission_flow_->request_complete();
        observe_mission_flow();
    }
}

void JCGameSession::fail_mission(std::string reason) {
    if (mission_flow_.has_value()) {
        mission_flow_->fail(std::move(reason));
    }
}

JCResult<std::size_t> JCGameSession::restore_checkpoint(std::uint32_t checkpoint_id,
                                                        const JCStateRestoreGate &gate) {
    if (!mission_.has_value() || !mission_flow_.has_value()) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "no mission is active"));
    }
    JCStateRecordSet target;
    auto restored = checkpoint_service_.restore(target, checkpoint_id, gate);
    if (!restored.has_value()) {
        return JCResult<std::size_t>::err(restored.error());
    }
    bool applied_flow = false;
    for (const JCStateRecord &record : target) {
        if (record.kind != JCRecordKind::mission_flow) {
            continue;
        }
        const auto *payload = std::get_if<JCMissionFlowRecord>(&record.payload);
        if (payload == nullptr) {
            return JCResult<std::size_t>::err(session_error(
                JCErrorCode::invalid_argument, "mission checkpoint record has a foreign payload"));
        }
        const std::span<const std::uint8_t> blob(payload->bytes.data(), payload->bytes.size());
        if (!mission_flow_->restore_checkpoint_blob(blob, *mission_)) {
            return JCResult<std::size_t>::err(
                session_error(JCErrorCode::invalid_argument, "mission checkpoint blob rejected"));
        }
        applied_flow = true;
    }
    if (!applied_flow) {
        // The set carried no mission state (a caller-captured checkpoint):
        // the save-system restore happened, nothing mission-side to apply.
        return JCResult<std::size_t>::ok(restored.value());
    }
    // A restored sequence row re-engages from its timeline start: the exact
    // mid-sequence cursor is presentation state, not VM state.
    sequence_players_.clear();
    return JCResult<std::size_t>::ok(restored.value());
}

JCStateRecordSet JCGameSession::capture_save_state() const {
    // The caller capture first (it may carry future combat/agent records),
    // then the live mission flow and the session fields. Same replacement
    // rule as checkpoint_capture_for_service: at most one mission_flow.
    JCStateRecordSet records = checkpoint_capture_;
    records.erase(std::remove_if(records.begin(), records.end(),
                                 [](const JCStateRecord &record) {
        return record.kind == JCRecordKind::mission_flow ||
               record.kind == JCRecordKind::session_state;
    }),
                  records.end());
    if (mission_.has_value() && mission_flow_.has_value()) {
        const std::vector<std::uint8_t> blob = mission_flow_->checkpoint_blob(*mission_);
        if (!blob.empty()) {
            JCStateRecord record;
            record.kind = JCRecordKind::mission_flow;
            record.stable_id = 0;
            JCMissionFlowRecord payload;
            std::copy(blob.begin(), blob.end(), payload.bytes.begin());
            record.payload = std::move(payload);
            records.push_back(std::move(record));
        }
    }
    JCSessionStateRecord session;
    session.tick = tick_;
    session.flow = static_cast<std::uint8_t>(flow_);
    session.substates = substates_;
    if (player_.has_value()) {
        const JCPlayerState &player = player_->state();
        session.player_flags = player_flag_byte(player);
        session.position = player.position;
        session.velocity = player.velocity;
    }
    session.anim_state = static_cast<std::uint8_t>(anim_cursor_.state);
    session.anim_time = anim_cursor_.time_in_state;
    session.anim_tick = anim_cursor_.tick;
    if (water_.has_value()) {
        session.water_present = 1;
        session.water_state = static_cast<std::uint8_t>(water_->state);
        session.water_depth = water_->depth;
        session.water_submerged = water_->submerged ? 1 : 0;
        session.water_ticks = water_->water_ticks;
    }
    JCStateRecord record;
    record.kind = JCRecordKind::session_state;
    // Reserved identity: 0 is the mission-flow record; 0xFFFFFFFF is the
    // session record (the save system requires unique stable ids per set).
    record.stable_id = 0xFFFFFFFFu;
    record.payload = session;
    records.push_back(std::move(record));
    // W6.6: every live death ragdoll contributes its versioned warm state
    // (the pure pose authority).
    append_ragdoll_capture_records(records);
    // W7.3: every driven vehicle contributes its chassis/engine state.
    append_vehicle_physics_capture_records(records);
    // W8.1: every active floating body contributes its pose/velocities/damping.
    append_floating_body_capture_records(records);
    return records;
}

void JCGameSession::append_ragdoll_capture_records(JCStateRecordSet &records) const {
    for (const auto &[index, ragdoll] : ragdolls_) {
        (void)index;
        bool duplicate = false;
        for (const JCStateRecord &existing : records) {
            if (existing.kind == JCRecordKind::ragdoll_warm_state &&
                existing.stable_id == ragdoll.logical_index) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        auto blob = jc_ragdoll_warm_state_serialize(jc_ragdoll_death_capture(ragdoll));
        if (!blob.has_value() || blob.value().size() != kJCRagdollWarmStateBlobBytes) {
            continue; // non-finite pose: never invented (the solver keeps finite)
        }
        JCStateRecord ragdoll_record;
        ragdoll_record.kind = JCRecordKind::ragdoll_warm_state;
        ragdoll_record.stable_id = ragdoll.logical_index;
        JCRagdollWarmStateRecord payload;
        std::copy(blob.value().begin(), blob.value().end(), payload.bytes.begin());
        ragdoll_record.payload = std::move(payload);
        records.push_back(std::move(ragdoll_record));
    }
}

JCResult<std::size_t> JCGameSession::restore_save_state(std::span<const std::uint8_t> bytes,
                                                        const JCStateRestoreGate &gate) {
    // Gate + validation first: the save system replaces `target` only after
    // every check passed, so a refused restore leaves the session untouched.
    JCStateRecordSet target;
    JCResult<std::size_t> restored = jc_apply_state_restore(target, bytes, gate);
    if (!restored) {
        return JCResult<std::size_t>::err(std::move(restored.error()));
    }
    // Semantic pre-validation of the session record BEFORE anything applies:
    // the save system guarantees structure and finite floats, not enum ranges.
    for (const JCStateRecord &record : target) {
        if (record.kind != JCRecordKind::session_state) {
            continue;
        }
        const auto *session = std::get_if<JCSessionStateRecord>(&record.payload);
        if (session == nullptr) {
            return JCResult<std::size_t>::err(session_error(
                JCErrorCode::invalid_argument, "session state record has a foreign payload"));
        }
        if (session->flow > static_cast<std::uint8_t>(JCGameFlowState::Failed)) {
            return JCResult<std::size_t>::err(
                session_error(JCErrorCode::invalid_argument, "session state flow is out of range"));
        }
        if (session->anim_state >= kJcAnimStateCount) {
            return JCResult<std::size_t>::err(session_error(
                JCErrorCode::invalid_argument, "session state animation state is out of range"));
        }
        if (session->water_present != 0 &&
            session->water_state > static_cast<std::uint8_t>(JcWaterState::Swimming)) {
            return JCResult<std::size_t>::err(session_error(
                JCErrorCode::invalid_argument, "session state water state is out of range"));
        }
    }
    // Mission flow first (the existing W5.5 path). A set carrying mission
    // state needs an active mission; nothing is applied otherwise.
    bool applied_flow = false;
    for (const JCStateRecord &record : target) {
        if (record.kind != JCRecordKind::mission_flow) {
            continue;
        }
        if (!mission_.has_value() || !mission_flow_.has_value()) {
            return JCResult<std::size_t>::err(
                session_error(JCErrorCode::invalid_argument, "no mission is active"));
        }
        const auto *payload = std::get_if<JCMissionFlowRecord>(&record.payload);
        if (payload == nullptr) {
            return JCResult<std::size_t>::err(session_error(
                JCErrorCode::invalid_argument, "mission checkpoint record has a foreign payload"));
        }
        const std::span<const std::uint8_t> blob(payload->bytes.data(), payload->bytes.size());
        if (!mission_flow_->restore_checkpoint_blob(blob, *mission_)) {
            return JCResult<std::size_t>::err(
                session_error(JCErrorCode::invalid_argument, "mission checkpoint blob rejected"));
        }
        applied_flow = true;
    }
    if (applied_flow) {
        sequence_players_.clear();
    }
    // Session fields. Pre-validated above, so the only assignments here.
    for (const JCStateRecord &record : target) {
        if (record.kind != JCRecordKind::session_state) {
            continue;
        }
        const auto *session = std::get_if<JCSessionStateRecord>(&record.payload);
        if (session == nullptr) {
            continue; // pre-validation rejected this already
        }
        tick_ = session->tick;
        flow_ = static_cast<JCGameFlowState>(session->flow);
        substates_ = static_cast<std::uint8_t>(session->substates & kJCGameSubstateAll);
        last_frame_actions_ = 0;
        if (player_.has_value()) {
            JCPlayerState player = player_->state();
            player.position = session->position;
            player.velocity = session->velocity;
            player.grounded = (session->player_flags & 1u) != 0;
            player.stepped_up = (session->player_flags & 2u) != 0;
            player.snapped_down = (session->player_flags & 4u) != 0;
            player.blocked = (session->player_flags & 8u) != 0;
            player_->set_state(player);
        }
        anim_cursor_.state = static_cast<JcAnimState>(session->anim_state);
        anim_cursor_.time_in_state = session->anim_time;
        anim_cursor_.tick = session->anim_tick;
        if (session->water_present != 0) {
            JcWaterRuntimeState water;
            water.state = static_cast<JcWaterState>(session->water_state);
            water.depth = session->water_depth;
            water.submerged = session->water_submerged != 0;
            water.water_ticks = session->water_ticks;
            water_ = water;
        } else {
            water_.reset();
        }
        // W8.3: the water presentation edge tracker is not checkpointed (it is
        // derived presentation state); reset it so a restored run starts clean
        // from the restored water state instead of a stale edge.
        water_fx_state_ = JcWaterFxState{};
        water_fx_projectile_hits_.clear();
        water_fx_ = JcWaterFxSnapshot{};
    }
    // W7.3: restore the driven-vehicle records (registry state always; the
    // attached Jolt vehicle too when this session still owns it).
    if (!apply_vehicle_physics_records(target)) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "vehicle physics record rejected"));
    }
    // W8.1: restore the floating-body records (registry state always; the
    // attached sea chassis too when this session still owns it).
    if (!apply_floating_body_records(target)) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "floating body record rejected"));
    }
    // W6.6: a save carrying the session state is authoritative for the
    // ragdoll runtime (the pure pose authority): the runtime is replaced and
    // every carried warm state re-applies. Each blob validates itself before
    // anything is applied; a rejected blob aborts the restore with its named
    // reason.
    bool carries_session_state = false;
    for (const JCStateRecord &record : target) {
        if (record.kind == JCRecordKind::session_state) {
            carries_session_state = true;
            break;
        }
    }
    if (carries_session_state) {
        std::vector<JCRagdollWarmState> restored_ragdolls;
        for (const JCStateRecord &record : target) {
            if (record.kind != JCRecordKind::ragdoll_warm_state) {
                continue;
            }
            const auto *payload = std::get_if<JCRagdollWarmStateRecord>(&record.payload);
            if (payload == nullptr) {
                return JCResult<std::size_t>::err(session_error(
                    JCErrorCode::invalid_argument, "ragdoll record has a foreign payload"));
            }
            auto decoded = jc_ragdoll_warm_state_deserialize(
                std::span<const std::uint8_t>(payload->bytes.data(), payload->bytes.size()));
            if (!decoded.has_value()) {
                return JCResult<std::size_t>::err(std::move(decoded.error()));
            }
            restored_ragdolls.push_back(std::move(decoded.value()));
        }
        ragdolls_.clear();
        ragdoll_physics_handles_.clear();
        for (const JCRagdollWarmState &state : restored_ragdolls) {
            auto applied = restore_ragdoll_warm_state(state);
            if (!applied.has_value()) {
                return JCResult<std::size_t>::err(std::move(applied.error()));
            }
        }
    }
    // A restored run re-engages from the restored tick; the cached hash is
    // refreshed so hash() reads the restored state (not the pre-restore one).
    state_hash_ = compute_state_hash();
    return JCResult<std::size_t>::ok(target.size());
}

JCResult<std::size_t> JCGameSession::restore_save_records(const JCStateRecordSet &records,
                                                          const JCStateRestoreGate &gate) {
    JCResult<std::vector<std::uint8_t>> serialized = jc_serialize_state_records(records);
    if (!serialized) {
        return JCResult<std::size_t>::err(std::move(serialized.error()));
    }
    return restore_save_state(std::span<const std::uint8_t>(serialized.value()), gate);
}

JCResult<std::size_t> JCGameSession::register_sequence(std::string name,
                                                       std::span<const std::uint8_t> bytes) {
    // Inputs: the mission's authored sequence_file name and the `.seq` bytes.
    // Outputs: the parsed timeline's entry count. Errors: invalid_argument
    // for an empty name; the parser's structured error for malformed bytes
    // (nothing is stored then).
    if (name.empty()) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "sequence name is empty"));
    }
    auto parsed = jc_parse_sequence(bytes, name);
    if (!parsed.has_value()) {
        return JCResult<std::size_t>::err(std::move(parsed.error()));
    }
    const std::size_t entry_count = parsed.value().entries.size();
    sequences_[std::move(name)] = std::move(parsed.value());
    return JCResult<std::size_t>::ok(entry_count);
}

JCResult<std::size_t>
JCGameSession::register_audio_mapping(const JCWorldCommandAudioMapping &mapping) {
    // Inputs: one play_audio mapping. Errors (invalid_argument): no command
    // realizer (attach an audio director and start a mission first), or the
    // realizer's own validation (empty sound, unset bank slot, duplicate).
    if (!command_realizer_.has_value()) {
        return JCResult<std::size_t>::err(session_error(
            JCErrorCode::invalid_argument,
            "no world-command realizer: attach an audio director and start a mission first"));
    }
    return command_realizer_->register_audio_mapping(mapping);
}

JCResult<std::size_t> JCGameSession::submit_checkpoint_request(const JCCheckpointRequest &request) {
    // Forwards to the checkpoint service (the documented injected-request
    // input). Errors: duplicate_checkpoint_id / unknown_request_kind.
    return checkpoint_service_.submit(request);
}

JCResult<std::size_t> JCGameSession::set_checkpoint_capture(const JCStateRecordSet &records) {
    // Validates eagerly (serialize = validate + encode): an invalid set is
    // rejected here and the previous set is kept, so phase-10 servicing can
    // never fail on validation. Errors: forwarded save-system reasons.
    // Outputs: the number of records stored.
    auto serialized = jc_serialize_state_records(records);
    if (!serialized.has_value()) {
        return JCResult<std::size_t>::err(serialized.error());
    }
    checkpoint_capture_ = records;
    return JCResult<std::size_t>::ok(records.size());
}

JCResult<std::uint32_t> JCGameSession::attach_terrain(const TerrainWorldPlan &plan) {
    // One-shot: the Jolt heightfield body cannot be removed at this stage, so
    // a second attach is rejected before anything mutates (nothing changes).
    if (terrain_.has_value()) {
        JCError error;
        error.code = JCErrorCode::invalid_argument;
        error.source = "game_session";
        error.offset = 0;
        error.reason = "terrain already attached (the heightfield body cannot be removed)";
        return JCResult<std::uint32_t>::err(error);
    }

    // With a physics world: add the byte-quantized collision heightfield body
    // (decision D1) at the plan's section 1007 jolt offset on the terrain
    // stable slot. The samples are consumed once at creation (the caller's
    // buffer may be released), so the plan's collision samples feed straight
    // into the desc. Atomic: nothing is stored (and the capsule field is not
    // fed) unless the body is added. Without an attached physics world NO
    // collision body is created (labelled: attach the world BEFORE this call
    // when the Jolt collision surface is needed); the plan is still stored
    // and the capsule field is still fed below.
    std::uint32_t body_handle = kJCTerrainNoBody;
    bool body_valid = false;
    if (physics_ != nullptr) {
        JCPhysicsTerrainDesc desc;
        desc.samples = std::span<const float>(plan.collision.samples);
        desc.sample_count = plan.collision.sample_count;
        desc.node_spacing = plan.collision.node_spacing;
        desc.position = plan.collision.jolt_offset;
        desc.stable_ordinal = jc_stable_class_base(JCPhysicsBodyClass::terrain);
        auto body = physics_->add_terrain_heightfield(desc);
        if (!body.has_value()) {
            return JCResult<std::uint32_t>::err(body.error());
        }
        body_handle = body.value();
        body_valid = true;
    }

    // Store the plan and feed the player capsule world (W4.3): the capsule
    // ground support comes from the plan's capsule field (decision D1 byte
    // path — the plan builder forces the field's Physics slot to the guest
    // byte model). The borrowed pointer targets the session's own plan copy
    // (terrain_ above): the session owns the parsed field for as long as it
    // lives, and the collision world only reads it during step() — both are
    // session members with no cross-dereference at destruction. Plans on
    // grids smaller than the decoded 512x512 carry an unsampleable field
    // (jc_terrain_sample_bilinear's contract): the capsule simply has no
    // terrain ground there.
    terrain_ = plan;
    terrain_body_ = body_handle;
    terrain_body_valid_ = body_valid;
    if (terrain_->capsule_field.has_value()) {
        collision_world_.set_terrain(&*terrain_->capsule_field, TerrainSourceSlot::Physics);
    }
    return JCResult<std::uint32_t>::ok(body_handle);
}

std::vector<JcChunkCell> JCGameSession::focus_cells() const {
    // The W1.5 diagnostic/test surface for the phase-2 streaming view: the
    // same mission_focus_cells rule step() feeds the streamer with. Empty
    // without a mission (the view stays player-only).
    if (!mission_.has_value()) {
        return {};
    }
    return mission_focus_cells(mission_->definition());
}

JCResult<std::uint32_t> JCGameSession::add_static_box(const JCStaticBoxDesc &desc) {
    // API-only seam (W4.3): forwards into the session-owned capsule collision
    // world (the player's collision surface). Nothing else is fed — the Jolt
    // world and the scene graph are W1.4's concern. W6.2 keeps a parallel copy
    // of the accepted description (insertion order = handle) so the combat
    // trace can see the same static bodies. Errors forwarded from
    // JCCapsuleCollisionWorld::add_static_box (nothing is stored on failure).
    JCResult<std::uint32_t> added = collision_world_.add_static_box(desc);
    if (added.has_value()) {
        combat_static_boxes_.push_back(desc);
    }
    return added;
}

JCResult<JCPlayerState> JCGameSession::apply_teleport(const JCWorldCommandTeleportPoint &point) {
    // Spawn semantics (W4.3; labelled native wiring over decoded records):
    // the point is the FEET position (create()'s spawn convention — the
    // capsule centre lands at point.y + the feet offset), the velocity is
    // zeroed and the player is grounded. The event flags stay false (a fresh
    // spawn, not a step outcome). The position payload is undefined until the
    // W5 mission-token producer lands (mission_tokens.hpp), so the seam
    // applies the record verbatim and never fabricates one.
    if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z)) {
        return JCResult<JCPlayerState>::err(session_error(
            JCErrorCode::invalid_argument, "teleport position component is non-finite"));
    }
    if (!player_.has_value()) {
        return JCResult<JCPlayerState>::err(
            session_error(JCErrorCode::invalid_argument, "no player controller"));
    }
    JCPlayerState state;
    state.position = {point.x, point.y + player_->feet_offset(), point.z};
    state.velocity = {0.0f, 0.0f, 0.0f};
    state.grounded = true;
    player_->set_state(state);
    return JCResult<JCPlayerState>::ok(player_->state());
}

JCResult<std::size_t>
JCGameSession::register_teleport_point(const JCWorldCommandTeleportPoint &point) {
    // Forwards to the command realizer's teleport table (the phase-8
    // application resolves recorded subjects through it). The coordinate
    // finiteness is validated HERE (the realizer validates the subject only)
    // so the phase-8 application can never fail on a registered point.
    if (!command_realizer_.has_value()) {
        return JCResult<std::size_t>::err(session_error(
            JCErrorCode::invalid_argument,
            "no world-command realizer: attach an audio director and start a mission first"));
    }
    if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z)) {
        return JCResult<std::size_t>::err(session_error(JCErrorCode::invalid_argument,
                                                        "teleport point coordinate is non-finite"));
    }
    return command_realizer_->register_teleport_point(point);
}

JCResult<std::size_t> JCGameSession::inject_world_command(const WorldCommand &command) {
    // Injection seam (W4.3, labelled native wiring): the same drain the
    // phase-2 VM path uses, for producers outside the mission VM. The
    // teleport kind has no MissionRuntime producer yet (mission_tokens.hpp —
    // owner: W5 mission tokens); until it lands this is how the phase-8
    // teleport application is exercised end to end. The command's fields
    // pass through verbatim (the seam never invents tick/sequence).
    if (!consumer_.has_value()) {
        return JCResult<std::size_t>::err(session_error(
            JCErrorCode::invalid_argument, "no world-command consumer: start a mission first"));
    }
    const std::vector<WorldCommand> commands{command};
    drain_commands(commands);
    return JCResult<std::size_t>::ok(1);
}

JCResult<JCPlayerState> JCGameSession::begin_flight(const std::array<float, 3> &feet_position,
                                                    bool auto_deploy) {
    // W4.4: starts the native freefall/parachute controller from a FEET point
    // (the create()/apply_teleport convention — the capsule centre lands at
    // feet.y + the capsule feet offset). The guidance arm is evaluated HERE
    // (session policy): terrain attached AND the terrain height under the
    // start below the water level (start-over-water). The target-supplied half
    // of the gate is checked when the flight world is built. Attach terrain
    // BEFORE this call for guidance; without terrain the arm stays false.
    if (!player_.has_value()) {
        return JCResult<JCPlayerState>::err(
            session_error(JCErrorCode::invalid_argument, "no player controller"));
    }
    if (!vec3_finite(feet_position)) {
        return JCResult<JCPlayerState>::err(session_error(
            JCErrorCode::invalid_argument, "flight feet position has a non-finite component"));
    }
    const std::array<float, 3> center{feet_position[0], feet_position[1] + player_->feet_offset(),
                                      feet_position[2]};
    flight_start_center_ = center;
    flight_start_over_water_ = false;
    flight_guided_armed_ = terrain_.has_value();
    if (flight_guided_armed_ && collision_world_.terrain() != nullptr) {
        const float water = flight_water_override_ ? flight_water_level_ : terrain_->water_level;
        const auto ground = jc_terrain_sample_bilinear(*collision_world_.terrain(), center[0],
                                                       center[2], collision_world_.terrain_slot());
        flight_start_over_water_ = ground.has_value() && ground.value() < water;
        flight_guided_armed_ = flight_start_over_water_;
    }
    JCPlayerState state = player_->state();
    flight_.emplace();
    jc_flight_start_freefall(state, *flight_, center, auto_deploy);
    player_->set_state(state);
    return JCResult<JCPlayerState>::ok(player_->state());
}

JCResult<bool> JCGameSession::set_flight_landing_target(const std::array<float, 3> &target) {
    // Stores the decoded landing target the guidance law steers toward. The
    // W5 teleport producer is a separate seam (not implemented here); the
    // caller supplies the decoded point. Guidance engages only when the arm
    // flag from begin_flight is set AND this target is present.
    if (!vec3_finite(target)) {
        return JCResult<bool>::err(session_error(
            JCErrorCode::invalid_argument, "flight landing target has a non-finite component"));
    }
    flight_landing_target_ = target;
    return JCResult<bool>::ok(flight_guided_armed_);
}

JCResult<bool> JCGameSession::set_flight_water(bool has_water, float level) {
    // Overrides the flight water plane. When never called, the flight water is
    // the terrain plan's water level when terrain is attached, else no water.
    if (has_water && !std::isfinite(level)) {
        return JCResult<bool>::err(
            session_error(JCErrorCode::invalid_argument, "flight water level is non-finite"));
    }
    flight_water_override_ = true;
    flight_water_has_ = has_water;
    flight_water_level_ = level;
    return JCResult<bool>::ok(true);
}

JcFlightWorld JCGameSession::build_flight_world() const noexcept {
    // The flight world the phase-3 tick samples through: the session-owned
    // collision world (terrain), the effective water plane and the decoded
    // landing target (only when guidance is armed AND a target is stored).
    JcFlightWorld world;
    world.collision = &collision_world_;
    if (flight_water_override_) {
        world.has_water = flight_water_has_;
        world.water_level = flight_water_level_;
    } else if (terrain_.has_value()) {
        world.has_water = true;
        world.water_level = terrain_->water_level;
    }
    if (flight_guided_armed_ && flight_landing_target_.has_value()) {
        world.has_landing_target = true;
        world.landing_target = *flight_landing_target_;
    }
    return world;
}

JCResult<bool> JCGameSession::set_water_locomotion(bool has_water, float level) {
    // Overrides the water locomotion plane (the same policy shape as
    // set_flight_water). When never called, the water plane is the terrain
    // plan's water level when terrain is attached, else no water. The phase-3
    // water tick still needs a terrain sample under the feet to engage; the
    // override only moves the plane.
    if (has_water && !std::isfinite(level)) {
        return JCResult<bool>::err(
            session_error(JCErrorCode::invalid_argument, "water locomotion level is non-finite"));
    }
    water_override_ = true;
    water_has_ = has_water;
    water_level_ = level;
    return JCResult<bool>::ok(true);
}

bool JCGameSession::build_water_reading(JcWaterReading &reading) const noexcept {
    // The water reading the phase-3 tick evaluates through: the player's feet
    // reference (capsule centre - feet offset), the terrain height under the
    // feet (the same bilinear sample the capsule controller uses) and the
    // effective water plane. False when no water plane is defined (the tick
    // stays skipped and any water runtime is handed back).
    if (!player_.has_value()) {
        return false;
    }
    if (water_override_) {
        if (!water_has_) {
            return false;
        }
        reading.water_level = water_level_;
    } else if (terrain_.has_value()) {
        reading.water_level = terrain_->water_level;
    } else {
        return false;
    }
    const JCPlayerState &player = player_->state();
    reading.feet_y = player.position[1] - player_->feet_offset();
    reading.has_terrain = false;
    reading.terrain_y = 0.0f;
    if (collision_world_.terrain() != nullptr) {
        const auto ground =
            jc_terrain_sample_bilinear(*collision_world_.terrain(), player.position[0],
                                       player.position[2], collision_world_.terrain_slot());
        if (ground.has_value()) {
            reading.has_terrain = true;
            reading.terrain_y = ground.value();
        }
    }
    return true;
}

// --- W7.3 vehicle drive (vehicle_engine.hpp; docs section 7.12) --------------

JCVehicleEngineCurves jc_default_vehicle_engine_curves() noexcept {
    // The decoded Sheldon `lave_006_sheldon` row (docs/decoding-reference.md
    // section 7.12): peak 700 Nm, torque 0.5/0.5, resistance 0.25/0.35/1.0,
    // slip 2000, RPM 1000/4800/9000, primary 8.236, gears
    // 3.375/2.25/1.5/1.3, down/up 3200/7000, wheel radius 0.51.
    // The VALUES are decoded; using this row as the placeholder powertrain for
    // every vehicle is a labelled NATIVE choice until per-vehicle engine
    // selection is decoded into the registry.
    JCVehicleEngineCurves curves{};
    curves.peak_torque = 700.0f;
    curves.torque_at_min = 0.5f;
    curves.torque_at_max = 0.5f;
    curves.resistance_at_min = 0.25f;
    curves.resistance_at_opt = 0.35f;
    curves.resistance_at_max = 1.0f;
    curves.rpm_min = 1000.0f;
    curves.rpm_opt = 4800.0f;
    curves.rpm_max = 9000.0f;
    curves.clutch_slip_rpm = 2000.0f;
    curves.primary_ratio = 8.236f;
    curves.reverse_ratio = 3.375f;
    curves.upshift_rpm = 7000.0f;
    curves.downshift_rpm = 3200.0f;
    curves.clutch_delay = 0.1f;
    curves.wheel_radius = 0.51f;
    const float gears[] = {3.375f, 2.25f, 1.5f, 1.3f};
    for (std::size_t i = 0; i < 4; ++i) {
        curves.gear_ratios[i] = gears[i];
    }
    curves.gear_count = 4;
    return curves;
}

JCVehicleDriveConfig jc_default_vehicle_drive_config() noexcept {
    JCVehicleDriveConfig config;
    config.engine = jc_default_vehicle_engine_curves();
    return config;
}

namespace {

// The native input mapping while mounted in a driver seat (labelled NATIVE:
// the decoded data carries no in-vehicle input table). The movement axes are
// the analog drive axes (+z throttle forward/back, +x steer with +1 = right);
// the existing crouch bit is the brake and the jump bit is the handbrake, so
// no new InputMap action is invented.
constexpr std::uint32_t kJCVehicleBrakeAction = kJCInputActionCrouch;
constexpr std::uint32_t kJCVehicleHandbrakeAction = kJCInputActionJump;

// Minimum distance between the vehicle and the current objective marker for
// the auto-started route (a marker on the vehicle, e.g. the mount objective,
// is not a drive). Labelled native policy, not a decoded value.
constexpr float kJCVehicleRouteMinGoalMeters = 20.0f;

// Rotates one vector by a unit quaternion (x, y, z, w):
// v' = v + 2w(q x v) + 2 q x (q x v).
std::array<float, 3> rotate_by_quaternion(const std::array<float, 4> &q,
                                          const std::array<float, 3> &v) noexcept {
    const std::array<float, 3> u{q[0], q[1], q[2]};
    const float w = q[3];
    const std::array<float, 3> uv{u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2],
                                  u[0] * v[1] - u[1] * v[0]};
    const std::array<float, 3> uuv{u[1] * uv[2] - u[2] * uv[1], u[2] * uv[0] - u[0] * uv[2],
                                   u[0] * uv[1] - u[1] * uv[0]};
    return {v[0] + 2.0f * (w * uv[0] + uuv[0]), v[1] + 2.0f * (w * uv[1] + uuv[1]),
            v[2] + 2.0f * (w * uv[2] + uuv[2])};
}

// Yaw-only unit quaternion (the spawn transform carries yaw only).
std::array<float, 4> yaw_quaternion(float yaw) noexcept {
    const float half = yaw * 0.5f;
    return {0.0f, std::sin(half), 0.0f, std::cos(half)};
}

// The vehicle ROOT pose (the frame the seat table is authored against) from
// the chassis COM pose: root = COM - R * (0, lift, 0). Column-major matrix,
// translation at values[12..14] (the JcTransform4x4 layout).
JcTransform4x4 vehicle_pose_from_chassis(const JCVehiclePhysicsState &state, float lift) noexcept {
    const float x = state.rotation[0];
    const float y = state.rotation[1];
    const float z = state.rotation[2];
    const float w = state.rotation[3];
    const float m00 = 1.0f - 2.0f * (y * y + z * z);
    const float m10 = 2.0f * (x * y + w * z);
    const float m20 = 2.0f * (x * z - w * y);
    const float m01 = 2.0f * (x * y - w * z);
    const float m11 = 1.0f - 2.0f * (x * x + z * z);
    const float m21 = 2.0f * (y * z + w * x);
    const float m02 = 2.0f * (x * z + w * y);
    const float m12 = 2.0f * (y * z - w * x);
    const float m22 = 1.0f - 2.0f * (x * x + y * y);
    JcTransform4x4 out = jc_transform_identity();
    out.values[0] = m00;
    out.values[1] = m10;
    out.values[2] = m20;
    out.values[4] = m01;
    out.values[5] = m11;
    out.values[6] = m21;
    out.values[8] = m02;
    out.values[9] = m12;
    out.values[10] = m22;
    // The second column is the rotated up axis; the COM sits `lift` above the
    // root along it.
    out.values[12] = state.position[0] - lift * m01;
    out.values[13] = state.position[1] - lift * m11;
    out.values[14] = state.position[2] - lift * m21;
    return out;
}

JCVehicleEngineState engine_state_of(const JCVehiclePhysicsState &state) noexcept {
    JCVehicleEngineState engine;
    engine.engine_rpm = state.engine_rpm;
    engine.clutch_slip_rpm = state.clutch_slip_rpm;
    engine.clutch_transmitted_torque = state.clutch_transmitted_torque;
    engine.current_gear = state.current_gear;
    return engine;
}

void write_engine_state(JCVehiclePhysicsState &state, const JCVehicleEngineState &engine) noexcept {
    state.engine_rpm = engine.engine_rpm;
    state.clutch_slip_rpm = engine.clutch_slip_rpm;
    state.clutch_transmitted_torque = engine.clutch_transmitted_torque;
    state.current_gear = engine.current_gear;
}

// The stable identity of a vehicle-physics save record: a namespace above the
// small spawn indices other record kinds use (duplicate identities are
// rejected across the whole set).
constexpr std::uint32_t kJCVehiclePhysicsRecordIdBase = 0x80000000u;

} // namespace

// --- W7.2 vehicle seats (vehicle_seat.hpp; docs sections 2.6, 2.8 and 7.14) ---

std::uint64_t JCVehicleMountState::state_hash() const noexcept {
    // Fixed field order; floats by IEEE-754 bits through fnv_feed.
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u8(hash, mounted ? 1u : 0u);
    hash = fnv_feed_u64(hash, vehicle);
    hash = fnv_feed_u64(hash, static_cast<std::uint64_t>(static_cast<std::int64_t>(seat)));
    hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(seat_data.kind));
    hash = fnv_feed_u64(hash, jc_mounted_gun_state_hash(gun));
    hash = fnv_feed_u8(hash, action_held ? 1u : 0u);
    hash = fnv_feed(hash, seat_world.data(), seat_world.size() * sizeof(float));
    hash = fnv_feed(hash, &seat_yaw, sizeof(seat_yaw));
    hash = fnv_feed(hash, occupant_position.data(), occupant_position.size() * sizeof(float));
    hash = fnv_feed(hash, exit_position.data(), exit_position.size() * sizeof(float));
    hash = fnv_feed_u64(hash, jc_seat_camera_hash(camera));
    hash = fnv_feed_u64(hash, enters);
    hash = fnv_feed_u64(hash, exits);
    // W7.3 drive readback (tail): active flag, world handle, chassis pose,
    // velocity and the native engine state.
    hash = fnv_feed_u8(hash, physics.active ? 1u : 0u);
    hash = fnv_feed_u64(hash, physics.world_handle);
    hash = fnv_feed(hash, physics.position.data(), physics.position.size() * sizeof(float));
    hash = fnv_feed(hash, physics.rotation.data(), physics.rotation.size() * sizeof(float));
    hash = fnv_feed(hash, physics.linear_velocity.data(),
                    physics.linear_velocity.size() * sizeof(float));
    hash = fnv_feed(hash, &physics.engine_rpm, sizeof(physics.engine_rpm));
    hash = fnv_feed(hash, &physics.clutch_slip_rpm, sizeof(physics.clutch_slip_rpm));
    hash = fnv_feed(hash, &physics.clutch_transmitted_torque,
                    sizeof(physics.clutch_transmitted_torque));
    hash = fnv_feed_u64(
        hash, static_cast<std::uint64_t>(static_cast<std::int64_t>(physics.current_gear)));
    // W7.4 mounted-gun combat state (tail): trigger/cooldown/magazine/spread
    // RNG and the last muzzle/sound/hit read-outs. The aim/recoil/shots and the
    // last impact read-out are already in jc_mounted_gun_state_hash above.
    hash = fnv_feed_u64(hash, jc_combat_state_hash(gun_combat));
    return hash;
}

JCResult<bool> JCGameSession::enter_vehicle_seat(SpawnIndex vehicle, std::int32_t seat_index) {
    using Res = JCResult<bool>;
    if (!player_.has_value()) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "no player controller; cannot mount"));
    }
    if (vehicle_mount_.mounted) {
        return Res::err(session_error(JCErrorCode::invalid_argument,
                                      "already mounted; exit the current seat first"));
    }
    if (!player_damageable_.health.alive) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "a dead player cannot enter a vehicle"));
    }
    if (flight_.has_value() && flight_->phase != JcFlightPhase::Grounded) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "cannot enter a vehicle during a flight"));
    }
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value()) {
        return Res::err(session_error(JCErrorCode::out_of_range,
                                      "spawn index was never registered; no vehicle to mount"));
    }
    if (record->kind != ActorKind::vehicle) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    if (seat_index < 0 || static_cast<std::size_t>(seat_index) >= record->vehicle_seats.size()) {
        return Res::err(
            session_error(JCErrorCode::out_of_range, "seat index outside the seat table"));
    }
    const JcVehicleSeat *seat = record->vehicle_seats.seat(static_cast<std::size_t>(seat_index));
    if (seat == nullptr || !seat->decoded) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "the seat carries no decoded placement"));
    }
    if (record->occupant_seat >= 0) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "the vehicle seat is occupied"));
    }

    vehicle_mount_.mounted = true;
    vehicle_mount_.vehicle = vehicle;
    vehicle_mount_.seat = seat_index;
    vehicle_mount_.seat_data = *seat;
    vehicle_mount_.gun = JcMountedGunState{};
    vehicle_mount_.gun_combat = JcPlayerCombat{};
    vehicle_mount_.mounted_weapon = nullptr;
    ++vehicle_mount_.enters;
    // A seat is not a water or flight state: both runtimes are handed back.
    water_.reset();
    flight_.reset();

    // Occupancy on the vehicle record (the player is not a registry actor, so
    // occupant_spawn_index stays kInvalidSpawnIndex with occupant_player set).
    (void)registry_.set_vehicle_occupant(vehicle, seat_index, kInvalidSpawnIndex, true);
    refresh_vehicle_mount_physics();
    if (seat->kind == JcVehicleSeatKind::Gunner) {
        const float vehicle_yaw = vehicle_mount_yaw();
        (void)jc_mounted_gun_enter(
            vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw,
            jc_mounted_gun_neutral_yaw(vehicle_mount_.seat_data, vehicle_yaw), 0.0f);
        // W7.4: resolve the mounted weapon row and configure its fire state.
        resolve_mounted_weapon();
    }
    solve_vehicle_mount();
    apply_vehicle_mount_player_state();
    return Res::ok(true);
}

JCResult<bool> JCGameSession::enter_nearest_vehicle_seat() {
    using Res = JCResult<bool>;
    SpawnIndex vehicle = kInvalidSpawnIndex;
    std::int32_t seat = -1;
    if (!find_nearest_vehicle_seat(vehicle, seat)) {
        return Res::ok(false);
    }
    JCResult<bool> entered = enter_vehicle_seat(vehicle, seat);
    if (!entered.has_value()) {
        return Res::err(std::move(entered.error()));
    }
    return Res::ok(true);
}

JCResult<bool> JCGameSession::exit_vehicle_seat() {
    using Res = JCResult<bool>;
    if (!vehicle_mount_.mounted) {
        return Res::ok(false);
    }
    // Exit placement policy (labelled NATIVE): the decoded data carries no
    // exit position (the spawn point's enter/exit seat lists 0x080a47a4/
    // 0x2a748f45/0x5408f582/0xe6420790/0xe86cc05c are not decoded, docs
    // section 2.8), so the seat's own world origin offset along its local +X
    // (the seat basis' first column) by kJCVehicleExitLateral is used, and the
    // capsule controller drops the player to the ground on the following
    // ticks. The seat matrix and its basis are decoded; only the clearance is
    // native.
    constexpr float kJCVehicleExitLateral = 1.2f;
    const JcTransform4x4 seat_local = jc_transform_from_matrix4x3(vehicle_mount_.seat_data.matrix);
    const std::array<float, 3> right{seat_local.values[0], seat_local.values[1],
                                     seat_local.values[2]};
    const float length = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    const float scale = length > 1e-6f ? kJCVehicleExitLateral / length : 0.0f;
    vehicle_mount_.exit_position = {
        vehicle_mount_.seat_world[0] + right[0] * scale,
        vehicle_mount_.seat_world[1],
        vehicle_mount_.seat_world[2] + right[2] * scale,
    };

    (void)registry_.clear_vehicle_occupant(vehicle_mount_.vehicle);
    jc_mounted_gun_exit(vehicle_mount_.gun);
    ++vehicle_mount_.exits;
    // W7.5: leaving the seat ends the route the gunner mount started (the
    // decoded exit token `a1m1_rico_exit_sheldons_car` maps to this stop; the
    // mapping is native) and re-arms the objective auto-start.
    if (vehicle_route_.active && vehicle_route_.vehicle == vehicle_mount_.vehicle) {
        stop_vehicle_route();
    }
    if (vehicle_route_.vehicle == vehicle_mount_.vehicle) {
        route_autostart_objective_.reset();
    }

    JCPlayerState state = player_->state();
    state.position = vehicle_mount_.exit_position;
    state.velocity = {0.0f, 0.0f, 0.0f};
    state.grounded = false;
    state.stepped_up = false;
    state.snapped_down = false;
    state.blocked = false;
    player_->set_state(state);
    vehicle_mount_.mounted = false;
    return Res::ok(true);
}

JCResult<bool> JCGameSession::toggle_vehicle_seat() {
    if (vehicle_mount_.mounted) {
        return exit_vehicle_seat();
    }
    return enter_nearest_vehicle_seat();
}

JCResult<bool> JCGameSession::aim_mounted_gun(float world_yaw, float pitch) {
    using Res = JCResult<bool>;
    if (!vehicle_mount_.mounted || vehicle_mount_.seat_data.kind != JcVehicleSeatKind::Gunner) {
        return Res::ok(false);
    }
    if (!std::isfinite(world_yaw) || !std::isfinite(pitch)) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "mounted gun aim is non-finite"));
    }
    (void)jc_mounted_gun_aim(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_mount_yaw(),
                             world_yaw, pitch, static_cast<float>(kJCGameFixedDt));
    solve_vehicle_mount();
    return Res::ok(true);
}

float JCGameSession::vehicle_mount_yaw() const {
    const std::optional<ActorRecord> record = registry_.lookup(vehicle_mount_.vehicle);
    if (!record.has_value()) {
        return 0.0f;
    }
    if (record->vehicle_physics.active) {
        const auto config = vehicle_drive_configs_.find(vehicle_mount_.vehicle);
        const float lift =
            config != vehicle_drive_configs_.end() ? config->second.chassis_lift : 1.0f;
        return jc_transform_facing_yaw(vehicle_pose_from_chassis(record->vehicle_physics, lift));
    }
    if (!record->transform.authored) {
        return 0.0f;
    }
    return std::atan2(record->transform.values[0], record->transform.values[2]);
}

void JCGameSession::resolve_mounted_weapon() {
    vehicle_mount_.mounted_weapon = nullptr;
    if (!vehicle_mount_.mounted || vehicle_mount_.seat_data.kind != JcVehicleSeatKind::Gunner ||
        weapon_table_ == nullptr) {
        return;
    }
    const std::optional<ActorRecord> record = registry_.lookup(vehicle_mount_.vehicle);
    if (!record.has_value()) {
        return;
    }
    // The prototype's authored mounted-weapon name (section 2.6) resolves the
    // shipped weapon row. Every M60 row ships `usableinvehicle` false, so the
    // flag is NOT a gate here (the mount wiring is original-code owned).
    const JcWeaponRecord *weapon = nullptr;
    if (!record->vehicle_seats.mounted_weapon.empty()) {
        weapon = weapon_table_->by_name(record->vehicle_seats.mounted_weapon);
    }
    if (weapon == nullptr) {
        // Labelled native fallback: the documented M60 row (section 7.14).
        weapon = weapon_table_->by_id(5);
    }
    if (weapon == nullptr) {
        return;
    }
    vehicle_mount_.mounted_weapon = weapon;
    (void)jc_combat_configure(vehicle_mount_.gun_combat, weapon_table_, {weapon->id});
}

void JCGameSession::record_mounted_gun_impact(const JcShotResult &shot) {
    if (!shot.nearest.hit) {
        return;
    }
    const JcMaterialHit material =
        jc_material_hit_mapping(shot.nearest.kind, shot.nearest.material);
    vehicle_mount_.gun.last_impact_material = static_cast<std::uint8_t>(material.material);
    vehicle_mount_.gun.last_impact_effect = std::string(material.effect_id);
    vehicle_mount_.gun.last_impact_sound_id = material.sound_id;
}

void JCGameSession::update_mounted_gun(const JCInputFrame &frame, std::uint64_t post_tick) {
    if (!vehicle_mount_.mounted || vehicle_mount_.seat_data.kind != JcVehicleSeatKind::Gunner) {
        return;
    }
    // The trigger is the attack bit; the look mapping is the same native
    // sensitivity the on-foot combat uses (0.01 rad per quantized unit).
    const float dt = static_cast<float>(kJCGameFixedDt);
    jc_mounted_gun_update_recoil(vehicle_mount_.gun, dt);
    const float vehicle_yaw = vehicle_mount_yaw();
    const float current_yaw =
        jc_mounted_gun_world_yaw(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw);
    (void)jc_mounted_gun_aim(
        vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw,
        current_yaw + static_cast<float>(frame.look_yaw) * kJcCombatLookSensitivity,
        vehicle_mount_.gun.pitch + static_cast<float>(frame.look_pitch) * kJcCombatLookSensitivity,
        dt);

    if (vehicle_mount_.mounted_weapon == nullptr) {
        resolve_mounted_weapon(); // the table may be attached after the mount
    }
    if (vehicle_mount_.mounted_weapon == nullptr) {
        return;
    }
    // The combat state owns the trigger rules (automatic while held, cooldown,
    // magazine, spread RNG, muzzle/sound read-outs). Only attack/reload pass
    // through: the look axes above already drove the clamped mount aim.
    JcPlayerCombat &gun = vehicle_mount_.gun_combat;
    gun.yaw = jc_mounted_gun_world_yaw(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw);
    gun.pitch = jc_mounted_gun_aim_pitch(vehicle_mount_.gun, vehicle_mount_.seat_data);
    JCInputFrame gun_frame;
    gun_frame.actions = frame.actions & (kJCInputActionAttack | kJCInputActionReload);
    const JcCombatTick tick = jc_combat_step(gun, gun_frame);
    const JcWeaponRecord &weapon = *vehicle_mount_.mounted_weapon;
    if (tick.fired) {
        // The shot leaves along the aim at trigger time; the kick then moves
        // the camera for the next frames.
        const std::array<float, 3> muzzle = vehicle_mount_.seat_world;
        const std::array<float, 3> forward =
            jc_mounted_gun_forward(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw);
        jc_mounted_gun_fired(vehicle_mount_.gun);
        const JcCombatVec3 origin{muzzle[0], muzzle[1], muzzle[2]};
        if (jc_weapon_delivery(weapon) == JcWeaponDelivery::projectile) {
            (void)jc_projectile_spawn_from_weapon(
                projectiles_, weapon, origin, forward, JcProjectileOwner::player, 0,
                static_cast<std::uint32_t>(std::min<std::uint64_t>(post_tick, 0xFFFFFFFFull)));
            jc_combat_discard_shot(gun);
        } else {
            JCCombatScene scene = build_combat_trace_scene();
            // The gun is mounted on this vehicle: never shoot it.
            scene.targets.erase(std::remove_if(scene.targets.begin(), scene.targets.end(),
                                               [this](const JcCombatTarget &target) {
                return target.id == vehicle_mount_.vehicle;
            }),
                                scene.targets.end());
            const JcShotResult shot = jc_combat_fire_from(gun, scene, origin);
            if (shot.fired) {
                apply_shot_damage(shot, weapon, post_tick);
                record_mounted_gun_impact(shot);
            }
        }
    }
    if (tick.placed_explosive) {
        const JcProjectileSpec spec = jc_projectile_spec_from_weapon(weapon);
        const std::array<float, 3> muzzle = vehicle_mount_.seat_world;
        const std::array<float, 3> forward =
            jc_mounted_gun_forward(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw);
        const std::uint32_t tick32 =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(post_tick, 0xFFFFFFFFull));
        if (spec.placement == JcExplosivePlacement::remote) {
            const JcCombatVec3 position{muzzle[0] + forward[0] * 0.5f,
                                        muzzle[1] + forward[1] * 0.5f,
                                        muzzle[2] + forward[2] * 0.5f};
            (void)jc_projectile_place_explosive(projectiles_, spec, position, {}, tick32);
        } else {
            (void)jc_projectile_spawn(projectiles_, spec, muzzle, forward, tick32);
        }
    }
}

void JCGameSession::update_vehicle_mount(const JCInputFrame &frame, std::uint64_t post_tick) {
    const bool held = (frame.actions & kJCInputActionEnterExit) != 0;
    const bool rising = held && !vehicle_mount_.action_held;
    vehicle_mount_.action_held = held;
    if (rising) {
        // The toggle's errors are impossible on this path (the nearest-seat
        // search only returns registered vehicle slots and free decoded
        // seats); a failure leaves the mount unchanged, never a partially
        // entered seat.
        (void)toggle_vehicle_seat();
    }
    update_mounted_gun(frame, post_tick);
}

bool JCGameSession::find_nearest_vehicle_seat(SpawnIndex &vehicle, std::int32_t &seat) const {
    if (!player_.has_value()) {
        return false;
    }
    const JCPlayerState &player = player_->state();
    const std::array<float, 3> player_position = player.position;
    bool found = false;
    float best_distance = kJCVehicleEnterRadius;
    // Ascending spawn index (std::map): the documented deterministic order.
    for (const auto &[index, record] : registry_.records()) {
        if (record.kind != ActorKind::vehicle || record.vehicle_seats.empty()) {
            continue;
        }
        const std::array<float, 3> position{record.transform.values[9], record.transform.values[10],
                                            record.transform.values[11]};
        const float yaw = record.transform.authored
                              ? std::atan2(record.transform.values[0], record.transform.values[2])
                              : 0.0f;
        const JcTransform4x4 pose = jc_vehicle_pose(position, yaw);
        for (std::size_t i = 0; i < record.vehicle_seats.size(); ++i) {
            const JcVehicleSeat *entry = record.vehicle_seats.seat(i);
            if (entry == nullptr || !entry->decoded) {
                continue;
            }
            if (record.occupant_seat == static_cast<std::int32_t>(i)) {
                continue; // occupied
            }
            const JcTransform4x4 world = jc_vehicle_seat_world(*entry, pose);
            const std::array<float, 3> translation = jc_transform_translation_of(world);
            const float dx = translation[0] - player_position[0];
            const float dy = translation[1] - player_position[1];
            const float dz = translation[2] - player_position[2];
            const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (distance <= best_distance) {
                // Strict `<` keeps the first on ties (ascending index, seat
                // order); `<=` on the initial radius admits the boundary.
                if (!found || distance < best_distance) {
                    best_distance = distance;
                    vehicle = index;
                    seat = static_cast<std::int32_t>(i);
                    found = true;
                }
            }
        }
    }
    return found;
}

void JCGameSession::solve_vehicle_mount() {
    const std::optional<ActorRecord> record = registry_.lookup(vehicle_mount_.vehicle);
    if (!record.has_value()) {
        return;
    }
    // W7.3: once the drive loop has a chassis body, its readback pose is the
    // mount source; before that (no attached physics world) the W7.2 spawn
    // transform stays authoritative.
    JcTransform4x4 pose;
    const float vehicle_yaw = vehicle_mount_yaw();
    if (record->vehicle_physics.active) {
        const auto config = vehicle_drive_configs_.find(vehicle_mount_.vehicle);
        const float lift =
            config != vehicle_drive_configs_.end() ? config->second.chassis_lift : 1.0f;
        pose = vehicle_pose_from_chassis(record->vehicle_physics, lift);
    } else {
        const std::array<float, 3> position{record->transform.values[9],
                                            record->transform.values[10],
                                            record->transform.values[11]};
        pose = jc_vehicle_pose(position, vehicle_yaw);
    }
    const JcTransform4x4 seat_world = jc_vehicle_seat_world(vehicle_mount_.seat_data, pose);
    const JcTransform4x4 occupant =
        jc_vehicle_occupant_transform(seat_world, vehicle_mount_.seat_data.pelvis_local);
    vehicle_mount_.seat_world = jc_transform_translation_of(seat_world);
    vehicle_mount_.occupant_position = jc_transform_translation_of(occupant);
    vehicle_mount_.seat_yaw = jc_transform_facing_yaw(seat_world);

    // Seat camera (labelled native composition over the decoded camera
    // constants, section 7.14): third person is the documented default. The
    // driver looks where the vehicle points (native: the seat basis is a
    // mirrored seated-animation frame, not the character forward); the gunner
    // looks along the mount's neutral yaw, or the clamped gun aim once the gun
    // is entered.
    float view_yaw = vehicle_yaw;
    float view_pitch = 0.0f;
    if (vehicle_mount_.seat_data.kind == JcVehicleSeatKind::Gunner) {
        view_yaw = vehicle_mount_.gun.entered
                       ? jc_mounted_gun_world_yaw(vehicle_mount_.gun, vehicle_mount_.seat_data,
                                                  vehicle_yaw)
                       : jc_mounted_gun_neutral_yaw(vehicle_mount_.seat_data, vehicle_yaw);
        view_pitch = vehicle_mount_.gun.entered
                         ? vehicle_mount_.gun.pitch + vehicle_mount_.gun.recoil
                         : 0.0f;
    }
    vehicle_mount_.camera = jc_vehicle_seat_camera(
        seat_world, view_yaw, view_pitch, /*third_person=*/true, kJCCameraThirdPersonUp,
        kJCCameraThirdPersonBack, kJCCameraThirdPersonSide);
}

void JCGameSession::apply_vehicle_mount_player_state() {
    if (!vehicle_mount_.mounted || !player_.has_value()) {
        return;
    }
    // The W7.4 gun recoil decays in update_mounted_gun (one fixed tick per
    // step, before the shot kick), so the kick survives the tick it fired on.
    solve_vehicle_mount();
    JCPlayerState state = player_->state();
    state.position = vehicle_mount_.occupant_position;
    state.velocity = {0.0f, 0.0f, 0.0f};
    state.grounded = false;
    state.stepped_up = false;
    state.snapped_down = false;
    state.blocked = false;
    player_->set_state(state);
}

// --- W7.3 vehicle drive (the Jolt chassis + native RPM/clutch model) ---------

JCResult<bool> JCGameSession::set_vehicle_drive_config(SpawnIndex vehicle,
                                                       const JCVehicleDriveConfig &config) {
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value()) {
        return JCResult<bool>::err(session_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no vehicle drive"));
    }
    if (record->kind != ActorKind::vehicle) {
        return JCResult<bool>::err(
            session_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    vehicle_drive_configs_[vehicle] = config;
    return JCResult<bool>::ok(true);
}

const JCVehicleDriveConfig *JCGameSession::vehicle_drive_config(SpawnIndex vehicle) const {
    const auto it = vehicle_drive_configs_.find(vehicle);
    return it != vehicle_drive_configs_.end() ? &it->second : nullptr;
}

const JCVehiclePhysicsState *JCGameSession::vehicle_physics_state(SpawnIndex vehicle) const {
    const auto it = registry_.records().find(vehicle);
    return it != registry_.records().end() ? &it->second.vehicle_physics : nullptr;
}

const JCVehicleDriveConfig &JCGameSession::drive_config_for(SpawnIndex vehicle) {
    const auto it = vehicle_drive_configs_.find(vehicle);
    if (it != vehicle_drive_configs_.end()) {
        return it->second;
    }
    return vehicle_drive_configs_.emplace(vehicle, jc_default_vehicle_drive_config()).first->second;
}

bool JCGameSession::ensure_vehicle_drive(SpawnIndex vehicle) {
    if (physics_ == nullptr) {
        return false; // the W7.2 static mount path stays without a physics world
    }
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value() || record->kind != ActorKind::vehicle) {
        return false;
    }
    JCVehiclePhysicsState state = record->vehicle_physics;
    if (state.active && state.world_handle != kInvalidVehicleWorldHandle &&
        vehicle_drive_index_ == vehicle) {
        return true; // already attached in this world
    }
    // The decoded stable-ordering rule makes the vehicle chassis class a
    // SINGLE slot (stable_order.hpp): at most one Jolt vehicle per world. A
    // second mounted vehicle keeps the W7.2 static mount path.
    if (vehicle_drive_index_ != kInvalidSpawnIndex && vehicle_drive_index_ != vehicle) {
        return false;
    }
    const JCVehicleDriveConfig &config = drive_config_for(vehicle);
    const bool restored = state.active; // a checkpointed state waiting for its body

    JCPhysicsVehicleDesc desc;
    desc.chassis.shape = JCPhysicsShapeKind::box;
    desc.chassis.motion = JCPhysicsMotionKind::dynamic;
    desc.chassis.box_half_extents = config.chassis_half_extents;
    desc.chassis.mass = config.chassis_mass;
    desc.chassis.friction = 0.8f;
    desc.chassis.stable_ordinal = jc_stable_ordinal(JCPhysicsBodyClass::vehicle, 0).value();
    desc.chassis.linear_damping = 0.05f;
    desc.chassis.angular_damping = 0.5f;
    if (restored) {
        desc.chassis.position = state.position;
        desc.chassis.rotation = state.rotation;
        desc.chassis.linear_velocity = state.linear_velocity;
    } else {
        const std::array<float, 3> root{record->transform.values[9], record->transform.values[10],
                                        record->transform.values[11]};
        const float yaw = record->transform.authored
                              ? std::atan2(record->transform.values[0], record->transform.values[2])
                              : 0.0f;
        desc.chassis.position = {root[0], root[1] + config.chassis_lift, root[2]};
        desc.chassis.rotation = yaw_quaternion(yaw);
    }
    desc.up = {0.0f, 1.0f, 0.0f};
    desc.forward = {0.0f, 0.0f, 1.0f};
    desc.drive_mode = JCPhysicsVehicleDriveMode::native;
    for (std::size_t i = 0; i < 4; ++i) {
        JCPhysicsVehicleWheelDesc &wheel = desc.wheels[i];
        wheel.position = config.wheel_positions[i];
        wheel.radius = config.wheel_radius;
        wheel.width = 0.4f;
        wheel.suspension_min_length = config.suspension_min_length;
        wheel.suspension_max_length = config.suspension_max_length;
        wheel.suspension_strength_kn_per_m = config.suspension_strength_kn_per_m;
        wheel.suspension_damping_kn_s_per_m = config.suspension_damping_kn_s_per_m;
        wheel.steerable = i < 2; // reference layout: front pair steers
        wheel.driven = i >= 2;   // reference layout: rear pair drives
        wheel.handbrake = i >= 2;
        wheel.brake_torque = config.brake_torque;
        wheel.handbrake_torque = config.handbrake_torque;
        wheel.max_steer_angle = config.max_steer_angle;
        wheel.tire_friction = config.tire_friction;
        wheel.wheel_mass = config.wheel_mass;
    }
    JCPhysicsVehicleEngineDesc &engine_desc = desc.engine;
    const JCVehicleEngineCurves &curves = config.engine;
    engine_desc.peak_torque = curves.peak_torque;
    engine_desc.torque_at_min = curves.torque_at_min;
    engine_desc.torque_at_max = curves.torque_at_max;
    engine_desc.resistance_at_min = curves.resistance_at_min;
    engine_desc.resistance_at_opt = curves.resistance_at_opt;
    engine_desc.resistance_at_max = curves.resistance_at_max;
    engine_desc.rpm_min = curves.rpm_min;
    engine_desc.rpm_opt = curves.rpm_opt;
    engine_desc.rpm_max = curves.rpm_max;
    engine_desc.clutch_slip_rpm = curves.clutch_slip_rpm;
    engine_desc.primary_ratio = curves.primary_ratio;
    engine_desc.reverse_ratio = curves.reverse_ratio;
    engine_desc.upshift_rpm = curves.upshift_rpm;
    engine_desc.downshift_rpm = curves.downshift_rpm;
    engine_desc.clutch_delay = curves.clutch_delay;
    engine_desc.gear_ratios = curves.gear_ratios;
    engine_desc.gear_count = curves.gear_count;

    const JCResult<std::uint32_t> added = physics_->add_vehicle(desc);
    if (!added.has_value()) {
        return false; // structured world rejection; the mount stays static
    }
    state.active = true;
    state.world_handle = added.value();
    if (!restored) {
        state.position = desc.chassis.position;
        state.rotation = desc.chassis.rotation;
        state.linear_velocity = {0.0f, 0.0f, 0.0f};
        write_engine_state(state, jc_vehicle_engine_initial_state(curves));
    }
    if (restored) {
        physics_->restore_vehicle_state(state.world_handle,
                                        JCPhysicsBodyTransform{state.position, state.rotation},
                                        state.linear_velocity, engine_state_of(state));
    } else {
        physics_->set_vehicle_engine_state(state.world_handle, engine_state_of(state));
    }
    (void)registry_.set_vehicle_physics_state(vehicle, state);
    vehicle_drive_index_ = vehicle;
    return true;
}

void JCGameSession::step_vehicle_drive(const JCInputFrame &frame) {
    if (!vehicle_mount_.mounted || vehicle_mount_.seat_data.kind != JcVehicleSeatKind::Driver) {
        return;
    }
    const SpawnIndex index = vehicle_mount_.vehicle;
    if (vehicle_route_.active && vehicle_route_.vehicle == index) {
        return; // W7.5: the route autopilot owns this vehicle's input
    }
    if (!ensure_vehicle_drive(index)) {
        return;
    }

    JCPhysicsVehicleInput input;
    input.throttle = std::clamp(static_cast<float>(frame.move_z) / 127.0f, -1.0f, 1.0f);
    input.steering = std::clamp(static_cast<float>(frame.move_x) / 127.0f, -1.0f, 1.0f);
    input.brake = (frame.actions & kJCVehicleBrakeAction) != 0 ? 1.0f : 0.0f;
    input.handbrake = (frame.actions & kJCVehicleHandbrakeAction) != 0;
    apply_vehicle_drive_input(index, input);
}

void JCGameSession::apply_vehicle_drive_input(SpawnIndex index,
                                              const JCPhysicsVehicleInput &input) {
    const std::optional<ActorRecord> record = registry_.lookup(index);
    if (!record.has_value() || record->vehicle_physics.world_handle == kInvalidVehicleWorldHandle) {
        return;
    }
    const JCVehicleDriveConfig &config = drive_config_for(index);
    JCVehiclePhysicsState state = record->vehicle_physics;

    const std::array<float, 3> forward =
        rotate_by_quaternion(state.rotation, std::array<float, 3>{0.0f, 0.0f, 1.0f});
    const float forward_speed = forward[0] * state.linear_velocity[0] +
                                forward[1] * state.linear_velocity[1] +
                                forward[2] * state.linear_velocity[2];

    // The pure RPM/clutch model is the deterministic authority; Jolt only
    // integrates the chassis.
    JCVehicleEngineInput engine_input;
    engine_input.throttle = input.throttle;
    engine_input.forward_speed = forward_speed;
    engine_input.dt = static_cast<float>(kJCGameFixedDt);
    JCVehicleEngineState engine = engine_state_of(state);
    JCPhysicsVehicleEngineOutput output;
    const JCResult<JCVehicleEngineStepResult> stepped =
        jc_vehicle_engine_step(config.engine, engine, engine_input);
    if (stepped.has_value()) {
        engine = stepped.value().state;
        output.axle_force = stepped.value().derived.axle_force;
        output.engine_omega = stepped.value().derived.omega;
    }
    physics_->set_vehicle_input(state.world_handle, input);
    physics_->set_vehicle_engine_state(state.world_handle, engine);
    physics_->set_vehicle_engine_output(state.world_handle, output);
    write_engine_state(state, engine);
    (void)registry_.set_vehicle_physics_state(index, state);
    if (vehicle_mount_.mounted && vehicle_mount_.vehicle == index) {
        vehicle_mount_.physics = state;
    }
}

void JCGameSession::sync_vehicle_drive() {
    if (physics_ == nullptr) {
        return;
    }
    for (const auto &[index, config] : vehicle_drive_configs_) {
        (void)config;
        const std::optional<ActorRecord> record = registry_.lookup(index);
        if (!record.has_value() || !record->vehicle_physics.active ||
            record->vehicle_physics.world_handle == kInvalidVehicleWorldHandle) {
            continue;
        }
        const JCResult<JCPhysicsVehicleState> readback =
            physics_->get_vehicle_state(record->vehicle_physics.world_handle);
        if (!readback.has_value()) {
            continue;
        }
        JCVehiclePhysicsState state = record->vehicle_physics;
        state.position = readback.value().transform.position;
        state.rotation = readback.value().transform.rotation;
        state.linear_velocity = readback.value().linear_velocity;
        write_engine_state(state, readback.value().engine_state);
        (void)registry_.set_vehicle_physics_state(index, state);
    }
    refresh_vehicle_mount_physics();
}

void JCGameSession::refresh_vehicle_mount_physics() {
    vehicle_mount_.physics = JCVehiclePhysicsState{};
    if (!vehicle_mount_.mounted) {
        return;
    }
    const std::optional<ActorRecord> record = registry_.lookup(vehicle_mount_.vehicle);
    if (record.has_value()) {
        vehicle_mount_.physics = record->vehicle_physics;
    }
}

// --- W8.1 floating bodies (buoyancy_integration.hpp) ------------------------

namespace {

// Stable identity namespace of the floating-body save records (above the
// small spawn indices and distinct from the W7.3 vehicle namespace
// 0x80000000).
constexpr std::uint32_t kJCFloatingBodyRecordIdBase = 0xC0000000u;

JCVec3 to_jc_vec(const std::array<float, 3> &values) noexcept {
    return JCVec3{values[0], values[1], values[2]};
}

std::array<float, 3> from_jc_vec(const JCVec3 &value) noexcept {
    return {value.x, value.y, value.z};
}

// Canonical hash of one registry floating-body row in fixed field order.
std::uint64_t floating_body_row_hash(const JCFloatingBodyRuntimeState &state) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u8(hash, state.active ? 1u : 0u);
    hash = fnv_feed(hash, state.position.data(), state.position.size() * sizeof(float));
    hash = fnv_feed(hash, state.rotation.data(), state.rotation.size() * sizeof(float));
    hash =
        fnv_feed(hash, state.linear_velocity.data(), state.linear_velocity.size() * sizeof(float));
    hash = fnv_feed(hash, state.angular_velocity.data(),
                    state.angular_velocity.size() * sizeof(float));
    hash = fnv_feed(hash, &state.damp_val, sizeof(state.damp_val));
    hash = fnv_feed(hash, &state.sum_volume, sizeof(state.sum_volume));
    hash = fnv_feed(hash, &state.ticks, sizeof(state.ticks));
    return hash;
}

} // namespace

bool JCGameSession::floating_water_level(float &level) const noexcept {
    if (water_override_) {
        if (!water_has_) {
            return false;
        }
        level = water_level_;
        return true;
    }
    if (terrain_.has_value()) {
        level = terrain_->water_level;
        return true;
    }
    return false;
}

JCResult<bool> JCGameSession::set_floating_body_config(SpawnIndex vehicle,
                                                       const JCFloatingBodyConfig &config) {
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value()) {
        return JCResult<bool>::err(
            session_error(JCErrorCode::out_of_range, "unknown spawn index; no floating body"));
    }
    if (record->kind != ActorKind::vehicle) {
        return JCResult<bool>::err(
            session_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    // Validate the model through the pure path: init (mass/pose domain) then a
    // zero-dt probe step (inertia/COM/rate/pfxBoyancy domain). Nothing mutates.
    const auto probe =
        jc_floating_body_state_init(config.model, JCVec3{}, {0.0f, 0.0f, 0.0f, 1.0f});
    if (!probe.has_value()) {
        return JCResult<bool>::err(probe.error());
    }
    JCFloatingBodyStepInput probe_input;
    probe_input.dt = 0.0f;
    probe_input.inv_mass = 1.0f / config.model.mass;
    probe_input.gravity = JCVec3{};
    const auto probe_step = jc_floating_body_step(config.model, probe.value(), probe_input);
    if (!probe_step.has_value()) {
        return JCResult<bool>::err(probe_step.error());
    }
    if (!std::isfinite(config.gravity_factor) || !(config.gravity_factor > 0.0f)) {
        return JCResult<bool>::err(
            session_error(JCErrorCode::invalid_argument, "gravity factor must be > 0 and finite"));
    }
    floating_body_configs_[vehicle] = config;
    return JCResult<bool>::ok(true);
}

const JCFloatingBodyConfig *JCGameSession::floating_body_config(SpawnIndex vehicle) const {
    const auto it = floating_body_configs_.find(vehicle);
    return it != floating_body_configs_.end() ? &it->second : nullptr;
}

const JCFloatingBodyRuntimeState *JCGameSession::floating_body_state(SpawnIndex vehicle) const {
    const auto it = registry_.records().find(vehicle);
    return it != registry_.records().end() ? &it->second.floating_body : nullptr;
}

void JCGameSession::step_floating_bodies(const JCInputFrame &frame) {
    float water_level = 0.0f;
    if (!floating_water_level(water_level)) {
        return; // no effective water plane: the bodies stay untouched
    }
    const std::array<float, 3> gravity_values =
        physics_ != nullptr ? physics_->gravity() : kJCPhysicsWorldDefaultGravity;
    const JCVec3 gravity{gravity_values[0], gravity_values[1], gravity_values[2]};

    for (auto &[index, config] : floating_body_configs_) {
        const std::optional<ActorRecord> record = registry_.lookup(index);
        if (!record.has_value() || record->kind != ActorKind::vehicle) {
            continue;
        }
        const JCFloatingBodyRuntimeState &runtime = record->floating_body;

        // The pure authority state: restored from the registry when active,
        // else initialized from the vehicle pose (physics readback first).
        JCFloatingBodyState pure;
        if (runtime.active) {
            pure.position = to_jc_vec(runtime.position);
            pure.rotation = runtime.rotation;
            pure.linear_velocity = to_jc_vec(runtime.linear_velocity);
            pure.angular_velocity = to_jc_vec(runtime.angular_velocity);
            pure.damping.seed = config.model.mass;
            pure.damping.damp_val = runtime.damp_val;
            pure.ticks = runtime.ticks;
        } else {
            JCVec3 position;
            std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f};
            if (record->vehicle_physics.active) {
                position = to_jc_vec(record->vehicle_physics.position);
                rotation = record->vehicle_physics.rotation;
            } else if (record->transform.authored) {
                const float lift = drive_config_for(index).chassis_lift;
                position = JCVec3{record->transform.values[9], record->transform.values[10] + lift,
                                  record->transform.values[11]};
                rotation = yaw_quaternion(
                    std::atan2(record->transform.values[0], record->transform.values[2]));
            }
            const auto initialized = jc_floating_body_state_init(config.model, position, rotation);
            if (!initialized.has_value()) {
                continue; // invalid model/pose: never fabricated
            }
            pure = initialized.value();
        }

        float throttle = 0.0f;
        float steering = 0.0f;
        if (vehicle_route_.active && vehicle_route_.vehicle == index) {
            throttle = vehicle_route_.last_input.throttle;
            steering = vehicle_route_.last_input.steering;
        } else if (vehicle_mount_.mounted && vehicle_mount_.vehicle == index &&
                   vehicle_mount_.seat_data.kind == JcVehicleSeatKind::Driver) {
            throttle = std::clamp(static_cast<float>(frame.move_z) / 127.0f, -1.0f, 1.0f);
            steering = std::clamp(static_cast<float>(frame.move_x) / 127.0f, -1.0f, 1.0f);
        }

        JCFloatingBodyStepInput input;
        input.water_level = water_level;
        input.dt = static_cast<float>(kJCGameFixedDt);
        // The decoded sea chassis multiplies the scene gravity by 9.82/22
        // (mGravityFactor, section 7.16). The pure authority mirrors it, so
        // the decoded F_lift = 1000*Boyancy*V*9.82 balance holds exactly.
        input.gravity = JCVec3{gravity.x * config.gravity_factor, gravity.y * config.gravity_factor,
                               gravity.z * config.gravity_factor};
        input.inv_mass =
            pure.damping.damp_val > 0.0f ? 1.0f / pure.damping.damp_val : 1.0f / config.model.mass;
        JCBoatRudderInput rudder;
        if (config.engine_enabled) {
            input.engine = &config.engine;
            input.throttle = throttle;
            input.body_right = jc_rotate_by_quaternion(pure.rotation, JCVec3{1.0f, 0.0f, 0.0f});
            input.engine_axis_world =
                jc_rotate_by_quaternion(pure.rotation, config.engine.engine_axis);
            const JCVec3 rudder_local{
                config.engine.rudder_position_cs.x - config.model.center_of_mass[0],
                config.engine.rudder_position_cs.y - config.model.center_of_mass[1],
                config.engine.rudder_position_cs.z - config.model.center_of_mass[2]};
            rudder.velocity_com = pure.linear_velocity;
            rudder.omega = pure.angular_velocity;
            rudder.rudder_offset = jc_rotate_by_quaternion(pure.rotation, rudder_local);
            rudder.prop_angle = steering * config.engine.max_prop_angle;
            rudder.right_native = input.body_right;
            rudder.up = jc_rotate_by_quaternion(pure.rotation, JCVec3{0.0f, 1.0f, 0.0f});
            rudder.turn_force = config.engine.turn_force;
            rudder.max_turn_force = config.engine.max_turn_force;
            rudder.force_scale = 1.0f;
            input.rudder = &rudder;
        }

        const auto stepped = jc_floating_body_step(config.model, pure, input);
        if (!stepped.has_value()) {
            continue; // a rejected step leaves the stored state untouched
        }
        JCFloatingBodyRuntimeState next = runtime;
        next.active = true;
        next.position = from_jc_vec(stepped.value().state.position);
        next.rotation = stepped.value().state.rotation;
        next.linear_velocity = from_jc_vec(stepped.value().state.linear_velocity);
        next.angular_velocity = from_jc_vec(stepped.value().state.angular_velocity);
        next.damp_val = stepped.value().damp_val;
        next.sum_volume = stepped.value().sum_volume;
        next.ticks = stepped.value().state.ticks;
        (void)registry_.set_floating_body_state(index, next);
    }
}

void JCGameSession::sync_floating_bodies() {
    if (physics_ == nullptr) {
        return;
    }
    for (auto &[index, config] : floating_body_configs_) {
        const std::optional<ActorRecord> record = registry_.lookup(index);
        if (!record.has_value() || !record->floating_body.active) {
            continue;
        }
        JCFloatingBodyRuntimeState runtime = record->floating_body;
        if (runtime.world_handle == kInvalidVehicleWorldHandle) {
            JCPhysicsSeaChassisDesc chassis;
            chassis.hull = config.hull;
            chassis.mass = config.model.mass;
            chassis.inertia_diagonal = config.model.inertia_diagonal;
            chassis.shape_center_of_mass = config.shape_center_of_mass;
            chassis.position = runtime.position;
            chassis.rotation = runtime.rotation;
            chassis.gravity_factor = config.gravity_factor;
            chassis.stable_ordinal = config.stable_ordinal;
            const JCResult<std::uint32_t> added = physics_->add_sea_chassis(chassis);
            if (!added.has_value()) {
                continue; // structured rejection: no body this tick
            }
            runtime.world_handle = added.value();
            (void)registry_.set_floating_body_state(index, runtime);
        }
        physics_->set_body_transform(runtime.world_handle,
                                     JCPhysicsBodyTransform{runtime.position, runtime.rotation});
        physics_->set_body_linear_velocity(runtime.world_handle, runtime.linear_velocity);
        physics_->set_body_angular_velocity(runtime.world_handle, runtime.angular_velocity);
    }
}

// --- W7.5 vehicle route autopilot (route_follow.hpp; docs section 7.13) ------

std::uint64_t JCVehicleRouteState::state_hash() const noexcept {
    // Fixed field order; floats by IEEE-754 bits through fnv_feed.
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u8(hash, static_cast<std::uint8_t>((active ? 1u : 0u) | (completed ? 2u : 0u) |
                                                       (has_goal ? 4u : 0u)));
    hash = fnv_feed_u64(hash, vehicle);
    hash = fnv_feed_floats(hash, goal);
    hash = fnv_feed_u64(hash, plan.hash);
    hash = fnv_feed_u8(hash, plan.retry_tier);
    hash = fnv_feed_u64(hash, jc_route_follow_state_hash(follow));
    hash = fnv_feed(hash, &last_input.throttle, sizeof(last_input.throttle));
    hash = fnv_feed(hash, &last_input.steering, sizeof(last_input.steering));
    hash = fnv_feed(hash, &last_input.brake, sizeof(last_input.brake));
    hash = fnv_feed_u8(hash, last_input.handbrake ? 1u : 0u);
    hash = fnv_feed_u64(hash, replans);
    hash = fnv_feed_u64(hash, completions);
    hash = fnv_feed_u64(hash, started_tick);
    hash = fnv_feed_u64(hash, completed_tick);
    return hash;
}

JCResult<bool>
JCGameSession::start_vehicle_route(SpawnIndex vehicle,
                                   const std::vector<std::array<float, 3>> &waypoints,
                                   std::string completion_token) {
    using Res = JCResult<bool>;
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value()) {
        return Res::err(session_error(JCErrorCode::out_of_range,
                                      "spawn index was never registered; no vehicle route"));
    }
    if (record->kind != ActorKind::vehicle) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    if (waypoints.size() < 2) {
        return Res::err(session_error(JCErrorCode::invalid_argument,
                                      "a vehicle route needs at least two waypoints"));
    }
    for (const std::array<float, 3> &point : waypoints) {
        for (const float value : point) {
            if (!std::isfinite(value)) {
                return Res::err(session_error(JCErrorCode::invalid_argument,
                                              "vehicle route waypoint is non-finite"));
            }
        }
    }
    const JCRouteVehiclePose pose = route_vehicle_pose(vehicle);
    vehicle_route_ = JCVehicleRouteState{};
    vehicle_route_.vehicle = vehicle;
    vehicle_route_.goal = waypoints.back();
    vehicle_route_.has_goal = true;
    vehicle_route_.completion_token = std::move(completion_token);
    vehicle_route_.plan.ok = true;
    vehicle_route_.plan.status = "explicit";
    vehicle_route_.plan.source = "explicit";
    vehicle_route_.plan.points = waypoints;
    vehicle_route_.plan.hash = jc_route_plan_hash(vehicle_route_.plan);
    jc_route_follow_init(vehicle_route_.follow, vehicle_route_.plan.points, pose,
                         vehicle_route_.config);
    vehicle_route_.active = vehicle_route_.follow.active;
    vehicle_route_.started_tick = tick_;
    return Res::ok(vehicle_route_.active);
}

JCResult<bool> JCGameSession::start_vehicle_route_to(SpawnIndex vehicle,
                                                     const std::array<float, 3> &goal,
                                                     const RdsFile *roads,
                                                     std::string completion_token) {
    using Res = JCResult<bool>;
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value()) {
        return Res::err(session_error(JCErrorCode::out_of_range,
                                      "spawn index was never registered; no vehicle route"));
    }
    if (record->kind != ActorKind::vehicle) {
        return Res::err(
            session_error(JCErrorCode::invalid_argument, "the record is not a vehicle"));
    }
    for (const float value : goal) {
        if (!std::isfinite(value)) {
            return Res::err(
                session_error(JCErrorCode::invalid_argument, "vehicle route goal is non-finite"));
        }
    }
    const TerrainHeightfield *terrain = collision_world_.terrain();
    if (terrain == nullptr) {
        return Res::err(session_error(JCErrorCode::invalid_argument,
                                      "no terrain attached; cannot plan a vehicle route"));
    }
    const JCRouteVehiclePose pose = route_vehicle_pose(vehicle);
    const std::vector<JCRouteObstacle> obstacles = route_obstacles();
    const JCRoutePlannerConfig config{};
    const JCRouteRetryPolicy policy{};
    JCResult<JCRoutePlan> planned =
        jc_plan_vehicle_route_with_retries(*terrain, collision_world_.terrain_slot(), pose.position,
                                           goal, obstacles, roads, config, policy);
    if (!planned.has_value()) {
        return Res::err(std::move(planned.error()));
    }
    vehicle_route_ = JCVehicleRouteState{};
    vehicle_route_.vehicle = vehicle;
    vehicle_route_.goal = goal;
    vehicle_route_.has_goal = true;
    vehicle_route_.completion_token = std::move(completion_token);
    vehicle_route_.started_tick = tick_;
    vehicle_route_.plan = std::move(planned.value());
    if (!vehicle_route_.plan.ok) {
        // Structured no-route: retain the plan for diagnostics, drive nothing.
        return Res::ok(false);
    }
    jc_route_follow_init(vehicle_route_.follow, vehicle_route_.plan.points, pose,
                         vehicle_route_.config);
    vehicle_route_.active = vehicle_route_.follow.active;
    return Res::ok(vehicle_route_.active);
}

void JCGameSession::stop_vehicle_route() noexcept {
    vehicle_route_.active = false;
    vehicle_route_.follow.replan_requested = false;
    vehicle_route_.follow.reversing = false;
    vehicle_route_.follow.reverse_remaining = 0.0f;
}

void JCGameSession::complete_vehicle_route() {
    ++vehicle_route_.completions;
    vehicle_route_.completed = true;
    vehicle_route_.completed_tick = tick_;
    vehicle_route_.active = false;
    const std::string token = vehicle_route_.completion_token;
    if (!token.empty() && mission_.has_value()) {
        MissionToken mission_token;
        mission_token.text = token;
        mission_token.origin = "vehicle_route";
        mission_token.tick = tick_;
        // Errors are impossible with an active mission (process_token's only
        // error path); the token feed never fails the step.
        (void)process_token(mission_token);
    }
}

JCRouteVehiclePose JCGameSession::route_vehicle_pose(SpawnIndex vehicle) const {
    JCRouteVehiclePose pose;
    const std::optional<ActorRecord> record = registry_.lookup(vehicle);
    if (!record.has_value()) {
        return pose;
    }
    if (record->vehicle_physics.active) {
        const JCVehiclePhysicsState &state = record->vehicle_physics;
        pose.position = state.position;
        const std::array<float, 3> forward =
            rotate_by_quaternion(state.rotation, std::array<float, 3>{0.0f, 0.0f, 1.0f});
        pose.yaw = std::atan2(forward[0], forward[2]);
        pose.forward_speed = forward[0] * state.linear_velocity[0] +
                             forward[1] * state.linear_velocity[1] +
                             forward[2] * state.linear_velocity[2];
    } else if (record->transform.authored) {
        const auto config = vehicle_drive_configs_.find(vehicle);
        const float lift =
            config != vehicle_drive_configs_.end() ? config->second.chassis_lift : 1.0f;
        pose.position = {record->transform.values[9], record->transform.values[10] + lift,
                         record->transform.values[11]};
        pose.yaw = std::atan2(record->transform.values[0], record->transform.values[2]);
    }
    const TerrainHeightfield *terrain = collision_world_.terrain();
    if (terrain != nullptr) {
        const TerrainSourceSlot slot = collision_world_.terrain_slot();
        const JCResult<float> now =
            jc_terrain_sample_bilinear(*terrain, pose.position[0], pose.position[2], slot);
        const float ahead_x = pose.position[0] + std::sin(pose.yaw) * 12.0f;
        const float ahead_z = pose.position[2] + std::cos(pose.yaw) * 12.0f;
        const JCResult<float> ahead = jc_terrain_sample_bilinear(*terrain, ahead_x, ahead_z, slot);
        if (now.has_value() && ahead.has_value()) {
            pose.has_ground = true;
            pose.ground_now = now.value();
            pose.ground_ahead = ahead.value();
        }
    }
    return pose;
}

bool JCGameSession::mission_route_goal(std::array<float, 3> &goal,
                                       std::size_t &objective_index) const {
    if (!mission_.has_value()) {
        return false;
    }
    const std::optional<std::size_t> current = mission_->current_objective();
    if (!current.has_value()) {
        return false;
    }
    const std::vector<MissionObjectiveState> &rows = mission_->objectives();
    if (current.value() >= rows.size()) {
        return false;
    }
    const std::size_t object_index = rows[current.value()].object_index;
    const std::vector<MissionObject> &objects = mission_->definition().objects;
    if (object_index >= objects.size()) {
        return false;
    }
    const MissionObject &object = objects[object_index];
    std::optional<MissionVec3> position;
    if (object.marker.has_value()) {
        position = object.marker;
    } else if (object.transform.has_value()) {
        position = object.transform->position;
    }
    if (!position.has_value()) {
        return false;
    }
    goal = {position->x, position->y, position->z};
    objective_index = current.value();
    return true;
}

std::vector<JCRouteObstacle> JCGameSession::route_obstacles() const {
    std::vector<JCRouteObstacle> obstacles;
    obstacles.reserve(combat_static_boxes_.size());
    for (const JCStaticBoxDesc &box : combat_static_boxes_) {
        bool finite = true;
        for (const float value : box.center) {
            finite = finite && std::isfinite(value);
        }
        for (const float value : box.half_extents) {
            finite = finite && std::isfinite(value);
        }
        for (const float value : box.rotation) {
            finite = finite && std::isfinite(value);
        }
        if (!finite) {
            continue;
        }
        JCRouteObstacle obstacle;
        obstacle.center = box.center;
        obstacle.axis[0] =
            rotate_by_quaternion(box.rotation, std::array<float, 3>{1.0f, 0.0f, 0.0f});
        obstacle.axis[1] =
            rotate_by_quaternion(box.rotation, std::array<float, 3>{0.0f, 1.0f, 0.0f});
        obstacle.axis[2] =
            rotate_by_quaternion(box.rotation, std::array<float, 3>{0.0f, 0.0f, 1.0f});
        obstacle.half = box.half_extents;
        obstacle.flat_top = false;
        obstacle.top_y = box.center[1] + box.half_extents[1];
        for (std::size_t component = 0; component < 3; ++component) {
            float extent = 0.0f;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                extent += std::abs(obstacle.axis[axis][component]) * obstacle.half[axis];
            }
            obstacle.bounds_min[component] = obstacle.center[component] - extent;
            obstacle.bounds_max[component] = obstacle.center[component] + extent;
        }
        obstacles.push_back(obstacle);
    }
    return obstacles;
}

void JCGameSession::replan_vehicle_route() {
    if (!vehicle_route_.active || !vehicle_route_.has_goal) {
        stop_vehicle_route();
        return;
    }
    const TerrainHeightfield *terrain = collision_world_.terrain();
    if (terrain == nullptr) {
        stop_vehicle_route();
        return;
    }
    const SpawnIndex vehicle = vehicle_route_.vehicle;
    const JCRouteVehiclePose pose = route_vehicle_pose(vehicle);
    const std::vector<JCRouteObstacle> obstacles = route_obstacles();
    JCRoutePlannerConfig config{};
    config.max_climb = vehicle_route_.follow.recovery_climb;
    config.max_descent = vehicle_route_.follow.recovery_climb;
    const JCRouteRetryPolicy policy{};
    JCResult<JCRoutePlan> planned = jc_plan_vehicle_route_with_retries(
        *terrain, collision_world_.terrain_slot(), pose.position, vehicle_route_.goal, obstacles,
        road_graph_, config, policy);
    ++vehicle_route_.replans;
    if (!planned.has_value() || !planned.value().ok) {
        // The recovery ladder's last climb did not produce a route: stop.
        stop_vehicle_route();
        return;
    }
    vehicle_route_.plan = std::move(planned.value());
    jc_route_follow_replan(vehicle_route_.follow, vehicle_route_.plan.points, pose);
}

void JCGameSession::step_vehicle_route() {
    if (vehicle_route_.active) {
        // The VM moved past the objective that started the route: stop (the
        // mission boundary owns route lifetime; the auto-start below may
        // immediately follow the new objective).
        if (vehicle_route_.objective_index.has_value() && mission_.has_value()) {
            const std::optional<std::size_t> current = mission_->current_objective();
            if (!current.has_value() || current.value() != vehicle_route_.objective_index.value()) {
                stop_vehicle_route();
            }
        }
    }
    if (vehicle_route_.active) {
        const SpawnIndex vehicle = vehicle_route_.vehicle;
        if (!ensure_vehicle_drive(vehicle)) {
            return; // no physics world, or another vehicle owns the single slot
        }
        const JCRouteVehiclePose pose = route_vehicle_pose(vehicle);
        const JCRouteFollowOutput output =
            jc_route_follow_step(vehicle_route_.follow, vehicle_route_.plan.points, pose,
                                 static_cast<float>(kJCGameFixedDt), vehicle_route_.config);
        JCPhysicsVehicleInput input;
        input.throttle = output.input.throttle;
        input.steering = output.input.steering;
        input.brake = output.input.brake;
        input.handbrake = output.input.handbrake;
        vehicle_route_.last_input = output.input;
        apply_vehicle_drive_input(vehicle, input);
        if (output.replan_requested) {
            replan_vehicle_route();
        }
        if (output.completed) {
            complete_vehicle_route();
        }
        return;
    }
    // Route-start mapping (labelled native): while the player mans a gunner
    // seat, follow the current VM objective marker once per objective. The
    // original engine produces the MG enter token and the native planner
    // drives; no decoded route-start token exists in the A1M1 stream (docs
    // section 7.13).
    if (!vehicle_mount_.mounted || vehicle_mount_.seat_data.kind != JcVehicleSeatKind::Gunner) {
        return;
    }
    std::array<float, 3> goal{};
    std::size_t objective_index = 0;
    if (!mission_route_goal(goal, objective_index)) {
        return;
    }
    if (route_autostart_objective_.has_value() &&
        route_autostart_objective_.value() == objective_index) {
        return; // already attempted for this objective
    }
    route_autostart_objective_ = objective_index;
    apply_vehicle_route_autostart(vehicle_mount_.vehicle);
}

void JCGameSession::apply_vehicle_route_autostart(SpawnIndex vehicle) {
    if (vehicle_route_.active || physics_ == nullptr || !mission_.has_value()) {
        return;
    }
    if (collision_world_.terrain() == nullptr) {
        return;
    }
    std::array<float, 3> goal{};
    std::size_t objective_index = 0;
    if (!mission_route_goal(goal, objective_index)) {
        return;
    }
    // A marker at the vehicle (e.g. the mount objective) is not a drive.
    const JCRouteVehiclePose pose = route_vehicle_pose(vehicle);
    const float dx = goal[0] - pose.position[0];
    const float dz = goal[2] - pose.position[2];
    if (std::sqrt(dx * dx + dz * dz) < kJCVehicleRouteMinGoalMeters) {
        return;
    }
    const JCResult<bool> started =
        start_vehicle_route_to(vehicle, goal, road_graph_, vehicle_route_.completion_token);
    if (started.has_value() && started.value()) {
        vehicle_route_.objective_index = objective_index;
    }
}

void JCGameSession::append_vehicle_physics_capture_records(JCStateRecordSet &records) const {
    for (const auto &[index, actor] : registry_.records()) {
        if (actor.kind != ActorKind::vehicle || !actor.vehicle_physics.active) {
            continue;
        }
        JCVehiclePhysicsStateRecord payload;
        payload.stable_index = static_cast<std::uint32_t>(index);
        payload.position = actor.vehicle_physics.position;
        payload.rotation = actor.vehicle_physics.rotation;
        payload.linear_velocity = actor.vehicle_physics.linear_velocity;
        payload.engine_rpm = actor.vehicle_physics.engine_rpm;
        payload.clutch_slip_rpm = actor.vehicle_physics.clutch_slip_rpm;
        payload.clutch_transmitted_torque = actor.vehicle_physics.clutch_transmitted_torque;
        payload.current_gear = actor.vehicle_physics.current_gear;
        JCStateRecord record;
        record.kind = JCRecordKind::vehicle_physics_state;
        record.stable_id =
            kJCVehiclePhysicsRecordIdBase | (static_cast<std::uint32_t>(index) & 0x7FFFFFFFu);
        record.payload = payload;
        // The live state replaces any caller-captured record of the same
        // identity (never duplicated in the set).
        records.erase(std::remove_if(records.begin(), records.end(),
                                     [&record](const JCStateRecord &existing) {
            return existing.kind == record.kind && existing.stable_id == record.stable_id;
        }),
                      records.end());
        records.push_back(std::move(record));
    }
}

bool JCGameSession::apply_vehicle_physics_records(const JCStateRecordSet &records) {
    for (const JCStateRecord &record : records) {
        if (record.kind != JCRecordKind::vehicle_physics_state) {
            continue;
        }
        const auto *payload = std::get_if<JCVehiclePhysicsStateRecord>(&record.payload);
        if (payload == nullptr) {
            continue; // the save gate rejects a foreign payload before this
        }
        const SpawnIndex index = payload->stable_index;
        const std::optional<ActorRecord> existing = registry_.lookup(index);
        if (!existing.has_value() || existing->kind != ActorKind::vehicle) {
            continue; // never fabricated: an unknown slot is ignored
        }
        JCVehiclePhysicsState state = existing->vehicle_physics;
        state.active = true;
        state.position = payload->position;
        state.rotation = payload->rotation;
        state.linear_velocity = payload->linear_velocity;
        state.engine_rpm = payload->engine_rpm;
        state.clutch_slip_rpm = payload->clutch_slip_rpm;
        state.clutch_transmitted_torque = payload->clutch_transmitted_torque;
        state.current_gear = payload->current_gear;
        // The world handle is only valid in the session that created it; a
        // fresh session re-creates the Jolt vehicle on the next mount.
        if (physics_ == nullptr || vehicle_drive_index_ != index) {
            state.world_handle = kInvalidVehicleWorldHandle;
        }
        (void)registry_.set_vehicle_physics_state(index, state);
        if (physics_ != nullptr && state.world_handle != kInvalidVehicleWorldHandle) {
            physics_->restore_vehicle_state(state.world_handle,
                                            JCPhysicsBodyTransform{state.position, state.rotation},
                                            state.linear_velocity, engine_state_of(state));
        }
        if (vehicle_mount_.mounted && vehicle_mount_.vehicle == index) {
            refresh_vehicle_mount_physics();
            solve_vehicle_mount();
        }
    }
    return true;
}

void JCGameSession::append_floating_body_capture_records(JCStateRecordSet &records) const {
    for (const auto &[index, actor] : registry_.records()) {
        if (actor.kind != ActorKind::vehicle || !actor.floating_body.active) {
            continue;
        }
        JCFloatingBodyStateRecord payload;
        payload.stable_index = static_cast<std::uint32_t>(index);
        payload.position = actor.floating_body.position;
        payload.rotation = actor.floating_body.rotation;
        payload.linear_velocity = actor.floating_body.linear_velocity;
        payload.angular_velocity = actor.floating_body.angular_velocity;
        payload.damp_val = actor.floating_body.damp_val;
        JCStateRecord record;
        record.kind = JCRecordKind::floating_body_state;
        record.stable_id =
            kJCFloatingBodyRecordIdBase | (static_cast<std::uint32_t>(index) & 0x3FFFFFFFu);
        record.payload = payload;
        // Same replacement rule as the vehicle records: never duplicated.
        records.erase(std::remove_if(records.begin(), records.end(),
                                     [&record](const JCStateRecord &existing) {
            return existing.kind == record.kind && existing.stable_id == record.stable_id;
        }),
                      records.end());
        records.push_back(std::move(record));
    }
}

bool JCGameSession::apply_floating_body_records(const JCStateRecordSet &records) {
    for (const JCStateRecord &record : records) {
        if (record.kind != JCRecordKind::floating_body_state) {
            continue;
        }
        const auto *payload = std::get_if<JCFloatingBodyStateRecord>(&record.payload);
        if (payload == nullptr) {
            continue; // the save gate rejects a foreign payload before this
        }
        const SpawnIndex index = payload->stable_index;
        const std::optional<ActorRecord> existing = registry_.lookup(index);
        if (!existing.has_value() || existing->kind != ActorKind::vehicle) {
            continue; // never fabricated: an unknown slot is ignored
        }
        JCFloatingBodyRuntimeState state = existing->floating_body;
        state.active = true;
        state.position = payload->position;
        state.rotation = payload->rotation;
        state.linear_velocity = payload->linear_velocity;
        state.angular_velocity = payload->angular_velocity;
        state.damp_val = payload->damp_val;
        // The world handle is only valid in the session that created it; a
        // fresh session re-creates the sea chassis on the next floating tick.
        // The floating CONFIG is not serialized either (the same bound as the
        // W7.3 drive config): a restored state keeps stepping only after the
        // caller reconfigures the vehicle with set_floating_body_config.
        if (physics_ == nullptr) {
            state.world_handle = kInvalidVehicleWorldHandle;
        }
        (void)registry_.set_floating_body_state(index, state);
        if (physics_ != nullptr && state.world_handle != kInvalidVehicleWorldHandle) {
            physics_->set_body_transform(state.world_handle,
                                         JCPhysicsBodyTransform{state.position, state.rotation});
            physics_->set_body_linear_velocity(state.world_handle, state.linear_velocity);
            physics_->set_body_angular_velocity(state.world_handle, state.angular_velocity);
        }
    }
    return true;
}

// --- W6 combat (W6.2 player combat over the W6.3 damageable core) ------------

namespace {
// Native actor proxy shape for vehicles/objects: the entity registry carries
// spawn transforms, not collision shapes, so the combat scene uses one
// documented native box (half extents) lifted so its centre sits above the
// spawn position. Agents use the decoded capsule dimensions.
constexpr float kJcCombatActorBoxHalfExtents[3] = {1.0f, 0.8f, 2.0f};
constexpr float kJcCombatActorBoxLift = 0.8f;
} // namespace

JCResult<std::size_t> JCGameSession::set_combat_loadout(const std::vector<int> &weapon_ids) {
    if (weapon_table_ == nullptr) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "no weapon table is attached"));
    }
    if (!jc_combat_configure(combat_, weapon_table_, weapon_ids)) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument,
                          "a loadout weapon id does not resolve in the attached table"));
    }
    return JCResult<std::size_t>::ok(weapon_ids.size());
}

JCCombatScene JCGameSession::build_combat_trace_scene() const {
    // The trace world: the same terrain field the player capsule walks on,
    // the static box descriptions accepted by add_static_box (insertion
    // order = handle = stable id) and every registry actor that is live,
    // enabled and not destroyed. Actor positions are the spawn transform
    // translation (values 9..11): agents are vertical capsules at it (feet),
    // vehicles/objects a native box proxy (see above).
    JCCombatScene scene;
    scene.terrain = collision_world_.terrain();
    scene.terrain_slot = collision_world_.terrain_slot();
    scene.statics.reserve(combat_static_boxes_.size());
    for (std::size_t i = 0; i < combat_static_boxes_.size(); ++i) {
        const JCStaticBoxDesc &desc = combat_static_boxes_[i];
        JcCombatStatic body;
        body.id = i;
        body.center = desc.center;
        body.half_extents = desc.half_extents;
        body.rotation = quaternion_to_rows(desc.rotation);
        scene.statics.push_back(body);
    }
    for (const auto &[index, record] : registry_.records()) {
        if (!record.enabled || record.status != ActorStatus::live ||
            jc_damageable_destroyed(record.damage)) {
            continue;
        }
        JcCombatTarget target;
        target.id = index;
        target.position = {record.transform.values[9], record.transform.values[10],
                           record.transform.values[11]};
        switch (record.kind) {
        case ActorKind::agent:
            target.kind = JcCombatTargetKind::agent;
            target.radius = kJCCapsuleDefaultRadius;
            target.height = kJCCapsuleDefaultHeight;
            break;
        case ActorKind::vehicle:
            target.kind = JcCombatTargetKind::vehicle;
            target.position[1] += kJcCombatActorBoxLift;
            target.half_extents = {kJcCombatActorBoxHalfExtents[0], kJcCombatActorBoxHalfExtents[1],
                                   kJcCombatActorBoxHalfExtents[2]};
            break;
        case ActorKind::object:
            target.kind = JcCombatTargetKind::object;
            target.position[1] += kJcCombatActorBoxLift;
            target.half_extents = {kJcCombatActorBoxHalfExtents[0], kJcCombatActorBoxHalfExtents[1],
                                   kJcCombatActorBoxHalfExtents[2]};
            break;
        }
        scene.targets.push_back(target);
    }
    return scene;
}

JCResult<JcDamageResult> JCGameSession::apply_player_damage(float amount, JcDamageSource source,
                                                            std::uint64_t tick) {
    if (!std::isfinite(amount) || amount < 0.0f) {
        return JCResult<JcDamageResult>::err(session_error(
            JCErrorCode::invalid_argument, "player damage amount is non-finite or negative"));
    }
    // Invulnerability is the mission VM's rico_vulnerable flag (default
    // vulnerable when no command realizer exists).
    bool vulnerable = true;
    if (command_realizer_.has_value()) {
        vulnerable = command_realizer_->flags().rico_vulnerable;
    }
    player_damageable_.invulnerable = !vulnerable;
    const JcDamageResult result = jc_apply_damage(player_damageable_, amount, source, tick);
    if (result.died) {
        ++player_deaths_;
        player_dead_ = true;
        fail_mission("player died");
    }
    return JCResult<JcDamageResult>::ok(result);
}

JCResult<JcDamageResult> JCGameSession::damage_player(float amount, JcDamageSource source) {
    return apply_player_damage(amount, source, tick_);
}

JCResult<JcDamageResult> JCGameSession::apply_actor_damage(SpawnIndex spawn_index, float amount,
                                                           JcDamageSource source,
                                                           std::uint64_t tick) {
    if (!std::isfinite(amount) || amount < 0.0f) {
        return JCResult<JcDamageResult>::err(session_error(
            JCErrorCode::invalid_argument, "actor damage amount is non-finite or negative"));
    }
    const std::optional<ActorRecord> record = registry_.lookup(spawn_index);
    if (!record.has_value()) {
        return JCResult<JcDamageResult>::err(session_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no actor to damage"));
    }
    JcDamageable damage = record->damage;
    const JcDamageResult result = jc_apply_damage(damage, amount, source, tick);
    if (result.armour_damage > 0.0f || result.health_damage > 0.0f || result.died) {
        auto stored = registry_.set_actor_damageable(spawn_index, damage);
        if (!stored.has_value()) {
            return JCResult<JcDamageResult>::err(stored.error());
        }
    }
    if (result.died) {
        ++destroyed_actors_;
        last_destroyed_spawn_index_ = spawn_index;
        last_destroyed_lod_ = damage.destroyed_lod;
        // W6.6: a dying agent starts its death ragdoll (the pure pose state;
        // the registry capsule stays as the destroyed record).
        if (record->kind == ActorKind::agent) {
            spawn_ragdoll_for_actor(spawn_index, tick);
        }
        // The documented death-token path: every authored token is fed into
        // the mission VM in order (MissionRuntime::process), and its commands
        // drain through the same consumer as any other VM output. Without a
        // active mission the tokens stay recorded on the actor only.
        if (mission_.has_value()) {
            for (const std::string &token_text : damage.death_tokens) {
                MissionToken token;
                token.text = token_text;
                token.origin = "combat.death";
                token.sequence = ++death_token_sequence_;
                token.tick = tick;
                drain_commands(mission_->process(token));
            }
            observe_mission_flow();
        }
    }
    return JCResult<JcDamageResult>::ok(result);
}

JCResult<JcDamageResult> JCGameSession::damage_actor(SpawnIndex spawn_index, float amount,
                                                     JcDamageSource source) {
    return apply_actor_damage(spawn_index, amount, source, tick_);
}

JCResult<ActorRecord> JCGameSession::configure_actor_damage(
    SpawnIndex spawn_index, float max_health, const std::string &destroyed_lod,
    const std::string &destroyed_effect, const std::vector<std::string> &death_tokens) {
    if (!std::isfinite(max_health) || max_health <= 0.0f) {
        return JCResult<ActorRecord>::err(session_error(
            JCErrorCode::invalid_argument, "actor max health is non-finite or non-positive"));
    }
    const std::optional<ActorRecord> record = registry_.lookup(spawn_index);
    if (!record.has_value()) {
        return JCResult<ActorRecord>::err(session_error(
            JCErrorCode::out_of_range, "spawn index was never registered; no actor to configure"));
    }
    JcDamageable damage = record->damage;
    const float old_max = damage.health.max;
    damage.health.max = max_health;
    // A record at its old full health becomes full at the new max; otherwise
    // the current value is clamped (never silently healed or killed).
    if (damage.health.alive && damage.health.current >= old_max) {
        damage.health.current = max_health;
    } else {
        damage.health.current = std::clamp(damage.health.current, 0.0f, max_health);
    }
    damage.destroyed_lod = destroyed_lod;
    damage.destroyed_effect = destroyed_effect;
    damage.death_tokens = death_tokens;
    return registry_.set_actor_damageable(spawn_index, damage);
}

void JCGameSession::apply_spawn_damage_profiles() { // Phase 8 (W6.3): the decoded agent profile of
                                                    // every spawn realized since
    // the last call seeds the registry record: max health from the prototype
    // field 0x721305f0 and the death token list 0xa0cc3516. The sink report
    // only grows within one mission; a new mission replaces the sink, so a
    // shrunken report resets the cursor.
    if (!spawn_sink_.has_value()) {
        return;
    }
    const std::vector<JCSpawnSinkEntry> &entries = spawn_sink_->report().entries;
    if (entries.size() < last_damage_profile_entries_) {
        last_damage_profile_entries_ = 0;
    }
    for (; last_damage_profile_entries_ < entries.size(); ++last_damage_profile_entries_) {
        const JCSpawnSinkEntry &entry = entries[last_damage_profile_entries_];
        if (entry.status != JCSpawnSinkStatus::spawned || !entry.result.has_value() ||
            !entry.result->agent.has_value()) {
            continue;
        }
        const AgentPrototype &agent = *entry.result->agent;
        const float max_health =
            agent.max_health > 0 ? static_cast<float>(agent.max_health) : kJcDefaultMaxHealth;
        (void)configure_actor_damage(entry.result->spawn_index, max_health, std::string(),
                                     std::string(), split_space_tokens(agent.death_tokens));
    }
}

// --- W6.4 agent AI -----------------------------------------------------------

namespace {

// The authored behaviour reference is an `.xml` stem (possibly with
// directories); the shipped graph entries are `<stem>.fsm` / `<stem>.bfsm`.
std::string behaviour_stem(std::string_view reference) {
    std::string stem(reference);
    const std::size_t slash = stem.find_last_of("\\/");
    if (slash != std::string::npos) {
        stem.erase(0, slash + 1);
    }
    const std::size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos) {
        stem.erase(dot);
    }
    return stem;
}

float basis_yaw(const ActorTransform &transform) noexcept {
    // Mission spawn matrix: values 0..2 are the forward row (docs section
    // 1.3/2.8). A zero row keeps yaw 0 (never guessed).
    const float x = transform.values[0];
    const float z = transform.values[2];
    if (std::abs(x) < 1e-20f && std::abs(z) < 1e-20f) {
        return 0.0f;
    }
    return std::atan2(x, z);
}

} // namespace

void JCGameSession::attach_agent_behaviour(JcSessionAgent &agent, std::string_view reference) {
    if (resolver_ == nullptr || reference.empty()) {
        return;
    }
    const std::string stem = behaviour_stem(reference);
    if (stem.empty()) {
        return;
    }
    const std::string fsm_name = stem + ".fsm";
    auto cached = fsm_cache_.find(fsm_name);
    if (cached == fsm_cache_.end()) {
        std::shared_ptr<const JcFsmGraph> parsed_graph;
        auto resolved = resolver_->resolve(fsm_name);
        if (resolved.has_value() && resolved.value().has_value()) {
            const std::vector<std::uint8_t> &bytes = *resolved.value();
            auto parsed = jc_parse_fsm(std::span<const std::uint8_t>(bytes), fsm_name);
            if (parsed.has_value() && parsed.value().parsed) {
                parsed_graph = std::make_shared<const JcFsmGraph>(std::move(parsed.value()));
            }
        }
        cached = fsm_cache_.emplace(fsm_name, std::move(parsed_graph)).first;
    }
    agent.authored = cached->second;
    if (!agent.authored) {
        return; // labelled miss: the native state machine stays in charge
    }
    const std::string bfsm_name = stem + ".bfsm";
    auto cooked_cached = bfsm_cache_.find(bfsm_name);
    if (cooked_cached == bfsm_cache_.end()) {
        std::shared_ptr<const JcCookedBehaviour> parsed_cooked;
        auto resolved = resolver_->resolve(bfsm_name);
        if (resolved.has_value() && resolved.value().has_value()) {
            const std::vector<std::uint8_t> &bytes = *resolved.value();
            auto parsed = jc_parse_cooked_fsm(std::span<const std::uint8_t>(bytes), bfsm_name);
            if (parsed.has_value() && parsed.value().parsed) {
                parsed_cooked =
                    std::make_shared<const JcCookedBehaviour>(std::move(parsed.value()));
            }
        }
        cooked_cached = bfsm_cache_.emplace(bfsm_name, std::move(parsed_cooked)).first;
    }
    agent.cooked = cooked_cached->second;
    if (agent.cooked && agent.cooked->transition_graph_resolved) {
        agent.alignment = jc_align_cooked_fsm(*agent.cooked, *agent.authored);
        if (!agent.alignment.validated) {
            agent.cooked.reset(); // non-unique alignment: never guessed
        }
    } else {
        agent.cooked.reset();
    }
    agent.behaviour.reset(agent.authored.get(), agent.cooked.get(),
                          agent.cooked ? &agent.alignment : nullptr);
}

void JCGameSession::sync_agent_runtime() {
    if (!spawn_sink_.has_value()) {
        return;
    }
    const std::vector<JCSpawnSinkEntry> &entries = spawn_sink_->report().entries;
    if (entries.size() < last_agent_scan_entries_) {
        last_agent_scan_entries_ = 0;
    }
    struct Pending {
        SpawnIndex spawn_index = kInvalidSpawnIndex;
        Generation generation = kInvalidGeneration;
        const AgentPrototype *agent = nullptr;
    };
    std::vector<Pending> pending;
    for (; last_agent_scan_entries_ < entries.size(); ++last_agent_scan_entries_) {
        const JCSpawnSinkEntry &entry = entries[last_agent_scan_entries_];
        if (entry.status != JCSpawnSinkStatus::spawned || !entry.result.has_value() ||
            !entry.result->agent.has_value()) {
            continue;
        }
        const auto existing = agents_.find(entry.result->spawn_index);
        if (existing != agents_.end()) {
            if (existing->second.generation == entry.result->handle.generation) {
                continue; // already managed
            }
            // Slot reuse (respawn): drop the old lifetime's brain; the new
            // lifetime is registered below like a first spawn.
            agents_.erase(existing);
        }
        pending.push_back(
            {entry.result->spawn_index, entry.result->handle.generation, &*entry.result->agent});
    }
    // Deterministic cap policy: newly realized agents are registered in
    // ascending spawn-index order; once kJcAgentPopulationBudget managed
    // agents exist, the rest stay inert for the mission and are counted.
    // Sorting the batch makes the outcome independent of command order.
    std::sort(pending.begin(), pending.end(), [](const Pending &lhs, const Pending &rhs) {
        return lhs.spawn_index < rhs.spawn_index;
    });
    for (const Pending &item : pending) {
        if (agents_.size() >= kJcAgentPopulationBudget) {
            ++agent_over_budget_;
            continue;
        }
        auto inserted = agents_.emplace(item.spawn_index, JcSessionAgent{});
        JcSessionAgent &agent = inserted.first->second;
        agent.spawn_index = item.spawn_index;
        agent.generation = item.generation;
        const std::optional<ActorRecord> record = registry_.lookup(item.spawn_index);
        agent.faction =
            record.has_value() && record->faction >= 0 ? record->faction : item.agent->faction;
        agent.hostile = jc_faction_hostility(agent.faction) != 0;
        agent.weapon_id = item.agent->weapon_id;
        agent.yaw = record.has_value() ? basis_yaw(record->transform) : 0.0f;
        agent.rng_state = jc_agent_rng_seed(agent_world_seed_, item.spawn_index);
        // Native policy mirrors the reference: squad alert radius is the
        // sight radius and authored cover is searched within 40 m.
        agent.config.squad_alert_radius = agent.config.detect_range;
        agent.config.cover_radius = agent_nav_graph_.has_value() ? 40.0f : 0.0f;
        if (weapon_table_ != nullptr && agent.weapon_id >= 0) {
            const JcWeaponRecord *weapon = weapon_table_->by_id(agent.weapon_id);
            if (weapon != nullptr) {
                if (weapon->magazine > 0) {
                    agent.config.magazine = weapon->magazine;
                }
                if (weapon->reload_time > 0.0f) {
                    agent.config.reload_time = weapon->reload_time;
                }
                if (weapon->pellets > 0) {
                    agent.config.pellets = weapon->pellets;
                }
                agent.config.area_radius = weapon->area_radius;
                if (weapon->damage_ai > 0.0f) {
                    agent.config.damage = weapon->damage_ai;
                }
                if (weapon->fire_interval > 0.0f) {
                    agent.config.fire_interval = weapon->fire_interval;
                }
                if (weapon->accuracy_ai > 0.0f) {
                    agent.config.accuracy = weapon->accuracy_ai;
                }
            }
        }
        attach_agent_behaviour(agent, item.agent->base_behaviour);
    }
}

void JCGameSession::step_agent_runtime(std::uint64_t post_tick) {
    if (agents_.empty()) {
        return;
    }
    struct SquadSource {
        std::array<float, 3> position{};
        std::int32_t faction = -1;
    };
    std::vector<SquadSource> squad_sources;
    for (const auto &[index, agent] : agents_) {
        if (!agent.hostile || (agent.brain.activity != JcAgentActivity::alert &&
                               agent.brain.activity != JcAgentActivity::engage)) {
            continue;
        }
        const std::optional<ActorRecord> record = registry_.lookup(index);
        if (!record.has_value()) {
            continue;
        }
        squad_sources.push_back({{record->transform.values[9], record->transform.values[10],
                                  record->transform.values[11]},
                                 agent.faction});
    }
    const bool has_player = player_.has_value();
    std::array<float, 3> target{};
    bool player_alive = false;
    if (has_player) {
        const JCPlayerState &state = player_->state();
        target = {state.position[0], state.position[1], state.position[2]};
        player_alive = player_damageable_.health.alive;
    }
    const bool ai_sighted = !command_realizer_.has_value() || command_realizer_->flags().ai_sighted;
    const JCCombatScene scene = build_combat_trace_scene();
    // LOS world: terrain + static bodies only, so an agent's own capsule (or
    // any other actor's) never blocks its sight. Documented native rule.
    JCCombatScene los_scene;
    los_scene.terrain = scene.terrain;
    los_scene.terrain_slot = scene.terrain_slot;
    los_scene.statics = scene.statics;
    const float dt = static_cast<float>(kJCGameFixedDt);
    const JcAiGraph *nav = agent_nav_graph_.has_value() ? &*agent_nav_graph_ : nullptr;
    for (auto &[index, agent] : agents_) {
        const std::optional<ActorRecord> record_opt = registry_.lookup(index);
        if (!record_opt.has_value()) {
            continue;
        }
        const ActorRecord &record = *record_opt;
        const bool alive = record.enabled && record.status == ActorStatus::live &&
                           record.damage.health.alive && !jc_damageable_destroyed(record.damage);
        if (!alive) {
            if (agent.brain.activity != JcAgentActivity::dead) {
                agent.brain.activity = JcAgentActivity::dead;
            }
            agent.moving = false;
            agent.firing = false;
            if (agent.anim_state != JcAnimState::Dead) {
                agent.anim_state = JcAnimState::Dead;
                agent.anim_time = 0.0f;
            } else {
                agent.anim_time += dt;
            }
            continue;
        }
        const std::array<float, 3> position{record.transform.values[9], record.transform.values[10],
                                            record.transform.values[11]};
        // Squad alert before this agent's own acquisition (reference order).
        if (agent.hostile && agent.config.squad_alert_radius > 0.0f &&
            agent.brain.activity != JcAgentActivity::alert &&
            agent.brain.activity != JcAgentActivity::engage) {
            for (const SquadSource &source : squad_sources) {
                if (source.faction != agent.faction) {
                    continue;
                }
                const float dx = source.position[0] - position[0];
                const float dz = source.position[2] - position[2];
                const float distance = std::sqrt(dx * dx + dz * dz);
                if (distance > agent.config.squad_alert_radius) {
                    continue;
                }
                jc_agent_alert(agent.brain, target, agent.config.reaction_time);
                break;
            }
        }
        JcAgentSenses senses;
        senses.position = position;
        senses.forward = {std::sin(agent.yaw), 0.0f, std::cos(agent.yaw)};
        senses.target = target;
        const float dx = target[0] - position[0];
        const float dz = target[2] - position[2];
        const float dy = target[1] - (position[1] + 1.55f);
        senses.distance = std::sqrt(dx * dx + dz * dz);
        senses.target_distance2 = dx * dx + dy * dy + dz * dz;
        senses.target_alive = has_player && player_alive && agent.hostile;
        senses.ai_sighted = ai_sighted;
        if (has_player) {
            const std::array<float, 3> eye{position[0], position[1] + 1.55f, position[2]};
            const JcCombatHit los = jc_combat_trace(los_scene, eye, target);
            senses.line_of_sight = !los.hit || los.t >= 0.999f;
        }
        const float health_fraction = jc_health_fraction(record.damage.health);
        const JcAgentDecision decision =
            jc_agent_step(agent.brain, alive, health_fraction, senses, agent.config, nav, nav,
                          &agent.behaviour, agent.rng_state, dt);
        if (decision.has_aim) {
            agent.aim_yaw = decision.aim_yaw;
            agent.aim_pitch = decision.aim_pitch;
            agent.yaw = decision.aim_yaw;
        }
        agent.moving = decision.move;
        agent.firing = decision.fire;
        if (decision.move) {
            std::array<float, 3> next = position;
            next[0] += decision.move_direction[0] * agent.config.move_speed * dt;
            next[2] += decision.move_direction[2] * agent.config.move_speed * dt;
            if (collision_world_.terrain() != nullptr) {
                const auto ground = jc_terrain_sample_bilinear(
                    *collision_world_.terrain(), next[0], next[2], collision_world_.terrain_slot());
                if (ground.has_value()) {
                    next[1] = ground.value();
                }
            }
            (void)registry_.set_actor_position(index, next[0], next[1], next[2]);
        }
        if (decision.fire) {
            const JcWeaponRecord *weapon = weapon_table_ != nullptr && agent.weapon_id >= 0
                                               ? weapon_table_->by_id(agent.weapon_id)
                                               : nullptr;
            const std::array<float, 3> eye{position[0], position[1] + 1.55f, position[2]};
            const JcAgentShot shot =
                jc_agent_fire(agent.config, weapon, scene, index, eye, target, agent.rng_state);
            if (shot.player_hit) {
                (void)apply_player_damage(shot.damage, JcDamageSource::weapon, post_tick);
                ++agent.brain.hits;
                agent.brain.damage_done += shot.damage;
            } else if (shot.actor_hit != kInvalidSpawnIndex) {
                (void)apply_actor_damage(shot.actor_hit, shot.damage, JcDamageSource::weapon,
                                         post_tick);
            }
        }
        JcAnimState next = jc_agent_anim_state(agent.brain.activity);
        if (agent.brain.activity == JcAgentActivity::engage && !decision.fire) {
            next = JcAnimState::Aim;
        }
        if (next != agent.anim_state) {
            agent.anim_state = next;
            agent.anim_time = 0.0f;
        } else {
            agent.anim_time += dt;
        }
    }
}

std::uint64_t JCGameSession::agent_runtime_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u64(hash, agents_.size());
    hash = fnv_feed_u64(hash, agent_over_budget_);
    const auto feed_float = [&hash](float value) {
        hash = fnv_feed(hash, &value, sizeof(value));
    };
    for (const auto &[index, agent] : agents_) {
        hash = fnv_feed_u64(hash, index);
        hash = fnv_feed_u64(hash,
                            static_cast<std::uint64_t>(static_cast<std::uint32_t>(agent.faction)));
        hash = fnv_feed_u64(
            hash, static_cast<std::uint64_t>(static_cast<std::uint32_t>(agent.weapon_id)));
        hash = fnv_feed_u8(hash, agent.hostile ? 1u : 0u);
        hash = fnv_feed_u64(hash, agent.rng_state);
        hash = fnv_feed_u64(hash, jc_agent_brain_hash(agent.brain));
        hash = fnv_feed_u64(hash, agent.behaviour.state_hash());
        feed_float(agent.yaw);
        feed_float(agent.aim_yaw);
        feed_float(agent.aim_pitch);
        hash = fnv_feed_u8(hash, agent.moving ? 1u : 0u);
        hash = fnv_feed_u8(hash, agent.firing ? 1u : 0u);
        hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(agent.anim_state));
        feed_float(agent.anim_time);
    }
    return hash;
}

// --- W6.5/W6.6 runtime helpers ------------------------------------------------

void JCGameSession::step_projectile_runtime(std::uint64_t post_tick) {
    if (projectiles_.projectiles.empty()) {
        return;
    }
    std::vector<JcProjectileEvent> events;
    jc_projectile_step(projectiles_, build_combat_trace_scene(), events);
    apply_projectile_events(events, post_tick);
}

void JCGameSession::apply_projectile_events(const std::vector<JcProjectileEvent> &events,
                                            std::uint64_t post_tick) {
    if (events.empty()) {
        return;
    }
    // The LOS world for splash: terrain + static bodies only (actors never
    // block each other -- the same documented rule as agent perception).
    JCCombatScene los_scene;
    {
        const JCCombatScene scene = build_combat_trace_scene();
        los_scene.terrain = scene.terrain;
        los_scene.terrain_slot = scene.terrain_slot;
        los_scene.terrain_material = scene.terrain_material;
        los_scene.statics = scene.statics;
    }
    for (const JcProjectileEvent &event : events) {
        if (event.kind == JcProjectileEventKind::impact) {
            last_impact_effect_ = std::string(event.material.effect_id);
            last_impact_sound_id_ = event.material.sound_id;
            // W8.3: water impacts feed the water contact presentation block
            // (the decoded `water_bullet` mapping -> ring + bubble effects).
            if (event.material.material == JcSurfaceMaterial::water) {
                JcWaterFxProjectileSample sample;
                sample.projectile = event.projectile_id;
                sample.position = event.position;
                sample.material = event.material.material;
                sample.exploded = event.exploded;
                water_fx_projectile_hits_.push_back(sample);
            }
        }
        if (event.exploded && event.area_radius > 0.0f) {
            // Splash victims in fixed order: registry records (their stored
            // order), then the player. The explosion centre is the impact /
            // detonation point; the direct victim takes full damage.
            std::vector<JcExplosionTarget> targets;
            for (const auto &[index, record] : registry_.records()) {
                if (!record.enabled || record.status != ActorStatus::live ||
                    jc_damageable_destroyed(record.damage)) {
                    continue;
                }
                JcExplosionTarget target;
                target.id = index;
                target.point = {record.transform.values[9], record.transform.values[10],
                                record.transform.values[11]};
                switch (record.kind) {
                case ActorKind::agent:
                    target.kind = JcCombatTargetKind::agent;
                    target.point[1] += kJCCapsuleDefaultHeight * 0.5f;
                    break;
                case ActorKind::vehicle:
                    target.kind = JcCombatTargetKind::vehicle;
                    break;
                case ActorKind::object:
                    target.kind = JcCombatTargetKind::object;
                    break;
                }
                targets.push_back(target);
            }
            if (player_.has_value() && player_damageable_.health.alive) {
                JcExplosionTarget target;
                target.kind = JcCombatTargetKind::agent;
                target.id = kInvalidSpawnIndex;
                const JCPlayerState &state = player_->state();
                target.point = {state.position[0], state.position[1], state.position[2]};
                targets.push_back(target);
            }
            const JcCombatTargetKind direct_kind =
                event.hit.kind == JcCombatHitKind::vehicle
                    ? JcCombatTargetKind::vehicle
                    : (event.hit.kind == JcCombatHitKind::object ? JcCombatTargetKind::object
                                                                 : JcCombatTargetKind::agent);
            const std::uint64_t direct_id =
                event.hit.hit ? event.hit.id : static_cast<std::uint64_t>(kInvalidSpawnIndex) + 1;
            const std::vector<JcExplosionHit> hits =
                jc_explosion_targets(los_scene, event.position, event.area_radius,
                                     event.base_damage, targets, direct_kind, direct_id);
            for (const JcExplosionHit &hit : hits) {
                if (!(hit.damage > 0.0f)) {
                    continue; // blocked by cover: reported, never applied
                }
                if (hit.kind == JcCombatTargetKind::agent && hit.id == kInvalidSpawnIndex) {
                    (void)apply_player_damage(hit.damage, JcDamageSource::explosion, post_tick);
                } else {
                    (void)apply_actor_damage(static_cast<SpawnIndex>(hit.id), hit.damage,
                                             JcDamageSource::explosion, post_tick);
                }
            }
        } else if (event.kind == JcProjectileEventKind::impact && event.hit.hit &&
                   event.hit.kind != JcCombatHitKind::terrain &&
                   event.hit.kind != JcCombatHitKind::static_body && event.base_damage > 0.0f) {
            // Plain projectile direct hit (no splash): one damage event on the
            // hit actor/vehicle/object.
            (void)apply_actor_damage(static_cast<SpawnIndex>(event.hit.id), event.base_damage,
                                     JcDamageSource::weapon, post_tick);
        }
    }
}

void JCGameSession::spawn_ragdoll_for_actor(SpawnIndex spawn_index, std::uint64_t tick) {
    if (ragdolls_.find(spawn_index) != ragdolls_.end()) {
        return;
    }
    const std::optional<ActorRecord> record = registry_.lookup(spawn_index);
    if (!record.has_value() || record->kind != ActorKind::agent) {
        return;
    }
    JcRagdollDeathSpawn spawn;
    spawn.feet = {record->transform.values[9], record->transform.values[10],
                  record->transform.values[11]};
    spawn.yaw = basis_yaw(record->transform);
    // Deterministic spread: a pure function of the spawn slot and the death
    // tick (no wall clock, no randomness source outside the state).
    spawn.seed = static_cast<std::uint64_t>(spawn_index) * 0x9E3779B97F4A7C15ull ^ tick;
    const std::uint32_t logical_index =
        static_cast<std::uint32_t>(spawn_index % 0x8000u); // the section 7.9 bound
    JcRagdollInstance instance = jc_ragdoll_death_init(logical_index, spawn_index, spawn);
    ragdolls_.emplace(spawn_index, std::move(instance));
    if (ragdoll_physics_enabled_ && physics_ != nullptr) {
        // Main-thread Jolt mirror at the death boundary: one Jolt ragdoll per
        // death (bounded by the agent population). The pure pose below stays
        // the authority; this world has no removal API, so the mirror is
        // presentation-only and opt-in.
        JCRagdollDesc desc;
        const JcRagdollInstance &stored = ragdolls_.at(spawn_index);
        desc.root_position = stored.parts[0].position;
        desc.root_rotation = stored.parts[0].rotation;
        desc.logical_index = logical_index;
        desc.collision_group_id = logical_index + 1u; // 0 is a valid Jolt group
        auto added = physics_->add_ragdoll(desc);
        if (added.has_value()) {
            ragdoll_physics_handles_[spawn_index] = added.value();
        }
    }
}

void JCGameSession::step_ragdoll_runtime() {
    if (ragdolls_.empty()) {
        return;
    }
    const TerrainHeightfield *terrain = collision_world_.terrain();
    const TerrainSourceSlot slot = collision_world_.terrain_slot();
    for (auto &[index, ragdoll] : ragdolls_) {
        (void)index;
        jc_ragdoll_death_step(ragdoll, terrain, slot);
    }
}

std::uint64_t JCGameSession::ragdoll_runtime_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u64(hash, ragdolls_.size());
    for (const auto &[index, ragdoll] : ragdolls_) {
        hash = fnv_feed_u64(hash, index);
        hash = fnv_feed_u64(hash, ragdoll.logical_index);
        hash = fnv_feed_u8(hash, ragdoll.active ? 1u : 0u);
        hash = fnv_feed_u64(hash, jc_ragdoll_pose_hash(ragdoll));
    }
    return hash;
}

const JcRagdollInstance *JCGameSession::ragdoll_for(SpawnIndex spawn_index) const noexcept {
    const auto found = ragdolls_.find(spawn_index);
    return found != ragdolls_.end() ? &found->second : nullptr;
}

JCResult<std::size_t> JCGameSession::restore_ragdoll_warm_state(const JCRagdollWarmState &state) {
    const SpawnIndex spawn_index = static_cast<SpawnIndex>(state.logical_index);
    auto found = ragdolls_.find(spawn_index);
    if (found == ragdolls_.end()) {
        JcRagdollInstance instance;
        instance.logical_index = state.logical_index;
        instance.spawn_index = spawn_index;
        found = ragdolls_.emplace(spawn_index, instance).first;
    }
    if (!jc_ragdoll_death_restore(found->second, state)) {
        return JCResult<std::size_t>::err(
            session_error(JCErrorCode::invalid_argument, "ragdoll warm state rejected"));
    }
    return JCResult<std::size_t>::ok(kJCRagdollPartCount);
}

std::uint32_t JCGameSession::detonate_remote_explosives() {
    std::vector<JcProjectileEvent> events;
    const std::uint32_t detonated = jc_projectile_remote_trigger(projectiles_, events);
    apply_projectile_events(events, tick_);
    return detonated;
}

bool JCGameSession::process_grenade_token(std::string_view token) noexcept {
    return jc_projectile_grenade_token(projectiles_, token);
}

void JCGameSession::apply_fall_damage(std::uint64_t post_tick) {
    // The capsule zeroes velocity.y on the landing tick, so the impact speed
    // is the largest downward speed seen while airborne since the last
    // landing. A spawn starts grounded: no damage before a real fall.
    if (!player_.has_value()) {
        return;
    }
    const JCPlayerState &state = player_->state();
    const float downward = std::max(0.0f, -state.velocity[1]);
    if (!state.grounded) {
        was_airborne_ = true;
        fall_down_speed_ = std::max(fall_down_speed_, downward);
        return;
    }
    if (!was_airborne_) {
        fall_down_speed_ = 0.0f;
        return;
    }
    const float impact_speed = fall_down_speed_;
    was_airborne_ = false;
    fall_down_speed_ = 0.0f;
    const float damage = jc_fall_damage(impact_speed);
    if (damage > 0.0f) {
        (void)apply_player_damage(damage, JcDamageSource::fall, post_tick);
    }
}

void JCGameSession::apply_shot_damage(const JcShotResult &shot, const JcWeaponRecord &weapon,
                                      std::uint64_t post_tick) {
    // Direct pellet damage first, in pellet order (stable), then the decoded
    // splash radius around the impact for every other enabled actor. A
    // directly hit actor is not hit again by the same shot's splash.
    std::vector<SpawnIndex> direct;
    for (int pellet = 0; pellet < shot.pellets; ++pellet) {
        const JcShotPellet &out = shot.pellet_hits[static_cast<std::size_t>(pellet)];
        if (!out.hit.hit) {
            continue;
        }
        if (out.hit.kind == JcCombatHitKind::agent || out.hit.kind == JcCombatHitKind::vehicle ||
            out.hit.kind == JcCombatHitKind::object) {
            direct.push_back(out.hit.id);
            (void)apply_actor_damage(out.hit.id, out.damage, JcDamageSource::weapon, post_tick);
        }
    }
    if (!(weapon.area_radius > 0.0f) || !shot.nearest.hit) {
        return;
    }
    const std::array<float, 3> impact{shot.impact[0], shot.impact[1], shot.impact[2]};
    for (const auto &[index, record] : registry_.records()) {
        if (!record.enabled || record.status != ActorStatus::live ||
            jc_damageable_destroyed(record.damage)) {
            continue;
        }
        bool skip = false;
        for (const SpawnIndex hit : direct) {
            if (hit == index) {
                skip = true;
                break;
            }
        }
        if (skip) {
            continue;
        }
        const std::array<float, 3> position{record.transform.values[9], record.transform.values[10],
                                            record.transform.values[11]};
        const float dx = position[0] - impact[0];
        const float dy = position[1] - impact[1];
        const float dz = position[2] - impact[2];
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float damage =
            jc_explosion_damage(weapon.damage_player, weapon.area_radius, distance);
        if (damage > 0.0f) {
            (void)apply_actor_damage(index, damage, JcDamageSource::explosion, post_tick);
        }
    }
}

void JCGameSession::run_combat_tick(const JCInputFrame &frame, std::uint64_t post_tick) {
    // W7.4: while the player mans a mounted gun the on-foot weapon state is
    // frozen. update_mounted_gun already consumed the attack bit for the M60;
    // letting the equipped weapon fire too would double-resolve one trigger
    // pull. The combat state resumes unchanged after the seat is left.
    if (vehicle_mount_.mounted && vehicle_mount_.seat_data.kind == JcVehicleSeatKind::Gunner) {
        // Keep the on-foot edge tracker current so a trigger held across the
        // seat does not read as a fresh rising edge on dismount.
        combat_.last_actions = frame.actions;
        return;
    }
    // Phase 3 (W6.2): the combat state machine consumes the same filtered
    // frame as the player controller, then a fired trigger resolves against
    // the trace scene and the hits land on the W6.3 damageable core.
    const std::uint32_t previous_actions = combat_.last_actions;
    const JcCombatTick tick = jc_combat_step(combat_, frame);
    // W6.5 detonator input (native policy): the Use action's rising edge on
    // foot fires every armed remote charge. In flight the same bit deploys the
    // parachute (the flight controller owns it), so the detonator is gated.
    const bool use_edge =
        (frame.actions & kJCInputActionUse) != 0 && (previous_actions & kJCInputActionUse) == 0;
    if (use_edge && !flight_.has_value()) {
        std::vector<JcProjectileEvent> detonations;
        (void)jc_projectile_remote_trigger(projectiles_, detonations);
        apply_projectile_events(detonations, post_tick);
    }
    const JcWeaponRecord *weapon = jc_combat_weapon(combat_);
    if (tick.fired) {
        const JCCombatScene scene = build_combat_trace_scene();
        if (weapon != nullptr && jc_weapon_delivery(*weapon) == JcWeaponDelivery::projectile) {
            // W6.5: a projectile-delivery row becomes a persistent projectile
            // entity instead of the immediate W6.2 trace (one pull, one
            // entity). The manager resolves the impact on a later tick.
            const JcCombatVec3 eye = jc_combat_eye(player_->state());
            (void)jc_projectile_spawn_from_weapon(
                projectiles_, *weapon, eye, jc_combat_forward(combat_), JcProjectileOwner::player,
                0, static_cast<std::uint32_t>(std::min<std::uint64_t>(post_tick, 0xFFFFFFFFull)));
            jc_combat_discard_shot(combat_);
        } else {
            const JcShotResult shot = jc_combat_fire(combat_, scene, player_->state());
            if (weapon != nullptr && shot.fired) {
                apply_shot_damage(shot, *weapon, post_tick);
            }
        }
    }
    if (tick.placed_explosive && weapon != nullptr) {
        // W6.5 explosive placement: timed charges are thrown, triggered ones
        // fly along the aim, remote charges are planted just ahead of the
        // player. The placement kind is the native row classification.
        const JcProjectileSpec spec = jc_projectile_spec_from_weapon(*weapon);
        const JcCombatVec3 eye = jc_combat_eye(player_->state());
        const JcCombatVec3 forward = jc_combat_forward(combat_);
        const std::uint32_t tick32 =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(post_tick, 0xFFFFFFFFull));
        if (spec.placement == JcExplosivePlacement::remote) {
            const JcCombatVec3 position{eye[0] + forward[0] * 0.5f, eye[1] + forward[1] * 0.5f,
                                        eye[2] + forward[2] * 0.5f};
            (void)jc_projectile_place_explosive(projectiles_, spec, position, {}, tick32);
        } else {
            (void)jc_projectile_spawn(projectiles_, spec, eye, forward, tick32);
        }
    }
    if (tick.melee) {
        const JCCombatScene scene = build_combat_trace_scene();
        const JcCombatHit hit = jc_combat_melee(combat_, scene, player_->state());
        if (hit.hit &&
            (hit.kind == JcCombatHitKind::agent || hit.kind == JcCombatHitKind::vehicle ||
             hit.kind == JcCombatHitKind::object)) {
            (void)apply_actor_damage(hit.id, jc_combat_melee_damage(), JcDamageSource::weapon,
                                     post_tick);
        }
    }
}

void JCGameSession::apply_recorded_teleports() {
    // Phase 8 (W4.3): apply the teleport requests the command realizer
    // recorded since the last call. Resolved entries apply through
    // apply_teleport in recorded order (last wins); unresolved entries (no
    // registered point for the subject) stay recorded, never dropped. The
    // application cannot fail: register_teleport_point validated every
    // coordinate's finiteness, and apply_teleport's only rejection is a
    // non-finite component. The player already stepped this tick (phase 3
    // ran first); the teleport supersedes that step's motion — deterministic
    // and documented (the next tick steps from the teleported state).
    if (!command_realizer_.has_value()) {
        return;
    }
    const std::vector<JCWorldCommandTeleportEntry> &entries = command_realizer_->report().teleport;
    for (std::size_t i = last_teleport_entries_; i < entries.size(); ++i) {
        if (!entries[i].point.has_value()) {
            continue;
        }
        const JCWorldCommandTeleportPoint &point = *entries[i].point;
        if (point.target == JCWorldCommandTeleportTarget::vehicle) {
            // W5.6 vehicle teleport: move the registry actor the injected point
            // names. The registry is the identity authority; an unknown slot is
            // a no-op (the request stays recorded in the realizer report).
            (void)registry_.set_actor_position(point.spawn_index, point.x, point.y, point.z);
            continue;
        }
        (void)apply_teleport(point);
        // W5.3 native airborne-teleport policy: a destination clearly
        // above the attached terrain starts a freefall/parachute flight
        // (the A1M1 start teleport is 929 m over the beach). The
        // clearance threshold is native, not decoded; without terrain no
        // flight is started (the height cannot be judged).
        if (!flight_active() && collision_world_.terrain() != nullptr) {
            const auto ground = jc_terrain_sample_bilinear(
                *collision_world_.terrain(), point.x, point.z, collision_world_.terrain_slot());
            if (ground.has_value() && point.y - ground.value() > kJcTeleportFlightClearanceMeters) {
                const std::array<float, 3> feet{point.x, point.y, point.z};
                (void)begin_flight(feet, true);
            }
        }
    }
    last_teleport_entries_ = entries.size();
}

void JCGameSession::apply_recorded_enable_actors() {
    // Phase 8 (W5.6): apply the consumer's enable_actor requests since the last
    // call to the registry. The request's source object names the producing
    // MissionObject: a spawn point's root index is its registry spawn index, so
    // spawn destroy/killed resolves directly. Actor visibility requests name a
    // different object, so the subject (actor/template name) is the fallback
    // match against the record's prototype reference. An unresolved request
    // advances the cursor (never retried) and is counted: nothing is dropped
    // from the consumer's list.
    if (!consumer_.has_value()) {
        return;
    }
    const std::vector<JCEnableActorEffect> &effects = consumer_->enable_actor();
    for (std::size_t i = last_enable_actor_effects_; i < effects.size(); ++i) {
        const JCEnableActorEffect &effect = effects[i];
        std::optional<SpawnIndex> target;
        if (registry_.lookup(effect.source_object).has_value()) {
            target = effect.source_object;
        } else if (!effect.subject.empty()) {
            for (const auto &[index, record] : registry_.records()) {
                if (record.prototype_reference == effect.subject) {
                    target = index;
                    break;
                }
            }
        }
        if (!target.has_value()) {
            ++enable_actor_unresolved_;
            continue;
        }
        auto applied = registry_.set_enabled(*target, effect.enabled);
        if (!applied.has_value()) {
            ++enable_actor_unresolved_; // unreachable: the slot was just found
            continue;
        }
        ++enable_actor_applied_;
    }
    last_enable_actor_effects_ = effects.size();
}

void JCGameSession::advance_sequences() {
    // Phase 2 (W5.4): one fixed tick of every started .seq timeline player.
    // The mission row's `started` flag is the only input from the VM; players
    // never write back. Row order is the mission's sequencer order, so the
    // per-tick order is deterministic.
    if (!mission_.has_value()) {
        return;
    }
    const std::vector<MissionSequencerState> &rows = mission_->sequencers();
    if (sequence_players_.size() != rows.size()) {
        sequence_players_.resize(rows.size());
    }
    const MissionDefinition &definition = mission_->definition();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!rows[i].started || sequence_players_[i].has_value()) {
            continue;
        }
        if (rows[i].object_index >= definition.objects.size()) {
            continue;
        }
        const MissionObject &object = definition.objects[rows[i].object_index];
        if (!object.sequencer.has_value() || !object.sequencer->sequence_file.has_value()) {
            continue;
        }
        const auto found = sequences_.find(*object.sequencer->sequence_file);
        if (found == sequences_.end()) {
            continue; // no registered timeline: the sequence stays inert
        }
        sequence_players_[i].emplace(found->second);
    }
    for (std::optional<SequencerPlayer> &player : sequence_players_) {
        if (player.has_value()) {
            player->advance(1);
        }
    }
    // W5.5 end hook: a player that reached the timeline end this tick reports
    // the end to the VM for its row. finish_sequence fires the decoded end
    // event list, drains the queue and returns the emitted commands; the
    // consumer realizes them now. The `.seq` player is presentation state and
    // never writes mission state directly.
    for (std::size_t i = 0; i < sequence_players_.size() && i < rows.size(); ++i) {
        const std::optional<SequencerPlayer> &player = sequence_players_[i];
        if (!player.has_value() || !player->frame().stopped || rows[i].finished) {
            continue;
        }
        drain_commands(mission_->finish_sequence(i));
    }
}

void JCGameSession::observe_mission_flow() {
    if (mission_.has_value() && mission_flow_.has_value()) {
        mission_flow_->observe(*mission_);
    }
}

void JCGameSession::drain_commands(const std::vector<WorldCommand> &commands) {
    // No consumer exists before start_mission; the drain is a no-op then
    // (no mission means no commands — defensive total path).
    if (consumer_.has_value()) {
        consumer_->consume_all(commands);
    }
}

bool JCGameSession::bridge_checkpoint_effects(std::uint64_t post_tick) {
    // Bridges the consumer's capture_checkpoint effects recorded since the
    // last call into the checkpoint service. The VM does not distinguish
    // immediate/delayed yet (mission_tokens.hpp: the capture_checkpoint
    // producer is deferred), so every bridged request is immediate at the
    // post-step tick — labelled native policy. Ids are session-assigned
    // (1-based, monotonic); a wrap collision is impossible within one run's
    // bounded effect count and would surface as a submit error anyway.
    if (!consumer_.has_value()) {
        return true;
    }
    const std::vector<JCCheckpointEffect> &effects = consumer_->checkpoints();
    for (std::size_t i = last_checkpoint_effects_; i < effects.size(); ++i) {
        JCCheckpointRequest request;
        request.checkpoint_id = static_cast<std::uint32_t>(next_checkpoint_id_++);
        request.tick = post_tick;
        request.kind = JCCheckpointRequestKind::immediate;
        auto submitted = checkpoint_service_.submit(request);
        if (!submitted.has_value()) {
            return false; // impossible with fresh ids; the caller reports it
        }
    }
    last_checkpoint_effects_ = effects.size();
    return true;
}

JCStateRecordSet JCGameSession::checkpoint_capture_for_service() const {
    JCStateRecordSet records = checkpoint_capture_;
    const bool servicing = checkpoint_service_.pending_count() > 0;
    if (mission_.has_value() && mission_flow_.has_value() && servicing) {
        const std::vector<std::uint8_t> blob = mission_flow_->checkpoint_blob(*mission_);
        if (!blob.empty()) {
            // The live mission flow replaces any caller-provided record of the
            // same kind: at most one per set (stable_id 0).
            records.erase(std::remove_if(records.begin(), records.end(),
                                         [](const JCStateRecord &record) {
                return record.kind == JCRecordKind::mission_flow;
            }),
                          records.end());
            JCStateRecord record;
            record.kind = JCRecordKind::mission_flow;
            record.stable_id = 0;
            JCMissionFlowRecord payload;
            std::copy(blob.begin(), blob.end(), payload.bytes.begin());
            record.payload = std::move(payload);
            records.push_back(std::move(record));
        }
        // An empty blob is the documented capacity bound: nothing invented.
    }
    // W6.6: ragdoll warm states ride the checkpoint capture too (the save and
    // checkpoint paths share one record layout). Built only when a request is
    // actually being serviced -- the same bounded-work rule as the flow blob.
    if (servicing) {
        append_ragdoll_capture_records(records);
        append_vehicle_physics_capture_records(records);
        append_floating_body_capture_records(records);
    }
    return records;
}

JCResult<JCGameSnapshot> JCGameSession::step(const JCInputFrame &frame) {
    // The twelve phases of the plan's step order (player_controller.hpp
    // header comment; the map in this library's header documents every
    // phase and its owner). No wall clock, no map iteration, no allocation
    // beyond the composed seams' own bounded paths.
    if (flow_ != JCGameFlowState::Playing) {
        return JCResult<JCGameSnapshot>::err(
            session_error(JCErrorCode::invalid_argument,
                          std::string("step requires the playing flow state (current: ") +
                              jc_game_flow_state_name(flow_) + ")"));
    }
    // Pre-validation BEFORE any phase mutates: a non-finite player state
    // rejects the whole step (the tick does not advance, nothing changes).
    // This also makes the phase-3 capsule rejection unreachable (the
    // capsule controller rejects exactly non-finite state), keeping the
    // step atomic: phase-2 mission mutations cannot survive a rejected
    // step.
    if (player_.has_value() && !player_state_finite(player_->state())) {
        return JCResult<JCGameSnapshot>::err(session_error(
            JCErrorCode::invalid_argument, "player state has a non-finite component"));
    }

    const std::uint64_t post_tick = tick_ + 1;

    // W13.2 instrumentation: one WORK tick per executed phase, plus the
    // presentation-only wall time since the previous mark. The clock is read
    // ONLY while instrumentation is enabled, and its value goes to
    // JCDiagnosticsPresentation, which is never hashed: the simulation
    // canonical hash is identical with instrumentation on or off. With it
    // off nothing is recorded.
    auto phase_clock = std::chrono::steady_clock::time_point{};
    if (instrumentation_enabled_) {
        phase_clock = std::chrono::steady_clock::now();
    }
    const auto mark_phase = [this, &phase_clock](JCDiagnosticPhase phase) {
        if (!instrumentation_enabled_) {
            return;
        }
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        const double milliseconds =
            std::chrono::duration<double, std::milli>(now - phase_clock).count();
        diagnostics_.set_phase_wall_ms(phase, milliseconds);
        (void)diagnostics_.add_phase_ticks(phase, 1);
        phase_clock = now;
    };

    // Phase 1: consume one quantized JCInputFrame, filtered through the
    // W0.6 allowed-inputs table (menu/FMV/pause/modal states consume every
    // action and axis; Playing passes them through).
    //
    // Phase 1a (W0.4 pause policy, game_session.hpp): the pause action bit
    // is a session control bit consumed BEFORE the filter — a paused
    // simulation must still consume it, or it could never unpause. A rising
    // edge (held this frame, not held on the previous raw frame) toggles
    // kJCGameSubstatePaused while the flow state is Playing; in menu states
    // the bit is irrelevant and ignored. The edge tracker is the raw frame,
    // so the bit survives filtering either way.
    if (flow_ == JCGameFlowState::Playing) {
        const bool pause_held = (frame.actions & kJCInputActionPause) != 0;
        const bool pause_was_held = (last_frame_actions_ & kJCInputActionPause) != 0;
        if (pause_held && !pause_was_held) {
            substates_ = static_cast<std::uint8_t>(substates_ ^ kJCGameSubstatePaused);
        }
    }
    last_frame_actions_ = frame.actions;

    const JCInputFrame consumed = jc_game_filter_frame(flow_, substates_, frame);

    // Phase 1b (W7.2/W7.4): the enter/exit (F) rising edge toggles the vehicle
    // seat before the phase-3 player tick, so the entering tick already
    // suspends the capsule controller and the exiting tick already resumes it.
    // In a gunner seat the same frame drives the mounted gun (look aim + fire).
    update_vehicle_mount(consumed, post_tick);
    mark_phase(JCDiagnosticPhase::input);

    // Phase 2: mission VM boundary. Order (labelled native): (a) the VM
    // advances one tick and fires due timers; (b) every enabled trigger with
    // a decoded transform is volume-sampled at the player position (once per
    // tick); (c) when an audio director is attached, the director clock
    // advances to the post-step tick and the mission-input completion tokens
    // (dialogue/music voices that finished) are fed back through
    // MissionRuntime::process. Every emitted command list drains through the
    // consumer; the spawn sink and command realizer realize as sinks fire.
    if (mission_.has_value()) {
        drain_commands(mission_->advance(1));
        if (player_.has_value()) {
            const JCPlayerState &player = player_->state();
            const MissionVec3 position{player.position[0], player.position[1], player.position[2]};
            drain_commands(mission_->sample_triggers(position));
        }
        if (audio_ != nullptr && command_realizer_.has_value()) {
            auto events = audio_->advance_to_tick(post_tick);
            if (!events.has_value()) {
                // Unreachable: post_tick is strictly increasing and starts
                // above the director's tick (the director is only advanced
                // here). Forwarded for totality.
                return JCResult<JCGameSnapshot>::err(events.error());
            }
            for (const MissionToken &token :
                 command_realizer_->audio_mission_input_tokens(events.value())) {
                drain_commands(mission_->process(token));
            }
        }
        // W5.4: advance the .seq timeline players one fixed tick. The mission
        // VM above owns the start; the players own the timeline and feed only
        // presentation state (never the VM) except the W5.5 end hook, which
        // reports a finished timeline back to the VM.
        advance_sequences();
        // W5.5: refresh the flow state machine (outcome, movie lifecycle) from
        // the VM after every phase-2 mutation.
        observe_mission_flow();
    }

    // World streaming update (labelled native placement: phase 2 world
    // update, not one of the twelve original phases). The view is the
    // player cell on the 64 m grid plus the mission focus cells (W1.5: the
    // started mission's objective/spawn positions — mission_focus_cells
    // above, labelled native focus policy). Without a mission the view stays
    // player-only: the pre-W1.5 behavior is byte-identical.
    if (streamer_ != nullptr && player_.has_value()) {
        const JCPlayerState &player = player_->state();
        JcChunkStreamerView view;
        view.has_player = true;
        view.player.x = game_cell_coordinate(player.position[0]);
        view.player.z = game_cell_coordinate(player.position[2]);
        if (mission_.has_value()) {
            view.focus = mission_focus_cells(mission_->definition());
        }
        streamer_->advance(view);
    }
    mark_phase(JCDiagnosticPhase::mission);

    // Phase 3: player and agent controllers — the player runs the fixed
    // capsule tick with the filtered frame, OR — while a freefall/parachute
    // flight is in progress (W4.4) — the native flight controller
    // (parachute.hpp) steps the same fixed tick over the session's collision
    // world and writes the player state back. A flight that reached Grounded
    // is cleared HERE and the on-foot controller resumes on the NEXT tick.
    // Agent controllers: NO-OP seam (owner: W6/W5).
    if (player_.has_value()) {
        if (vehicle_mount_.mounted) {
            // W7.2/W7.3: the seat suspends the capsule controller. The drive
            // loop steps the native engine model and feeds the Jolt vehicle;
            // the mount pin runs after the physics step below.
            step_vehicle_drive(consumed);
        } else if (flight_.has_value() && flight_->phase != JcFlightPhase::Grounded) {
            const JcFlightWorld world = build_flight_world();
            JCPlayerState state = player_->state();
            auto stepped = jc_flight_step(state, *flight_, consumed, world, flight_config_,
                                          static_cast<float>(kJCGameFixedDt));
            if (!stepped.has_value()) {
                // Unreachable after the pre-validation above for the player
                // state; forwarded for totality (a non-finite water/target or
                // config would reject here too) — nothing advances on a
                // rejected step.
                return JCResult<JCGameSnapshot>::err(stepped.error());
            }
            player_->set_state(state);
        } else {
            flight_.reset();
            auto stepped = player_->step(consumed);
            if (!stepped.has_value()) {
                // Unreachable after the pre-validation above (the capsule
                // controller rejects exactly non-finite state); forwarded for
                // totality — nothing advances on a rejected step.
                return JCResult<JCGameSnapshot>::err(stepped.error());
            }
            // W4.5 water locomotion: evaluate + apply on top of the stepped
            // on-foot state (never while a flight is in progress — the flight
            // branch above skips water). The reading needs an effective water
            // plane (override or terrain plan); without one the runtime is
            // handed back. A None tick resets the runtime (the plain on-foot
            // controller resumes the next tick). Errors are forwarded for
            // totality (unreachable after the step() pre-validation).
            JcWaterReading reading;
            if (build_water_reading(reading)) {
                JcWaterRuntimeState scratch = water_.value_or(JcWaterRuntimeState{});
                JCPlayerState watered = player_->state();
                auto applied = jc_water_step(watered, scratch, reading, water_config_,
                                             static_cast<float>(kJCGameFixedDt));
                if (!applied.has_value()) {
                    return JCResult<JCGameSnapshot>::err(applied.error());
                }
                player_->set_state(watered);
                if (scratch.state == JcWaterState::None) {
                    water_.reset();
                } else {
                    water_ = scratch;
                }
            } else {
                water_.reset();
            }
        }
    }

    // Phase 3c (W7.5): the vehicle route autopilot steps independently of the
    // player's seat: while a route is active the follower produces the drive
    // input for its vehicle (the gunner seat keeps the player on the gun). The
    // Jolt readback after the physics step closes the loop.
    step_vehicle_route();

    // Phase 3d (W8.1): the floating-body step runs after the drive/route inputs
    // are known and before the Jolt step; the pure integrator is the authority
    // (the sea chassis is synchronized from it in phase 7).
    step_floating_bodies(consumed);

    // Phase 3b (W6): fall damage from the completed capsule motion, then the
    // player combat tick over the same filtered frame and post-step state.
    // A dead player stops firing (death presentation/ragdoll is W6.6).
    if (player_.has_value()) {
        // W6.3: the mission VM's rico_vulnerable flag is the player's
        // invulnerability source (default vulnerable) and part of the
        // damageable state hash.
        player_damageable_.invulnerable =
            command_realizer_.has_value() && !command_realizer_->flags().rico_vulnerable;
        apply_fall_damage(post_tick);
        if (!player_dead_) {
            run_combat_tick(consumed, post_tick);
        }
    }
    mark_phase(JCDiagnosticPhase::player);

    // Phase 4 (W6.4): agent AI decisions. The agent runtime registers newly
    // realized agent spawns (ascending spawn index, capped by the native
    // 31-agent population budget), then each managed agent steps once in
    // ascending spawn-index order: squad alert, perception sample (FOV +
    // LOS through the combat trace world), the native brain, the optional
    // behaviour graph and the movement/aim/fire decision. New spawns realized
    // this tick step from the next tick (their profiles are seeded in phase
    // 8). Phases 5-6: vehicle controllers (owner W7), projectile and effect
    // simulation (owner W6): NO-OP seams.
    sync_agent_runtime();
    step_agent_runtime(post_tick);
    // W6.5: persistent projectiles and explosive placements step after the
    // agents (they can be spawned by the phase-3 combat tick or by a death
    // this tick); their impacts/explosions land on the damageable core.
    step_projectile_runtime(post_tick);
    // W6.6: death ragdolls advance their pure pose state one fixed tick.
    step_ragdoll_runtime();
    // W8.3: extract the water contact presentation events from this tick's
    // water/projectile/floating read-outs (no nodes, no audio; the Godot
    // driver consumes the snapshot block).
    step_water_fx(post_tick);
    mark_phase(JCDiagnosticPhase::agents);
    // Phases 5-6 are no-op seams at this stage; they still consume their
    // phase tick so the per-phase census stays one tick per executed phase.
    mark_phase(JCDiagnosticPhase::vehicles);
    mark_phase(JCDiagnosticPhase::projectiles);

    // Phase 7: physics step in stable ordinal order — one fixed Jolt tick
    // when a world is attached; otherwise a labelled no-op seam (owner:
    // W0.2 attach / W7). The player capsule is not yet a Jolt body
    // (MoveKinematic integration deferred); the attached world steps
    // independently. The cache-full return is unreachable under the stage-1
    // caps (jc_physics_world.hpp) and ignored by design.
    bool physics_stepped = false;
    if (physics_ != nullptr) {
        physics_->step();
        physics_stepped = true;
        // W7.3: the chassis pose/velocity/engine readback is the mount source
        // for the next solve; the occupant pin happens after it.
        sync_vehicle_drive();
        // W8.1: create the sea chassis on first need and synchronize it from
        // the pure floating-body authority (after the Jolt step).
        sync_floating_bodies();
    }
    if (vehicle_mount_.mounted) {
        apply_vehicle_mount_player_state();
    }
    mark_phase(JCDiagnosticPhase::physics);

    // Phase 8: apply outcomes (bounded) — bridge the consumer's
    // checkpoint-request effects into the checkpoint service, apply the
    // enable_actor requests to the registry (W5.6: actor show/hide and spawn
    // destroy/killed disable), then apply the teleport requests the command
    // realizer recorded since the last call (W4.3: resolved positions move the
    // player with spawn semantics, or a vehicle registry actor for a vehicle
    // target; the position producer is the W5 mission VM).
    // Deaths/health/tokens: NO-OP seam (owner W6).
    if (!bridge_checkpoint_effects(post_tick)) {
        return JCResult<JCGameSnapshot>::err(
            session_error(JCErrorCode::invalid_argument, "checkpoint request submission failed"));
    }
    apply_recorded_enable_actors();
    apply_recorded_teleports();
    // W6.3: seed the damageable profile of newly realized agent spawns from
    // the decoded prototype (max health 0x721305f0, death tokens 0xa0cc3516).
    apply_spawn_damage_profiles();
    mark_phase(JCDiagnosticPhase::apply);

    // Phase 9 (W3.3): animation cursors and presentation state — the
    // player's JcAnimCursor advances one fixed tick against the POST-step
    // player state (grounded flag + velocity are this tick's outcome) and
    // the filtered frame's action bits (the same filtered frame phase 3
    // consumed; the input vocabulary never reaches the render side). The
    // seek policy/clip mapping is the Godot driver's job (game_root.gd,
    // labelled native — decoding-reference 3.4 deferred). Agent/vehicle
    // cursors: NO-OP seam (owner: W6/W7 — no agent animation states are
    // simulated yet). Presentation state itself (the phase-12 snapshot
    // below) is read-only.
    if (player_.has_value()) {
        JcAnimInput anim_input;
        anim_input.actions = consumed.actions;
        // W4.4: the canopy-deployed flag drives the Parachute anim state (the
        // cursor's priority rule: extra.parachute && !grounded -> Parachute).
        anim_input.parachute = flight_.has_value() && flight_->canopy_deployed;
        // W4.5: the water cursor input (rule 4: in_water -> Swim). The water
        // runtime engages only when phase 3 ran the on-foot path (a flight
        // skips water), and a Grounded flight is cleared in phase 3, so the
        // flight gate keeps a flight in progress out of the Swim state.
        anim_input.in_water = water_.has_value() && !flight_.has_value();
        // W7.2: the vehicle mount producer (rule 2: in_vehicle -> Exit while
        // the enter/exit action is held, else Drive).
        anim_input.in_vehicle = vehicle_mount_.mounted;
        // W6.3: the damageable core owns death; the cursor's Dead rule is
        // absorbing, so a dead player stays Dead.
        anim_input.dead = !player_damageable_.health.alive;
        anim_cursor_ = jc_anim_cursor_advance(anim_cursor_, player_->state(), anim_input,
                                              static_cast<float>(kJCGameFixedDt));
    }
    mark_phase(JCDiagnosticPhase::animation);

    // Phase 10: checkpoint request service — service every pending request
    // whose servicing tick is due at the post-step tick, capturing the
    // session record set once. The capture set is validated at set time, so
    // servicing cannot fail on validation; the error path is forwarded for
    // totality.
    auto served = checkpoint_service_.service_due(post_tick, checkpoint_capture_for_service());
    if (!served.has_value()) {
        return JCResult<JCGameSnapshot>::err(served.error());
    }
    if (instrumentation_enabled_) {
        for (const JCServicedCheckpoint &entry : served.value()) {
            diagnostics_.add(JCDiagnosticCounter::checkpoint_bytes, entry.blob.size());
        }
    }
    mark_phase(JCDiagnosticPhase::checkpoint);

    // Phase 11: diagnostics + canonical hash. The tick advances by exactly
    // one per successful step (plan section 6.1 fixed clock). W0.7/W13.2:
    // the per-phase counters are WORK counters fed here (mission ticks,
    // physics steps/bodies, checkpoint bytes, spawned meshes/instances,
    // played voices, audio reclamations) — tick counts, never wall-clock
    // measurements. W13.2 gates every feed on instrumentation_enabled_:
    // instrumentation is passive, so the canonical hash below is identical
    // with it on or off. The diagnostics registry's own hash is NOT part of
    // compute_state_hash() (see the comment there).
    tick_ = post_tick;
    const auto note = [this](JCDiagnosticCounter counter, std::uint64_t delta) {
        if (instrumentation_enabled_) {
            (void)diagnostics_.add(counter, delta);
        }
    };
    if (mission_.has_value()) {
        note(JCDiagnosticCounter::mission_ticks, 1);
        if (instrumentation_enabled_) {
            diagnostics_.set_mission_state_hash(mission_->state_hash());
        }
    }
    if (physics_stepped) {
        note(JCDiagnosticCounter::physics_steps, 1);
        // W13.2 physics readback: bodies created (delta) plus the active-body
        // gauge. W14.6: the world produces its own deterministic island count
        // (last step's contact pairs plus ragdoll joint edges); the "islands
        // solved" work counter accumulates that per-step count. Every feed is
        // gated on instrumentation_enabled_ (passive).
        const JCPhysicsWorldStats physics_stats = physics_->stats();
        note(JCDiagnosticCounter::physics_islands, physics_stats.islands);
        // A re-attached world may hold fewer bodies: the delta never wraps.
        note(JCDiagnosticCounter::physics_bodies, physics_stats.bodies >= last_physics_bodies_
                                                      ? physics_stats.bodies - last_physics_bodies_
                                                      : 0);
        last_physics_bodies_ = physics_stats.bodies;
        if (instrumentation_enabled_) {
            diagnostics_.set_physics_active_bodies(physics_stats.active_bodies);
        }
    }
    if (spawn_sink_.has_value()) {
        const std::vector<JCSpawnSinkEntry> &entries = spawn_sink_->report().entries;
        for (std::size_t i = last_spawn_entries_; i < entries.size(); ++i) {
            if (entries[i].status == JCSpawnSinkStatus::spawned) {
                note(JCDiagnosticCounter::meshes, 1);
                note(JCDiagnosticCounter::mesh_instances, 1);
            }
        }
        last_spawn_entries_ = entries.size();
    }
    if (command_realizer_.has_value()) {
        const std::vector<JCWorldCommandAudioEntry> &entries = command_realizer_->report().audio;
        for (std::size_t i = last_audio_entries_; i < entries.size(); ++i) {
            if (entries[i].status == JCWorldCommandAudioStatus::played) {
                note(JCDiagnosticCounter::audio_voices, 1);
            }
        }
        last_audio_entries_ = entries.size();
    }
    if (audio_ != nullptr) {
        // W13.2 audio readback: a reclaimed voice is the deterministic
        // stand-in for an underrun (the pool was full and the oldest voice
        // was dropped). Voices allocated are counted from the play entries
        // above; this is the loss side.
        const std::uint64_t reclaimed = audio_->reclaimed_count();
        // A swapped director may report fewer reclamations: never wrap.
        note(JCDiagnosticCounter::audio_underruns,
             reclaimed >= last_audio_reclaimed_ ? reclaimed - last_audio_reclaimed_ : 0);
        last_audio_reclaimed_ = reclaimed;
    }
    state_hash_ = compute_state_hash();
    mark_phase(JCDiagnosticPhase::diagnostics);

    // Phase 12: visual interpolation state — the read-only snapshot below
    // (rendering interpolates only; never mutates simulation).
    mark_phase(JCDiagnosticPhase::snapshot);
    return JCResult<JCGameSnapshot>::ok(build_snapshot());
}

JCResult<std::uint64_t> JCGameSession::note_instrumentation(JCDiagnosticCounter counter,
                                                            std::uint64_t delta) {
    // W13.2 narrow counter accessor: passive by construction (the registry is
    // not part of the simulation hash), a no-op while instrumentation is off.
    // The enumerator is validated either way, so a bad counter is always an
    // error, never a silent no-op.
    if (jc_diagnostic_counter_name(counter) == nullptr) {
        return JCResult<std::uint64_t>::err(
            session_error(JCErrorCode::invalid_argument, "unknown diagnostic counter enumerator"));
    }
    if (!instrumentation_enabled_) {
        return JCResult<std::uint64_t>::ok(0);
    }
    return diagnostics_.add(counter, delta);
}

JCFloatingBodySnapshot JCGameSession::build_floating_body_snapshot() const {
    JCFloatingBodySnapshot snapshot;
    // Registry order is ascending spawn index (std::map): canonical.
    for (const auto &[index, actor] : registry_.records()) {
        if (actor.kind != ActorKind::vehicle) {
            continue;
        }
        const JCFloatingBodyRuntimeState &state = actor.floating_body;
        if (!state.active && state.ticks == 0) {
            continue;
        }
        JCFloatingBodySnapshotRow row;
        row.vehicle = index;
        row.active = state.active;
        row.world_handle = state.world_handle;
        row.position = state.position;
        row.rotation = state.rotation;
        row.linear_velocity = state.linear_velocity;
        row.angular_velocity = state.angular_velocity;
        row.damp_val = state.damp_val;
        row.sum_volume = state.sum_volume;
        row.ticks = state.ticks;
        row.state_hash = floating_body_row_hash(state);
        snapshot.rows.push_back(row);
    }
    snapshot.count = snapshot.rows.size();
    for (const JCFloatingBodySnapshotRow &row : snapshot.rows) {
        if (row.active) {
            ++snapshot.active;
        }
    }
    // Aggregate canonical hash: count, active count then each row hash in
    // ascending spawn-index order. The counts are fed as fixed-width u64 so the
    // hash is cross-platform (size_t width never leaks in).
    std::uint64_t hash = kFnvOffsetBasis;
    const std::uint64_t count = snapshot.count;
    const std::uint64_t active = snapshot.active;
    hash = fnv_feed(hash, &count, sizeof(count));
    hash = fnv_feed(hash, &active, sizeof(active));
    for (const JCFloatingBodySnapshotRow &row : snapshot.rows) {
        hash = fnv_feed(hash, &row.state_hash, sizeof(row.state_hash));
    }
    snapshot.state_hash = hash;
    return snapshot;
}

void JCGameSession::step_water_fx(std::uint64_t post_tick) {
    // W8.3: one pure extraction per tick. The inputs are read-outs of this
    // tick's simulation state only (no clock, no randomness): the W4.5 water
    // runtime, the W6.5 projectile water impacts recorded in
    // apply_projectile_events, and the W8.1 floating-body rows in registry
    // (ascending spawn index) order.
    JcWaterFxInput input;
    input.tick = post_tick;
    if (water_.has_value()) {
        input.player_state = water_->state;
        input.player_depth = water_->depth;
        input.player_submerged = water_->submerged;
        input.player_water_ticks = water_->water_ticks;
    }
    if (player_.has_value()) {
        const JCPlayerState &state = player_->state();
        input.player_position = state.position;
        input.player_speed =
            std::hypot(state.velocity[0], std::hypot(state.velocity[1], state.velocity[2]));
    }
    input.projectile_hits = std::move(water_fx_projectile_hits_);
    water_fx_projectile_hits_.clear();
    float water_level = 0.0f;
    if (floating_water_level(water_level)) {
        input.has_water_level = true;
        input.water_level = water_level;
    }
    for (const auto &[index, record] : registry_.records()) {
        if (record.kind != ActorKind::vehicle) {
            continue;
        }
        const JCFloatingBodyRuntimeState &runtime = record.floating_body;
        if (!runtime.active && runtime.ticks == 0) {
            continue;
        }
        JcWaterFxBodySample body;
        body.vehicle = index;
        body.active = runtime.active;
        body.position = runtime.position;
        body.linear_velocity = runtime.linear_velocity;
        body.sum_volume = runtime.sum_volume;
        // `gated` stays false: the W8.1 snapshot row does not carry the
        // step's plane-gate flag, so sum_volume > 0 is the contact gate.
        input.bodies.push_back(body);
    }
    jc_water_fx_collect(input, water_fx_config_, water_fx_state_, water_fx_);
}

std::uint64_t JCGameSession::compute_state_hash() const noexcept {
    // Fixed field order (the class comment lists it): no map iteration, no
    // wall clock, no randomness. The Jolt world contributes only the
    // attached flag + body count (labelled limit: no public Jolt state
    // hash; Jolt determinism is gated by the jc_physics_world tests).
    std::uint64_t hash = kFnvOffsetBasis;
    hash = fnv_feed_u64(hash, tick_);
    hash = fnv_feed_u8(hash, static_cast<std::uint8_t>(flow_));
    hash = fnv_feed_u8(hash, substates_);
    if (player_.has_value()) {
        const JCPlayerState &player = player_->state();
        hash = fnv_feed_floats(hash, player.position);
        hash = fnv_feed_floats(hash, player.velocity);
        hash = fnv_feed_u8(hash, player_flag_byte(player));
    }
    const bool mission_active = mission_.has_value();
    hash = fnv_feed_u8(hash, mission_active ? 1u : 0u);
    hash = fnv_feed_u64(hash, mission_active ? mission_->state_hash() : 0ull);
    hash = fnv_feed_u64(hash, registry_.state_hash());
    hash = fnv_feed_u64(hash, spawn_realizer_.has_value() ? spawn_realizer_->state_hash() : 0ull);
    hash = fnv_feed_u64(hash, consumer_.has_value() ? consumer_->state_hash() : 0ull);
    hash =
        fnv_feed_u64(hash, command_realizer_.has_value() ? command_realizer_->state_hash() : 0ull);
    hash = fnv_feed_u64(hash, checkpoint_service_.state_hash());
    hash = fnv_feed_u64(hash, streamer_ != nullptr ? streamer_->state_hash() : 0ull);
    hash = fnv_feed_u64(hash, audio_ != nullptr ? audio_->state_hash() : 0ull);
    // W13.2: the diagnostics registry is deliberately NOT fed into this hash.
    // Instrumentation is passive: the simulation canonical hash must be
    // identical with instrumentation on or off (the per-phase work ticks and
    // every counter live in their own diagnostics block/hash).
    hash = fnv_feed_u8(hash, physics_ != nullptr ? 1u : 0u);
    hash = fnv_feed_u64(hash, physics_ != nullptr ? physics_->body_count() : 0ull);
    // Terrain (W1.3): attached flag + body handle + the plan's canonical
    // hash (fixed field order; the plan is immutable value data, so the hash
    // is stable for identical inputs).
    hash = fnv_feed_u8(hash, terrain_.has_value() ? 1u : 0u);
    hash = fnv_feed_u64(hash, terrain_body());
    hash = fnv_feed_u64(hash, terrain_.has_value() ? terrain_->canonical_hash : 0ull);
    // Animation cursor (W3.3): the phase-9 player cursor's fixed-order
    // contribution (state byte, time bits, tick). Always fed (the default
    // cursor hashes too), so the field order never depends on the player
    // being present.
    hash = fnv_feed_u64(hash, jc_anim_cursor_hash(anim_cursor_));
    // Flight (W4.4): the flight-presence flag + the flight state's canonical
    // hash (jc_flight_state_hash; 0 when no flight). Fed at the END (after the
    // anim cursor) so the field order is stable for sessions without a flight;
    // a restored run that reproduces the same flight reproduces the same hash.
    hash = fnv_feed_u8(hash, flight_.has_value() ? 1u : 0u);
    hash = fnv_feed_u64(hash, flight_.has_value() ? jc_flight_state_hash(*flight_) : 0ull);
    // Water (W4.5): the water-presence flag + the water runtime's canonical
    // hash (jc_water_state_hash; 0 when no water state exists). Fed AFTER the
    // flight fields — the tail order is: flight, water — so the field order
    // stays stable for sessions without water; a restored run that reproduces
    // the same water engagement reproduces the same hash.
    hash = fnv_feed_u8(hash, water_.has_value() ? 1u : 0u);
    hash = fnv_feed_u64(hash, water_.has_value() ? jc_water_state_hash(*water_) : 0ull);
    // W5.4 sequencer: appended ONLY while a sequence is active, so every
    // session without a running sequence keeps its pre-W5.4 hash. Fixed
    // order: marker, row count, then per row the active flag and the
    // player's canonical state hash (inactive rows contribute only the flag).
    bool sequencer_active = false;
    for (const std::optional<SequencerPlayer> &player : sequence_players_) {
        if (player.has_value() && player->active()) {
            sequencer_active = true;
            break;
        }
    }
    if (sequencer_active) {
        hash = fnv_feed_u8(hash, 1u);
        hash = fnv_feed_u64(hash, sequence_players_.size());
        for (const std::optional<SequencerPlayer> &player : sequence_players_) {
            const bool active = player.has_value() && player->active();
            hash = fnv_feed_u8(hash, active ? 1u : 0u);
            if (active) {
                hash = fnv_feed_u64(hash, player->state_hash());
            }
        }
    }
    // W5.5 mission flow: appended ONLY while the flow is not pristine, so a
    // mission whose flow state is unchanged keeps its pre-W5.5 hash. Fixed
    // order: marker, then the flow's canonical hash (outcome, completion
    // flags, failure reason, movie lifecycle).
    if (mission_flow_.has_value() && !mission_flow_->pristine()) {
        hash = fnv_feed_u8(hash, 1u);
        hash = fnv_feed_u64(hash, mission_flow_->state_hash());
    }
    // W5.3 adds no new INDEPENDENT session state: the mission VM state feeds
    // mission_->state_hash(), and the HUD/status flags, movie queue and
    // enable_actor requests flow through the consumer/realizer hashes above.
    // The tail order therefore stays: flight, water (the W5.4 sequencer
    // fields only while a sequence is active, then the W5.5 mission flow
    // fields only while the flow is not pristine).
    // W6 combat: always appended AFTER every existing group (the documented
    // tail), so nothing before it reorders. Fixed order: the player combat
    // state hash, the player damageable hash, the player death counter, the
    // destroyed-actor counter, the last destroyed spawn index and its `.lod`
    // label (length-prefixed complete string).
    hash = fnv_feed_u64(hash, jc_combat_state_hash(combat_));
    hash = fnv_feed_u64(hash, jc_damageable_hash(player_damageable_));
    hash = fnv_feed_u64(hash, player_deaths_);
    hash = fnv_feed_u64(hash, destroyed_actors_);
    hash = fnv_feed_u64(hash, last_destroyed_spawn_index_);
    hash = fnv_feed_u64(hash, last_destroyed_lod_.size());
    hash = fnv_feed(hash, last_destroyed_lod_.data(), last_destroyed_lod_.size());
    // W6.4 agent AI: always appended after the combat fields (the documented
    // tail). The agent runtime hash covers the managed population, the
    // over-budget census and every agent's brain/behaviour/rng/presentation
    // state in ascending spawn-index order.
    hash = fnv_feed_u64(hash, agent_runtime_hash());
    // W6.5/W6.6: the projectile manager hash then the ragdoll runtime hash,
    // always appended after the agent runtime (documented tail order).
    hash = fnv_feed_u64(hash, jc_projectile_manager_hash(projectiles_));
    hash = fnv_feed_u64(hash, ragdoll_runtime_hash());
    // W7.2 vehicle seat mount: the mount state's canonical hash, always
    // appended after the ragdoll runtime (the documented tail). The inert
    // state hashes too: the F edge tracker is state (the rising edge depends
    // on the previous tick's held bit), so a mount/exit sequence reproduces
    // exactly.
    hash = fnv_feed_u64(hash, vehicle_mount_.state_hash());
    // W7.5 vehicle route autopilot: the route runtime's canonical hash, always
    // appended after the mount state (the documented tail). Inert before the
    // first route; the trace hash makes a route replay bit-identical.
    hash = fnv_feed_u64(hash, vehicle_route_.state_hash());
    // W8.1 floating bodies: the aggregate canonical hash of the registry
    // floating-body rows (ascending spawn index), always appended after the
    // route state (the documented tail). The empty set has a stable hash.
    hash = fnv_feed_u64(hash, build_floating_body_snapshot().state_hash);
    // W8.3 water contact presentation: the extracted block's canonical hash,
    // always appended after the floating-body aggregate (the documented tail).
    // The block is a deterministic function of this tick's simulation state;
    // its edge tracker is not checkpointed (water_fx.hpp).
    hash = fnv_feed_u64(hash, water_fx_.state_hash);
    return hash;
}

JCGameSnapshot JCGameSession::build_snapshot() const {
    // The phase-12 read-only snapshot: fixed field order, string copies only
    // (allocation bounded by the objective key; no hot-path concern — the
    // snapshot is the rendering hand-off, built once per step).
    JCGameSnapshot snapshot;
    snapshot.tick = tick_;
    snapshot.flow = flow_;
    snapshot.substates = substates_;
    if (player_.has_value()) {
        snapshot.player = player_->state();
    }
    snapshot.mission_active = mission_.has_value();
    if (mission_.has_value()) {
        snapshot.mission_state_hash = mission_->state_hash();
        for (const MissionObjectiveState &objective : mission_->objectives()) {
            if (objective.status == MissionObjectiveStatus::active) {
                ++snapshot.objectives_active;
            } else {
                ++snapshot.objectives_satisfied;
            }
        }
        const auto current = mission_->current_objective();
        if (current.has_value()) {
            snapshot.current_objective_key = mission_->objectives()[current.value()].key;
        }
    }
    snapshot.actors = registry_.size();
    snapshot.chunk_live = streamer_ != nullptr ? streamer_->live_count() : 0ull;
    snapshot.checkpoints_served = checkpoint_service_.checkpoints().size();
    snapshot.state_hash = state_hash_;
    snapshot.anim_cursor = anim_cursor_;
    // Flight (W4.4): the HUD/presentation read-outs the Godot driver maps.
    // `flight_active` is true only while a flight is in progress (a flight that
    // reached Grounded reads inactive). The speed is the player's |velocity|
    // (the flight writes the player state directly); the remaining fields read
    // the flight state. All zero/false when no flight exists.
    if (flight_.has_value()) {
        snapshot.flight_active = flight_->phase != JcFlightPhase::Grounded;
        snapshot.flight_phase = static_cast<std::uint8_t>(flight_->phase);
        snapshot.flight_altitude_agl = flight_->altitude_agl;
        snapshot.flight_deploy_prompt =
            flight_->phase == JcFlightPhase::Freefall && !flight_->canopy_deployed;
        snapshot.flight_canopy_open = flight_->canopy_open > 0.0f;
        snapshot.flight_phase_time = flight_->phase_time;
        // W4.5: the canopy steering/brake inputs the clip driver maps (both are
        // already inside the canonical flight hash — jc_flight_state_hash).
        snapshot.flight_turn = flight_->turn;
        snapshot.flight_braking = flight_->braking;
        snapshot.flight_state_hash = jc_flight_state_hash(*flight_);
        if (player_.has_value()) {
            const JCPlayerState &player = player_->state();
            snapshot.flight_speed =
                std::hypot(player.velocity[0], std::hypot(player.velocity[1], player.velocity[2]));
        }
    }
    // Water (W4.5): the presentation read-outs the Godot driver maps.
    // `water_active` mirrors water_active() (the runtime exists only while the
    // state is Wading/Swimming; a None tick resets it).
    if (water_.has_value()) {
        snapshot.water_active = water_->state != JcWaterState::None;
        snapshot.water_state = static_cast<std::uint8_t>(water_->state);
        snapshot.water_depth = water_->depth;
        snapshot.water_submerged = water_->submerged;
        snapshot.water_state_hash = jc_water_state_hash(*water_);
    }
    // Vehicle seat (W7.2): the mount read-out the Godot driver maps (seat
    // placement, occupant anchor, seat camera and the mounted-gun limits/
    // rates/clip). The state hash is the mount's canonical hash; it is
    // reported even unmounted (the F edge tracker is state).
    snapshot.vehicle.state_hash = vehicle_mount_.state_hash();
    if (vehicle_mount_.mounted) {
        snapshot.vehicle.mounted = true;
        snapshot.vehicle.vehicle = vehicle_mount_.vehicle;
        snapshot.vehicle.seat = vehicle_mount_.seat;
        snapshot.vehicle.seat_kind = vehicle_mount_.seat_data.kind;
        snapshot.vehicle.seat_world = vehicle_mount_.seat_world;
        snapshot.vehicle.seat_yaw = vehicle_mount_.seat_yaw;
        snapshot.vehicle.occupant_position = vehicle_mount_.occupant_position;
        snapshot.vehicle.camera_position = vehicle_mount_.camera.position;
        snapshot.vehicle.camera_yaw = vehicle_mount_.camera.yaw;
        snapshot.vehicle.camera_pitch = vehicle_mount_.camera.pitch;
        snapshot.vehicle.gun_available = vehicle_mount_.seat_data.gun_available;
        snapshot.vehicle.gun_has_limits = vehicle_mount_.seat_data.has_gun_limits;
        snapshot.vehicle.gun_min_pitch = vehicle_mount_.seat_data.gun_min_pitch;
        snapshot.vehicle.gun_max_pitch = vehicle_mount_.seat_data.gun_max_pitch;
        snapshot.vehicle.gun_min_yaw = vehicle_mount_.seat_data.gun_min_yaw;
        snapshot.vehicle.gun_max_yaw = vehicle_mount_.seat_data.gun_max_yaw;
        snapshot.vehicle.gun_pitch_rate = vehicle_mount_.seat_data.gun_pitch_rate;
        snapshot.vehicle.gun_yaw_rate = vehicle_mount_.seat_data.gun_yaw_rate;
        snapshot.vehicle.gunner_clip = vehicle_mount_.seat_data.gunner_clip;
        snapshot.vehicle.enters = vehicle_mount_.enters;
        snapshot.vehicle.exits = vehicle_mount_.exits;
        // W7.4 mounted-gun read-out: aim (clamped world yaw + elevation), the
        // decaying recoil kick, the fire origin/direction, the fire census and
        // the resolved weapon's decoded effect/sound ids.
        const float vehicle_yaw = vehicle_mount_yaw();
        snapshot.vehicle.gun_entered = vehicle_mount_.gun.entered;
        snapshot.vehicle.gun_yaw =
            jc_mounted_gun_world_yaw(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw);
        snapshot.vehicle.gun_pitch = vehicle_mount_.gun.pitch;
        snapshot.vehicle.gun_recoil = vehicle_mount_.gun.recoil;
        snapshot.vehicle.gun_muzzle = vehicle_mount_.seat_world;
        snapshot.vehicle.gun_forward =
            jc_mounted_gun_forward(vehicle_mount_.gun, vehicle_mount_.seat_data, vehicle_yaw);
        snapshot.vehicle.gun_shots = vehicle_mount_.gun.shots;
        snapshot.vehicle.gun_cooldown_ticks = vehicle_mount_.gun_combat.cooldown_ticks;
        const bool gun_unlimited = vehicle_mount_.mounted_weapon != nullptr &&
                                   (vehicle_mount_.mounted_weapon->magazine <= 0 ||
                                    vehicle_mount_.mounted_weapon->unlimited_ammo);
        snapshot.vehicle.gun_ammo = gun_unlimited ? -1 : jc_combat_ammo(vehicle_mount_.gun_combat);
        if (vehicle_mount_.mounted_weapon != nullptr) {
            snapshot.vehicle.gun_weapon_id = vehicle_mount_.mounted_weapon->id;
            snapshot.vehicle.gun_weapon_name = vehicle_mount_.mounted_weapon->name;
        }
        snapshot.vehicle.gun_muzzle_effect = vehicle_mount_.gun_combat.last_muzzle_effect;
        snapshot.vehicle.gun_fire_sound_id = vehicle_mount_.gun_combat.last_fire_sound_id;
        snapshot.vehicle.gun_impact_effect = vehicle_mount_.gun.last_impact_effect;
        snapshot.vehicle.gun_impact_sound_id = vehicle_mount_.gun.last_impact_sound_id;
        snapshot.vehicle.gun_impact_material = vehicle_mount_.gun.last_impact_material;
        snapshot.vehicle.gunner_pelvis_height = vehicle_mount_.seat_data.pelvis_local[1];
        snapshot.vehicle.physics = vehicle_mount_.physics;
    }
    // W7.5 vehicle route autopilot: the presentation read-out (waypoint
    // progress, retry/recovery counters, the last drive input and the
    // deterministic trace hash). Inert fields before the first route.
    const JCVehicleRouteState &route = vehicle_route_;
    JCVehicleRouteSnapshot &route_snapshot = snapshot.vehicle_route;
    route_snapshot.active = route.active;
    route_snapshot.completed = route.completed;
    route_snapshot.vehicle = route.vehicle;
    route_snapshot.waypoint = route.follow.waypoint;
    route_snapshot.waypoints = route.plan.points.size();
    route_snapshot.retries = route.follow.retries;
    route_snapshot.recoveries = static_cast<std::uint32_t>(route.replans);
    route_snapshot.waypoint_skips = route.follow.waypoint_skips;
    route_snapshot.stuck_count = route.follow.stuck_count;
    route_snapshot.reversing = route.follow.reversing;
    route_snapshot.recovery_exhausted = route.follow.recovery_exhausted;
    route_snapshot.recovery_climb = route.follow.recovery_climb;
    if (route.follow.waypoint < route.plan.points.size()) {
        route_snapshot.target = route.plan.points[route.follow.waypoint];
    } else if (!route.plan.points.empty()) {
        route_snapshot.target = route.plan.points.back();
    }
    route_snapshot.distance = route.follow.goal_distance;
    route_snapshot.heading_error = route.follow.heading_error;
    route_snapshot.target_speed = route.follow.target_speed;
    route_snapshot.input = route.last_input;
    route_snapshot.ticks = route.follow.ticks;
    route_snapshot.trace_hash = route.follow.trace_hash;
    route_snapshot.plan_hash = route.plan.hash;
    route_snapshot.plan_retry_tier = route.plan.retry_tier;
    route_snapshot.completions = route.completions;
    route_snapshot.state_hash = route.state_hash();
    // W8.1 floating bodies: the registry rows plus the aggregate hash (the
    // same value the session hash tail folds).
    snapshot.floating_bodies = build_floating_body_snapshot();
    // W8.3 water contact presentation: the extracted event block (the same
    // hash the session hash tail folds).
    snapshot.water_fx = water_fx_;
    // W5.3/W5.6 command state: the realizer's transient flags and presentation
    // labels, the deferred movie queue (-> W11 FMV) and the enable_actor
    // requests already applied to the registry.
    if (command_realizer_.has_value()) {
        snapshot.hud_visible = command_realizer_->flags().hud_visible;
        snapshot.rico_vulnerable = command_realizer_->flags().rico_vulnerable;
        snapshot.ai_sighted = command_realizer_->flags().ai_sighted;
        snapshot.hud_subject = command_realizer_->hud_subject();
        const JCWorldCommandMovieState &movie = command_realizer_->movie_state();
        snapshot.movie_subject = movie.subject;
        snapshot.movie_playing = movie.play_requested;
    }
    if (consumer_.has_value()) {
        snapshot.movie_queue = consumer_->movies().size();
        snapshot.enable_actor_requests = consumer_->enable_actor().size();
    }
    snapshot.enable_actor_applied = enable_actor_applied_;
    snapshot.enable_actor_unresolved = enable_actor_unresolved_;
    for (const auto &slot : registry_.records()) {
        if (!slot.second.enabled) {
            ++snapshot.actors_disabled;
        }
    }
    snapshot.checkpoints_pending = checkpoint_service_.pending_count();
    // W5.4 sequencer (tail): aggregate counters over every started timeline,
    // and the presentation of the newest ACTIVE player (row order: the last
    // active row wins). Presentation-only; never read back by the VM.
    for (const std::optional<SequencerPlayer> &player : sequence_players_) {
        if (!player.has_value()) {
            continue;
        }
        snapshot.sequencer_events += player->frame().emitted;
        snapshot.sequencer_actions += player->action_events();
        if (!player->active()) {
            continue;
        }
        const SequencerFrame &frame = player->frame();
        snapshot.sequencer_active = true;
        snapshot.sequencer_entry_index = frame.next_entry;
        snapshot.sequencer_tick = player->tick();
        snapshot.sequencer_camera = frame.camera_valid;
        snapshot.sequencer_camera_name = frame.camera_name;
        snapshot.sequencer_camera_matrix = frame.camera_matrix;
        snapshot.sequencer_fade = frame.fade_active;
        snapshot.sequencer_fade_to_black = frame.fade_to_black;
        snapshot.sequencer_fade_alpha = frame.fade_alpha;
    }
    // W5.5 mission flow HUD (tail): objective rows with CSV text and markers,
    // counters and the outcome state machine read-out.
    if (mission_.has_value() && mission_flow_.has_value()) {
        snapshot.mission_hud = mission_flow_->hud(*mission_, mission_text_);
    }
    // W6 combat (tail): the HUD/presentation read-out. `zoom` is the native
    // scope flag; `state_hash` folds the combat state + player damageable
    // canonical hashes in fixed order.
    const JcWeaponRecord *combat_weapon = jc_combat_weapon(combat_);
    JCCombatSnapshot &combat = snapshot.combat;
    combat.weapon_id = combat_weapon != nullptr ? combat_weapon->id : -1;
    combat.weapon_name = combat_weapon != nullptr ? combat_weapon->name : std::string();
    combat.ammo = jc_combat_ammo(combat_);
    combat.magazine = combat_weapon != nullptr ? combat_weapon->magazine : 0;
    combat.reloading = combat_.reloading;
    combat.reload_ticks_left = static_cast<int>(combat_.reload_ticks);
    combat.cooldown_ticks_left = static_cast<int>(combat_.cooldown_ticks);
    combat.aiming = combat_.aiming;
    combat.zoom_fov = jc_combat_zoom_fov(combat_);
    combat.zoom = combat.zoom_fov > 0.0f;
    combat.shots = combat_.shots;
    combat.shot_sequence = combat_.shot_sequence;
    combat.last_hit_kind = combat_.last_hit_kind;
    combat.last_hit_id = combat_.last_hit_id;
    combat.last_hit_distance = combat_.last_hit_distance;
    combat.last_muzzle_effect = combat_.last_muzzle_effect;
    combat.last_fire_sound_id = combat_.last_fire_sound_id;
    combat.health = player_damageable_.health.current;
    combat.max_health = player_damageable_.health.max;
    combat.armour = player_damageable_.health.armour;
    combat.dead = !player_damageable_.health.alive;
    combat.deaths = player_deaths_;
    combat.destroyed_actors = destroyed_actors_;
    combat.last_destroyed_spawn_index = last_destroyed_spawn_index_;
    combat.last_destroyed_lod = last_destroyed_lod_;
    std::uint64_t combat_hash = fnv_feed_u64(kFnvOffsetBasis, jc_combat_state_hash(combat_));
    combat_hash = fnv_feed_u64(combat_hash, jc_damageable_hash(player_damageable_));
    combat.state_hash = combat_hash;
    // W6.4 agent AI (tail): census, per-state counts and one minimal row per
    // managed agent in ascending spawn-index order. The block hash is the
    // same canonical runtime hash appended to the session hash tail.
    JCAgentSnapshot &agents = snapshot.agents;
    agents.managed = agents_.size();
    agents.over_budget = agent_over_budget_;
    for (const auto &[index, agent] : agents_) {
        JCAgentSnapshotRow row;
        row.spawn_index = index;
        row.activity = static_cast<std::uint8_t>(agent.brain.activity);
        row.faction = agent.faction;
        row.aim_yaw = agent.aim_yaw;
        row.aim_pitch = agent.aim_pitch;
        row.moving = agent.moving;
        row.firing = agent.firing;
        row.anim_state = static_cast<std::uint8_t>(agent.anim_state);
        row.anim_time = agent.anim_time;
        const std::optional<ActorRecord> record = registry_.lookup(index);
        row.health = record.has_value() ? record->damage.health.current : 0.0f;
        const std::size_t activity = static_cast<std::size_t>(agent.brain.activity);
        if (activity < agents.state_counts.size()) {
            ++agents.state_counts[activity];
        }
        if (agent.brain.activity == JcAgentActivity::dead) {
            ++agents.dead;
        }
        agents.rows.push_back(row);
    }
    agents.state_hash = agent_runtime_hash();
    // W6.5 projectiles (tail): census, counters, the last material read-out and
    // one minimal row per live projectile in ascending id order.
    JCProjectileSnapshot &projectiles = snapshot.projectiles;
    projectiles.live = projectiles_.projectiles.size();
    projectiles.next_id = projectiles_.next_id;
    projectiles.grenades_enabled = projectiles_.grenades_enabled;
    projectiles.spawned = projectiles_.spawned;
    projectiles.refused = projectiles_.refused;
    projectiles.impacts = projectiles_.impacts;
    projectiles.explosions = projectiles_.explosions;
    projectiles.expired = projectiles_.expired;
    projectiles.last_impact_effect = last_impact_effect_;
    projectiles.last_impact_sound_id = last_impact_sound_id_;
    for (const JcProjectile &projectile : projectiles_.projectiles) {
        JCProjectileSnapshotRow row;
        row.id = projectile.id;
        row.kind = static_cast<std::uint8_t>(projectile.spec.kind);
        row.placement = static_cast<std::uint8_t>(projectile.spec.placement);
        row.weapon_id = projectile.spec.weapon_id;
        row.position = projectile.position;
        row.velocity = projectile.velocity;
        row.travel = projectile.travel;
        row.ticks = projectile.ticks;
        row.fuse_ticks_left = projectile.fuse_ticks_left;
        row.area_radius = projectile.spec.area_radius;
        projectiles.rows.push_back(row);
    }
    projectiles.state_hash = jc_projectile_manager_hash(projectiles_);
    // W6.6 ragdolls (tail): one row per death ragdoll in ascending spawn index
    // with its canonical pure-pose hash.
    JCRagdollSnapshot &ragdolls = snapshot.ragdolls;
    ragdolls.count = ragdolls_.size();
    for (const auto &[index, ragdoll] : ragdolls_) {
        JCRagdollSnapshotRow row;
        row.spawn_index = index;
        row.logical_index = ragdoll.logical_index;
        row.active = ragdoll.active;
        row.pose_hash = jc_ragdoll_pose_hash(ragdoll);
        for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
            row.parts[part].position = ragdoll.parts[part].position;
            row.parts[part].rotation = ragdoll.parts[part].rotation;
        }
        if (ragdoll.active) {
            ++ragdolls.active;
        }
        ragdolls.rows.push_back(row);
    }
    ragdolls.state_hash = ragdoll_runtime_hash();
    return snapshot;
}

} // namespace just_godot
