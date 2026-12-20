#include "runtime/game_session.hpp"
#include "assets/terrain_reader.hpp"
#include "physics/stable_order.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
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
    return records;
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
    // world and the scene graph are W1.4's concern. Errors forwarded from
    // JCCapsuleCollisionWorld::add_static_box (nothing is stored on failure).
    return collision_world_.add_static_box(desc);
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
    if (!mission_.has_value() || !mission_flow_.has_value()) {
        return records;
    }
    if (checkpoint_service_.pending_count() == 0) {
        return records; // no request to service: skip the (bounded) blob build
    }
    const std::vector<std::uint8_t> blob = mission_flow_->checkpoint_blob(*mission_);
    if (blob.empty()) {
        return records; // documented capacity bound: nothing invented
    }
    // The live mission flow replaces any caller-provided record of the same
    // kind: at most one per set (stable_id 0).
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

    // Phase 3: player and agent controllers — the player runs the fixed
    // capsule tick with the filtered frame, OR — while a freefall/parachute
    // flight is in progress (W4.4) — the native flight controller
    // (parachute.hpp) steps the same fixed tick over the session's collision
    // world and writes the player state back. A flight that reached Grounded
    // is cleared HERE and the on-foot controller resumes on the NEXT tick.
    // Agent controllers: NO-OP seam (owner: W6/W5).
    if (player_.has_value()) {
        if (flight_.has_value() && flight_->phase != JcFlightPhase::Grounded) {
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

    // Phases 4-6: AI decisions + spawn commands (owner W6/W5 — VM-emitted
    // spawns already realized through the phase-2 sinks), vehicle controllers
    // (owner W7), projectile and effect simulation (owner W6): NO-OP seams.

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
    }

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
        anim_cursor_ = jc_anim_cursor_advance(anim_cursor_, player_->state(), anim_input,
                                              static_cast<float>(kJCGameFixedDt));
    }

    // Phase 10: checkpoint request service — service every pending request
    // whose servicing tick is due at the post-step tick, capturing the
    // session record set once. The capture set is validated at set time, so
    // servicing cannot fail on validation; the error path is forwarded for
    // totality.
    auto served = checkpoint_service_.service_due(post_tick, checkpoint_capture_for_service());
    if (!served.has_value()) {
        return JCResult<JCGameSnapshot>::err(served.error());
    }
    for (const JCServicedCheckpoint &entry : served.value()) {
        diagnostics_.add(JCDiagnosticCounter::checkpoint_bytes, entry.blob.size());
    }

    // Phase 11: diagnostics + canonical hash. The tick advances by exactly
    // one per successful step (plan section 6.1 fixed clock). W0.7: the
    // per-phase counters are WORK counters fed here (mission ticks, physics
    // steps, checkpoint bytes, spawned meshes/instances, played voices) —
    // tick counts, never wall-clock measurements; the existing
    // JCDiagnosticCounter enum covers the plan's set, so the registry is
    // not extended.
    tick_ = post_tick;
    if (mission_.has_value()) {
        diagnostics_.add(JCDiagnosticCounter::mission_ticks, 1);
        diagnostics_.set_mission_state_hash(mission_->state_hash());
    }
    if (physics_stepped) {
        diagnostics_.add(JCDiagnosticCounter::physics_steps, 1);
    }
    if (spawn_sink_.has_value()) {
        const std::vector<JCSpawnSinkEntry> &entries = spawn_sink_->report().entries;
        for (std::size_t i = last_spawn_entries_; i < entries.size(); ++i) {
            if (entries[i].status == JCSpawnSinkStatus::spawned) {
                diagnostics_.add(JCDiagnosticCounter::meshes, 1);
                diagnostics_.add(JCDiagnosticCounter::mesh_instances, 1);
            }
        }
        last_spawn_entries_ = entries.size();
    }
    if (command_realizer_.has_value()) {
        const std::vector<JCWorldCommandAudioEntry> &entries = command_realizer_->report().audio;
        for (std::size_t i = last_audio_entries_; i < entries.size(); ++i) {
            if (entries[i].status == JCWorldCommandAudioStatus::played) {
                diagnostics_.add(JCDiagnosticCounter::audio_voices, 1);
            }
        }
        last_audio_entries_ = entries.size();
    }
    state_hash_ = compute_state_hash();

    // Phase 12: visual interpolation state — the read-only snapshot below
    // (rendering interpolates only; never mutates simulation).
    return JCResult<JCGameSnapshot>::ok(build_snapshot());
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
    hash = fnv_feed_u64(hash, diagnostics_.state_hash());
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
    return snapshot;
}

} // namespace just_godot
