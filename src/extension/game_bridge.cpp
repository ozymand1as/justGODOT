#include "extension/game_bridge.hpp"

#include "archive/archive_reader.hpp"
#include "assets/blo_reader.hpp"
#include "assets/fmv_manifest.hpp"
#include "assets/lod_reader.hpp"
#include "assets/texture_decoder.hpp"
#include "extension/ai_bridge.hpp"
#include "extension/frontend_art_bridge.hpp"
#include "extension/game_content.hpp"
#include "extension/hud_art_bridge.hpp"
#include "extension/material_builder.hpp"
#include "extension/particle_plan.hpp"
#include "extension/shadow_mask_plan.hpp"
#include "extension/spawn_bridge.hpp"
#include "extension/terrain_bridge.hpp"
#include "extension/vegetation_plan.hpp"
#include "extension/water_clipmap.hpp"
#include "extension/water_render_plan.hpp"
#include "extension/world_assembler.hpp"
#include "mission/mission_world_map.hpp"
#include "runtime/combat.hpp"
#include "runtime/frontend_plan.hpp"
#include "runtime/world_terrain.hpp"

#include <godot_cpp/classes/audio_server.hpp>
#include <godot_cpp/classes/audio_stream_player.hpp>
#include <godot_cpp/classes/audio_stream_player3d.hpp>
#include <godot_cpp/classes/audio_stream_wav.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/variant.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>

// ---------------------------------------------------------------------------
// W10 audio: the bank-backed sound library and the Godot player bridge live on
// JCGameBridge (game_bridge.hpp). The silent provider of W5.6 is gone: an empty
// bank library still yields structured misses, so the director routes and the
// realizer records unmapped/error entries instead of dropping a command.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Pure seam: the W0.4 quantization, the W0.6 menu-action mapping and the W0.5
// replay packer/unpacker. No Godot types, no wall clock; unit-tested
// headlessly in tests/cpp/test_game_bridge.cpp.
// ---------------------------------------------------------------------------
namespace just_godot {
namespace {

// Writes one little-endian unsigned integer at the back of `bytes` (the same
// byte-order convention as the save system and the replay layout).
void append_u32_le(std::vector<std::uint8_t> &bytes, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}

// Reads one little-endian unsigned 32-bit integer from `bytes` at `offset`.
std::uint32_t read_u32_le(const std::uint8_t *bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

} // namespace

std::int8_t jc_quantize_input_axis(float value) noexcept {
    // The player_controller.hpp quantization contract: lroundf(v * 127.0f),
    // clamped to [-127, 127]. A non-finite axis decays to 0 (labelled native
    // policy: the frame value type can never carry a non-finite value, and a
    // rejected live axis must not crash the tick).
    if (!std::isfinite(value)) {
        return 0;
    }
    const long rounded = std::lroundf(value * 127.0f);
    if (rounded > 127) {
        return 127;
    }
    if (rounded < -127) {
        return -127;
    }
    return static_cast<std::int8_t>(rounded);
}

JCInputFrame jc_quantize_input_frame(const JCGameInputSample &sample) noexcept {
    JCInputFrame frame;
    frame.actions = sample.action_bits;
    frame.move_x = jc_quantize_input_axis(sample.move_x);
    frame.move_z = jc_quantize_input_axis(sample.move_z);
    frame.look_pitch = jc_quantize_input_axis(sample.look_pitch);
    frame.look_yaw = jc_quantize_input_axis(sample.look_yaw);
    return frame;
}

std::optional<JCGameEvent> jc_game_menu_event_from_name(std::string_view name) noexcept {
    // The stable lowercase event names of jc_game_event_name; any other name
    // (including "") is nullopt — the bridge turns that into a structured
    // invalid_argument error.
    if (name == "boot_complete") {
        return JCGameEvent::boot_complete;
    }
    if (name == "start_loading") {
        return JCGameEvent::start_loading;
    }
    if (name == "loading_complete") {
        return JCGameEvent::loading_complete;
    }
    if (name == "mission_complete") {
        return JCGameEvent::mission_complete;
    }
    if (name == "mission_failed") {
        return JCGameEvent::mission_failed;
    }
    if (name == "to_front_end") {
        return JCGameEvent::to_front_end;
    }
    return std::nullopt;
}

std::vector<std::uint8_t> jc_pack_input_frames(std::span<const JCInputFrame> frames) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(frames.size() * kJCReplayFrameSize);
    for (const JCInputFrame &frame : frames) {
        append_u32_le(bytes, frame.actions);
        bytes.push_back(static_cast<std::uint8_t>(frame.move_x));
        bytes.push_back(static_cast<std::uint8_t>(frame.move_z));
        bytes.push_back(static_cast<std::uint8_t>(frame.look_pitch));
        bytes.push_back(static_cast<std::uint8_t>(frame.look_yaw));
    }
    return bytes;
}

JCResult<std::vector<JCInputFrame>> jc_unpack_input_frames(std::span<const std::uint8_t> bytes) {
    if (bytes.size() % kJCReplayFrameSize != 0) {
        return JCResult<std::vector<JCInputFrame>>::err(
            JCError{JCErrorCode::malformed, "replay", bytes.size(),
                    "replay byte count is not a multiple of the 8-byte frame size"});
    }
    std::vector<JCInputFrame> frames;
    frames.reserve(bytes.size() / kJCReplayFrameSize);
    for (std::size_t offset = 0; offset < bytes.size(); offset += kJCReplayFrameSize) {
        JCInputFrame frame;
        frame.actions = read_u32_le(bytes.data(), offset);
        frame.move_x = static_cast<std::int8_t>(bytes[offset + 4]);
        frame.move_z = static_cast<std::int8_t>(bytes[offset + 5]);
        frame.look_pitch = static_cast<std::int8_t>(bytes[offset + 6]);
        frame.look_yaw = static_cast<std::int8_t>(bytes[offset + 7]);
        frames.push_back(frame);
    }
    return JCResult<std::vector<JCInputFrame>>::ok(std::move(frames));
}

std::array<float, 3> jc_camera_desired_position(const std::array<float, 3> &player_reference,
                                                float yaw_radians, float pitch_radians,
                                                JCCameraMode mode, float side_sign) noexcept {
    // W4.2 camera seam (labelled native approximation over the decoded
    // player_controller.hpp constants — see the header contract). Pure
    // arithmetic: no collision, no wall clock, deterministic; non-finite
    // inputs propagate non-finite outputs (total contract, same as
    // jc_third_person_camera_position).
    const float pitch = std::clamp(pitch_radians, -kJCCameraMaxPitch, kJCCameraMaxPitch);

    if (mode == JCCameraMode::first_person) {
        // Eye variant: the eye sits kJCCameraFirstPersonUp above the
        // reference and pulls back along the look direction by
        // kJCCameraFirstPersonBack. Look direction: yaw = 0 faces +z,
        // positive pitch looks up.
        const float sin_yaw = std::sin(yaw_radians);
        const float cos_yaw = std::cos(yaw_radians);
        const float sin_pitch = std::sin(pitch);
        const float cos_pitch = std::cos(pitch);
        const std::array<float, 3> look{sin_yaw * cos_pitch, sin_pitch, cos_yaw * cos_pitch};
        return {
            player_reference[0] - look[0] * kJCCameraFirstPersonBack,
            player_reference[1] + kJCCameraFirstPersonUp - look[1] * kJCCameraFirstPersonBack,
            player_reference[2] - look[2] * kJCCameraFirstPersonBack,
        };
    }

    // Third person: the base pose is the decoded helper verbatim; pitch then
    // rotates the camera around the reference on the fixed orbit radius,
    // preserving the back/side shoulder ratio.
    const std::array<float, 3> base =
        jc_third_person_camera_position(player_reference, yaw_radians, side_sign);
    if (pitch == 0.0f) {
        // Exact at the base pose (no atan2/sin round-trip rounding): the
        // documented pitch = 0 identity holds bit for bit.
        return base;
    }
    const float offset_x = base[0] - player_reference[0];
    const float offset_y = base[1] - player_reference[1];
    const float offset_z = base[2] - player_reference[2];

    // The horizontal (back/side) radius and the orbit radius. Both are > 0
    // for every decoded constant set (back = 3.8 m); the guards keep the
    // composition total if the constants ever degenerate.
    const float horizontal = std::sqrt(offset_x * offset_x + offset_z * offset_z);
    const float orbit = std::sqrt(horizontal * horizontal + offset_y * offset_y);
    if (horizontal <= 0.0f || orbit <= 0.0f) {
        return base;
    }

    // Base elevation -> pitched elevation; the horizontal offset scales by
    // cos(e)/cos(e0) and the vertical is orbit * sin(e) (at pitch = 0 the
    // scale is exactly 1 and orbit * sin(e0) = offset_y: the base pose is
    // exact). Past zenith (elevation > pi/2) the horizontal scale turns
    // negative — the camera orbits over the top to the other side (the
    // clamped pitch reaches ≈ 12 degrees past zenith at the decoded
    // constants; the orbit stays continuous and deterministic).
    const float base_elevation = std::atan2(offset_y, horizontal);
    const float elevation = base_elevation + pitch;
    const float horizontal_scale = std::cos(elevation) / std::cos(base_elevation);
    const float vertical = orbit * std::sin(elevation);
    return {
        player_reference[0] + offset_x * horizontal_scale,
        player_reference[1] + vertical,
        player_reference[2] + offset_z * horizontal_scale,
    };
}

// --- W1.6 spawn-report tail conversion (pure) ------------------------------------

JCSpawnReport jc_spawn_sink_report_tail(const JCSpawnSinkReport &report,
                                        std::size_t from) noexcept {
    JCSpawnReport batch;
    if (from >= report.entries.size()) {
        return batch; // the idempotent no-op tail
    }
    batch.outcomes.reserve(report.entries.size() - from);
    for (std::size_t index = from; index < report.entries.size(); ++index) {
        const JCSpawnSinkEntry &entry = report.entries[index];
        JCSpawnOutcome outcome;
        // The producing MissionObject root index (the effect carries it
        // verbatim; the spawn sink never renumbers).
        outcome.object_index = static_cast<std::size_t>(entry.effect.source_object);
        if (entry.status == JCSpawnSinkStatus::spawned && entry.result.has_value()) {
            outcome.spawn_index = entry.result->spawn_index;
            outcome.kind = entry.result->kind;
            outcome.result = entry.result;
            ++batch.spawned;
        } else {
            // Skipped and error entries carry no result (never fabricated).
            // An "error" entry (no matching spawn point / registry failure)
            // has no skip label of its own: the outcome reports skip_reason
            // none plus the structured error, and JCSpawnBridge::realize_report
            // surfaces it as a skipped entry carrying the error Dictionary.
            outcome.spawn_index =
                entry.result.has_value() ? entry.result->spawn_index : kInvalidSpawnIndex;
            // The effect's spawn kind and ActorKind share the
            // agent/vehicle/object values (the documented 1:1 mapping), so
            // the cast is faithful for result-less entries.
            outcome.kind =
                entry.result.has_value()
                    ? entry.result->kind
                    : static_cast<ActorKind>(static_cast<std::uint8_t>(entry.effect.spawn_kind));
            outcome.skip_reason = entry.skip_reason;
            outcome.error = entry.error;
            ++batch.skipped;
        }
        batch.outcomes.push_back(std::move(outcome));
    }
    return batch;
}

// --- W1.4 world archive index (pure) ----------------------------------------------

namespace {

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (char &character : out) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + 32);
        }
    }
    return out;
}

// The basename after the last '\' or '/' (the archive's separator rules).
std::string_view path_basename(std::string_view path) {
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

// Case-insensitive ASCII suffix check (the .blo/.lod/.rbm/.cgd filters).
bool ends_with_ignore_case(std::string_view text, std::string_view suffix) {
    if (suffix.size() > text.size()) {
        return false;
    }
    const std::string_view tail = text.substr(text.size() - suffix.size());
    for (std::size_t index = 0; index < suffix.size(); ++index) {
        char left = tail[index];
        char right = suffix[index];
        if (left >= 'A' && left <= 'Z') {
            left = static_cast<char>(left + 32);
        }
        if (right >= 'A' && right <= 'Z') {
            right = static_cast<char>(right + 32);
        }
        if (left != right) {
            return false;
        }
    }
    return true;
}

} // namespace

JCResult<JCWorldArchiveIndex> jc_build_world_archive_index(const ArchiveReader &reader) {
    JCWorldArchiveIndex index;
    const std::span<const PcTabRecord> records = reader.table().records();
    for (std::size_t record_index = 0; record_index < records.size(); ++record_index) {
        const PcTabRecord &record = records[record_index];
        // Entry table only (header + entry table): the walk never reads a
        // record payload whole. Non-SARC/unreadable records are skipped and
        // counted (the find_entries precedent — never fatal).
        const auto entries = reader.list_sarc(record);
        if (!entries.has_value()) {
            ++index.records_skipped;
            continue;
        }
        ++index.records_walked;
        for (const SarcEntry &entry : entries.value()) {
            if (ends_with_ignore_case(entry.name, ".blo")) {
                // The bounded entry read: exactly the entry's byte range at
                // its stream position. A read failure skips the entry and is
                // counted (never fatal, never fabricated).
                auto bytes = reader.read_entry_bounded(record, entry.name);
                if (!bytes.has_value()) {
                    ++index.blob_read_failures;
                    continue;
                }
                index.blobs.emplace_back(entry.name, std::move(bytes.value()));
            } else if (ends_with_ignore_case(entry.name, ".lod") ||
                       ends_with_ignore_case(entry.name, ".rbm") ||
                       ends_with_ignore_case(entry.name, ".cgd")) {
                // First wins (record order, then entry order): the
                // resolver's documented match order for basename lookups.
                const std::string key = ascii_lower(path_basename(entry.name));
                index.assets.emplace(
                    key, JCWorldAssetRef{record_index, entry.name, entry.offset, entry.size});
            }
        }
    }
    return JCResult<JCWorldArchiveIndex>::ok(std::move(index));
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing half: JCGameBridge — the Variant boundary over JCGameSession.
// ---------------------------------------------------------------------------
namespace godot {
namespace {

using just_godot::JCGameEvent;
using just_godot::JCGameFlowState;
using just_godot::JCGameSnapshot;
using just_godot::JCResult;

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

std::string string_to_view(const String &value) {
    // Keep the CharString buffer alive past the pointer: get_data() points
    // into the temporary returned by utf8() otherwise.
    const CharString utf8 = value.utf8();
    const char *data = utf8.get_data();
    return data != nullptr ? std::string(data) : std::string();
}

// The structured error Dictionary shared with the other bridges:
// {code, source, offset, reason, formatted}.
Dictionary make_error_dictionary(const just_godot::JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(just_godot::jc_error_code_name(error.code));
    error_info["source"] = string_from_view(error.source);
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = string_from_view(error.reason);
    error_info["formatted"] = string_from_view(error.format());
    return error_info;
}

// A bridge-level rejection. invalid_argument sourced "game_bridge"; the
// offset is always 0 — the error names its cause in the reason.
just_godot::JCError bridge_error(const std::string &reason) {
    return just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0, reason};
}

// Basename without directory or extension: the stem rule the AI loaders share
// with the reference (a stem, a bare name, a scene name or a full path all
// resolve to "<stem>.<suffix>" through the archive's basename matching).
std::string ai_base_stem(std::string_view spec) {
    std::string text(spec);
    const auto slash = text.find_last_of("\\/");
    if (slash != std::string::npos) {
        text.erase(0, slash + 1);
    }
    const auto dot = text.find_last_of('.');
    if (dot != std::string::npos) {
        text.erase(dot);
    }
    return text;
}

// Reads one numeric Dictionary field (INT or FLOAT); missing/NIL/wrongly
// typed keys read as 0 (the documented frame-dict convention).
double dict_number_field(const Dictionary &dict, const char *key) {
    const Variant value = dict.get(StringName(key), Variant());
    if (value.get_type() == Variant::INT) {
        return static_cast<double>(static_cast<int64_t>(value));
    }
    if (value.get_type() == Variant::FLOAT) {
        return static_cast<double>(static_cast<float>(value));
    }
    return 0.0;
}

// Reads one action-bits field, clamped to [0, 2^32-1] (the JCInputFrame
// actions field is unsigned; negative/oversized values clamp, never wrap).
// Key order (W0.4): "actions" first (the live input bridge's shape), then
// "action_bits" (step_input's historical shape). Missing/NIL read as 0.
std::uint32_t dict_action_bits_field(const Dictionary &dict) {
    // Key existence decides precedence (an explicit "actions": 0 is not
    // "missing"); only the winner is read.
    const char *key = dict.has(StringName("actions")) ? "actions" : "action_bits";
    double raw = dict_number_field(dict, key);
    if (raw <= 0.0) {
        return 0;
    }
    constexpr double kUint32Max = 4294967295.0;
    if (raw >= kUint32Max) {
        return 0xFFFFFFFFu;
    }
    return static_cast<std::uint32_t>(raw);
}

// Builds the W0.4 quantization sample from a frame Dictionary (the
// {move_x, move_z, look_pitch, look_yaw, action_bits} shape).
just_godot::JCGameInputSample sample_from_dictionary(const Dictionary &frame) {
    just_godot::JCGameInputSample sample;
    sample.move_x = static_cast<float>(dict_number_field(frame, "move_x"));
    sample.move_z = static_cast<float>(dict_number_field(frame, "move_z"));
    sample.look_pitch = static_cast<float>(dict_number_field(frame, "look_pitch"));
    sample.look_yaw = static_cast<float>(dict_number_field(frame, "look_yaw"));
    sample.action_bits = dict_action_bits_field(frame);
    return sample;
}

// One position/velocity triple as an Array of floats (the snapshot shape).
Array float_array(const std::array<float, 3> &values) {
    Array array;
    for (const float component : values) {
        array.push_back(component);
    }
    return array;
}

// The JCGameSnapshot fields as the snapshot Dictionary (fixed field order;
// see the class comment). W3.3: the "anim" sub-Dictionary carries the
// phase-9 player animation cursor (state name + raw state byte + time +
// tick) — the Godot driver's clip-name + seek input.
// W5.5 mission flow read-out (mission_flow.hpp): objective rows with their
// CSV text, markers, counters and the outcome state machine. Fixed key order;
// arrays keep the module's deterministic row order.
Dictionary mission_hud_dictionary(const just_godot::MissionHudState &hud) {
    Dictionary mission;
    mission["active"] = hud.mission_active;
    mission["outcome"] = static_cast<int64_t>(hud.outcome);
    mission["outcome_name"] = string_from_view(just_godot::jc_mission_outcome_name(hud.outcome));
    mission["complete_requested"] = hud.complete_requested;
    mission["complete"] = hud.mission_complete;
    mission["failure_reason"] = string_from_view(hud.failure_reason);
    mission["objective_key"] = string_from_view(hud.active_objective_key);
    mission["objective_text"] = string_from_view(hud.active_objective_text);
    mission["objectives_active"] = static_cast<int64_t>(hud.objectives_active);
    mission["objectives_satisfied"] = static_cast<int64_t>(hud.objectives_satisfied);

    Array objectives;
    for (const just_godot::MissionObjectiveHud &row : hud.objectives) {
        Dictionary entry;
        entry["key"] = string_from_view(row.key);
        entry["text"] = string_from_view(row.text);
        entry["text_localized"] = row.text_localized;
        entry["status"] = static_cast<int64_t>(row.status);
        entry["status_name"] =
            string_from_view(just_godot::jc_mission_objective_status_name(row.status));
        entry["current"] = row.current;
        entry["icon"] = string_from_view(row.icon);
        entry["has_marker"] = row.has_marker;
        entry["marker"] = Vector3(row.marker.x, row.marker.y, row.marker.z);
        entry["added_tick"] = static_cast<int64_t>(row.added_tick);
        entry["completed_tick"] =
            row.completed_tick.has_value() ? static_cast<int64_t>(*row.completed_tick) : -1;
        objectives.push_back(entry);
    }
    mission["objectives"] = objectives;

    Array markers;
    for (const just_godot::MissionMarkerHud &row : hud.markers) {
        Dictionary entry;
        entry["key"] = string_from_view(row.key);
        entry["position"] = Vector3(row.position.x, row.position.y, row.position.z);
        entry["active"] = row.active;
        entry["icon"] = string_from_view(row.icon);
        markers.push_back(entry);
    }
    mission["markers"] = markers;

    Array counters;
    for (const just_godot::MissionCounterHud &row : hud.counters) {
        Dictionary entry;
        entry["name"] = string_from_view(row.name);
        entry["count"] = static_cast<int64_t>(row.count);
        entry["target"] = row.target.has_value() ? static_cast<int64_t>(*row.target) : -1;
        entry["completed"] = row.completed;
        entry["enabled"] = row.enabled;
        counters.push_back(entry);
    }
    mission["counters"] = counters;

    Dictionary movies;
    movies["queued"] = static_cast<int64_t>(hud.movies_queued);
    movies["finished"] = static_cast<int64_t>(hud.movies_finished);
    movies["outro"] = hud.outro_movie.has_value() ? static_cast<int64_t>(*hud.outro_movie) : -1;
    mission["movies"] = movies;
    return mission;
}

Dictionary snapshot_dictionary(const JCGameSnapshot &snapshot) {
    Dictionary player;
    player["position"] = float_array(snapshot.player.position);
    player["velocity"] = float_array(snapshot.player.velocity);
    player["grounded"] = snapshot.player.grounded;
    player["stepped_up"] = snapshot.player.stepped_up;
    player["snapped_down"] = snapshot.player.snapped_down;
    player["blocked"] = snapshot.player.blocked;

    Dictionary anim;
    anim["state"] = static_cast<int64_t>(snapshot.anim_cursor.state);
    anim["state_name"] =
        string_from_view(just_godot::jc_anim_state_name(snapshot.anim_cursor.state));
    anim["time_in_state"] = static_cast<double>(snapshot.anim_cursor.time_in_state);
    anim["tick"] = static_cast<int64_t>(snapshot.anim_cursor.tick);

    // W4.4 flight read-outs (the HUD/canopy driver maps these; fixed order).
    Dictionary flight;
    flight["active"] = snapshot.flight_active;
    flight["phase"] = static_cast<int64_t>(snapshot.flight_phase);
    flight["phase_name"] = string_from_view(just_godot::jc_flight_phase_name(
        static_cast<just_godot::JcFlightPhase>(snapshot.flight_phase)));
    flight["altitude_agl"] = static_cast<double>(snapshot.flight_altitude_agl);
    flight["speed"] = static_cast<double>(snapshot.flight_speed);
    flight["deploy_prompt"] = snapshot.flight_deploy_prompt;
    flight["canopy_open"] = snapshot.flight_canopy_open;
    flight["phase_time"] = static_cast<double>(snapshot.flight_phase_time);
    // W4.5: the canopy steering/brake read-outs the clip driver maps.
    flight["turn"] = static_cast<int64_t>(snapshot.flight_turn);
    flight["braking"] = snapshot.flight_braking;
    flight["state_hash"] = static_cast<int64_t>(snapshot.flight_state_hash);

    // W4.5 water read-outs (the driver maps these; fixed order).
    Dictionary water;
    water["active"] = snapshot.water_active;
    water["state"] = static_cast<int64_t>(snapshot.water_state);
    water["state_name"] = string_from_view(just_godot::jc_water_state_name(
        static_cast<just_godot::JcWaterState>(snapshot.water_state)));
    water["depth"] = static_cast<double>(snapshot.water_depth);
    water["submerged"] = snapshot.water_submerged;
    water["state_hash"] = static_cast<int64_t>(snapshot.water_state_hash);

    // W7.2 vehicle seat read-out (fixed order): the mounted seat, its world
    // placement and occupant anchor, the seat camera the rig applies and the
    // mounted-gun limits/rates/clip. seat_kind_name is the stable label;
    // state_hash is the mount's canonical hash. Inert (mounted false, seat -1)
    // when not mounted.
    Dictionary vehicle;
    vehicle["mounted"] = snapshot.vehicle.mounted;
    vehicle["spawn_index"] = static_cast<int64_t>(snapshot.vehicle.vehicle);
    vehicle["seat"] = static_cast<int64_t>(snapshot.vehicle.seat);
    vehicle["seat_kind"] = static_cast<int64_t>(snapshot.vehicle.seat_kind);
    vehicle["seat_kind_name"] =
        string_from_view(just_godot::jc_vehicle_seat_kind_name(snapshot.vehicle.seat_kind));
    vehicle["seat_world"] = float_array(snapshot.vehicle.seat_world);
    vehicle["seat_yaw"] = static_cast<double>(snapshot.vehicle.seat_yaw);
    vehicle["occupant_position"] = float_array(snapshot.vehicle.occupant_position);
    vehicle["camera_position"] = float_array(snapshot.vehicle.camera_position);
    vehicle["camera_yaw"] = static_cast<double>(snapshot.vehicle.camera_yaw);
    vehicle["camera_pitch"] = static_cast<double>(snapshot.vehicle.camera_pitch);
    vehicle["gun_available"] = snapshot.vehicle.gun_available;
    vehicle["gun_has_limits"] = snapshot.vehicle.gun_has_limits;
    vehicle["gun_min_pitch"] = static_cast<double>(snapshot.vehicle.gun_min_pitch);
    vehicle["gun_max_pitch"] = static_cast<double>(snapshot.vehicle.gun_max_pitch);
    vehicle["gun_min_yaw"] = static_cast<double>(snapshot.vehicle.gun_min_yaw);
    vehicle["gun_max_yaw"] = static_cast<double>(snapshot.vehicle.gun_max_yaw);
    vehicle["gun_pitch_rate"] = static_cast<double>(snapshot.vehicle.gun_pitch_rate);
    vehicle["gun_yaw_rate"] = static_cast<double>(snapshot.vehicle.gun_yaw_rate);
    vehicle["gunner_clip"] = String(snapshot.vehicle.gunner_clip.c_str());
    vehicle["enters"] = static_cast<int64_t>(snapshot.vehicle.enters);
    vehicle["exits"] = static_cast<int64_t>(snapshot.vehicle.exits);
    // W7.4 mounted-gun read-out (tail): the entered flag, clamped world aim,
    // recoil kick, fire origin/direction, fire census and the decoded weapon
    // effect/sound ids plus the W6.5 impact material mapping. gun_ammo -1 is
    // unlimited (the M60 rows ship no magazine); heat is unmodelled (no
    // authored column). The Godot side resolves the ids natively.
    vehicle["gun_entered"] = snapshot.vehicle.gun_entered;
    vehicle["gun_yaw"] = static_cast<double>(snapshot.vehicle.gun_yaw);
    vehicle["gun_pitch"] = static_cast<double>(snapshot.vehicle.gun_pitch);
    vehicle["gun_recoil"] = static_cast<double>(snapshot.vehicle.gun_recoil);
    vehicle["gun_muzzle"] = float_array(snapshot.vehicle.gun_muzzle);
    vehicle["gun_forward"] = float_array(snapshot.vehicle.gun_forward);
    vehicle["gun_shots"] = static_cast<int64_t>(snapshot.vehicle.gun_shots);
    vehicle["gun_cooldown_ticks"] = static_cast<int64_t>(snapshot.vehicle.gun_cooldown_ticks);
    vehicle["gun_ammo"] = static_cast<int64_t>(snapshot.vehicle.gun_ammo);
    vehicle["gun_weapon_id"] = static_cast<int64_t>(snapshot.vehicle.gun_weapon_id);
    vehicle["gun_weapon_name"] = String(snapshot.vehicle.gun_weapon_name.c_str());
    vehicle["gun_muzzle_effect"] = String(snapshot.vehicle.gun_muzzle_effect.c_str());
    vehicle["gun_fire_sound_id"] = static_cast<int64_t>(snapshot.vehicle.gun_fire_sound_id);
    vehicle["gun_impact_effect"] = String(snapshot.vehicle.gun_impact_effect.c_str());
    vehicle["gun_impact_sound_id"] = static_cast<int64_t>(snapshot.vehicle.gun_impact_sound_id);
    vehicle["gun_impact_material"] = static_cast<int64_t>(snapshot.vehicle.gun_impact_material);
    vehicle["gun_impact_material_name"] = string_from_view(just_godot::jc_surface_material_name(
        static_cast<just_godot::JcSurfaceMaterial>(snapshot.vehicle.gun_impact_material)));
    vehicle["gunner_pelvis_height"] = static_cast<double>(snapshot.vehicle.gunner_pelvis_height);
    // W7.3 drive read-out (tail): the attached Jolt vehicle handle, the
    // chassis pose/velocity and the native engine state. speed is |v|.
    vehicle["physics_active"] = snapshot.vehicle.physics.active;
    vehicle["physics_handle"] = static_cast<int64_t>(snapshot.vehicle.physics.world_handle);
    vehicle["chassis_position"] = float_array(snapshot.vehicle.physics.position);
    vehicle["chassis_velocity"] = float_array(snapshot.vehicle.physics.linear_velocity);
    vehicle["engine_rpm"] = static_cast<double>(snapshot.vehicle.physics.engine_rpm);
    vehicle["gear"] = static_cast<int64_t>(snapshot.vehicle.physics.current_gear);
    vehicle["speed"] = static_cast<double>(std::sqrt(
        snapshot.vehicle.physics.linear_velocity[0] * snapshot.vehicle.physics.linear_velocity[0] +
        snapshot.vehicle.physics.linear_velocity[1] * snapshot.vehicle.physics.linear_velocity[1] +
        snapshot.vehicle.physics.linear_velocity[2] * snapshot.vehicle.physics.linear_velocity[2]));
    vehicle["state_hash"] = static_cast<int64_t>(snapshot.vehicle.state_hash);

    // W7.5 vehicle route autopilot read-out (tail): the active/completed
    // flags, waypoint progress, retry/recovery counters, the last drive input
    // and the deterministic per-tick trace hash. Inert before the first route.
    Dictionary vehicle_route;
    vehicle_route["active"] = snapshot.vehicle_route.active;
    vehicle_route["completed"] = snapshot.vehicle_route.completed;
    vehicle_route["spawn_index"] = static_cast<int64_t>(snapshot.vehicle_route.vehicle);
    vehicle_route["waypoint"] = static_cast<int64_t>(snapshot.vehicle_route.waypoint);
    vehicle_route["waypoints"] = static_cast<int64_t>(snapshot.vehicle_route.waypoints);
    vehicle_route["retries"] = static_cast<int64_t>(snapshot.vehicle_route.retries);
    vehicle_route["recoveries"] = static_cast<int64_t>(snapshot.vehicle_route.recoveries);
    vehicle_route["waypoint_skips"] = static_cast<int64_t>(snapshot.vehicle_route.waypoint_skips);
    vehicle_route["stuck_count"] = static_cast<int64_t>(snapshot.vehicle_route.stuck_count);
    vehicle_route["reversing"] = snapshot.vehicle_route.reversing;
    vehicle_route["recovery_exhausted"] = snapshot.vehicle_route.recovery_exhausted;
    vehicle_route["recovery_climb"] = static_cast<double>(snapshot.vehicle_route.recovery_climb);
    vehicle_route["target"] = float_array(snapshot.vehicle_route.target);
    vehicle_route["distance"] = static_cast<double>(snapshot.vehicle_route.distance);
    vehicle_route["heading_error"] = static_cast<double>(snapshot.vehicle_route.heading_error);
    vehicle_route["target_speed"] = static_cast<double>(snapshot.vehicle_route.target_speed);
    Dictionary vehicle_route_input;
    vehicle_route_input["throttle"] = static_cast<double>(snapshot.vehicle_route.input.throttle);
    vehicle_route_input["steering"] = static_cast<double>(snapshot.vehicle_route.input.steering);
    vehicle_route_input["brake"] = static_cast<double>(snapshot.vehicle_route.input.brake);
    vehicle_route_input["handbrake"] = snapshot.vehicle_route.input.handbrake;
    vehicle_route["input"] = vehicle_route_input;
    vehicle_route["ticks"] = static_cast<int64_t>(snapshot.vehicle_route.ticks);
    vehicle_route["trace_hash"] = static_cast<int64_t>(snapshot.vehicle_route.trace_hash);
    vehicle_route["plan_hash"] = static_cast<int64_t>(snapshot.vehicle_route.plan_hash);
    vehicle_route["plan_retry_tier"] = static_cast<int64_t>(snapshot.vehicle_route.plan_retry_tier);
    vehicle_route["completions"] = static_cast<int64_t>(snapshot.vehicle_route.completions);
    vehicle_route["state_hash"] = static_cast<int64_t>(snapshot.vehicle_route.state_hash);

    // W5.3/W5.6 command state (tail): transient HUD/status flags (restore =
    // visible/vulnerable/sighted), the HUD subject, the FMV movie queue state
    // (W11 plays it) and the enable_actor application census.
    Dictionary command_state;
    command_state["hud_visible"] = snapshot.hud_visible;
    command_state["hud_subject"] = string_from_view(snapshot.hud_subject);
    command_state["rico_vulnerable"] = snapshot.rico_vulnerable;
    command_state["ai_sighted"] = snapshot.ai_sighted;
    command_state["movie_queue"] = static_cast<int64_t>(snapshot.movie_queue);
    command_state["movie_subject"] = string_from_view(snapshot.movie_subject);
    command_state["movie_playing"] = snapshot.movie_playing;
    command_state["enable_actor_requests"] = static_cast<int64_t>(snapshot.enable_actor_requests);
    command_state["enable_actor_applied"] = static_cast<int64_t>(snapshot.enable_actor_applied);
    command_state["enable_actor_unresolved"] =
        static_cast<int64_t>(snapshot.enable_actor_unresolved);
    command_state["actors_disabled"] = static_cast<int64_t>(snapshot.actors_disabled);

    // W5.4 sequencer read-outs (presentation-only; the Godot driver applies
    // the camera override and the fade). The camera matrix is the decoded
    // Matrix4x3 as 12 floats (empty when no camera entry is active).
    Dictionary sequence;
    sequence["active"] = snapshot.sequencer_active;
    sequence["entry_index"] = static_cast<int64_t>(snapshot.sequencer_entry_index);
    sequence["tick"] = static_cast<int64_t>(snapshot.sequencer_tick);
    sequence["events"] = static_cast<int64_t>(snapshot.sequencer_events);
    sequence["actions"] = static_cast<int64_t>(snapshot.sequencer_actions);
    Dictionary sequence_camera;
    sequence_camera["valid"] = snapshot.sequencer_camera;
    sequence_camera["name"] = string_from_view(snapshot.sequencer_camera_name);
    PackedFloat32Array camera_matrix;
    if (snapshot.sequencer_camera) {
        camera_matrix.resize(12);
        for (int i = 0; i < 12; ++i) {
            camera_matrix[i] = snapshot.sequencer_camera_matrix[static_cast<std::size_t>(i)];
        }
    }
    sequence_camera["matrix"] = camera_matrix;
    sequence["camera"] = sequence_camera;
    Dictionary sequence_fade;
    sequence_fade["active"] = snapshot.sequencer_fade;
    sequence_fade["to_black"] = snapshot.sequencer_fade_to_black;
    sequence_fade["alpha"] = static_cast<double>(snapshot.sequencer_fade_alpha);
    sequence["fade"] = sequence_fade;

    // W6 combat read-out (the HUD/presentation driver maps these; fixed
    // order). The muzzle effect and sound id stay the decoded ids; the
    // Godot side resolves them natively (labelled skip when absent).
    Dictionary combat;
    combat["weapon_id"] = static_cast<int64_t>(snapshot.combat.weapon_id);
    combat["weapon_name"] = string_from_view(snapshot.combat.weapon_name);
    combat["ammo"] = static_cast<int64_t>(snapshot.combat.ammo);
    combat["magazine"] = static_cast<int64_t>(snapshot.combat.magazine);
    combat["reloading"] = snapshot.combat.reloading;
    combat["reload_ticks_left"] = static_cast<int64_t>(snapshot.combat.reload_ticks_left);
    combat["cooldown_ticks_left"] = static_cast<int64_t>(snapshot.combat.cooldown_ticks_left);
    combat["aiming"] = snapshot.combat.aiming;
    combat["zoom"] = snapshot.combat.zoom;
    combat["zoom_fov"] = static_cast<double>(snapshot.combat.zoom_fov);
    combat["shots"] = static_cast<int64_t>(snapshot.combat.shots);
    combat["shot_sequence"] = static_cast<int64_t>(snapshot.combat.shot_sequence);
    combat["last_hit_kind"] = static_cast<int64_t>(snapshot.combat.last_hit_kind);
    combat["last_hit_id"] = static_cast<int64_t>(snapshot.combat.last_hit_id);
    combat["last_hit_distance"] = static_cast<double>(snapshot.combat.last_hit_distance);
    combat["last_muzzle_effect"] = string_from_view(snapshot.combat.last_muzzle_effect);
    combat["last_fire_sound_id"] = static_cast<int64_t>(snapshot.combat.last_fire_sound_id);
    combat["health"] = static_cast<double>(snapshot.combat.health);
    combat["max_health"] = static_cast<double>(snapshot.combat.max_health);
    combat["armour"] = static_cast<double>(snapshot.combat.armour);
    combat["dead"] = snapshot.combat.dead;
    combat["deaths"] = static_cast<int64_t>(snapshot.combat.deaths);
    combat["destroyed_actors"] = static_cast<int64_t>(snapshot.combat.destroyed_actors);
    combat["last_destroyed_spawn_index"] =
        static_cast<int64_t>(snapshot.combat.last_destroyed_spawn_index);
    combat["last_destroyed_lod"] = string_from_view(snapshot.combat.last_destroyed_lod);
    combat["state_hash"] = static_cast<int64_t>(snapshot.combat.state_hash);

    // W6.4 agent AI read-out: census, per-state counts and minimal rows in
    // ascending spawn-index order (the presentation driver maps activity to
    // the animation vocabulary and facing).
    Dictionary agents;
    agents["managed"] = static_cast<int64_t>(snapshot.agents.managed);
    agents["dead"] = static_cast<int64_t>(snapshot.agents.dead);
    agents["over_budget"] = static_cast<int64_t>(snapshot.agents.over_budget);
    Array state_counts;
    for (const std::size_t count : snapshot.agents.state_counts) {
        state_counts.push_back(static_cast<int64_t>(count));
    }
    agents["state_counts"] = state_counts;
    Array agent_rows;
    for (const just_godot::JCAgentSnapshotRow &row : snapshot.agents.rows) {
        Dictionary entry;
        entry["spawn_index"] = static_cast<int64_t>(row.spawn_index);
        entry["activity"] = static_cast<int64_t>(row.activity);
        entry["activity_name"] = string_from_view(just_godot::jc_agent_activity_name(
            static_cast<just_godot::JcAgentActivity>(row.activity)));
        entry["faction"] = static_cast<int64_t>(row.faction);
        entry["faction_name"] = string_from_view(just_godot::jc_faction_name(row.faction));
        entry["aim_yaw"] = static_cast<double>(row.aim_yaw);
        entry["aim_pitch"] = static_cast<double>(row.aim_pitch);
        entry["moving"] = row.moving;
        entry["firing"] = row.firing;
        entry["health"] = static_cast<double>(row.health);
        entry["anim_state"] = static_cast<int64_t>(row.anim_state);
        entry["anim_state_name"] = string_from_view(
            just_godot::jc_anim_state_name(static_cast<just_godot::JcAnimState>(row.anim_state)));
        entry["anim_time"] = static_cast<double>(row.anim_time);
        agent_rows.push_back(entry);
    }
    agents["rows"] = agent_rows;
    agents["state_hash"] = static_cast<int64_t>(snapshot.agents.state_hash);

    // W6.5 projectile read-out: census, counters, the last material impact and
    // one minimal row per live projectile in ascending id order.
    Dictionary projectiles;
    projectiles["live"] = static_cast<int64_t>(snapshot.projectiles.live);
    projectiles["next_id"] = static_cast<int64_t>(snapshot.projectiles.next_id);
    projectiles["grenades_enabled"] = snapshot.projectiles.grenades_enabled;
    projectiles["spawned"] = static_cast<int64_t>(snapshot.projectiles.spawned);
    projectiles["refused"] = static_cast<int64_t>(snapshot.projectiles.refused);
    projectiles["impacts"] = static_cast<int64_t>(snapshot.projectiles.impacts);
    projectiles["explosions"] = static_cast<int64_t>(snapshot.projectiles.explosions);
    projectiles["expired"] = static_cast<int64_t>(snapshot.projectiles.expired);
    projectiles["last_impact_effect"] = string_from_view(snapshot.projectiles.last_impact_effect);
    projectiles["last_impact_sound_id"] =
        static_cast<int64_t>(snapshot.projectiles.last_impact_sound_id);
    Array projectile_rows;
    for (const just_godot::JCProjectileSnapshotRow &row : snapshot.projectiles.rows) {
        Dictionary entry;
        entry["id"] = static_cast<int64_t>(row.id);
        entry["kind"] = static_cast<int64_t>(row.kind);
        entry["kind_name"] = string_from_view(just_godot::jc_projectile_kind_name(
            static_cast<just_godot::JcProjectileKind>(row.kind)));
        entry["placement"] = static_cast<int64_t>(row.placement);
        entry["placement_name"] = string_from_view(just_godot::jc_explosive_placement_name(
            static_cast<just_godot::JcExplosivePlacement>(row.placement)));
        entry["weapon_id"] = static_cast<int64_t>(row.weapon_id);
        entry["position"] = float_array(row.position);
        entry["velocity"] = float_array(row.velocity);
        entry["travel"] = static_cast<double>(row.travel);
        entry["ticks"] = static_cast<int64_t>(row.ticks);
        entry["fuse_ticks_left"] = static_cast<int64_t>(row.fuse_ticks_left);
        entry["area_radius"] = static_cast<double>(row.area_radius);
        projectile_rows.push_back(entry);
    }
    projectiles["rows"] = projectile_rows;
    projectiles["state_hash"] = static_cast<int64_t>(snapshot.projectiles.state_hash);

    // W6.6 ragdoll read-out: one row per death ragdoll (ascending spawn index)
    // with the pure-pose hash the presentation can match against its bones.
    Dictionary ragdolls;
    ragdolls["count"] = static_cast<int64_t>(snapshot.ragdolls.count);
    ragdolls["active"] = static_cast<int64_t>(snapshot.ragdolls.active);
    Array ragdoll_rows;
    for (const just_godot::JCRagdollSnapshotRow &row : snapshot.ragdolls.rows) {
        Dictionary entry;
        entry["spawn_index"] = static_cast<int64_t>(row.spawn_index);
        entry["logical_index"] = static_cast<int64_t>(row.logical_index);
        entry["active"] = row.active;
        entry["pose_hash"] = static_cast<int64_t>(row.pose_hash);
        Array part_rows;
        for (const just_godot::JCRagdollSnapshotPart &part : row.parts) {
            Dictionary part_entry;
            part_entry["position"] = float_array(part.position);
            Array rotation;
            for (const float value : part.rotation) {
                rotation.push_back(static_cast<double>(value));
            }
            part_entry["rotation"] = rotation;
            part_rows.push_back(part_entry);
        }
        entry["parts"] = part_rows;
        ragdoll_rows.push_back(entry);
    }
    ragdolls["rows"] = ragdoll_rows;
    ragdolls["state_hash"] = static_cast<int64_t>(snapshot.ragdolls.state_hash);

    // W8.1 floating-body read-out: one row per registry floating body
    // (ascending spawn index) with the pure authority pose/velocities and the
    // aggregate canonical hash.
    Dictionary floating_bodies;
    floating_bodies["count"] = static_cast<int64_t>(snapshot.floating_bodies.count);
    floating_bodies["active"] = static_cast<int64_t>(snapshot.floating_bodies.active);
    Array floating_rows;
    for (const just_godot::JCFloatingBodySnapshotRow &row : snapshot.floating_bodies.rows) {
        Dictionary entry;
        entry["spawn_index"] = static_cast<int64_t>(row.vehicle);
        entry["active"] = row.active;
        entry["world_handle"] = static_cast<int64_t>(row.world_handle);
        entry["position"] = float_array(row.position);
        Array rotation;
        for (const float value : row.rotation) {
            rotation.push_back(static_cast<double>(value));
        }
        entry["rotation"] = rotation;
        entry["linear_velocity"] = float_array(row.linear_velocity);
        entry["angular_velocity"] = float_array(row.angular_velocity);
        entry["damp_val"] = static_cast<double>(row.damp_val);
        entry["sum_volume"] = static_cast<double>(row.sum_volume);
        entry["ticks"] = static_cast<int64_t>(row.ticks);
        entry["state_hash"] = static_cast<int64_t>(row.state_hash);
        floating_rows.push_back(entry);
    }
    floating_bodies["rows"] = floating_rows;
    floating_bodies["state_hash"] = static_cast<int64_t>(snapshot.floating_bodies.state_hash);

    // W8.3 water contact presentation: the extracted events with their kind
    // names, positions, intensities, sources and deterministic seeds, the
    // per-kind counts and the block's canonical hash. The Godot driver
    // (godot/scripts/water_fx.gd) maps each event to a particle one-shot and an
    // optional splash sound; this block never mutates the simulation.
    Dictionary water_fx;
    water_fx["count"] = static_cast<int64_t>(snapshot.water_fx.count);
    Array water_kind_counts;
    for (const std::size_t kind_count : snapshot.water_fx.kind_counts) {
        water_kind_counts.push_back(static_cast<int64_t>(kind_count));
    }
    water_fx["kind_counts"] = water_kind_counts;
    Array water_events;
    for (const just_godot::JcWaterFxEvent &event : snapshot.water_fx.events) {
        Dictionary entry;
        entry["kind"] = static_cast<int64_t>(event.kind);
        entry["kind_name"] = string_from_view(just_godot::jc_water_fx_kind_name(event.kind));
        entry["tick"] = static_cast<int64_t>(event.tick);
        entry["position"] = float_array(event.position);
        entry["intensity"] = static_cast<double>(event.intensity);
        entry["source"] = static_cast<int64_t>(event.source);
        entry["seed"] = static_cast<int64_t>(event.seed);
        water_events.push_back(entry);
    }
    water_fx["events"] = water_events;
    water_fx["state_hash"] = static_cast<int64_t>(snapshot.water_fx.state_hash);

    Dictionary result;
    result["tick"] = static_cast<int64_t>(snapshot.tick);
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(snapshot.flow));
    result["substates"] = static_cast<int64_t>(snapshot.substates);
    result["player"] = player;
    result["anim"] = anim;
    result["flight"] = flight;
    result["water"] = water;
    result["vehicle"] = vehicle;
    result["vehicle_route"] = vehicle_route;
    result["command_state"] = command_state;
    result["sequence"] = sequence;
    result["combat"] = combat;
    result["agents"] = agents;
    result["projectiles"] = projectiles;
    result["ragdolls"] = ragdolls;
    result["floating_bodies"] = floating_bodies;
    result["water_fx"] = water_fx;
    result["mission"] = mission_hud_dictionary(snapshot.mission_hud);
    result["mission_active"] = snapshot.mission_active;
    result["mission_state_hash"] = static_cast<int64_t>(snapshot.mission_state_hash);
    result["objectives_active"] = static_cast<int64_t>(snapshot.objectives_active);
    result["objectives_satisfied"] = static_cast<int64_t>(snapshot.objectives_satisfied);
    result["current_objective_key"] = string_from_view(snapshot.current_objective_key);
    result["actors"] = static_cast<int64_t>(snapshot.actors);
    result["chunk_live"] = static_cast<int64_t>(snapshot.chunk_live);
    result["checkpoints_served"] = static_cast<int64_t>(snapshot.checkpoints_served);
    result["checkpoints_pending"] = static_cast<int64_t>(snapshot.checkpoints_pending);
    result["state_hash"] = static_cast<int64_t>(snapshot.state_hash);
    return result;
}

// PackedByteArray -> std::span<const uint8_t> (the empty-array-safe pattern
// the other bridges use).
std::span<const std::uint8_t> byte_span(const PackedByteArray &bytes) {
    if (bytes.size() <= 0) {
        return std::span<const std::uint8_t>{};
    }
    return std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()));
}

// std::vector<uint8_t> -> PackedByteArray (the same copy pattern as the
// texture bridge).
PackedByteArray packed_from_bytes(const std::vector<std::uint8_t> &bytes) {
    PackedByteArray array;
    if (bytes.empty()) {
        return array;
    }
    array.resize(static_cast<int64_t>(bytes.size()));
    std::memcpy(array.ptrw(), bytes.data(), bytes.size());
    return array;
}

// The {disposition, flow, error} result base shared by every flow method
// ("flow" is "" without a session).
Dictionary flow_result(just_godot::JCGameSession *session) {
    Dictionary result;
    result["flow"] =
        session != nullptr
            ? string_from_view(just_godot::jc_game_flow_state_name(session->flow_state()))
            : String();
    result["error"] = Dictionary();
    return result;
}

// Attaches the structured error and the "error" disposition to a result.
Dictionary with_error(Dictionary result, const just_godot::JCError &error) {
    result["disposition"] = String("error");
    result["error"] = make_error_dictionary(error);
    return result;
}

// Builds the W1.1 "content" field for boot() and the content methods:
// {disposition, root, archive_directory, record_count, arc_count, cache_key,
// error} in fixed field order. `content` is null for the "skipped" and
// "error" dispositions (the zeroed shape); `error` attaches the structured
// error for the "error" disposition.
Dictionary content_field(const just_godot::JCGameContent *content, const char *disposition,
                         const just_godot::JCError *error = nullptr) {
    Dictionary result;
    result["disposition"] = String(disposition);
    result["root"] = content != nullptr ? string_from_view(content->root().string()) : String();
    result["archive_directory"] =
        content != nullptr ? string_from_view(content->archive_directory().string()) : String();
    result["record_count"] = content != nullptr ? static_cast<int64_t>(content->record_count())
                                                : static_cast<int64_t>(0);
    result["arc_count"] =
        content != nullptr ? static_cast<int64_t>(content->arc_count()) : static_cast<int64_t>(0);
    result["cache_key"] =
        content != nullptr ? string_from_view(content->cache_key_text()) : String();
    result["error"] = error != nullptr ? make_error_dictionary(*error) : Dictionary();
    return result;
}

// Builds the W1.3 terrain plan Dictionary (fixed field order) from a pure
// TerrainWorldPlan: heightfield summary, collision layout + byte hash, drawn
// patch request, rect, chunk enumeration, water level and the canonical hash.
// u64 hashes cross as int64 bit patterns (equality is what matters — the
// same policy state_hash() uses). No Godot resources are created here.
Dictionary terrain_plan_dictionary(const just_godot::TerrainWorldPlan &plan) {
    Dictionary plan_dict;
    plan_dict["record_id"] = static_cast<int64_t>(plan.record_id);
    plan_dict["grid_width"] = static_cast<int64_t>(plan.grid_width);
    plan_dict["grid_height"] = static_cast<int64_t>(plan.grid_height);
    plan_dict["sample_count"] = static_cast<int64_t>(static_cast<std::uint64_t>(plan.grid_width) *
                                                     static_cast<std::uint64_t>(plan.grid_height));
    plan_dict["origin_x"] = plan.origin_x;
    plan_dict["origin_z"] = plan.origin_z;
    plan_dict["cell_size"] = plan.cell_size;
    plan_dict["heights_hash"] = static_cast<int64_t>(plan.heights_hash);

    // Collision (decision D1: the byte-quantized, 2x-resampled grid).
    Dictionary collision;
    collision["sample_count"] = static_cast<int64_t>(plan.collision.sample_count);
    collision["node_spacing"] = plan.collision.node_spacing;
    Array jolt_offset;
    for (const float component : plan.collision.jolt_offset)
        jolt_offset.append(component);
    collision["jolt_offset"] = jolt_offset;
    Array terrain_origin;
    for (const float component : plan.collision.terrain_origin)
        terrain_origin.append(component);
    collision["terrain_origin"] = terrain_origin;
    Array scene_origin;
    for (const float component : plan.collision.scene_origin)
        scene_origin.append(component);
    collision["scene_origin"] = scene_origin;
    collision["max_quantization_error"] = plan.collision.max_quantization_error;
    collision["byte_hash"] = static_cast<int64_t>(plan.collision_byte_hash);
    plan_dict["collision"] = collision;

    // Drawn patch request (the u16 drawn path; JCTerrainBridge materializes
    // it from the same heightfield bytes). vertex/triangle counts follow the
    // patch contract: (w+1)*(h+1) vertices, w*h*2 triangles.
    Dictionary drawn;
    drawn["patch_origin_x"] = static_cast<int64_t>(plan.patch_origin_x);
    drawn["patch_origin_z"] = static_cast<int64_t>(plan.patch_origin_z);
    drawn["patch_width"] = static_cast<int64_t>(plan.patch_width);
    drawn["patch_height"] = static_cast<int64_t>(plan.patch_height);
    drawn["origin_world_x"] = plan.origin_x + plan.patch_origin_x * plan.cell_size;
    drawn["origin_world_z"] = plan.origin_z + plan.patch_origin_z * plan.cell_size;
    drawn["source_slot"] =
        string_from_view(just_godot::jc_terrain_source_slot_name(plan.drawn_slot));
    drawn["vertex_count"] =
        static_cast<int64_t>((static_cast<std::uint64_t>(plan.patch_width) + 1) *
                             (static_cast<std::uint64_t>(plan.patch_height) + 1));
    drawn["triangle_count"] =
        static_cast<int64_t>(static_cast<std::uint64_t>(plan.patch_width) *
                             static_cast<std::uint64_t>(plan.patch_height) * 2);
    drawn["diagonal"] = string_from_view(just_godot::kTerrainPatchDiagonal);
    plan_dict["drawn"] = drawn;

    // Rect + chunk enumeration (W2.2 consumes the chunk list).
    Dictionary rect_dict;
    rect_dict["valid"] = plan.rect_valid;
    rect_dict["first_sample_x"] = static_cast<int64_t>(plan.rect.first_sample_x);
    rect_dict["first_sample_z"] = static_cast<int64_t>(plan.rect.first_sample_z);
    rect_dict["last_sample_x"] = static_cast<int64_t>(plan.rect.last_sample_x);
    rect_dict["last_sample_z"] = static_cast<int64_t>(plan.rect.last_sample_z);
    rect_dict["min_world_x"] = plan.rect.min_world_x;
    rect_dict["min_world_z"] = plan.rect.min_world_z;
    rect_dict["max_world_x"] = plan.rect.max_world_x;
    rect_dict["max_world_z"] = plan.rect.max_world_z;
    rect_dict["position_count"] = static_cast<int64_t>(plan.rect.position_count);
    plan_dict["rect"] = rect_dict;

    Array chunks;
    for (const just_godot::TerrainWorldChunkRef &chunk : plan.chunks) {
        Dictionary chunk_dict;
        chunk_dict["index"] = static_cast<int64_t>(chunk.index);
        chunk_dict["col"] = static_cast<int64_t>(chunk.col);
        chunk_dict["row"] = static_cast<int64_t>(chunk.row);
        chunk_dict["min_world_x"] = chunk.min_world_x;
        chunk_dict["min_world_z"] = chunk.min_world_z;
        chunk_dict["max_world_x"] = chunk.max_world_x;
        chunk_dict["max_world_z"] = chunk.max_world_z;
        chunks.append(chunk_dict);
    }
    plan_dict["chunks"] = chunks;
    plan_dict["chunk_count"] = static_cast<int64_t>(plan.chunks.size());
    plan_dict["water_level"] = plan.water_level;
    plan_dict["canonical_hash"] = static_cast<int64_t>(plan.canonical_hash);
    return plan_dict;
}

// The "terrain" field of a load_terrain result: {attached, body,
// collision_body}. `body` is -1 when no collision body exists (no physics
// world attached at attach_terrain time).
Dictionary terrain_result_fields(just_godot::JCGameSession *session) {
    Dictionary terrain;
    const bool attached = session != nullptr && session->terrain_attached();
    const std::uint32_t body =
        session != nullptr ? session->terrain_body() : just_godot::kJCTerrainNoBody;
    terrain["attached"] = attached;
    terrain["body"] = body == just_godot::kJCTerrainNoBody ? static_cast<int64_t>(-1)
                                                           : static_cast<int64_t>(body);
    terrain["collision_body"] = attached && body != just_godot::kJCTerrainNoBody;
    return terrain;
}

// --- W1.4 mission world helpers -------------------------------------------------

using BlobEntry = std::pair<std::string, std::vector<std::uint8_t>>;

// Finds one `.blo` payload in the archive index by case-insensitive basename
// (the mapping report's scene/extra names are basenames). nullptr when absent.
const BlobEntry *find_blob(const just_godot::JCWorldArchiveIndex &index,
                           std::string_view basename) {
    const std::string key = just_godot::ascii_lower(basename);
    for (const BlobEntry &entry : index.blobs) {
        if (just_godot::ascii_lower(just_godot::path_basename(entry.first)) == key) {
            return &entry;
        }
    }
    return nullptr;
}

// Bounded read of one indexed asset (.lod/.rbm/.cgd) by basename through the
// archive index + ArchiveReader::read_entry_bounded. Errors (out_of_range)
// when the basename has no entry — a labelled miss, never fabricated.
just_godot::JCResult<std::vector<std::uint8_t>>
read_asset_bytes(const std::shared_ptr<just_godot::ArchiveReader> &reader,
                 const just_godot::JCWorldArchiveIndex &index, std::string_view basename) {
    using Res = just_godot::JCResult<std::vector<std::uint8_t>>;
    const auto it = index.assets.find(just_godot::ascii_lower(basename));
    if (it == index.assets.end()) {
        return Res::err(
            just_godot::JCError{just_godot::JCErrorCode::out_of_range, "game_bridge", 0,
                                "no archive entry matches '" + std::string(basename) + "'"});
    }
    const std::span<const just_godot::PcTabRecord> records = reader->table().records();
    if (it->second.record_index >= records.size()) {
        // Defensive: the index was built from this reader's table.
        return Res::err(just_godot::JCError{just_godot::JCErrorCode::malformed, "game_bridge", 0,
                                            "the world archive index references a record past the "
                                            "table end"});
    }
    return reader->read_entry_bounded(records[it->second.record_index], it->second.name);
}

// The W1.4 mapping report Dictionary (fixed field order): the
// jc_map_mission_world report fields + the reference report text + the
// canonical hash.
Dictionary mapping_report_dictionary(const just_godot::MissionWorldMapReport &report) {
    Dictionary result;
    result["mission_id"] = string_from_view(report.mission_id);
    result["scene"] = string_from_view(report.scene);
    result["fallback"] = report.fallback;
    result["note"] = string_from_view(report.note);
    Dictionary match;
    match["resolved"] = report.match.resolved;
    match["entry"] = string_from_view(report.match.entry);
    match["distance"] = report.match.distance;
    match["matched_positions"] = static_cast<int64_t>(report.match.matched_positions);
    match["source"] = string_from_view(report.match.source);
    match["instance_count"] = static_cast<int64_t>(report.match.instance_count);
    result["match"] = match;
    Dictionary terrain;
    terrain["valid"] = report.terrain.valid;
    terrain["first_sample_x"] = static_cast<int64_t>(report.terrain.first_sample_x);
    terrain["first_sample_z"] = static_cast<int64_t>(report.terrain.first_sample_z);
    terrain["last_sample_x"] = static_cast<int64_t>(report.terrain.last_sample_x);
    terrain["last_sample_z"] = static_cast<int64_t>(report.terrain.last_sample_z);
    terrain["min_world_x"] = report.terrain.min_world_x;
    terrain["min_world_z"] = report.terrain.min_world_z;
    terrain["max_world_x"] = report.terrain.max_world_x;
    terrain["max_world_z"] = report.terrain.max_world_z;
    terrain["position_count"] = static_cast<int64_t>(report.terrain.position_count);
    result["terrain"] = terrain;
    result["query_positions"] = static_cast<int64_t>(report.query_positions);
    result["indexed_points"] = static_cast<int64_t>(report.indexed_points);
    result["indexed_containers"] = static_cast<int64_t>(report.indexed_containers);
    result["attach_scoped"] = report.attach_scoped;
    Array extras;
    for (const std::string &extra : report.extra_world_specs) {
        extras.push_back(string_from_view(extra));
    }
    result["extra_world_specs"] = extras;
    result["include_cgd_placements"] = report.include_cgd_placements;
    result["cgd_fallback"] = report.cgd_fallback;
    Array cgd_specs;
    for (const std::string &spec : report.cgd_specs) {
        cgd_specs.push_back(string_from_view(spec));
    }
    result["cgd_specs"] = cgd_specs;
    result["report_text"] = string_from_view(just_godot::jc_mission_world_map_report(report));
    result["canonical_hash"] = static_cast<int64_t>(report.canonical_hash);
    return result;
}

// The W1.4 spawn points Dictionary (fixed field order): one entry per spawn
// point in root order (the mission definition's object order — the same
// order the mapping scored), with the per-kind and deferred counts.
Dictionary spawn_points_dictionary(const std::vector<just_godot::JCSpawnPointRef> &points) {
    Dictionary result;
    std::size_t agents = 0;
    std::size_t vehicles = 0;
    std::size_t objects = 0;
    std::size_t deferred = 0;
    Array entries;
    for (const just_godot::JCSpawnPointRef &point : points) {
        Dictionary entry;
        entry["object_index"] = static_cast<int64_t>(point.object_index);
        entry["spawn_index"] = static_cast<int64_t>(point.spawn_index);
        entry["kind"] = string_from_view(just_godot::jc_actor_kind_name(point.kind));
        entry["template_reference"] = string_from_view(point.template_reference);
        entry["deferred"] = point.deferred;
        entry["has_transform"] = point.has_transform;
        Array position;
        position.push_back(point.transform.position.x);
        position.push_back(point.transform.position.y);
        position.push_back(point.transform.position.z);
        entry["position"] = position;
        entry["yaw"] = point.transform.yaw;
        Array tokens;
        for (const std::string &token : point.trigger_tokens) {
            tokens.push_back(string_from_view(token));
        }
        entry["trigger_tokens"] = tokens;
        entries.push_back(entry);
        switch (point.kind) {
        case just_godot::ActorKind::agent:
            ++agents;
            break;
        case just_godot::ActorKind::vehicle:
            ++vehicles;
            break;
        case just_godot::ActorKind::object:
            ++objects;
            break;
        }
        if (point.deferred) {
            ++deferred;
        }
    }
    result["total"] = static_cast<int64_t>(points.size());
    result["agents"] = static_cast<int64_t>(agents);
    result["vehicles"] = static_cast<int64_t>(vehicles);
    result["objects"] = static_cast<int64_t>(objects);
    result["deferred"] = static_cast<int64_t>(deferred);
    result["points"] = entries;
    return result;
}

// One structured bridge-level skip entry: {what, name, reason}.
Dictionary skip_entry(const char *what, const std::string &name, const std::string &reason) {
    Dictionary entry;
    entry["what"] = String(what);
    entry["name"] = String(name.c_str());
    entry["reason"] = String(reason.c_str());
    return entry;
}

} // namespace

JCGameBridge::JCGameBridge() {
    // Fixed reserves above the shipped census (416 .sab / 219 .sob, docs
    // section 9): the bank provider holds spans over these vectors, so no
    // element may ever move after it exists. Inner payload buffers are stable
    // across outer reallocation, hence only the parsed vectors need reserves.
    audio_sabs_.reserve(512);
    audio_sobs_.reserve(256);
}

JCGameBridge::~JCGameBridge() {
    // Defensive detach: the session (still alive during the destructor body;
    // member destruction follows in reverse declaration order — session_
    // before streaming_) must not keep pointing at the streaming stack's
    // streamer once this bridge starts dying. stop_streaming() is the normal
    // path; this only covers a bridge destroyed while a stack is active.
    if (session_ != nullptr && streaming_.is_valid()) {
        session_->attach_chunk_streamer(nullptr);
    }
}

Dictionary JCGameBridge::boot(const String &install_root) {
    if (session_ != nullptr) {
        return with_error(flow_result(session_.get()),
                          bridge_error("boot: the session is already booted"));
    }
    install_root_ = string_to_view(install_root);
    auto created = just_godot::JCGameSession::create();
    if (!created.has_value()) {
        // Forwarded verbatim (the default spawn (0, 0, 0) is finite, so this
        // is unreachable on valid builds; kept total per the contract).
        Dictionary result = flow_result(nullptr);
        result["install_root"] = install_root;
        return with_error(result, created.error());
    }
    session_ = std::move(created.value());
    // W10: the audio director is created on first use (ensure_audio), not at
    // boot: banks load into the library before the provider's spans exist.
    // start_mission attaches it before the session builds its command
    // realizer, so the W5.6 routing contract is unchanged.
    Dictionary result = flow_result(session_.get());
    result["install_root"] = install_root;
    // W1.1: when the root resolves, open the archive content service and
    // attach the spawn realizer's resolver so missions started from this
    // session resolve `.ee`/`.lod`/`.rbm` from the real archive (the
    // session's attach contract: before start_mission). An empty root keeps
    // the boot-without-installation contract (the session needs no assets);
    // a failed open is reported in the "content" field and never fails boot.
    Dictionary content_result;
    if (install_root_.empty()) {
        content_result = content_field(nullptr, "skipped");
    } else {
        auto opened = just_godot::JCGameContent::open(std::filesystem::path(install_root_));
        if (opened.has_value()) {
            content_ = std::make_unique<just_godot::JCGameContent>(std::move(opened.value()));
            session_->attach_asset_resolver(*content_->archive_resolver());
            content_result = content_field(content_.get(), "ok");
        } else {
            content_result = content_field(nullptr, "error", &opened.error());
        }
    }
    result["content"] = content_result;
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::register_mission(const String &mission_id,
                                          const PackedByteArray &payload) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("register_mission: boot() has not run"));
    }
    const std::string id = string_to_view(mission_id);
    if (id.empty()) {
        return with_error(result, bridge_error("register_mission: the mission id is empty"));
    }
    if (missions_.contains(id)) {
        return with_error(result, bridge_error("register_mission: duplicate mission id '" + id +
                                               "' (never overwritten)"));
    }
    const std::span<const std::uint8_t> input = byte_span(payload);
    auto parsed = just_godot::jc_parse_mission(input, "mission");
    if (!parsed.has_value()) {
        // Fail fast: the parse error passes through unchanged and nothing is
        // stored (no partial registration).
        return with_error(result, parsed.error());
    }
    missions_.emplace(id, std::vector<std::uint8_t>(input.begin(), input.end()));
    result["disposition"] = String("ok");
    return result;
}

JCResult<const std::vector<std::uint8_t> *>
JCGameBridge::mission_payload_for(const std::string &id) {
    const auto registered = missions_.find(id);
    if (registered != missions_.end()) {
        return JCResult<const std::vector<std::uint8_t> *>::ok(&registered->second);
    }
    const just_godot::MissionCatalogEntry *entry = shipped_catalog_.find(id);
    if (entry == nullptr) {
        return JCResult<const std::vector<std::uint8_t> *>::err(just_godot::JCError{
            just_godot::JCErrorCode::out_of_range, "game_bridge", 0,
            "unknown mission id '" + id + "' (not in the shipped catalog and not registered)"});
    }
    if (content_ == nullptr) {
        return JCResult<const std::vector<std::uint8_t> *>::err(just_godot::JCError{
            just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
            "mission '" + id + "' (" + entry->archive_name +
                ") needs the content service (boot with an install root or call content_open)"});
    }
    auto resolved = shipped_catalog_.resolve_mission(id, *content_->archive_reader());
    if (!resolved.has_value()) {
        return JCResult<const std::vector<std::uint8_t> *>::err(resolved.error());
    }
    // Cache exactly like a registration: the same id can start again and
    // build_mission_world finds the bytes without a second archive read.
    const auto stored = missions_.emplace(id, std::move(resolved.value()));
    return JCResult<const std::vector<std::uint8_t> *>::ok(&stored.first->second);
}

Dictionary JCGameBridge::start_mission(const String &mission_id) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("start_mission: boot() has not run"));
    }
    const std::string id = string_to_view(mission_id);
    const auto payload = mission_payload_for(id);
    if (!payload.has_value()) {
        // A miss is a structured error naming the id — never fabricated.
        return with_error(result, payload.error());
    }
    auto parsed = just_godot::jc_parse_mission(
        std::span<const std::uint8_t>(payload.value()->data(), payload.value()->size()), "mission");
    if (!parsed.has_value()) {
        // Unreachable for registered bytes (registration parsed them), but
        // total per the contract.
        return with_error(result, parsed.error());
    }
    // W5.4: register the mission's .seq timelines before the session starts
    // (the sequencer may start on the first mission tick).
    const std::size_t sequences = register_mission_sequences(parsed.value());
    // W10: the audio director must exist before start_mission builds the
    // command realizer; banks loaded until now are locked into it.
    ensure_audio();
    auto started = session_->start_mission(std::move(parsed.value()));
    if (!started.has_value()) {
        return with_error(result, started.error());
    }
    // W10.4: expose every loaded `.sob` object as a name-resolved mapping so
    // the mission's play_audio/start_music subjects resolve through the bank
    // library (no bank slot has to be authored for a mission).
    audio_mappings_registered_ = register_mission_audio_mappings();
    // W1.6: the new mission built a new spawn sink — the realized-entry
    // count restarts (realize_pending_spawns realizes the fresh report).
    realized_spawn_entries_ = 0;
    current_mission_id_ = id; // slot metadata (W11.6)
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(started.value()));
    result["sequences"] = static_cast<int64_t>(sequences);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::start_mission_bytes(const PackedByteArray &payload) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("start_mission_bytes: boot() has not run"));
    }
    auto parsed = just_godot::jc_parse_mission(byte_span(payload), "mission");
    if (!parsed.has_value()) {
        return with_error(result, parsed.error());
    }
    // W5.4: register the mission's .seq timelines before the session starts.
    const std::size_t sequences = register_mission_sequences(parsed.value());
    ensure_audio();
    auto started = session_->start_mission(std::move(parsed.value()));
    if (!started.has_value()) {
        return with_error(result, started.error());
    }
    audio_mappings_registered_ = register_mission_audio_mappings();
    // W1.6: the new mission built a new spawn sink — see start_mission.
    realized_spawn_entries_ = 0;
    current_mission_id_.clear(); // the bytes path has no registered id (W11.6)
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(started.value()));
    result["sequences"] = static_cast<int64_t>(sequences);
    result["disposition"] = String("ok");
    return result;
}

std::size_t JCGameBridge::register_mission_sequences(const just_godot::MissionDefinition &mission) {
    if (content_ == nullptr || session_ == nullptr) {
        return 0;
    }
    std::size_t registered = 0;
    for (const just_godot::MissionObject &object : mission.objects) {
        if (!object.sequencer.has_value() || !object.sequencer->sequence_file.has_value()) {
            continue;
        }
        const std::string &name = *object.sequencer->sequence_file;
        if (name.empty()) {
            continue;
        }
        const auto attempt = [this, &name](const std::string &lookup) {
            const auto resolved = content_->resolve(lookup);
            if (!resolved.has_value() || !resolved.value().has_value() ||
                resolved.value()->empty()) {
                return false;
            }
            const std::vector<std::uint8_t> &data = *resolved.value();
            return session_
                ->register_sequence(name, std::span<const std::uint8_t>(data.data(), data.size()))
                .has_value();
        };
        if (attempt(name)) {
            ++registered;
        } else if (!name.ends_with(".seq") && attempt(name + ".seq")) {
            ++registered;
        }
    }
    return registered;
}

Dictionary JCGameBridge::step_input(const Dictionary &frame) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("step_input: boot() has not run"));
    }
    const just_godot::JCInputFrame quantized =
        just_godot::jc_quantize_input_frame(sample_from_dictionary(frame));
    auto stepped = session_->step(quantized);
    if (!stepped.has_value()) {
        return with_error(result, stepped.error());
    }
    result["snapshot"] = snapshot_dictionary(stepped.value());
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::step_input_bytes(const PackedByteArray &frame) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("step_input_bytes: boot() has not run"));
    }
    const std::span<const std::uint8_t> input = byte_span(frame);
    if (input.size() != just_godot::kJCReplayFrameSize) {
        return with_error(result, just_godot::JCError{
                                      just_godot::JCErrorCode::malformed, "game_bridge",
                                      static_cast<just_godot::JCOffset>(input.size()),
                                      "step_input_bytes: the frame is not exactly 8 replay bytes"});
    }
    auto unpacked = just_godot::jc_unpack_input_frames(input);
    if (!unpacked.has_value() || unpacked.value().empty()) {
        // Unreachable for an exactly-8-byte input; total per the contract.
        return with_error(result, unpacked.has_value()
                                      ? bridge_error("step_input_bytes: empty frame list")
                                      : unpacked.error());
    }
    auto stepped = session_->step(unpacked.value().front());
    if (!stepped.has_value()) {
        return with_error(result, stepped.error());
    }
    result["snapshot"] = snapshot_dictionary(stepped.value());
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::step_input_dict(const Dictionary &frame) {
    // The W0.4 live-input shape ({..., actions}) and step_input's shape
    // ({..., action_bits}) read through the same field reader, so the alias
    // is a straight delegation (one implementation, two GDScript names).
    return step_input(frame);
}

Dictionary JCGameBridge::run_replay(const PackedByteArray &frames) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("run_replay: boot() has not run"));
    }
    if (session_->flow_state() != JCGameFlowState::Playing) {
        return with_error(
            result, bridge_error("run_replay: the session must be in the playing flow state"));
    }
    const std::span<const std::uint8_t> input = byte_span(frames);
    auto unpacked = just_godot::jc_unpack_input_frames(input);
    if (!unpacked.has_value()) {
        return with_error(result, unpacked.error());
    }
    std::int64_t stepped = 0;
    for (const just_godot::JCInputFrame &frame : unpacked.value()) {
        auto outcome = session_->step(frame);
        if (!outcome.has_value()) {
            Dictionary failed = flow_result(session_.get());
            failed["frames_stepped"] = stepped;
            return with_error(failed, outcome.error());
        }
        stepped += 1;
    }
    result["frames_stepped"] = stepped;
    result["tick"] = static_cast<int64_t>(session_->tick());
    result["state_hash"] = static_cast<int64_t>(session_->state_hash());
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::snapshot() {
    return build_snapshot_dictionary();
}

Dictionary JCGameBridge::set_mission_text(const PackedByteArray &bytes) {
    // W5.5: parse the mission CSV text table and hand it to the session so the
    // objective HUD can resolve CObjective keys to English text. The table is
    // content, not simulation state (never hashed); malformed rows are simply
    // skipped by the lenient parser.
    Dictionary result;
    result["error"] = Dictionary();
    if (session_ == nullptr) {
        return with_error(result, bridge_error("set_mission_text: boot() has not run"));
    }
    const std::span<const std::uint8_t> input = byte_span(bytes);
    just_godot::MissionCsvTable table = just_godot::jc_parse_mission_csv(input);
    const int64_t entries = static_cast<int64_t>(table.size());
    session_->set_mission_text(std::move(table));
    result["disposition"] = String("ok");
    result["entries"] = entries;
    return result;
}

int64_t JCGameBridge::state_hash() {
    return session_ != nullptr ? static_cast<int64_t>(session_->state_hash()) : 0;
}

// --- W13.2 instrumentation ---------------------------------------------------------

namespace {

std::optional<just_godot::JCDiagnosticCounter> counter_from_name(const String &name) {
    for (std::size_t index = 0; index < just_godot::jc_diagnostic_counter_count; ++index) {
        const auto counter = static_cast<just_godot::JCDiagnosticCounter>(index);
        if (string_from_view(just_godot::jc_diagnostic_counter_name(counter)) == name) {
            return counter;
        }
    }
    return std::nullopt;
}

std::optional<just_godot::JCDiagnosticPhase> phase_from_name(const String &name) {
    for (std::size_t index = 0; index < just_godot::jc_diagnostic_phase_count; ++index) {
        const auto phase = static_cast<just_godot::JCDiagnosticPhase>(index);
        if (string_from_view(just_godot::jc_diagnostic_phase_name(phase)) == name) {
            return phase;
        }
    }
    return std::nullopt;
}

} // namespace

Dictionary JCGameBridge::diagnostics_report() {
    Dictionary result;
    result["disposition"] = String("inactive");
    result["enabled"] = false;
    result["counters"] = Dictionary();
    result["phase_ticks"] = Dictionary();
    result["phase_wall_ms"] = Dictionary();
    result["presentation_only"] = true;
    result["physics_active_bodies"] = static_cast<int64_t>(0);
    result["mission_state_hash"] = static_cast<int64_t>(0);
    result["state_hash"] = static_cast<int64_t>(0);
    result["simulation_hash"] = static_cast<int64_t>(0);
    result["report"] = String();
    result["presentation_report"] = String();
    Dictionary content;
    content["record_count"] = static_cast<int64_t>(0);
    content["arc_count"] = static_cast<int64_t>(0);
    content["cache_key"] = String();
    content["lookups"] = static_cast<int64_t>(0);
    content["hits"] = static_cast<int64_t>(0);
    content["misses"] = static_cast<int64_t>(0);
    content["errors"] = static_cast<int64_t>(0);
    content["bytes"] = static_cast<int64_t>(0);
    if (content_ != nullptr) {
        content["record_count"] = static_cast<int64_t>(content_->record_count());
        content["arc_count"] = static_cast<int64_t>(content_->arc_count());
        content["cache_key"] = content_->cache_key();
        const just_godot::JCGameContentCounters &counters = content_->counters();
        content["lookups"] = static_cast<int64_t>(counters.lookups);
        content["hits"] = static_cast<int64_t>(counters.hits);
        content["misses"] = static_cast<int64_t>(counters.misses);
        content["errors"] = static_cast<int64_t>(counters.errors);
        content["bytes"] = static_cast<int64_t>(counters.bytes);
    }
    result["content"] = content;
    result["error"] = Dictionary();
    if (session_ == nullptr) {
        return result; // no session: the zeroed fixed shape, never a crash
    }
    const just_godot::JCDiagnostics &diagnostics = session_->diagnostics();
    Dictionary counters;
    for (std::size_t index = 0; index < just_godot::jc_diagnostic_counter_count; ++index) {
        const auto counter = static_cast<just_godot::JCDiagnosticCounter>(index);
        counters[String(just_godot::jc_diagnostic_counter_name(counter))] =
            static_cast<int64_t>(diagnostics.counter(counter));
    }
    result["counters"] = counters;
    Dictionary phase_ticks;
    Dictionary phase_wall_ms;
    const just_godot::JCDiagnosticsPresentation presentation = diagnostics.presentation();
    for (std::size_t index = 0; index < just_godot::jc_diagnostic_phase_count; ++index) {
        const auto phase = static_cast<just_godot::JCDiagnosticPhase>(index);
        const String name(just_godot::jc_diagnostic_phase_name(phase));
        phase_ticks[name] = static_cast<int64_t>(diagnostics.phase_ticks(phase));
        phase_wall_ms[name] = presentation.phase_wall_ms[index];
    }
    result["phase_ticks"] = phase_ticks;
    result["phase_wall_ms"] = phase_wall_ms;
    result["disposition"] = String("ok");
    result["enabled"] = session_->instrumentation_enabled();
    const just_godot::JCDiagnosticsSnapshot snapshot = diagnostics.snapshot();
    result["physics_active_bodies"] = static_cast<int64_t>(snapshot.physics_active_bodies);
    result["mission_state_hash"] = static_cast<int64_t>(snapshot.mission_state_hash);
    result["state_hash"] = static_cast<int64_t>(diagnostics.state_hash());
    result["simulation_hash"] = static_cast<int64_t>(session_->state_hash());
    result["report"] = string_from_view(diagnostics.report());
    result["presentation_report"] = string_from_view(diagnostics.presentation_report());
    return result;
}

bool JCGameBridge::diagnostics_set_enabled(bool enabled) {
    if (session_ == nullptr) {
        return false;
    }
    session_->set_instrumentation_enabled(enabled);
    return true;
}

bool JCGameBridge::diagnostics_note(const String &counter, int64_t delta) {
    if (session_ == nullptr || delta < 0) {
        return false;
    }
    const std::optional<just_godot::JCDiagnosticCounter> resolved = counter_from_name(counter);
    if (!resolved.has_value()) {
        return false;
    }
    return session_->note_instrumentation(*resolved, static_cast<std::uint64_t>(delta)).has_value();
}

bool JCGameBridge::diagnostics_set_phase_wall_ms(const String &phase, double milliseconds) {
    if (session_ == nullptr || !std::isfinite(milliseconds) || milliseconds < 0.0) {
        return false;
    }
    const std::optional<just_godot::JCDiagnosticPhase> resolved = phase_from_name(phase);
    if (!resolved.has_value()) {
        return false;
    }
    session_->set_phase_wall_ms(*resolved, milliseconds);
    return true;
}

// --- W11.1 FMV seam ---------------------------------------------------------------

Dictionary JCGameBridge::movie_state() {
    Dictionary result;
    result["disposition"] = String("inactive");
    result["subject"] = String();
    result["playing"] = false;
    result["queue"] = static_cast<int64_t>(0);
    result["tick"] = static_cast<int64_t>(0);
    result["queued"] = static_cast<int64_t>(0);
    result["finished"] = static_cast<int64_t>(0);
    result["outro"] = static_cast<int64_t>(-1);
    result["rows"] = Array();
    result["error"] = Dictionary();
    if (session_ == nullptr) {
        return result; // no session yet: the zeroed shape, never a crash
    }
    const just_godot::MissionRuntime *mission = session_->mission();
    if (mission == nullptr) {
        return result; // no mission runs: nothing to observe
    }
    result["disposition"] = String("ok");
    const JCGameSnapshot snapshot = session_->current_snapshot();
    result["subject"] = string_from_view(snapshot.movie_subject);
    result["playing"] = snapshot.movie_playing;
    result["queue"] = static_cast<int64_t>(snapshot.movie_queue);
    result["tick"] = static_cast<int64_t>(snapshot.tick);
    Array rows;
    for (const just_godot::MissionMovieState &row : mission->movies()) {
        Dictionary entry;
        entry["object_index"] = static_cast<int64_t>(row.object_index);
        entry["playing"] = row.playing;
        entry["play_count"] = static_cast<int64_t>(row.play_count);
        rows.push_back(entry);
    }
    result["rows"] = rows;
    const just_godot::MissionFlow *flow = session_->mission_flow();
    if (flow != nullptr) {
        const just_godot::MissionHudState hud = flow->hud(*mission, session_->mission_text());
        result["queued"] = static_cast<int64_t>(hud.movies_queued);
        result["finished"] = static_cast<int64_t>(hud.movies_finished);
        result["outro"] = hud.outro_movie.has_value() ? static_cast<int64_t>(*hud.outro_movie)
                                                      : static_cast<int64_t>(-1);
    }
    return result;
}

Dictionary JCGameBridge::movie_finish(bool skipped) {
    Dictionary result;
    result["disposition"] = String("error");
    result["subject"] = String();
    result["token"] = String();
    result["origin"] = String();
    result["skipped"] = skipped;
    result["found"] = false;
    result["commands"] = static_cast<int64_t>(0);
    result["playing"] = false;
    result["queued"] = static_cast<int64_t>(0);
    result["finished"] = static_cast<int64_t>(0);
    result["error"] = Dictionary();
    if (session_ == nullptr) {
        result["error"] = make_error_dictionary(bridge_error("movie_finish: boot() has not run"));
        return result;
    }
    auto finished = session_->finish_playing_movie(skipped);
    if (!finished.has_value()) {
        result["error"] = make_error_dictionary(finished.error());
        return result;
    }
    const just_godot::MissionMovieFinish &finish = finished.value();
    result["disposition"] = String("ok");
    result["token"] = string_from_view(finish.token.text);
    result["origin"] = string_from_view(finish.token.origin);
    result["found"] = finish.found;
    result["commands"] = static_cast<int64_t>(finish.commands.size());
    const Dictionary state = movie_state();
    result["subject"] = state["subject"];
    result["playing"] = state["playing"];
    result["queued"] = state["queued"];
    result["finished"] = state["finished"];
    return result;
}

String JCGameBridge::flow_state() {
    return session_ != nullptr
               ? string_from_view(just_godot::jc_game_flow_state_name(session_->flow_state()))
               : String();
}

bool JCGameBridge::booted() {
    return session_ != nullptr;
}

// --- W1.1 archive content services ---------------------------------------------

Dictionary JCGameBridge::content_open(const String &root) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("content_open: boot() has not run"));
    }
    // The session binds the spawn realizer to the resolver at start_mission
    // (the attach contract: before start_mission). Re-opening past FrontEnd
    // is rejected so the live realizer's resolver can never dangle.
    const JCGameFlowState flow = session_->flow_state();
    if (flow != JCGameFlowState::Boot && flow != JCGameFlowState::FrontEnd) {
        return with_error(result, bridge_error("content_open: the resolver must be attached "
                                               "before start_mission (the flow is past FrontEnd)"));
    }
    const String effective = jc_game_content_effective_root(root);
    const std::string root_text = string_to_view(effective);
    if (root_text.empty()) {
        return with_error(
            result, bridge_error("content_open: no install root: pass one or set JC_GAME_ROOT"));
    }
    auto opened = just_godot::JCGameContent::open(std::filesystem::path(root_text));
    if (!opened.has_value()) {
        // The previous content (if any) stays attached: a failed re-open
        // never leaves the session pointing at a freed resolver.
        return with_error(result, opened.error());
    }
    content_ = std::make_unique<just_godot::JCGameContent>(std::move(opened.value()));
    session_->attach_asset_resolver(*content_->archive_resolver());
    Dictionary ok = flow_result(session_.get());
    ok["disposition"] = String("ok");
    ok["root"] = effective;
    ok["archive_directory"] = string_from_view(content_->archive_directory().string());
    ok["record_count"] = static_cast<int64_t>(content_->record_count());
    ok["arc_count"] = static_cast<int64_t>(content_->arc_count());
    ok["cache_key"] = string_from_view(content_->cache_key_text());
    ok["error"] = Dictionary();
    return ok;
}

bool JCGameBridge::content_ready() {
    return content_ != nullptr;
}

PackedByteArray JCGameBridge::content_resolve(const String &name) {
    if (content_ == nullptr) {
        return PackedByteArray();
    }
    const auto resolved = content_->resolve(string_to_view(name));
    // Empty covers miss, not-open and a lookup error (documented); use
    // content_has()/content_info() for the structured picture.
    if (!resolved.has_value() || !resolved.value().has_value()) {
        return PackedByteArray();
    }
    return packed_from_bytes(resolved.value().value());
}

bool JCGameBridge::content_has(const String &name) {
    return content_ != nullptr && content_->has(string_to_view(name));
}

PackedByteArray JCGameBridge::content_resolve_record(int64_t id) {
    if (content_ == nullptr || id < 0 || id > 0xffffffffll) {
        return PackedByteArray();
    }
    const auto resolved =
        content_->resolve_record(static_cast<std::uint32_t>(static_cast<std::uint64_t>(id)));
    // Empty covers miss, not-open and a lookup error (the same convention
    // content_resolve documents).
    if (!resolved.has_value() || !resolved.value().has_value()) {
        return PackedByteArray();
    }
    return packed_from_bytes(resolved.value().value());
}

PackedByteArray JCGameBridge::content_resolve_sarc_entry(int64_t id, const String &entry_name) {
    if (content_ == nullptr || id < 0 || id > 0xffffffffll) {
        return PackedByteArray();
    }
    const auto resolved = content_->resolve_sarc_entry(
        static_cast<std::uint32_t>(static_cast<std::uint64_t>(id)), string_to_view(entry_name));
    // Empty covers miss, not-open and a lookup error (the same convention
    // content_resolve documents).
    if (!resolved.has_value() || !resolved.value().has_value()) {
        return PackedByteArray();
    }
    return packed_from_bytes(resolved.value().value());
}

String JCGameBridge::content_cache_key() {
    return content_ != nullptr ? string_from_view(content_->cache_key_text()) : String();
}

Dictionary JCGameBridge::content_info() {
    return jc_game_content_info_dictionary(content_.get());
}

// --- W6.4 AI content loading -------------------------------------------------

namespace {

// u64 hash -> int64 Variant without changing the bit pattern.
int64_t hash_to_variant(std::uint64_t hash) {
    return std::bit_cast<int64_t>(hash);
}

// The uniform AI loader result: {disposition: "ok"|"miss"|"error", name,
// entry, matches, resource, report, error}.
Dictionary ai_result_shape(const String &name) {
    Dictionary result;
    result["disposition"] = String("error");
    result["name"] = name;
    result["entry"] = String();
    result["matches"] = static_cast<int64_t>(0);
    result["resource"] = Variant();
    result["report"] = Dictionary();
    result["error"] = Dictionary();
    return result;
}

std::string ai_source_name(const String &name, const char *fallback) {
    const std::string text = string_to_view(name);
    return text.empty() ? std::string(fallback) : text;
}

Dictionary cooked_alignment_report(const just_godot::JcCookedAlignment &alignment) {
    Dictionary report;
    report["validated"] = alignment.validated;
    report["exact"] = alignment.exact;
    report["solutions"] = static_cast<int64_t>(alignment.solutions);
    report["dropped_input"] = String(alignment.dropped_input.c_str());
    report["dropped_transition"] = String(alignment.dropped_transition.c_str());
    report["dropped_source"] = String(alignment.dropped_source.c_str());
    report["error"] = String(alignment.error.c_str());
    report["canonical_hash"] = hash_to_variant(alignment.canonical_hash());
    PackedStringArray states;
    int64_t unresolved_states = 0;
    for (const std::string &name : alignment.state_names) {
        states.append(String(name.c_str()));
        if (name.empty()) {
            ++unresolved_states;
        }
    }
    report["state_names"] = states;
    report["unresolved_states"] = unresolved_states;
    PackedStringArray inputs;
    int64_t unresolved_inputs = 0;
    for (const std::string &name : alignment.input_names) {
        inputs.append(String(name.c_str()));
        if (name.empty()) {
            ++unresolved_inputs;
        }
    }
    report["input_names"] = inputs;
    report["unresolved_inputs"] = unresolved_inputs;
    return report;
}

Dictionary fsm_report(const just_godot::JcFsmGraph &graph) {
    Dictionary report;
    report["kind"] = String("authored");
    report["source"] = String(graph.source_name.c_str());
    report["variables"] = static_cast<int64_t>(graph.variables.size());
    report["inputs"] = static_cast<int64_t>(graph.inputs.size());
    report["states"] = static_cast<int64_t>(graph.states.size());
    report["transitions"] = static_cast<int64_t>(graph.transitions.size());
    report["unresolved"] = static_cast<int64_t>(graph.unresolved.size());
    report["start_state"] = String(graph.start_state.c_str());
    report["done_state"] = String(graph.done_state.c_str());
    report["failed_state"] = String(graph.failed_state.c_str());
    report["action_stems"] = static_cast<int64_t>(just_godot::jc_fsm_action_stems(graph).size());
    report["canonical_hash"] = hash_to_variant(graph.canonical_hash());
    return report;
}

Dictionary cooked_report(const just_godot::JcCookedBehaviour &cooked,
                         const just_godot::JcCookedAlignment *alignment) {
    Dictionary report;
    report["kind"] = String("cooked");
    report["source"] = String(cooked.source_name.c_str());
    report["version"] = static_cast<int64_t>(cooked.version);
    report["states"] = static_cast<int64_t>(cooked.states.size());
    report["inputs"] = static_cast<int64_t>(cooked.inputs.size());
    report["actions"] = static_cast<int64_t>(cooked.actions.size());
    report["transitions"] = static_cast<int64_t>(cooked.transitions.size());
    report["source_lists"] = static_cast<int64_t>(cooked.source_lists.size());
    report["variables"] = static_cast<int64_t>(cooked.variables.size());
    report["constants"] = static_cast<int64_t>(cooked.constants.size());
    report["groups"] = static_cast<int64_t>(cooked.groups.size());
    report["action_strings"] = static_cast<int64_t>(cooked.action_strings.size());
    report["flagged_transitions"] = static_cast<int64_t>(cooked.flagged_transition_count());
    report["transition_graph_resolved"] = cooked.transition_graph_resolved;
    report["canonical_hash"] = hash_to_variant(cooked.canonical_hash());
    report["alignment"] = alignment != nullptr ? cooked_alignment_report(*alignment) : Dictionary();
    report["aligned"] = alignment != nullptr;
    return report;
}

Dictionary nav_report(const just_godot::JcAiGraph &graph) {
    Dictionary report;
    report["source"] = String(graph.source_name.c_str());
    report["nodes"] = static_cast<int64_t>(graph.nodes.size());
    report["edges"] = static_cast<int64_t>(graph.edges.size());
    report["hull"] = static_cast<int64_t>(graph.hull.size());
    report["enter"] = static_cast<int64_t>(graph.enter_count);
    report["hide"] = static_cast<int64_t>(graph.hide_count);
    report["crouch"] = static_cast<int64_t>(graph.crouch_count);
    report["road"] = static_cast<int64_t>(graph.road_count);
    report["bbox_min"] = Vector3(graph.bbox_min.x, graph.bbox_min.y, graph.bbox_min.z);
    report["bbox_max"] = Vector3(graph.bbox_max.x, graph.bbox_max.y, graph.bbox_max.z);
    report["kdtree_bytes"] =
        static_cast<int64_t>(graph.kdtree_type.size() + graph.kdtree_split.size());
    report["kdtree_hash"] = hash_to_variant(graph.kdtree_hash());
    report["canonical_hash"] = hash_to_variant(graph.canonical_hash());
    // The AStar3D conversion drops self and duplicate edges; count them so the
    // loss is reported, never silent.
    int64_t self_edges = 0;
    int64_t duplicate_edges = 0;
    int64_t astar_connections = 0;
    for (std::size_t i = 0; i < graph.nodes.size(); ++i) {
        std::vector<std::uint16_t> seen;
        const std::size_t begin = graph.nodes[i].edge_begin;
        const std::size_t end = begin + graph.nodes[i].edge_count;
        for (std::size_t e = begin; e < end && e < graph.edges.size(); ++e) {
            const std::uint16_t destination = graph.edges[e];
            if (destination == i) {
                ++self_edges;
            } else if (std::find(seen.begin(), seen.end(), destination) != seen.end()) {
                ++duplicate_edges;
            } else {
                seen.push_back(destination);
                ++astar_connections;
            }
        }
    }
    report["self_edges"] = self_edges;
    report["duplicate_edges"] = duplicate_edges;
    report["astar_connections"] = astar_connections;
    return report;
}

Dictionary fsm_result_from_bytes(std::span<const std::uint8_t> bytes, const String &name) {
    Dictionary result = ai_result_shape(name);
    const std::string source = ai_source_name(name, "fsm");
    auto parsed = just_godot::jc_parse_fsm(bytes, source);
    if (!parsed) {
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    if (!parsed.value().parsed) {
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::malformed, source, 0, parsed.value().error});
        return result;
    }
    result["resource"] = jc_behaviour_graph_from_fsm(parsed.value());
    result["report"] = fsm_report(parsed.value());
    result["disposition"] = String("ok");
    return result;
}

Dictionary cooked_result_from_bytes(std::span<const std::uint8_t> bytes, const String &name,
                                    const just_godot::JcFsmGraph *authored) {
    Dictionary result = ai_result_shape(name);
    const std::string source = ai_source_name(name, "bfsm");
    auto parsed = just_godot::jc_parse_cooked_fsm(bytes, source);
    if (!parsed) {
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    just_godot::JcCookedAlignment alignment;
    bool has_alignment = false;
    if (authored != nullptr && authored->parsed) {
        alignment = just_godot::jc_align_cooked_fsm(parsed.value(), *authored);
        has_alignment = true;
    }
    result["resource"] = jc_behaviour_graph_from_cooked(parsed.value(), alignment, has_alignment);
    result["report"] = cooked_report(parsed.value(), has_alignment ? &alignment : nullptr);
    result["disposition"] = String("ok");
    return result;
}

Dictionary nav_result_from_bytes(std::span<const std::uint8_t> bytes, const String &name) {
    Dictionary result = ai_result_shape(name);
    const std::string source = ai_source_name(name, "spg");
    auto parsed = just_godot::jc_parse_ai_graph(bytes, source);
    if (!parsed) {
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    result["resource"] = jc_nav_graph_from_ai_graph(parsed.value());
    result["report"] = nav_report(parsed.value());
    result["disposition"] = String("ok");
    return result;
}

// One resolved archive entry -> its bytes span.
std::span<const std::uint8_t> resolved_span(const std::vector<std::uint8_t> &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

} // namespace

Dictionary JCGameBridge::load_fsm(const String &name) {
    Dictionary result = ai_result_shape(name);
    const std::string stem = ai_base_stem(string_to_view(name));
    if (stem.empty()) {
        result["error"] =
            make_error_dictionary(bridge_error("load_fsm: empty behaviour graph name"));
        return result;
    }
    if (content_ == nullptr) {
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::unsupported, "game_bridge", 0,
            "load_fsm: no content service is open (content_open or boot with an install root "
            "first)"});
        return result;
    }
    const std::string candidate = stem + ".fsm";
    result["entry"] = String(candidate.c_str());
    result["matches"] =
        static_cast<int64_t>(content_->archive_reader()->find_entries(candidate).size());
    auto resolved = content_->resolve(candidate);
    if (!resolved) {
        result["error"] = make_error_dictionary(resolved.error());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        return result;
    }
    Dictionary decoded = fsm_result_from_bytes(resolved_span(*resolved.value()), name);
    decoded["name"] = name;
    decoded["entry"] = result["entry"];
    decoded["matches"] = result["matches"];
    return decoded;
}

Dictionary JCGameBridge::load_bfsm(const String &name) {
    Dictionary result = ai_result_shape(name);
    const std::string stem = ai_base_stem(string_to_view(name));
    if (stem.empty()) {
        result["error"] =
            make_error_dictionary(bridge_error("load_bfsm: empty behaviour graph name"));
        return result;
    }
    if (content_ == nullptr) {
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::unsupported, "game_bridge", 0,
            "load_bfsm: no content service is open (content_open or boot with an install root "
            "first)"});
        return result;
    }
    const std::string candidate = stem + ".bfsm";
    result["entry"] = String(candidate.c_str());
    result["matches"] =
        static_cast<int64_t>(content_->archive_reader()->find_entries(candidate).size());
    auto resolved = content_->resolve(candidate);
    if (!resolved) {
        result["error"] = make_error_dictionary(resolved.error());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        return result;
    }
    // The authored graph (same stem) is optional: when it is shipped and
    // parses, the cooked graph is aligned to it (names recovered structurally,
    // never guessed).
    std::optional<just_godot::JcFsmGraph> authored;
    const std::string authored_candidate = stem + ".fsm";
    auto authored_bytes = content_->resolve(authored_candidate);
    if (authored_bytes && authored_bytes.value().has_value()) {
        auto parsed =
            just_godot::jc_parse_fsm(resolved_span(*authored_bytes.value()), authored_candidate);
        if (parsed && parsed.value().parsed) {
            authored = std::move(parsed.value());
        }
    }
    Dictionary decoded = cooked_result_from_bytes(resolved_span(*resolved.value()), name,
                                                  authored.has_value() ? &*authored : nullptr);
    decoded["name"] = name;
    decoded["entry"] = result["entry"];
    decoded["matches"] = result["matches"];
    return decoded;
}

Dictionary JCGameBridge::load_ai_graph(const String &name) {
    Dictionary result = ai_result_shape(name);
    const std::string stem = ai_base_stem(string_to_view(name));
    if (stem.empty()) {
        result["error"] = make_error_dictionary(bridge_error("load_ai_graph: empty AI graph name"));
        return result;
    }
    if (content_ == nullptr) {
        result["error"] = make_error_dictionary(just_godot::JCError{
            just_godot::JCErrorCode::unsupported, "game_bridge", 0,
            "load_ai_graph: no content service is open (content_open or boot with an install "
            "root first)"});
        return result;
    }
    const std::string candidate = stem + ".spg";
    result["entry"] = String(candidate.c_str());
    result["matches"] =
        static_cast<int64_t>(content_->archive_reader()->find_entries(candidate).size());
    auto resolved = content_->resolve(candidate);
    if (!resolved) {
        result["error"] = make_error_dictionary(resolved.error());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        return result;
    }
    Dictionary decoded = nav_result_from_bytes(resolved_span(*resolved.value()), name);
    decoded["name"] = name;
    decoded["entry"] = result["entry"];
    decoded["matches"] = result["matches"];
    return decoded;
}

Dictionary JCGameBridge::decode_fsm(const PackedByteArray &bytes, const String &name) {
    return fsm_result_from_bytes(byte_span(bytes), name);
}

Dictionary JCGameBridge::decode_bfsm(const PackedByteArray &bytes, const String &name) {
    return cooked_result_from_bytes(byte_span(bytes), name, nullptr);
}

Dictionary JCGameBridge::decode_ai_graph(const PackedByteArray &bytes, const String &name) {
    return nav_result_from_bytes(byte_span(bytes), name);
}

// --- W2.4 water t3 texture resolution -----------------------------------------

Dictionary JCGameBridge::water_detail_texture() {
    // Resolves + decodes the water t3 detail texture (record 2815089603,
    // docs/decoding-reference.md section 5.5) through the content service +
    // the pure jc_water_detail_level0 resolver (the W2.2 terrain-detail
    // record-id resolution pattern). Main-thread only (creates Godot
    // image/texture resources). Never crashes: a miss/error is a structured
    // disposition (the caller stands the diagnostic checker in).
    Dictionary result;
    result["disposition"] = String("skipped");
    result["texture"] = Variant();
    result["record_id"] = static_cast<int64_t>(just_godot::kJcWaterDetailRecordId);
    result["container"] = String();
    result["width"] = 0;
    result["height"] = 0;
    result["reason"] = String();
    if (content_ == nullptr) {
        result["reason"] = String("no content service (no installation)");
        return result;
    }
    const auto resolved = content_->resolve_record(just_godot::kJcWaterDetailRecordId);
    if (!resolved.has_value()) {
        result["disposition"] = String("error");
        result["reason"] = string_from_view(resolved.error().format());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["reason"] = String("water t3 record 2815089603 not found in the archive");
        return result;
    }
    auto level0 = just_godot::jc_water_detail_level0(resolved.value().value());
    if (!level0.has_value()) {
        result["disposition"] = String("error");
        result["reason"] = string_from_view(level0.error().format());
        return result;
    }
    const just_godot::JcWaterDetailLevel0 &detail = level0.value();
    if (detail.rgba.size() !=
        static_cast<std::size_t>(detail.width) * static_cast<std::size_t>(detail.height) * 4) {
        result["disposition"] = String("error");
        result["reason"] = String("water detail level-0 byte count mismatch (defensive)");
        return result;
    }
    Ref<Image> image = Image::create_from_data(static_cast<int32_t>(detail.width),
                                               static_cast<int32_t>(detail.height), false,
                                               Image::FORMAT_RGBA8, packed_from_bytes(detail.rgba));
    if (image.is_null()) {
        result["disposition"] = String("error");
        result["reason"] = String("water detail image build failed (defensive)");
        return result;
    }
    result["texture"] = ImageTexture::create_from_image(image);
    result["disposition"] = String("resolved");
    result["container"] = String(std::string(detail.container).c_str());
    result["width"] = static_cast<int64_t>(detail.width);
    result["height"] = static_cast<int64_t>(detail.height);
    return result;
}

// --- W8.3 water contact particle atlas resolution ------------------------------

Dictionary JCGameBridge::water_particle_texture(int64_t record_id, const String &source_name) {
    // Resolves one water contact particle atlas (docs/decoding-reference.md
    // section 5.9: water_ring.dds 2679611970, particle_water.dds 662255893,
    // bubble.dds 4190819503) through the content service and decodes it with
    // the shared jc_decode_image DDS path (the W2.4 water_detail_texture
    // pattern). Main-thread only. Never crashes: a miss/decode failure is a
    // structured disposition and the caller keeps its labelled native
    // fallback.
    Dictionary result;
    result["disposition"] = String("skipped");
    result["texture"] = Variant();
    result["record_id"] = record_id;
    result["source"] = source_name;
    result["width"] = 0;
    result["height"] = 0;
    result["mip_count"] = 0;
    result["reason"] = String();
    if (content_ == nullptr) {
        result["reason"] = String("no content service (no installation)");
        return result;
    }
    if (record_id < 0 || record_id > 0xffffffffll) {
        result["disposition"] = String("error");
        result["reason"] = String("particle atlas record id is out of range");
        return result;
    }
    const auto resolved = content_->resolve_record(static_cast<std::uint32_t>(record_id));
    if (!resolved.has_value()) {
        result["disposition"] = String("error");
        result["reason"] = string_from_view(resolved.error().format());
        return result;
    }
    if (!resolved.value().has_value()) {
        result["reason"] = String("particle atlas record not found in the archive");
        return result;
    }
    const auto &bytes = resolved.value().value();
    auto decoded = just_godot::jc_decode_image(
        std::span<const std::uint8_t>(bytes.data(), bytes.size()), string_to_view(source_name));
    if (!decoded.has_value()) {
        result["disposition"] = String("error");
        result["reason"] = string_from_view(decoded.error().format());
        return result;
    }
    const just_godot::Texture &texture = decoded.value();
    if (texture.levels.empty()) {
        result["disposition"] = String("error");
        result["reason"] = String("decoded atlas carries no level 0 (defensive)");
        return result;
    }
    const just_godot::TextureLevel &level = texture.levels.front();
    const std::size_t expected =
        static_cast<std::size_t>(level.width) * static_cast<std::size_t>(level.height) * 4u;
    if (level.rgba.size() != expected) {
        result["disposition"] = String("error");
        result["reason"] = String("particle atlas level-0 byte count mismatch (defensive)");
        return result;
    }
    Ref<Image> image = Image::create_from_data(static_cast<int32_t>(level.width),
                                               static_cast<int32_t>(level.height), false,
                                               Image::FORMAT_RGBA8, packed_from_bytes(level.rgba));
    if (image.is_null()) {
        result["disposition"] = String("error");
        result["reason"] = String("particle atlas image build failed (defensive)");
        return result;
    }
    result["texture"] = ImageTexture::create_from_image(image);
    result["disposition"] = String("resolved");
    result["width"] = static_cast<int64_t>(level.width);
    result["height"] = static_cast<int64_t>(level.height);
    result["mip_count"] = static_cast<int64_t>(texture.mip_count);
    return result;
}

// --- W1.3 terrain world mesh + collision ----------------------------------------

Dictionary JCGameBridge::load_terrain_global() {
    return load_terrain_impl(nullptr);
}

Dictionary JCGameBridge::load_terrain_for_rect(int64_t first_x, int64_t first_z, int64_t last_x,
                                               int64_t last_z) {
    Dictionary result = flow_result(session_.get());
    // Zeroed terrain fields on the early-error paths (fixed key presence),
    // matching load_terrain_impl; the delegating call overwrites them.
    result["plan"] = Dictionary();
    result["mesh"] = Variant();
    result["terrain"] = terrain_result_fields(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("load_terrain_for_rect: boot() has not run"));
    }
    // Validate the explicit rect BEFORE the content check (a pure input gate:
    // an invalid rect is rejected even without an installation). Components
    // are terrain-sample indices on the decoded 512x512 grid.
    constexpr std::int64_t kMaxSample =
        static_cast<std::int64_t>(just_godot::kTerrainGridWidth - 1);
    for (const std::int64_t component : {first_x, first_z, last_x, last_z}) {
        if (component < 0 || component > kMaxSample) {
            return with_error(result,
                              bridge_error("terrain rect components must be in 0..511 inclusive"));
        }
    }
    if (first_x > last_x || first_z > last_z) {
        return with_error(result,
                          bridge_error("terrain rect must be non-inverted (first <= last)"));
    }
    just_godot::MissionTerrainRect rect;
    rect.valid = true;
    rect.first_sample_x = static_cast<int>(first_x);
    rect.first_sample_z = static_cast<int>(first_z);
    rect.last_sample_x = static_cast<int>(last_x);
    rect.last_sample_z = static_cast<int>(last_z);
    return load_terrain_impl(&rect);
}

Dictionary JCGameBridge::load_terrain_impl(const just_godot::MissionTerrainRect *rect) {
    Dictionary result = flow_result(session_.get());
    // Zeroed terrain fields on EVERY path (fixed key presence): plan {},
    // mesh null, terrain {attached: false, body: -1, collision_body: false}.
    // Later stages overwrite them; the early errors below return as-is.
    result["plan"] = Dictionary();
    result["mesh"] = Variant();
    result["terrain"] = terrain_result_fields(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("load_terrain: boot() has not run"));
    }
    if (content_ == nullptr) {
        return with_error(
            result, bridge_error("load_terrain: the content service is not open (boot with an "
                                 "install root or call content_open)"));
    }

    // Resolve + read the GlobalHeights record (the canonical selector, docs
    // section 5.1). The payload is read once and released with the plan.
    const std::shared_ptr<just_godot::ArchiveReader> &reader = content_->archive_reader();
    const auto record = reader->find_record(just_godot::kTerrainGlobalHeightsRecordId);
    if (!record.has_value()) {
        return with_error(
            result,
            just_godot::JCError{just_godot::JCErrorCode::out_of_range, "pc.tab", 0,
                                "terrain height record " +
                                    std::to_string(just_godot::kTerrainGlobalHeightsRecordId) +
                                    " not found in the archive"});
    }
    auto payload = reader->read_payload(*record);
    if (!payload.has_value()) {
        return with_error(result, payload.error());
    }
    auto field = just_godot::jc_parse_global_heights(payload.value(), "GlobalHeights.raw");
    if (!field.has_value()) {
        return with_error(result, field.error());
    }
    // The parser validates size, not identity; the canonical selector is the
    // record id we resolved through.
    field.value().record_id = just_godot::kTerrainGlobalHeightsRecordId;

    // The plan description: the rect (when given) scopes the drawn patch +
    // the chunk enumeration; its world extents come from the field frame
    // (the explicit caller input carries sample indices only).
    just_godot::JCTerrainPlanDesc desc;
    if (rect != nullptr) {
        desc.rect = *rect;
        desc.rect.min_world_x = field.value().origin_x +
                                static_cast<float>(rect->first_sample_x) * field.value().cell_size;
        desc.rect.min_world_z = field.value().origin_z +
                                static_cast<float>(rect->first_sample_z) * field.value().cell_size;
        desc.rect.max_world_x = field.value().origin_x +
                                static_cast<float>(rect->last_sample_x) * field.value().cell_size;
        desc.rect.max_world_z = field.value().origin_z +
                                static_cast<float>(rect->last_sample_z) * field.value().cell_size;
        desc.rect.position_count = 0; // an explicit rect carries no query positions
    }
    auto plan = just_godot::jc_build_terrain_plan(field.value(), desc);
    if (!plan.has_value()) {
        return with_error(result, plan.error());
    }

    // Attach the plan to the session (the collision body when a physics world
    // is attached — the bridge owns none today, so the plan is stored and
    // "terrain" reports collision_body=false; W4.3 attaches the world before
    // this call for collision). Atomic: a rejected attach changes nothing.
    auto attached = session_->attach_terrain(plan.value());
    if (!attached.has_value()) {
        Dictionary failure = with_error(flow_result(session_.get()), attached.error());
        failure["plan"] = terrain_plan_dictionary(plan.value());
        failure["mesh"] = Variant();
        failure["terrain"] = terrain_result_fields(session_.get());
        return failure;
    }

    // Materialize the drawn mesh (the u16 drawn path) through JCTerrainBridge
    // from the same heightfield bytes. The bridge patch is SQUARE (one size
    // per side); a non-square rect keeps the plan's drawn request unmeshed —
    // W2.2's chunk mesh supersedes the patch mesh for mission rects.
    Dictionary mesh_result;
    const bool square_patch =
        plan.value().patch_width == plan.value().patch_height && plan.value().patch_width >= 1;
    if (square_patch) {
        const float origin_world_x =
            field.value().origin_x +
            static_cast<float>(plan.value().patch_origin_x) * field.value().cell_size;
        const float origin_world_z =
            field.value().origin_z +
            static_cast<float>(plan.value().patch_origin_z) * field.value().cell_size;
        mesh_result = JCTerrainBridge::build_patch_from_heightfield_bytes(
            packed_from_bytes(payload.value()), origin_world_x, origin_world_z,
            static_cast<int64_t>(plan.value().patch_width),
            String(just_godot::jc_terrain_source_slot_name(plan.value().drawn_slot)));
        const String disposition =
            static_cast<String>(mesh_result.get(StringName("disposition"), Variant()));
        if (disposition != String("ok")) {
            // The mesh build failed after a successful plan + attach: report
            // the structured mesh error, keep the plan and the attach state.
            const String mesh_error = static_cast<String>(
                static_cast<Dictionary>(mesh_result.get(StringName("error"), Variant()))
                    .get(StringName("formatted"), String()));
            Dictionary failure = with_error(
                flow_result(session_.get()),
                just_godot::JCError{just_godot::JCErrorCode::malformed, "terrain_bridge", 0,
                                    "the drawn terrain patch mesh failed to build: " +
                                        string_to_view(mesh_error)});
            failure["plan"] = terrain_plan_dictionary(plan.value());
            failure["mesh"] = Variant();
            failure["terrain"] = terrain_result_fields(session_.get());
            return failure;
        }
    }

    Dictionary ok = flow_result(session_.get());
    ok["disposition"] = String("ok");
    ok["plan"] = terrain_plan_dictionary(plan.value());
    ok["mesh"] = square_patch ? mesh_result.get(StringName("mesh"), Variant()) : Variant();
    ok["terrain"] = terrain_result_fields(session_.get());
    ok["error"] = Dictionary();
    return ok;
}

Dictionary JCGameBridge::build_mission_world(const String &mission_id) {
    // Fixed field order; every field is zeroed on the early-error paths
    // (the structured error carries the reason). Main-thread only: the call
    // creates scene nodes (the assembler + the terrain patch).
    Dictionary result = flow_result(session_.get());
    result["disposition"] = String();
    result["provenance"] = String();
    result["mapping_report"] = Dictionary();
    result["root"] = Variant();
    result["plan"] = Dictionary();
    result["scene_hash"] = static_cast<int64_t>(0);
    result["spawn_points"] = Dictionary();
    result["terrain"] = Dictionary();
    // The mission world's source origin (the reference scene recentre rule
    // over the placed instances; W14.12 uses its Y for the water clipmap's
    // scene-local mask). Zero when no scene is built (the global fallback).
    result["scene_origin"] = Vector3();
    Array skips;
    result["skips"] = skips;
    Array seams;
    result["seams"] = seams;
    result["error"] = Dictionary();

    if (session_ == nullptr) {
        return with_error(result, bridge_error("build_mission_world: boot() has not run"));
    }
    const std::string id = string_to_view(mission_id);
    if (id.empty()) {
        return with_error(result, bridge_error("build_mission_world: the mission id is empty"));
    }
    const auto payload = mission_payload_for(id);
    if (!payload.has_value()) {
        // A miss is a structured error naming the id — never fabricated.
        return with_error(result, payload.error());
    }
    if (content_ == nullptr) {
        return with_error(
            result,
            bridge_error("build_mission_world: the content service is not open (boot with an "
                         "install root or call content_open)"));
    }

    // Re-parse the mission definition from the bridge-owned bytes. The
    // session owns its own moved copy (MissionDefinition is move-only); this
    // parse feeds the mapping + the spawn-point census and is deterministic
    // over the same bytes.
    auto parsed = just_godot::jc_parse_mission(
        std::span<const std::uint8_t>(payload.value()->data(), payload.value()->size()), "mission");
    if (!parsed.has_value()) {
        return with_error(result, parsed.error());
    }
    const just_godot::MissionDefinition &mission = parsed.value();

    // One bounded archive walk: the full .blo inventory payloads (the
    // mapping's reference-parity input) + the .lod/.rbm/.cgd asset index.
    const std::shared_ptr<just_godot::ArchiveReader> &reader = content_->archive_reader();
    auto indexed = just_godot::jc_build_world_archive_index(*reader);
    if (!indexed.has_value()) {
        return with_error(result, indexed.error());
    }
    const just_godot::JCWorldArchiveIndex &index = indexed.value();

    // The mapping over the full inventory (jc_map_mission_world: cover rule,
    // labelled fallback, terrain rect, attach plan, sibling-.cgd fallback).
    std::vector<just_godot::MissionBloPayload> payloads;
    payloads.reserve(index.blobs.size());
    for (const BlobEntry &blob : index.blobs) {
        payloads.push_back(
            just_godot::MissionBloPayload{blob.first, std::span<const std::uint8_t>(blob.second)});
    }
    auto mapped = just_godot::jc_map_mission_world(id, mission, payloads);
    if (!mapped.has_value()) {
        return with_error(result, mapped.error());
    }
    const just_godot::MissionWorldMapReport &report = mapped.value();
    result["mapping_report"] = mapping_report_dictionary(report);

    // The primary `.blo` + the mission-scoped extras (attach order). A
    // missing payload is a structured skip, never fatal (the reference
    // treats a missing primary as fatal; this seam reports and keeps the
    // call total — the terrain + spawn census still ride along).
    Array blo_containers;
    std::vector<std::string> loaded_names; // as the mapping named them (for sibling .cgd)
    const BlobEntry *primary = find_blob(index, report.scene);
    if (primary == nullptr) {
        skips.push_back(
            skip_entry("primary_blo", report.scene,
                       "the mapped scene payload is missing from the archive inventory"));
    } else {
        Dictionary container;
        container["name"] = string_from_view(primary->first);
        container["bytes"] = packed_from_bytes(primary->second);
        blo_containers.push_back(container);
        loaded_names.push_back(report.scene);
    }
    for (const std::string &extra : report.extra_world_specs) {
        const BlobEntry *found = find_blob(index, extra);
        if (found == nullptr) {
            // Unresolvable extras never join the scene (the reference drops
            // them with a warning); the sibling-.cgd rule already excluded
            // them from the mapping's cgd decision.
            skips.push_back(skip_entry("extra_blo", extra,
                                       "the extra container payload is missing from the archive "
                                       "inventory"));
            continue;
        }
        Dictionary container;
        container["name"] = string_from_view(found->first);
        container["bytes"] = packed_from_bytes(found->second);
        blo_containers.push_back(container);
        loaded_names.push_back(extra);
    }

    // The `.cgd` set: the attach table's explicit request, else the A3M19
    // sibling fallback the mapping decided (report.cgd_specs).
    std::vector<std::string> cgd_specs;
    if (report.include_cgd_placements) {
        cgd_specs = just_godot::jc_sibling_cgd_specs(loaded_names);
    } else if (report.cgd_fallback) {
        cgd_specs = report.cgd_specs;
    }
    Array cgd_assets;
    for (const std::string &spec : cgd_specs) {
        const auto bytes = read_asset_bytes(reader, index, just_godot::path_basename(spec));
        if (!bytes.has_value()) {
            skips.push_back(skip_entry("cgd", spec, bytes.error().reason));
            continue;
        }
        Dictionary entry_dict;
        entry_dict["name"] = string_from_view(spec);
        entry_dict["bytes"] = packed_from_bytes(bytes.value());
        cgd_assets.push_back(entry_dict);
    }

    // Asset resolution: collect the `.lod` references of the parsed
    // containers + the `.cgd` lod strings, resolve every referenced `.lod`
    // by basename through the index, then the `.lod` levels' `.rbm`
    // references. Unresolved references stay absent from the dictionaries —
    // the assembler's planning seam reports them as per-record skips (never
    // fabricated). std::map iteration keeps the asset dictionaries in a
    // deterministic (sorted basename) order.
    std::map<std::string, std::vector<std::uint8_t>> lod_bytes;
    std::map<std::string, std::vector<std::uint8_t>> rbm_bytes;
    {
        std::vector<std::string> lod_order; // first-reference order (deduped)
        std::map<std::string, bool> lod_seen;
        auto collect_lod = [&](std::string_view reference) {
            const std::string basename(just_godot::jc_lod_basename(reference));
            if (lod_seen.count(basename) != 0) {
                return;
            }
            lod_seen[basename] = true;
            lod_order.push_back(basename);
        };
        for (int64_t i = 0; i < blo_containers.size(); ++i) {
            const Dictionary container = blo_containers[i];
            const PackedByteArray bytes = container.get(StringName("bytes"), PackedByteArray());
            const std::span<const std::uint8_t> input = byte_span(bytes);
            const auto parsed_blo = just_godot::jc_parse_blo(input, "mission_blo");
            if (!parsed_blo.has_value()) {
                continue; // the assembler reports the container parse failure
            }
            for (const just_godot::BloRecord &record : parsed_blo.value().records) {
                for (const std::string &reference : record.lod_references) {
                    collect_lod(reference);
                }
            }
        }
        for (int64_t i = 0; i < cgd_assets.size(); ++i) {
            const Dictionary entry_dict = cgd_assets[i];
            const PackedByteArray bytes = entry_dict.get(StringName("bytes"), PackedByteArray());
            const auto parsed_cgd = just_godot::jc_parse_cgd(byte_span(bytes), "mission_cgd");
            if (!parsed_cgd.has_value()) {
                continue; // the assembler reports the cgd parse failure
            }
            for (const std::string &reference : parsed_cgd.value().lod_strings) {
                collect_lod(reference);
            }
        }
        for (const std::string &basename : lod_order) {
            auto bytes = read_asset_bytes(reader, index, basename);
            if (!bytes.has_value()) {
                continue; // unresolved: the assembler reports the per-record skip
            }
            lod_bytes.emplace(basename, std::move(bytes.value()));
        }
        // The `.lod` levels' `.rbm` references (only for the resolved lods).
        std::vector<std::string> rbm_order;
        std::map<std::string, bool> rbm_seen;
        for (const auto &[basename, bytes] : lod_bytes) {
            const auto parsed_lod =
                just_godot::jc_parse_lod(std::span<const std::uint8_t>(bytes), basename);
            if (!parsed_lod.has_value()) {
                continue; // the assembler reports the unparseable lod
            }
            for (const just_godot::LodLevel &level : parsed_lod.value().levels) {
                if (level.placeholder) {
                    continue;
                }
                const std::string rbm_basename(just_godot::jc_lod_basename(level.reference));
                if (rbm_seen.count(rbm_basename) != 0) {
                    continue;
                }
                rbm_seen[rbm_basename] = true;
                rbm_order.push_back(rbm_basename);
            }
        }
        for (const std::string &basename : rbm_order) {
            auto bytes = read_asset_bytes(reader, index, basename);
            if (!bytes.has_value()) {
                continue; // unresolved: the assembler reports the per-record skip
            }
            rbm_bytes.emplace(basename, std::move(bytes.value()));
        }
    }
    Dictionary lod_assets;
    for (const auto &[basename, bytes] : lod_bytes) {
        lod_assets[String(basename.c_str())] = packed_from_bytes(bytes);
    }
    Dictionary rbm_assets;
    for (const auto &[basename, bytes] : rbm_bytes) {
        rbm_assets[String(basename.c_str())] = packed_from_bytes(bytes);
    }

    // The scene graph (JCWorldAssembler::build_mission_world_scene: the
    // primary + extras containers and the .cgd placements through the same
    // planning seam as the beach frame).
    if (!blo_containers.is_empty()) {
        const Dictionary scene = JCWorldAssembler::build_mission_world_scene(
            blo_containers, cgd_assets, lod_assets, rbm_assets, Dictionary());
        const String scene_disposition =
            static_cast<String>(scene.get(StringName("disposition"), Variant()));
        if (scene_disposition == String("ok")) {
            result["root"] = scene.get(StringName("root"), Variant());
            result["provenance"] = scene.get(StringName("provenance"), Variant());
            result["plan"] = scene.get(StringName("plan"), Dictionary());
            result["scene_hash"] = scene.get(StringName("scene_hash"), Variant());
            result["scene_origin"] = scene.get(StringName("scene_origin"), Vector3());
        } else {
            // No container parsed: a structured skip, not a crash (the
            // per-container errors live in the assembler's plan report).
            skips.push_back(skip_entry("scene", id,
                                       "no .blo container parsed (see the assembler error below)"));
            result["error"] = scene.get(StringName("error"), Dictionary());
        }
    }

    // The terrain (W1.3 path): the mapping report's terrain rect scopes the
    // plan + the session attach + the drawn patch; a terrain failure is
    // reported, it never fails the scene.
    Dictionary terrain;
    terrain["disposition"] = String("absent");
    terrain["error"] = Dictionary();
    terrain["plan"] = Dictionary();
    terrain["node"] = Variant();
    terrain["attached"] = false;
    terrain["body"] = static_cast<int64_t>(-1);
    terrain["collision_body"] = false;
    if (report.terrain.valid) {
        // The rect components are clamped 0..511 by the mapping itself; the
        // guard keeps the W1.3 validation contract total.
        constexpr int kMaxSample = just_godot::kTerrainGridWidth - 1;
        const just_godot::MissionTerrainRect &rect = report.terrain;
        const bool in_range = rect.first_sample_x >= 0 && rect.first_sample_x <= kMaxSample &&
                              rect.first_sample_z >= 0 && rect.first_sample_z <= kMaxSample &&
                              rect.last_sample_x >= 0 && rect.last_sample_x <= kMaxSample &&
                              rect.last_sample_z >= 0 && rect.last_sample_z <= kMaxSample;
        if (!in_range || rect.first_sample_x > rect.last_sample_x ||
            rect.first_sample_z > rect.last_sample_z) {
            terrain["disposition"] = String("error");
            terrain["error"] = make_error_dictionary(
                bridge_error("the mapping terrain rect is out of the 0..511 sample range"));
            skips.push_back(
                skip_entry("terrain", report.scene, "the mapping terrain rect failed validation"));
        } else {
            const Dictionary terrain_result = load_terrain_impl(&rect);
            const String terrain_disposition =
                static_cast<String>(terrain_result.get(StringName("disposition"), Variant()));
            terrain["disposition"] = terrain_disposition;
            terrain["plan"] = terrain_result.get(StringName("plan"), Dictionary());
            terrain["error"] = terrain_result.get(StringName("error"), Dictionary());
            const Dictionary attached_fields =
                static_cast<Dictionary>(terrain_result.get(StringName("terrain"), Variant()));
            terrain["attached"] = attached_fields.get(StringName("attached"), false);
            terrain["body"] = attached_fields.get(StringName("body"), static_cast<int64_t>(-1));
            terrain["collision_body"] = attached_fields.get(StringName("collision_body"), false);
            if (terrain_disposition == String("ok")) {
                const Variant mesh = terrain_result.get(StringName("mesh"), Variant());
                const Variant root_value = result.get(StringName("root"), Variant());
                Node3D *root = root_value.get_type() == Variant::OBJECT
                                   ? Object::cast_to<Node3D>(static_cast<Object *>(root_value))
                                   : nullptr;
                if (mesh.get_type() != Variant::NIL && root != nullptr) {
                    MeshInstance3D *terrain_node = memnew(MeshInstance3D);
                    terrain_node->set_name(String("TerrainPatch"));
                    const Ref<Mesh> mesh_ref = mesh; // the same Variant conversion the bridges use
                    terrain_node->set_mesh(mesh_ref);
                    terrain_node->set_meta(StringName("material_provenance"), String("native"));
                    root->add_child(terrain_node);
                    terrain["node"] = terrain_node;
                } else if (mesh.get_type() != Variant::NIL) {
                    // The terrain mesh built but no scene root exists to carry
                    // it: reported, never leaked unparented.
                    skips.push_back(
                        skip_entry("terrain_mesh", report.scene,
                                   "the terrain mesh built but no scene root exists to attach it"));
                }
            } else {
                skips.push_back(
                    skip_entry("terrain", report.scene,
                               "the terrain load failed (the error field carries the reason)"));
            }
        }
    } else {
        terrain["reason"] = "the mapping report terrain rect is invalid (no usable positions)";
    }
    result["terrain"] = terrain;

    // The spawn points (root order — the mission definition's object order,
    // the same order the mapping scored; the session's realizer tracks the
    // same points from its own definition copy).
    const std::vector<just_godot::JCSpawnPointRef> points =
        just_godot::jc_collect_spawn_points(mission);
    result["spawn_points"] = spawn_points_dictionary(points);

    // The labelled unwired seams (never fabricated; owners named).
    {
        Dictionary static_boxes;
        static_boxes["name"] = String("static_boxes");
        static_boxes["owner"] = String("the collision/physics increment (capsule_controller.hpp "
                                       "names RBMDL-AABB proxies as a later increment; the box "
                                       "pool has no removal API, so a rebuild would duplicate)");
        static_boxes["note"] = String("placed instances carry no collision boxes yet; the "
                                      "assembler plan + the resolved .rbm references are the "
                                      "input when it lands");
        seams.push_back(static_boxes);
    }
    {
        Dictionary teleport;
        teleport["name"] = String("teleport");
        teleport["owner"] = String("W5 mission tokens (the reader decodes no start position; "
                                   "the W4.3 apply_teleport seam + the session create()-time "
                                   "spawn stand)");
        teleport["note"] = String("the mission start position is not applied at mission start");
        seams.push_back(teleport);
    }
    {
        Dictionary despawn;
        despawn["name"] = String("despawn");
        despawn["owner"] =
            String("W5/W6 (no decoded despawn producer; JCSpawnBridge::despawn_actor(handle) "
                   "stands)");
        despawn["note"] = String("no session-side despawn trigger is wired");
        seams.push_back(despawn);
    }

    // The disposition: "ok" when the scene root was built, "skipped" when
    // the call is valid but no scene could be built (the skips explain).
    const Variant root_value = result.get(StringName("root"), Variant());
    result["disposition"] =
        root_value.get_type() == Variant::NIL ? String("skipped") : String("ok");
    return result;
}

Dictionary JCGameBridge::configure_combat(const Array &weapon_ids) {
    // W6.2: loads the shipped weapon table on first use (read-only through a
    // second ArchiveReader over the content service's archive directory),
    // attaches it to the session and sets the loadout. An empty id array
    // selects the native default loadout: the first three FIREABLE rows in
    // document order (a native policy over decoded rows, never invented
    // names).
    Dictionary result;
    result["disposition"] = String("error");
    result["weapons"] = static_cast<int64_t>(0);
    result["loadout"] = static_cast<int64_t>(0);
    result["error"] = Dictionary();
    if (session_ == nullptr) {
        result["error"] =
            make_error_dictionary(bridge_error("configure_combat: boot() has not run"));
        return result;
    }
    if (!content_) {
        // No installation: combat stays disabled, a labelled skip.
        result["disposition"] = String("skipped");
        return result;
    }
    if (!weapon_table_.has_value()) {
        auto reader = just_godot::ArchiveReader::open_directory(content_->archive_directory());
        if (!reader) {
            result["error"] = make_error_dictionary(reader.error());
            return result;
        }
        auto loaded = just_godot::jc_load_weapon_table(reader.value(), "pc.tab");
        if (!loaded) {
            result["error"] = make_error_dictionary(loaded.error());
            return result;
        }
        weapon_table_ = std::move(loaded.value());
        session_->attach_weapon_table(&*weapon_table_);
    }
    const just_godot::JcWeaponTable &table = *weapon_table_;
    result["weapons"] = static_cast<int64_t>(table.weapons.size());
    std::vector<int> ids;
    if (weapon_ids.is_empty()) {
        for (const just_godot::JcWeaponRecord &weapon : table.weapons) {
            if (just_godot::jc_weapon_fireable(weapon)) {
                ids.push_back(weapon.id);
            }
            if (ids.size() == 3) {
                break;
            }
        }
    } else {
        for (int64_t i = 0; i < weapon_ids.size(); ++i) {
            ids.push_back(static_cast<int>(weapon_ids[i]));
        }
    }
    auto configured = session_->set_combat_loadout(ids);
    if (!configured.has_value()) {
        result["error"] = make_error_dictionary(configured.error());
        return result;
    }
    result["disposition"] = String("ok");
    result["loadout"] = static_cast<int64_t>(configured.value());
    return result;
}

Dictionary JCGameBridge::realize_pending_spawns(Node *parent) {
    // Fixed field order; the idempotency contract is documented on the
    // method (the sink report never clears — only the appended tail is
    // realized). Main-thread only (creates scene nodes).
    Dictionary result = flow_result(session_.get());
    result["disposition"] = String();
    result["tick"] = static_cast<int64_t>(0);
    result["report_total"] = static_cast<int64_t>(0);
    result["realized_before"] = static_cast<int64_t>(0);
    result["realized_new"] = static_cast<int64_t>(0);
    result["spawned_count"] = static_cast<int64_t>(0);
    result["skipped_count"] = static_cast<int64_t>(0);
    result["node_count"] = static_cast<int64_t>(0);
    result["error_count"] = static_cast<int64_t>(0);
    Array outcomes;
    result["outcomes"] = outcomes;
    result["reason"] = String();
    result["error"] = Dictionary();

    if (session_ == nullptr) {
        return with_error(result, bridge_error("realize_pending_spawns: boot() has not run"));
    }
    result["tick"] = static_cast<int64_t>(session_->tick());
    const just_godot::JCSpawnSinkReport *report = session_->spawn_report();
    if (report == nullptr) {
        // No spawn path (no resolver attached at mission start): a labelled
        // skip, never an error and never a crash.
        result["disposition"] = String("skipped");
        result["reason"] =
            String("no spawn path: the content service was not attached at mission start "
                   "(the session collected no spawn report)");
        return result;
    }
    if (report->entries.size() < realized_spawn_entries_) {
        // A new mission replaced the sink (defensive reset; start_mission
        // also resets on success).
        realized_spawn_entries_ = 0;
    }
    const std::size_t from = realized_spawn_entries_;
    const std::size_t total = report->entries.size();
    result["report_total"] = static_cast<int64_t>(total);
    result["realized_before"] = static_cast<int64_t>(from);
    result["realized_new"] = static_cast<int64_t>(total - from);
    if (total == from) {
        // Nothing new: the idempotent no-op (repeated calls never
        // re-realize an outcome).
        result["disposition"] = String("ok");
        return result;
    }

    // The new tail -> the batch report -> the owned spawn bridge. W3.4: the
    // agent-visuals path resolves template `.skl` names through the opened
    // content service (nullptr keeps every agent on the static mesh path).
    const just_godot::JCSpawnReport batch = just_godot::jc_spawn_sink_report_tail(*report, from);
    if (spawn_bridge_ == nullptr) {
        spawn_bridge_ = std::make_unique<JCSpawnBridge>();
    }
    spawn_bridge_->set_content(content_.get());
    const Dictionary realized = spawn_bridge_->realize_report(batch, parent, false);
    realized_spawn_entries_ = total;
    for (const char *key :
         {"spawned_count", "skipped_count", "node_count", "error_count", "outcomes"}) {
        result[key] = realized.get(StringName(key), Variant());
    }
    result["disposition"] = String("ok");
    return result;
}

// --- W1.5 chunk streaming --------------------------------------------------------

Dictionary JCGameBridge::start_streaming(Node *parent) {
    // Fixed field order; MAIN THREAD ONLY (creates scene nodes). The stack is
    // mission-scoped (game_root builds it with the mission world): without an
    // opened content service the call is a structured skip — streaming needs
    // the terrain chunk record (1335310099) and never fabricates.
    Dictionary result = flow_result(session_.get());
    result["bridge"] = Variant();
    result["config"] = Dictionary();
    result["stats"] = Dictionary();
    result["error"] = Dictionary();

    if (session_ == nullptr) {
        return with_error(result, bridge_error("start_streaming: boot() has not run"));
    }
    if (content_ == nullptr) {
        result["disposition"] = String("skipped");
        result["reason"] = String("no content service (boot with an install root or call "
                                  "content_open): the streaming stack needs the terrain chunk "
                                  "record");
        return result;
    }
    // Idempotent re-arm: an active stack is torn down first (the streamer is
    // detached from the session and the chunk nodes freed).
    if (streaming_.is_valid()) {
        stop_streaming();
    }
    Ref<JCStreamingBridge> bridge;
    bridge.instantiate();
    bridge->configure(content_->archive_reader(), content_->archive_resolver(), parent,
                      just_godot::jc_stream_production_config());
    // The session borrows the streamer (phase 2 advances it every step). The
    // attach happens here rather than at boot: the streaming stack is
    // mission-scoped (no-mission runs never attach — their behavior is
    // byte-identical), and attach_chunk_streamer is a raw setter (start_mission
    // does not consume it, so a mission-scoped attach is safe).
    session_->attach_chunk_streamer(bridge->streamer());
    streaming_ = bridge;

    const Dictionary stats = bridge->stats();
    result["disposition"] = String("ok");
    result["bridge"] = bridge;
    result["config"] = stats.get(StringName("config"), Variant());
    result["stats"] = stats;
    return result;
}

Dictionary JCGameBridge::stop_streaming() {
    // Fixed field order; MAIN THREAD ONLY. Detach the streamer from the
    // session FIRST (the session must never advance a freed streamer), then
    // free the chunk nodes and clear the queue. Idempotent: without an active
    // stack this is an "ok" no-op. Call BEFORE freeing the parent node.
    Dictionary result = flow_result(session_.get());
    const bool was_active = streaming_.is_valid();
    if (was_active) {
        if (session_ != nullptr) {
            session_->attach_chunk_streamer(nullptr);
        }
        streaming_->teardown();
        streaming_ = Ref<JCStreamingBridge>();
    }
    result["disposition"] = String("ok");
    result["was_active"] = was_active;
    result["error"] = Dictionary();
    return result;
}

Dictionary JCGameBridge::configure_save_directory(const String &directory) {
    // The Godot caller passes the globalized user:// path; the pure store only
    // ever touches that directory. Empty clears the configuration.
    Dictionary result;
    result["error"] = Dictionary();
    const std::string path = string_to_view(directory);
    if (path.empty()) {
        slot_store_.reset();
    } else {
        slot_store_.emplace(path);
    }
    result["directory"] = directory;
    result["disposition"] = String("ok");
    return result;
}

String JCGameBridge::save_directory() const {
    return slot_store_.has_value() ? string_from_view(slot_store_->directory()) : String();
}

namespace {
// Fixed-order slot metadata Dictionary (slot, mission, label, objective,
// tick). u64 values cross as int64 bit patterns like every other bridge hash.
Dictionary slot_metadata_dictionary(const just_godot::JCSaveSlotMetadata &metadata) {
    Dictionary result;
    result["slot"] = static_cast<int64_t>(metadata.slot);
    result["mission"] = string_from_view(metadata.mission);
    result["label"] = string_from_view(metadata.label);
    result["objective"] = string_from_view(metadata.objective);
    result["tick"] = static_cast<int64_t>(metadata.tick);
    return result;
}
just_godot::JCError slot_error(const std::string &reason) {
    return just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0, reason};
}
} // namespace

Dictionary JCGameBridge::save_slot(int64_t slot, const String &label) {
    Dictionary result = flow_result(session_.get());
    if (!slot_store_.has_value()) {
        return with_error(result, slot_error("save_slot: save_directory_not_configured"));
    }
    if (session_ == nullptr) {
        return with_error(result, slot_error("save_slot: boot() has not run"));
    }
    if (slot < 0 || slot > static_cast<int64_t>(just_godot::kSaveSlotMaxIndex)) {
        return with_error(result, slot_error("save_slot: invalid_slot"));
    }
    just_godot::JCSaveSlotMetadata metadata;
    metadata.slot = static_cast<std::uint32_t>(slot);
    metadata.tick = session_->tick();
    metadata.mission = current_mission_id_;
    const just_godot::JCGameSnapshot snapshot = session_->current_snapshot();
    metadata.objective = snapshot.current_objective_key;
    const std::string label_text = string_to_view(label);
    metadata.label = label_text.empty() ? ("Slot " + std::to_string(slot)) : label_text;
    auto saved = slot_store_->save(metadata.slot, metadata, session_->capture_save_state());
    if (!saved.has_value()) {
        return with_error(result, saved.error());
    }
    result["slot"] = slot;
    result["metadata"] = slot_metadata_dictionary(saved.value().metadata);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::load_slot(int64_t slot) {
    Dictionary result = flow_result(session_.get());
    if (!slot_store_.has_value()) {
        return with_error(result, slot_error("load_slot: save_directory_not_configured"));
    }
    if (session_ == nullptr) {
        return with_error(result, slot_error("load_slot: boot() has not run"));
    }
    if (slot < 0 || slot > static_cast<int64_t>(just_godot::kSaveSlotMaxIndex)) {
        return with_error(result, slot_error("load_slot: invalid_slot"));
    }
    auto loaded = slot_store_->load(static_cast<std::uint32_t>(slot));
    if (!loaded.has_value()) {
        return with_error(result, loaded.error());
    }
    const just_godot::JCSaveSlotData &data = loaded.value();
    // Cross-process path: a fresh bridge has no mission; the slot's mission id
    // re-starts the registered payload before the restore. A running mission
    // is restored in place (the mission blob replaces the VM state), but a
    // slot that names a DIFFERENT mission is refused (never restore one
    // mission's VM into another).
    if (session_->mission() != nullptr && !data.metadata.mission.empty() &&
        !current_mission_id_.empty() && data.metadata.mission != current_mission_id_) {
        just_godot::JCError error{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                  "mission_mismatch: slot is '" + data.metadata.mission +
                                      "', running '" + current_mission_id_ + "'"};
        return with_error(result, error);
    }
    if (session_->mission() == nullptr && !data.metadata.mission.empty()) {
        if (!missions_.contains(data.metadata.mission)) {
            just_godot::JCError error{just_godot::JCErrorCode::out_of_range, "game_bridge", 0,
                                      "slot names unregistered mission '" + data.metadata.mission +
                                          "'"};
            return with_error(result, error);
        }
        Dictionary started = start_mission(string_from_view(data.metadata.mission));
        if (started.get("disposition", String()) != String("ok")) {
            return started;
        }
        Dictionary playing = menu_action("loading_complete");
        if (playing.get("disposition", String()) != String("ok")) {
            return playing;
        }
    }
    just_godot::JCStateRestoreGate gate;
    gate.restore_enabled = true; // explicit user load; backend/mission still checked
    auto restored = session_->restore_save_state(std::span<const std::uint8_t>(data.payload), gate);
    if (!restored.has_value()) {
        return with_error(result, restored.error());
    }
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(session_->flow_state()));
    result["slot"] = slot;
    result["metadata"] = slot_metadata_dictionary(data.metadata);
    result["records"] = static_cast<int64_t>(restored.value());
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::list_slots() {
    Dictionary result = flow_result(session_.get());
    result["directory"] = save_directory();
    result["slots"] = Array();
    result["invalid_slots"] = Array();
    if (!slot_store_.has_value()) {
        return with_error(result, slot_error("list_slots: save_directory_not_configured"));
    }
    auto listing = slot_store_->list();
    if (!listing.has_value()) {
        return with_error(result, listing.error());
    }
    Array slots;
    for (const just_godot::JCSaveSlotEntry &entry : listing.value().slots) {
        Dictionary item = slot_metadata_dictionary(entry.metadata);
        item["payload_size"] = static_cast<int64_t>(entry.payload_size);
        item["payload_hash"] = static_cast<int64_t>(entry.payload_hash);
        slots.push_back(item);
    }
    Array invalid;
    for (const std::uint32_t index : listing.value().invalid_slots) {
        invalid.push_back(static_cast<int64_t>(index));
    }
    result["slots"] = slots;
    result["invalid_slots"] = invalid;
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::delete_slot(int64_t slot) {
    Dictionary result = flow_result(session_.get());
    if (!slot_store_.has_value()) {
        return with_error(result, slot_error("delete_slot: save_directory_not_configured"));
    }
    if (slot < 0 || slot > static_cast<int64_t>(just_godot::kSaveSlotMaxIndex)) {
        return with_error(result, slot_error("delete_slot: invalid_slot"));
    }
    auto removed = slot_store_->remove(static_cast<std::uint32_t>(slot));
    if (!removed.has_value()) {
        return with_error(result, removed.error());
    }
    result["slot"] = slot;
    result["removed"] = removed.value();
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::menu_action(const String &action) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("menu_action: boot() has not run"));
    }
    const std::string name = string_to_view(action);
    const auto event = just_godot::jc_game_menu_event_from_name(name);
    if (!event.has_value()) {
        return with_error(result, bridge_error("menu_action: unknown action '" + name + "'"));
    }
    auto transitioned = session_->transition(*event);
    if (!transitioned.has_value()) {
        return with_error(result, transitioned.error());
    }
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(transitioned.value()));
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::set_substates(int64_t mask) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("set_substates: boot() has not run"));
    }
    session_->set_substates(static_cast<std::uint8_t>(mask & 0xFF));
    result["substates"] = static_cast<int64_t>(session_->substates());
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::build_snapshot_dictionary() const {
    if (session_ == nullptr) {
        // Zeroed snapshot with flow "" (the no-session convention).
        JCGameSnapshot snapshot;
        snapshot.flow = JCGameFlowState::Boot;
        Dictionary result = snapshot_dictionary(snapshot);
        result["flow"] = String();
        return result;
    }
    // The session's phase-12 snapshot is the single source (it carries the
    // player, flight/water, W5.3/W5.6 command state, W5.4 sequence, W5.5
    // mission HUD and the canonical hash); this bridge only maps it to
    // Variants. Before W5.6 the bridge rebuilt a partial snapshot by hand and
    // lost the command-state block; the session accessor is the fix.
    return snapshot_dictionary(session_->current_snapshot());
}

PackedByteArray JCGameBridge::pack_input_frame(float move_x, float move_z, float look_pitch,
                                               float look_yaw, int64_t action_bits) {
    just_godot::JCGameInputSample sample;
    sample.move_x = move_x;
    sample.move_z = move_z;
    sample.look_pitch = look_pitch;
    sample.look_yaw = look_yaw;
    // Clamp into the unsigned frame field (the same rule as the dict path).
    if (action_bits <= 0) {
        sample.action_bits = 0;
    } else if (action_bits > 0xFFFFFFFFll) {
        sample.action_bits = 0xFFFFFFFFu;
    } else {
        sample.action_bits = static_cast<std::uint32_t>(action_bits);
    }
    const just_godot::JCInputFrame frame = just_godot::jc_quantize_input_frame(sample);
    const std::vector<std::uint8_t> packed =
        just_godot::jc_pack_input_frames(std::span<const just_godot::JCInputFrame>(&frame, 1));
    return packed_from_bytes(packed);
}

Dictionary JCGameBridge::unpack_input_frame(const PackedByteArray &bytes) {
    Dictionary result;
    result["error"] = Dictionary();
    const std::span<const std::uint8_t> input = byte_span(bytes);
    if (input.size() != just_godot::kJCReplayFrameSize) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(
            just_godot::JCError{just_godot::JCErrorCode::malformed, "game_bridge",
                                static_cast<just_godot::JCOffset>(input.size()),
                                "unpack_input_frame: the frame is not exactly 8 replay bytes"});
        return result;
    }
    auto unpacked = just_godot::jc_unpack_input_frames(input);
    if (!unpacked.has_value()) {
        result["disposition"] = String("error");
        result["error"] = make_error_dictionary(unpacked.error());
        return result;
    }
    const just_godot::JCInputFrame &frame = unpacked.value().front();
    Dictionary decoded;
    decoded["move_x"] = static_cast<float>(frame.move_x) / 127.0f;
    decoded["move_z"] = static_cast<float>(frame.move_z) / 127.0f;
    decoded["look_pitch"] = static_cast<float>(frame.look_pitch) / 127.0f;
    decoded["look_yaw"] = static_cast<float>(frame.look_yaw) / 127.0f;
    decoded["action_bits"] = static_cast<int64_t>(frame.actions);
    result["disposition"] = String("ok");
    result["frame"] = decoded;
    return result;
}

// --- W11.1 FMV manifest/timing exposure ----------------------------------------------

Dictionary JCGameBridge::fmv_manifest_summary(const String &metadata_json) {
    Dictionary result;
    result["disposition"] = String("error");
    result["manifest"] = Dictionary();
    result["error"] = Dictionary();
    auto parsed = just_godot::jc_parse_fmv_manifest_json(string_to_view(metadata_json));
    if (!parsed.has_value()) {
        result["error"] = make_error_dictionary(parsed.error());
        return result;
    }
    auto validated = just_godot::jc_validate_fmv_manifest(parsed.value());
    if (!validated.has_value()) {
        result["error"] = make_error_dictionary(validated.error());
        return result;
    }
    const just_godot::JCFmvManifest &manifest = validated.value();
    Dictionary summary;
    summary["schema_version"] = static_cast<int64_t>(manifest.schema_version);
    summary["source_path"] = string_from_view(manifest.source_path);
    summary["source_hash"] = static_cast<int64_t>(manifest.source_hash);
    summary["frame_width"] = static_cast<int64_t>(manifest.frame_width);
    summary["frame_height"] = static_cast<int64_t>(manifest.frame_height);
    summary["frame_count"] = static_cast<int64_t>(manifest.frame_count);
    summary["fps_num"] = static_cast<int64_t>(manifest.fps_num);
    summary["fps_den"] = static_cast<int64_t>(manifest.fps_den);
    summary["duration_seconds"] = manifest.duration_seconds;
    summary["mission_steps"] =
        static_cast<int64_t>(just_godot::jc_mission_steps_for_duration(manifest.duration_seconds));
    summary["video_output_name"] = string_from_view(manifest.video_output_name);
    summary["video_size"] = static_cast<int64_t>(manifest.video_size);
    summary["video_content_hash"] = static_cast<int64_t>(manifest.video_content_hash);
    summary["ffmpeg_version"] = string_from_view(manifest.ffmpeg_version);
    summary["backend"] = string_from_view(manifest.backend);
    Array frame_hashes;
    for (const std::uint64_t frame_hash : manifest.frame_hashes) {
        frame_hashes.push_back(static_cast<int64_t>(frame_hash));
    }
    summary["frame_hashes"] = frame_hashes;
    Array tracks;
    for (const just_godot::JCFmvAudioTrack &track : manifest.audio_tracks) {
        Dictionary row;
        row["source_index"] = static_cast<int64_t>(track.source_index);
        row["output_name"] = string_from_view(track.output_name);
        row["sample_rate"] = static_cast<int64_t>(track.sample_rate);
        row["channels"] = static_cast<int64_t>(track.channels);
        row["size"] = static_cast<int64_t>(track.size);
        row["content_hash"] = static_cast<int64_t>(track.content_hash);
        tracks.push_back(row);
    }
    summary["audio_tracks"] = tracks;
    summary["canonical_hash"] =
        static_cast<int64_t>(just_godot::jc_fmv_manifest_canonical_hash(manifest));
    result["disposition"] = String("ok");
    result["manifest"] = summary;
    return result;
}

int64_t JCGameBridge::fmv_mission_steps(double duration_seconds) {
    return static_cast<int64_t>(just_godot::jc_mission_steps_for_duration(duration_seconds));
}

double JCGameBridge::fmv_frame_due_wall_time(int64_t frame, int64_t fps_num, int64_t fps_den,
                                             double wall_start) {
    auto clamp_u32 = [](int64_t value) {
        if (value <= 0) {
            return std::uint32_t{0};
        }
        if (value >= static_cast<int64_t>(UINT32_MAX)) {
            return UINT32_MAX;
        }
        return static_cast<std::uint32_t>(value);
    };
    return just_godot::jc_fmv_frame_due_wall_time(clamp_u32(frame), clamp_u32(fps_num),
                                                  clamp_u32(fps_den), wall_start);
}

Dictionary JCGameBridge::fmv_decode_next(int64_t frames_decoded, int64_t frame_count) {
    auto clamp_u32 = [](int64_t value) {
        if (value <= 0) {
            return std::uint32_t{0};
        }
        if (value >= static_cast<int64_t>(UINT32_MAX)) {
            return UINT32_MAX;
        }
        return static_cast<std::uint32_t>(value);
    };
    just_godot::JCFmvPlaybackCursor cursor;
    cursor.frames_decoded = clamp_u32(frames_decoded);
    just_godot::jc_fmv_playback_decode_next(cursor, clamp_u32(frame_count));
    Dictionary result;
    result["frames_decoded"] = static_cast<int64_t>(cursor.frames_decoded);
    result["finished"] = cursor.finished;
    return result;
}

Vector3 JCGameBridge::camera_desired_position(Vector3 player_reference, float yaw_radians,
                                              float pitch_radians, bool first_person) {
    // W4.2 camera seam exposure (pure; constants single-sourced in
    // player_controller.hpp via jc_camera_desired_position). Presentation
    // only: nothing here enters the simulation.
    const std::array<float, 3> position = just_godot::jc_camera_desired_position(
        {player_reference.x, player_reference.y, player_reference.z}, yaw_radians, pitch_radians,
        first_person ? just_godot::JCCameraMode::first_person
                     : just_godot::JCCameraMode::third_person);
    return Vector3(position[0], position[1], position[2]);
}

String JCGameBridge::weapon_fire_sound_name(int64_t sound_fire_id) {
    // W6.2: single source for the native sound-id mapping (combat.hpp).
    if (sound_fire_id < 0 || sound_fire_id > 0xFFFFll) {
        return String();
    }
    return string_from_view(just_godot::jc_weapon_fire_sound_name(static_cast<int>(sound_fire_id)));
}

Dictionary JCGameBridge::camera_constants() {
    // The decoded/native camera constants in one fixed-order Dictionary (the
    // single-source exposure for the rig's segment composition).
    Dictionary constants;
    constants["up"] = just_godot::kJCCameraThirdPersonUp;
    constants["back"] = just_godot::kJCCameraThirdPersonBack;
    constants["side"] = just_godot::kJCCameraThirdPersonSide;
    constants["first_person_up"] = just_godot::kJCCameraFirstPersonUp;
    constants["first_person_back"] = just_godot::kJCCameraFirstPersonBack;
    constants["segment_margin"] = just_godot::kJCCameraSegmentMargin;
    constants["min_distance"] = just_godot::kJCCameraSegmentMinDistance;
    constants["eye_pull"] = just_godot::kJCCameraEyePull;
    constants["bounded_push"] = just_godot::kJCCameraBoundedPush;
    constants["max_pitch"] = just_godot::kJCCameraMaxPitch;
    return constants;
}

Dictionary JCGameBridge::material_plan() {
    // The W2.1 mapping table exposure (single source: the pure plan table via
    // JCMaterialBuilder::material_plan; deterministic, no engine state).
    return JCMaterialBuilder::material_plan();
}

Dictionary JCGameBridge::prop_batch_plan_report(const PackedStringArray &families,
                                                const PackedInt32Array &lod_levels,
                                                const PackedFloat32Array &distances,
                                                int64_t max_instances_per_batch,
                                                int64_t max_batches,
                                                const PackedInt64Array &triangle_counts) {
    // W13.1: the static prop batching plan exposure. Fixed field order on
    // every path; the grouping/budget rule lives in the pure seam
    // (just_godot::jc_plan_prop_batches), the LOD bands in
    // jc_prop_lod_level_index. W13.2 adds the optional per-item triangle
    // census and the instrumentation `stats` block.
    Dictionary result;
    result["disposition"] = String("ok");
    result["error"] = Dictionary();
    result["families"] = Array();
    result["groups"] = Array();
    result["batch_count"] = static_cast<int64_t>(0);
    result["batched_instances"] = static_cast<int64_t>(0);
    result["single_instances"] = static_cast<int64_t>(0);
    result["flushed_batches"] = static_cast<int64_t>(0);
    result["dropped_batches"] = static_cast<int64_t>(0);
    result["dropped_instances"] = static_cast<int64_t>(0);
    result["item_count"] = static_cast<int64_t>(0);
    result["batched_triangles"] = static_cast<int64_t>(0);
    result["single_triangles"] = static_cast<int64_t>(0);
    Array lod_bands;
    lod_bands.push_back(static_cast<double>(just_godot::kJCStreamLodBandNearMeters));
    lod_bands.push_back(static_cast<double>(just_godot::kJCStreamLodBandFarMeters));
    result["lod_bands"] = lod_bands;
    result["lod_threshold_provenance"] = String("native");
    Dictionary budget;
    budget["max_instances_per_batch"] = static_cast<int64_t>(1);
    budget["max_batches"] = static_cast<int64_t>(0);
    result["budget"] = budget;
    Dictionary stats;
    stats["meshes"] = static_cast<int64_t>(0);
    stats["draws"] = static_cast<int64_t>(0);
    stats["triangles"] = static_cast<int64_t>(0);
    stats["dropped_instances"] = static_cast<int64_t>(0);
    stats["plan_hash"] = static_cast<int64_t>(0);
    result["stats"] = stats;
    result["plan_hash"] = static_cast<int64_t>(0);

    if (families.size() != lod_levels.size() || families.size() != distances.size()) {
        return with_error(
            result, just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                        "prop_batch_plan_report: families, lod_levels "
                                        "and distances must have equal length"});
    }
    if (triangle_counts.size() != 0 && triangle_counts.size() != families.size()) {
        return with_error(
            result, just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                        "prop_batch_plan_report: triangle_counts must be "
                                        "empty or the same length as families"});
    }

    std::vector<just_godot::JcPropBatchItem> items;
    items.reserve(static_cast<std::size_t>(families.size()));
    for (int64_t index = 0; index < families.size(); ++index) {
        just_godot::JcPropBatchItem item;
        item.family = std::string(families[index].utf8().get_data());
        item.lod_levels =
            lod_levels[index] < 0 ? 0u : static_cast<std::uint32_t>(lod_levels[index]);
        item.distance_meters = distances[index] < 0.0f ? 0.0f : distances[index];
        const int64_t triangles = triangle_counts.size() == 0 ? 0 : triangle_counts[index];
        item.triangles = triangles <= 0 ? 0u : static_cast<std::uint32_t>(triangles);
        items.push_back(std::move(item));
    }
    just_godot::JcPropBatchBudget batch_budget;
    batch_budget.max_instances_per_batch =
        max_instances_per_batch <= 0 ? 1u : static_cast<std::uint32_t>(max_instances_per_batch);
    batch_budget.max_batches = max_batches <= 0 ? 0u : static_cast<std::uint32_t>(max_batches);
    budget["max_instances_per_batch"] = static_cast<int64_t>(batch_budget.max_instances_per_batch);
    budget["max_batches"] = static_cast<int64_t>(batch_budget.max_batches);
    result["budget"] = budget;

    const just_godot::JcPropBatchPlan plan = just_godot::jc_plan_prop_batches(items, batch_budget);

    // The family aggregate: first-seen family order (the plan's attach order),
    // with the per-family instance/batch counts and the LOD levels that
    // actually produced a batch (ascending).
    Array family_rows;
    Array groups;
    for (const just_godot::JcPropBatchGroup &group : plan.groups) {
        Dictionary row;
        row["family"] = String(group.family.c_str());
        row["lod_level"] = static_cast<int64_t>(group.lod_level);
        row["batch"] = static_cast<int64_t>(group.batch);
        row["instances"] = static_cast<int64_t>(group.item_indices.size());
        row["first_item"] = static_cast<int64_t>(group.item_indices.front());
        Array group_items;
        for (const std::uint32_t item_index : group.item_indices) {
            group_items.push_back(static_cast<int64_t>(item_index));
        }
        row["items"] = group_items;
        groups.push_back(row);

        bool merged = false;
        for (int64_t index = 0; index < family_rows.size(); ++index) {
            Dictionary existing = family_rows[index];
            if (String(existing.get("family", String())) != String(group.family.c_str())) {
                continue;
            }
            existing["instances"] = static_cast<int64_t>(existing.get("instances", 0)) +
                                    static_cast<int64_t>(group.item_indices.size());
            existing["batches"] = static_cast<int64_t>(existing.get("batches", 0)) + 1;
            Array levels = existing.get("lod_levels", Array());
            const int64_t level = static_cast<int64_t>(group.lod_level);
            if (!levels.has(level)) {
                levels.push_back(level);
            }
            existing["lod_levels"] = levels;
            family_rows[index] = existing;
            merged = true;
            break;
        }
        if (!merged) {
            Dictionary row_family;
            row_family["family"] = String(group.family.c_str());
            row_family["instances"] = static_cast<int64_t>(group.item_indices.size());
            row_family["batches"] = static_cast<int64_t>(1);
            Array levels;
            levels.push_back(static_cast<int64_t>(group.lod_level));
            row_family["lod_levels"] = levels;
            family_rows.push_back(row_family);
        }
    }

    result["families"] = family_rows;
    result["groups"] = groups;
    result["batch_count"] = static_cast<int64_t>(plan.batch_count);
    result["batched_instances"] = static_cast<int64_t>(plan.batched_instances);
    result["single_instances"] = static_cast<int64_t>(plan.single_instances);
    result["flushed_batches"] = static_cast<int64_t>(plan.flushed_batches);
    result["dropped_batches"] = static_cast<int64_t>(plan.dropped_batches);
    result["dropped_instances"] = static_cast<int64_t>(plan.dropped_instances);
    result["item_count"] = static_cast<int64_t>(items.size());
    result["batched_triangles"] = static_cast<int64_t>(plan.batched_triangles);
    result["single_triangles"] = static_cast<int64_t>(plan.single_triangles);
    const just_godot::JcPropBatchStats plan_stats = just_godot::jc_prop_batch_stats(plan);
    Dictionary stats_out;
    stats_out["meshes"] = static_cast<int64_t>(plan_stats.meshes);
    stats_out["draws"] = static_cast<int64_t>(plan_stats.draws);
    stats_out["triangles"] = static_cast<int64_t>(plan_stats.triangles);
    stats_out["dropped_instances"] = static_cast<int64_t>(plan_stats.dropped_instances);
    stats_out["plan_hash"] = static_cast<int64_t>(plan_stats.plan_hash);
    result["stats"] = stats_out;
    result["plan_hash"] = static_cast<int64_t>(plan.plan_hash);
    return result;
}

Dictionary JCGameBridge::material_pass_policy_report() {
    // The W2.8 pass/alpha policy exposure (single source:
    // JCMaterialBuilder::pass_policy_report; deterministic).
    return JCMaterialBuilder::pass_policy_report();
}

Dictionary JCGameBridge::terrain_render_report() {
    // The W2.2 terrain render report exposure (single source: the pure
    // terrain plan + sun/atmosphere seam via
    // JCMaterialBuilder::terrain_render_report; deterministic).
    return JCMaterialBuilder::terrain_render_report();
}

Dictionary JCGameBridge::sky_setup_report() {
    // The W2.3 sky/atmosphere setup report exposure (single source: the
    // native §5.10 constants + fog law + light basis via
    // JCMaterialBuilder::sky_setup_report; deterministic, loads no shaders).
    return JCMaterialBuilder::sky_setup_report();
}

Dictionary JCGameBridge::water_render_report() {
    // The W2.4 water render report exposure (single source: the pure water
    // plan via JCMaterialBuilder::water_render_report; deterministic, loads
    // only jc_water.gdshader).
    return JCMaterialBuilder::water_render_report();
}

Dictionary JCGameBridge::water_clipmap_plan(double eye_x, double eye_y, double eye_z,
                                            double level_m, double scene_origin_y) {
    // W14.12 (C1): the per-camera clipmap from the attached terrain plan. The
    // tile rule and strip layout are the pure water_clipmap module; this
    // wrapper only samples the session heightfield for the sea mask and packs
    // the result for Godot. Fixed key presence on every path.
    Dictionary result;
    result["disposition"] = String("skipped");
    result["reason"] = String();
    result["level_m"] = level_m;
    result["scene_origin_y"] = scene_origin_y;
    result["scene_local_level_m"] = level_m - scene_origin_y;
    Array anchor;
    anchor.push_back(static_cast<int64_t>(0));
    anchor.push_back(static_cast<int64_t>(0));
    result["anchor"] = anchor;
    result["tile_count"] = static_cast<int64_t>(0);
    result["high_tiles"] = static_cast<int64_t>(0);
    result["low_tiles"] = static_cast<int64_t>(0);
    result["real_triangles"] = static_cast<int64_t>(0);
    result["strip_primitives"] = static_cast<int64_t>(0);
    result["hash"] = static_cast<int64_t>(0);
    result["mesh_hash"] = static_cast<int64_t>(0);
    result["vertices"] = PackedVector3Array();
    result["indices"] = PackedInt32Array();
    result["tiles"] = Array();
    result["provenance"] = String("decoded");
    result["note"] = String("section 5.5 clipmap; the sea mask is the caller's heightfield "
                            "comparison (scene-local ground vs world level)");
    if (session_ == nullptr) {
        result["disposition"] = String("error");
        result["reason"] = String("water_clipmap_plan: boot() has not run");
        return result;
    }
    const just_godot::TerrainWorldPlan *terrain = session_->terrain_plan();
    if (terrain == nullptr || !terrain->capsule_field.has_value()) {
        result["reason"] = String("no terrain heightfield attached (load_terrain_global first)");
        return result;
    }
    const just_godot::TerrainHeightfield &field = *terrain->capsule_field;
    const float level = static_cast<float>(level_m);
    const float origin_y = static_cast<float>(scene_origin_y);
    const just_godot::JcWaterMask mask = [&field, level, origin_y](float world_x, float world_z) {
        const auto ground = just_godot::jc_terrain_sample_bilinear(
            field, world_x, world_z, just_godot::TerrainSourceSlot::Drawn);
        if (!ground.has_value()) {
            return true; // outside the decoded heightfield = open sea
        }
        return ground.value() - origin_y < level - 0.2f;
    };
    const just_godot::JcWaterClipmapEye eye{static_cast<float>(eye_x), static_cast<float>(eye_y),
                                            static_cast<float>(eye_z)};
    const just_godot::JcWaterClipmapPlan plan =
        just_godot::jc_water_clipmap_plan(eye, level, origin_y, mask);
    if (plan.tiles.empty()) {
        result["reason"] = String("the clipmap selected no tile (dry mask or non-finite eye)");
        result["hash"] = static_cast<int64_t>(plan.hash);
        return result;
    }
    const just_godot::JcWaterClipmapMesh mesh = just_godot::jc_water_clipmap_mesh(plan);
    PackedVector3Array vertices;
    vertices.resize(static_cast<int64_t>(mesh.vertices.size()));
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        vertices[static_cast<int64_t>(i)] =
            Vector3(mesh.vertices[i].x, mesh.vertices[i].y, mesh.vertices[i].z);
    }
    PackedInt32Array indices;
    indices.resize(static_cast<int64_t>(mesh.indices.size()));
    for (std::size_t i = 0; i < mesh.indices.size(); ++i) {
        indices[static_cast<int64_t>(i)] = static_cast<int32_t>(mesh.indices[i]);
    }
    Array tiles;
    for (const just_godot::JcWaterClipmapTile &tile : plan.tiles) {
        Dictionary entry;
        entry["level"] = static_cast<int64_t>(tile.level);
        entry["origin_x"] = tile.origin_x;
        entry["origin_z"] = tile.origin_z;
        entry["size"] = tile.size;
        entry["grid_n"] = static_cast<int64_t>(tile.grid_n);
        entry["real_triangles"] = static_cast<int64_t>(tile.real_triangles);
        tiles.push_back(entry);
    }
    anchor[0] = static_cast<int64_t>(plan.anchor_x);
    anchor[1] = static_cast<int64_t>(plan.anchor_z);
    result["anchor"] = anchor;
    result["tile_count"] = static_cast<int64_t>(plan.tiles.size());
    result["high_tiles"] = static_cast<int64_t>(plan.high_tiles);
    result["low_tiles"] = static_cast<int64_t>(plan.low_tiles);
    result["real_triangles"] = static_cast<int64_t>(plan.real_triangles);
    result["strip_primitives"] = static_cast<int64_t>(plan.strip_primitives);
    result["hash"] = static_cast<int64_t>(plan.hash);
    result["mesh_hash"] = static_cast<int64_t>(mesh.hash);
    result["vertices"] = vertices;
    result["indices"] = indices;
    result["tiles"] = tiles;
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::shadow_render_report() {
    // The W2.5 shadow-mask report exposure (single source: the pure shadow
    // plan via JCMaterialBuilder::shadow_render_report; deterministic, loads
    // only jc_shadow_mask.gdshader).
    return JCMaterialBuilder::shadow_render_report();
}

Vector3 JCGameBridge::shadow_follow_centre(const Vector3 &eye) {
    // §5.6 follow rule, no ground sample: 64 m cells + camera-height delta.
    const std::array<float, 3> centre =
        just_godot::jc_shadow_mask_follow_centre({eye.x, eye.y, eye.z});
    return Vector3(centre[0], centre[1], centre[2]);
}

Vector3 JCGameBridge::shadow_receiver_uv(const Vector3 &world) {
    // §5.6 exact receiver rows: (u, v, depth).
    const std::array<float, 3> uv =
        just_godot::jc_shadow_mask_receiver_uv({world.x, world.y, world.z});
    return Vector3(uv[0], uv[1], uv[2]);
}

Dictionary JCGameBridge::vegetation_plan_report(float anchor_x, float anchor_z) {
    // The W2.6 content-side plan: decoded tables/map/heightfield in, the native
    // scatter out. Fixed key order on every path; a failure is the structured
    // bridge error and the remaining fields stay at their zero shapes.
    Dictionary result;
    result["disposition"] = String("skipped");
    result["error"] = Dictionary();
    Array anchor;
    anchor.push_back(anchor_x);
    anchor.push_back(anchor_z);
    result["anchor"] = anchor;
    result["types"] = Array();
    result["sets"] = Array();
    result["grass_types"] = Array();
    result["tree_transforms"] = PackedFloat32Array();
    result["grass_transforms"] = PackedFloat32Array();
    result["cards"] = Array();
    result["census"] = Array();
    result["fallbacks"] = Array();
    result["textures"] = Dictionary();
    result["lod_rules"] = Array();
    result["fallback_aliases"] = Array();
    result["stats"] = Dictionary();
    result["hash"] = static_cast<int64_t>(0);
    result["material_report"] = JCMaterialBuilder::vegetation_material_report();

    auto fail = [&result](const just_godot::JCError &error) -> Dictionary {
        return with_error(result, error);
    };
    if (session_ == nullptr) {
        return fail(just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                        "vegetation_plan_report: boot() has not run"});
    }
    if (content_ == nullptr) {
        return fail(just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                        "vegetation_plan_report: the content service is not "
                                        "open (boot with an install root or call content_open)"});
    }
    const std::shared_ptr<just_godot::ArchiveReader> &reader = content_->archive_reader();

    // 1. The three decoded XML tables.
    auto table = just_godot::jc_load_vegetation_table(*reader, "pc.tab");
    if (!table.has_value()) {
        return fail(table.error());
    }

    // 2. The decoded heightfield and land-cover map.
    auto heights = content_->resolve_record(just_godot::kTerrainGlobalHeightsRecordId);
    if (!heights.has_value()) {
        return fail(heights.error());
    }
    if (!heights.value().has_value()) {
        return fail(just_godot::JCError{
            just_godot::JCErrorCode::out_of_range, "pc.tab", 0,
            "terrain height record " + std::to_string(just_godot::kTerrainGlobalHeightsRecordId) +
                " not found"});
    }
    const std::vector<std::uint8_t> &height_bytes = heights.value().value();
    auto field = just_godot::jc_parse_global_heights(
        std::span<const std::uint8_t>(height_bytes.data(), height_bytes.size()),
        "GlobalHeights.raw");
    if (!field.has_value()) {
        return fail(field.error());
    }
    auto cover_bytes = content_->resolve_record(just_godot::kVegetationLandCoverRecordId);
    if (!cover_bytes.has_value()) {
        return fail(cover_bytes.error());
    }
    if (!cover_bytes.value().has_value()) {
        return fail(just_godot::JCError{
            just_godot::JCErrorCode::out_of_range, "pc.tab", 0,
            "vegetation land-cover record " +
                std::to_string(just_godot::kVegetationLandCoverRecordId) + " not found"});
    }
    const std::vector<std::uint8_t> &cover_payload = cover_bytes.value().value();
    auto cover_image = just_godot::jc_decode_image(
        std::span<const std::uint8_t>(cover_payload.data(), cover_payload.size()),
        "vegetation_land_cover");
    if (!cover_image.has_value()) {
        return fail(cover_image.error());
    }
    const just_godot::TextureLevel &cover_level = cover_image.value().level(0, 0);
    just_godot::JcVegetationLandCover land_cover;
    land_cover.rgba = cover_level.rgba;
    land_cover.width = cover_level.width;
    land_cover.height = cover_level.height;
    land_cover.origin_x = field.value().origin_x;
    land_cover.origin_z = field.value().origin_z;
    land_cover.span_x = static_cast<float>(just_godot::kTerrainGridWidth) * field.value().cell_size;
    land_cover.span_z =
        static_cast<float>(just_godot::kTerrainGridHeight) * field.value().cell_size;

    // 3. The native scatter (documented constants; anchor from the caller).
    just_godot::JcVegetationOptions options;
    options.anchor_x = anchor_x;
    options.anchor_z = anchor_z;
    auto planned =
        just_godot::jc_plan_vegetation(table.value(), land_cover, field.value(), options);
    if (!planned.has_value()) {
        return fail(planned.error());
    }
    const just_godot::JcVegetationPlan &plan = planned.value();

    // 4. The report fields.
    Array types;
    for (std::size_t i = 0; i < table.value().types.size(); ++i) {
        const just_godot::JcVegetationTypeRecord &record = table.value().types[i];
        Dictionary entry;
        entry["index"] = static_cast<int64_t>(i);
        entry["name"] = String(record.name.c_str());
        entry["lod"] = String(record.lod.c_str());
        entry["radius"] = record.radius;
        entry["bushcount"] = static_cast<int64_t>(record.bushcount);
        entry["has_collision"] = record.has_collision;
        Array sprite;
        for (const float value : record.point_sprite) {
            sprite.push_back(value);
        }
        entry["point_sprite"] = sprite;
        types.push_back(entry);
    }
    result["types"] = types;
    Array sets;
    for (const just_godot::JcVegetationSetRecord &record : table.value().sets) {
        Dictionary entry;
        entry["name"] = String(record.name.c_str());
        entry["trees"] = static_cast<int64_t>(record.trees.size());
        entry["bushes"] = static_cast<int64_t>(record.bushes.size());
        entry["grasses"] = static_cast<int64_t>(record.grasses.size());
        entry["max_slope"] = record.max_slope;
        entry["min_height"] = record.min_height;
        entry["far_tree_layer"] = static_cast<int64_t>(record.far_tree_layer);
        sets.push_back(entry);
    }
    result["sets"] = sets;
    Array grass_types;
    for (std::size_t i = 0; i < table.value().grass_types.size(); ++i) {
        const just_godot::JcGrassTypeRecord &record = table.value().grass_types[i];
        Dictionary entry;
        entry["index"] = static_cast<int64_t>(i);
        entry["name"] = String(record.object_name.c_str());
        Array rect;
        for (const float value : record.rect) {
            rect.push_back(value);
        }
        entry["rect"] = rect;
        entry["width"] = record.width;
        entry["height"] = record.height;
        grass_types.push_back(entry);
    }
    result["grass_types"] = grass_types;

    PackedFloat32Array tree_transforms;
    tree_transforms.resize(static_cast<int32_t>(plan.trees.size() * 6));
    for (std::size_t i = 0; i < plan.trees.size(); ++i) {
        const just_godot::JcVegetationInstance &instance = plan.trees[i];
        const std::size_t base = i * 6;
        tree_transforms[base + 0] = static_cast<float>(instance.type_index);
        tree_transforms[base + 1] = instance.x;
        tree_transforms[base + 2] = instance.y;
        tree_transforms[base + 3] = instance.z;
        tree_transforms[base + 4] = instance.yaw;
        tree_transforms[base + 5] = instance.scale;
    }
    result["tree_transforms"] = tree_transforms;
    PackedFloat32Array grass_transforms;
    grass_transforms.resize(static_cast<int32_t>(plan.grass.size() * 6));
    for (std::size_t i = 0; i < plan.grass.size(); ++i) {
        const just_godot::JcVegetationInstance &instance = plan.grass[i];
        const std::size_t base = i * 6;
        grass_transforms[base + 0] = static_cast<float>(instance.type_index);
        grass_transforms[base + 1] = instance.x;
        grass_transforms[base + 2] = instance.y;
        grass_transforms[base + 3] = instance.z;
        grass_transforms[base + 4] = instance.yaw;
        grass_transforms[base + 5] = instance.scale;
    }
    result["grass_transforms"] = grass_transforms;

    Array cards;
    for (std::size_t i = 0; i < table.value().types.size(); ++i) {
        const just_godot::JcVegetationTypeRecord &record = table.value().types[i];
        std::uint32_t count = 0;
        for (const just_godot::JcVegetationCard &card : plan.cards) {
            if (card.type_index == i) {
                ++count;
            }
        }
        if (count == 0) {
            continue;
        }
        Dictionary entry;
        entry["type_index"] = static_cast<int64_t>(i);
        entry["name"] = String(record.name.c_str());
        Array rect;
        for (const float value : record.point_sprite) {
            rect.push_back(value);
        }
        entry["uv_rect"] = rect;
        entry["radius"] = record.radius;
        entry["rect_fallback"] = !(record.point_sprite[2] > record.point_sprite[0] &&
                                   record.point_sprite[3] > record.point_sprite[1]);
        entry["count"] = static_cast<int64_t>(count);
        cards.push_back(entry);
    }
    result["cards"] = cards;

    Array census;
    for (const just_godot::JcVegetationTypeCensus &row : plan.census) {
        Dictionary entry;
        entry["name"] = String(row.name.c_str());
        entry["is_grass"] = row.is_grass;
        entry["has_lod"] = row.has_lod_name;
        entry["picked"] = static_cast<int64_t>(row.picked);
        entry["placed"] = static_cast<int64_t>(row.placed);
        entry["fallback_from"] = static_cast<int64_t>(row.fallback_from);
        entry["fallback_to"] = static_cast<int64_t>(row.fallback_to);
        census.push_back(entry);
    }
    result["census"] = census;
    Array fallbacks;
    for (const just_godot::JcVegetationFallback &row : plan.fallbacks) {
        Dictionary entry;
        entry["missing"] = String(row.missing.c_str());
        entry["stand_in"] = String(row.stand_in.c_str());
        entry["reason"] = String(row.reason.c_str());
        entry["count"] = static_cast<int64_t>(row.count);
        fallbacks.push_back(entry);
    }
    result["fallbacks"] = fallbacks;

    // Texture census: metadata only (the layer resolves the actual Godot
    // textures through content_resolve_record/content_resolve_sarc_entry).
    Dictionary textures;
    auto texture_entry = [](const char *label, std::uint32_t record_id,
                            const std::optional<std::vector<std::uint8_t>> &bytes) {
        Dictionary entry;
        entry["record_id"] = static_cast<int64_t>(record_id);
        entry["label"] = String(label);
        bool resolved = bytes.has_value() && !bytes->empty();
        entry["resolved"] = resolved;
        entry["width"] = 0;
        entry["height"] = 0;
        entry["format"] = String();
        entry["hash"] = static_cast<int64_t>(0);
        if (resolved) {
            auto decoded = just_godot::jc_decode_image(
                std::span<const std::uint8_t>(bytes->data(), bytes->size()), label);
            if (decoded.has_value()) {
                const just_godot::TextureLevel &level = decoded.value().level(0, 0);
                entry["width"] = static_cast<int64_t>(level.width);
                entry["height"] = static_cast<int64_t>(level.height);
                entry["format"] =
                    String(just_godot::jc_texture_format_name(decoded.value().format));
                std::uint64_t hash = 0xcbf29ce484222325ULL;
                for (const std::uint8_t byte : level.rgba) {
                    hash ^= byte;
                    hash *= 0x100000001b3ULL;
                }
                entry["hash"] = static_cast<int64_t>(hash);
            }
        }
        return entry;
    };
    auto tree_point = content_->resolve_record(just_godot::kVegetationTreePointRecordId);
    textures["tree_point"] = texture_entry(
        "TreePoint.dds", just_godot::kVegetationTreePointRecordId,
        tree_point.has_value() ? tree_point.value() : std::optional<std::vector<std::uint8_t>>());
    Dictionary grass_entry;
    grass_entry["record_id"] = static_cast<int64_t>(0);
    grass_entry["entry"] = String(std::string(just_godot::kGrassAtlasEntryName).c_str());
    grass_entry["engine_name"] = String(std::string(just_godot::kGrassAtlasEngineName).c_str());
    grass_entry["resolved"] = false;
    grass_entry["width"] = 0;
    grass_entry["height"] = 0;
    grass_entry["format"] = String();
    const auto grass_matches = reader->find_entries(just_godot::kGrassAtlasEntryName);
    if (!grass_matches.empty()) {
        grass_entry["record_id"] = static_cast<int64_t>(grass_matches.front().record.id);
        auto grass_bytes =
            reader->read_entry(grass_matches.front().record, grass_matches.front().name);
        if (grass_bytes.has_value() && !grass_bytes.value().empty()) {
            auto decoded = just_godot::jc_decode_image(
                std::span<const std::uint8_t>(grass_bytes.value().data(),
                                              grass_bytes.value().size()),
                "grass.dds");
            if (decoded.has_value()) {
                const just_godot::TextureLevel &level = decoded.value().level(0, 0);
                grass_entry["resolved"] = true;
                grass_entry["width"] = static_cast<int64_t>(level.width);
                grass_entry["height"] = static_cast<int64_t>(level.height);
                grass_entry["format"] =
                    String(just_godot::jc_texture_format_name(decoded.value().format));
            }
        }
    }
    textures["grass"] = grass_entry;
    Dictionary cover_entry;
    cover_entry["record_id"] = static_cast<int64_t>(just_godot::kVegetationLandCoverRecordId);
    cover_entry["resolved"] = true;
    cover_entry["width"] = static_cast<int64_t>(cover_level.width);
    cover_entry["height"] = static_cast<int64_t>(cover_level.height);
    cover_entry["format"] = String(just_godot::jc_texture_format_name(cover_image.value().format));
    textures["land_cover"] = cover_entry;
    result["textures"] = textures;

    Array lod_rules;
    for (const just_godot::JcVegetationLodRule &rule : just_godot::jc_vegetation_lod_rules()) {
        Dictionary entry;
        entry["kind"] = String(std::string(rule.kind).c_str());
        entry["begin_m"] = rule.begin_m;
        entry["end_m"] = rule.end_m;
        entry["fade"] = rule.fade;
        entry["provenance"] =
            String(std::string(just_godot::jc_provenance_name(rule.provenance)).c_str());
        entry["note"] = String(std::string(rule.note).c_str());
        lod_rules.push_back(entry);
    }
    result["lod_rules"] = lod_rules;
    Array aliases;
    for (const just_godot::JcVegetationFallbackAlias &alias :
         just_godot::jc_vegetation_fallback_aliases()) {
        Dictionary entry;
        entry["missing"] = String(std::string(alias.missing).c_str());
        entry["preferred"] = String(std::string(alias.preferred).c_str());
        entry["secondary"] = String(std::string(alias.secondary).c_str());
        entry["reason"] = String(std::string(alias.reason).c_str());
        aliases.push_back(entry);
    }
    result["fallback_aliases"] = aliases;

    Dictionary stats;
    stats["tree_instances"] = static_cast<int64_t>(plan.stats.tree_instances);
    stats["grass_instances"] = static_cast<int64_t>(plan.stats.grass_instances);
    stats["grass_types_used"] = static_cast<int64_t>(plan.stats.grass_types_used);
    stats["beach_palms"] = static_cast<int64_t>(plan.stats.beach_palms);
    stats["fallback_instances"] = static_cast<int64_t>(plan.stats.fallback_instances);
    stats["card_instances"] = static_cast<int64_t>(plan.stats.card_instances);
    stats["card_rect_fallbacks"] = static_cast<int64_t>(plan.stats.card_rect_fallbacks);
    stats["candidate_cells"] = static_cast<int64_t>(plan.stats.candidate_cells);
    stats["skipped_water"] = static_cast<int64_t>(plan.stats.skipped_water);
    stats["skipped_slope"] = static_cast<int64_t>(plan.stats.skipped_slope);
    stats["skipped_density"] = static_cast<int64_t>(plan.stats.skipped_density);
    stats["tree_limit"] = static_cast<int64_t>(plan.stats.tree_limit);
    stats["grass_limit"] = static_cast<int64_t>(plan.stats.grass_limit);
    stats["table_hash"] = static_cast<int64_t>(plan.stats.table_hash);
    stats["land_cover_hash"] = static_cast<int64_t>(plan.stats.land_cover_hash);
    stats["heightfield_hash"] = static_cast<int64_t>(plan.stats.heightfield_hash);
    result["stats"] = stats;
    result["hash"] = static_cast<int64_t>(plan.hash);
    result["disposition"] = String("ok");
    return result;
}

// --- W2.7 particle plan --------------------------------------------------------

Dictionary JCGameBridge::particle_plan_report(bool include_documents) {
    // The W2.7 content-side plan: the particles.bl catalog (and optionally the
    // scanned effect documents) in, the deterministic plan out. Fixed key order
    // on every path; a failure is the structured bridge error and the remaining
    // fields stay at their zero shapes.
    Dictionary result;
    result["disposition"] = String("skipped");
    result["error"] = Dictionary();
    result["include_documents"] = include_documents;
    result["catalog"] = Dictionary();
    result["effects"] = Array();
    result["sub_effects"] = Array();
    result["decals"] = Array();
    result["fallbacks"] = Array();
    result["atlases"] = Array();
    result["events"] = Array();
    result["census"] = Dictionary();
    result["hash"] = static_cast<int64_t>(0);

    auto fail = [&result](const just_godot::JCError &error) -> Dictionary {
        return with_error(result, error);
    };
    if (session_ == nullptr) {
        return fail(just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                        "particle_plan_report: boot() has not run"});
    }
    if (content_ == nullptr) {
        return fail(just_godot::JCError{just_godot::JCErrorCode::invalid_argument, "game_bridge", 0,
                                        "particle_plan_report: the content service is not open "
                                        "(boot with an install root or call content_open)"});
    }
    const std::shared_ptr<just_godot::ArchiveReader> &reader = content_->archive_reader();

    auto catalog = just_godot::jc_load_particle_catalog(*reader, "pc.tab");
    if (!catalog.has_value()) {
        return fail(catalog.error());
    }
    just_godot::JcParticleDocumentSet documents;
    const just_godot::JcParticleDocumentSet *document_ptr = nullptr;
    if (include_documents) {
        auto scanned = just_godot::jc_load_particle_documents(*reader, {}, "pc.tab");
        if (!scanned.has_value()) {
            return fail(scanned.error());
        }
        documents = std::move(scanned.value());
        document_ptr = &documents;
    }
    auto planned = just_godot::jc_plan_particles(catalog.value(), document_ptr);
    if (!planned.has_value()) {
        return fail(planned.error());
    }
    const just_godot::JcParticlePlan &plan = planned.value();

    const auto provenance_label = [](just_godot::JCProvenance provenance) {
        return String(std::string(just_godot::jc_provenance_name(provenance)).c_str());
    };

    Dictionary catalog_block;
    Array resource_names;
    for (const just_godot::JcParticleResource &resource : catalog.value().resources) {
        resource_names.push_back(String(resource.name.c_str()));
    }
    catalog_block["resources"] = resource_names;
    catalog_block["nodes"] = static_cast<int64_t>(catalog.value().node_count);
    catalog_block["variants"] = static_cast<int64_t>(catalog.value().variant_count);
    catalog_block["hash"] = static_cast<int64_t>(catalog.value().hash);
    result["catalog"] = catalog_block;

    auto effect_entry = [&provenance_label](const just_godot::JcParticleEffect &effect) {
        Dictionary entry;
        entry["name"] = String(effect.name.c_str());
        entry["display_name"] = String(effect.display_name.c_str());
        entry["record"] = static_cast<int64_t>(effect.document_record);
        entry["catalog_matched"] = effect.catalog_matched;
        entry["has_document"] = effect.has_document;
        entry["behaviour"] = String(just_godot::jc_particle_behaviour_name(effect.behaviour));
        entry["material"] = String(just_godot::jc_particle_material_family_name(effect.material));
        Dictionary atlas;
        atlas["texture"] = String(effect.texture.c_str());
        atlas["record_id"] = static_cast<int64_t>(effect.atlas_record);
        atlas["width"] = static_cast<int64_t>(effect.atlas_width);
        atlas["height"] = static_cast<int64_t>(effect.atlas_height);
        atlas["columns"] = static_cast<int64_t>(effect.atlas_columns);
        atlas["rows"] = static_cast<int64_t>(effect.atlas_rows);
        atlas["frame_count"] = static_cast<int64_t>(effect.frame_count);
        atlas["additive"] = effect.additive;
        atlas["provenance"] = provenance_label(effect.atlas_provenance);
        atlas["blend_provenance"] = provenance_label(effect.blend_provenance);
        entry["atlas"] = atlas;
        entry["size"] = effect.size;
        entry["lifetime"] = effect.lifetime;
        entry["radius"] = effect.radius;
        entry["opacity"] = effect.opacity;
        entry["damping"] = effect.damping;
        entry["force_lateral_a"] = effect.force_lateral_a;
        entry["force_vertical"] = effect.force_vertical;
        entry["force_lateral_b"] = effect.force_lateral_b;
        Array color;
        color.push_back(effect.color_red);
        color.push_back(effect.color_green);
        color.push_back(effect.color_blue);
        entry["color"] = color;
        Dictionary animation;
        animation["begin"] = static_cast<int64_t>(effect.anim_begin_frame);
        animation["end"] = static_cast<int64_t>(effect.anim_end_frame);
        animation["loop"] = effect.loop;
        animation["fps"] = effect.fps;
        entry["animation"] = animation;
        Dictionary blend;
        blend["additive"] = effect.additive;
        blend["document_additive"] = effect.additive_blend;
        blend["provenance"] = provenance_label(effect.blend_provenance);
        entry["blend"] = blend;
        Dictionary has;
        has["document"] = effect.has_document;
        has["size"] = effect.has_size;
        has["lifetime"] = effect.has_lifetime;
        has["radius"] = effect.has_radius;
        has["opacity"] = effect.has_opacity;
        has["damping"] = effect.has_damping;
        has["force"] = effect.has_force;
        has["color"] = effect.has_color;
        has["animation"] = effect.has_animation;
        has["blend"] = effect.has_blend;
        entry["has"] = has;
        Dictionary provenance;
        provenance["name"] = provenance_label(effect.name_provenance);
        provenance["document"] = provenance_label(effect.document_provenance);
        provenance["behaviour"] = provenance_label(effect.behaviour_provenance);
        provenance["material"] = provenance_label(effect.material_provenance);
        provenance["atlas"] = provenance_label(effect.atlas_provenance);
        provenance["blend"] = provenance_label(effect.blend_provenance);
        entry["provenance"] = provenance;
        Array evidence;
        for (const just_godot::JcParticleFieldEvidence &row : effect.evidence) {
            Dictionary item;
            item["field"] = String(std::string(row.field).c_str());
            item["property_id"] = static_cast<int64_t>(row.property_id);
            item["provenance"] = provenance_label(row.provenance);
            evidence.push_back(item);
        }
        entry["evidence"] = evidence;
        Array notes;
        for (const std::string &note : effect.notes) {
            notes.push_back(String(note.c_str()));
        }
        entry["notes"] = notes;
        return entry;
    };
    Array effects;
    for (const just_godot::JcParticleEffect &effect : plan.effects) {
        effects.push_back(effect_entry(effect));
    }
    result["effects"] = effects;
    Array sub_effects;
    for (const just_godot::JcParticleEffect &effect : plan.sub_effects) {
        sub_effects.push_back(effect_entry(effect));
    }
    result["sub_effects"] = sub_effects;

    Array decals;
    for (const just_godot::JcParticleDecal &decal : plan.decals) {
        Dictionary entry;
        entry["name"] = String(decal.name.c_str());
        entry["record"] = static_cast<int64_t>(decal.document_record);
        entry["size"] = decal.quad.size;
        entry["lifetime"] = decal.quad.lifetime;
        entry["fade"] = decal.quad.fade;
        entry["alpha_blend"] = decal.quad.alpha_blend;
        entry["provenance"] = provenance_label(decal.provenance);
        decals.push_back(entry);
    }
    result["decals"] = decals;

    Array fallbacks;
    for (const just_godot::JcParticleFallback &fallback : plan.fallbacks) {
        Dictionary entry;
        entry["behaviour"] = String(just_godot::jc_particle_behaviour_name(fallback.behaviour));
        entry["name"] = String(std::string(fallback.name).c_str());
        entry["additive"] = fallback.additive;
        entry["lifetime"] = fallback.lifetime;
        entry["gravity"] = fallback.gravity;
        entry["drag"] = fallback.drag;
        entry["start_size"] = fallback.start_size;
        entry["end_size"] = fallback.end_size;
        entry["start_alpha"] = fallback.start_alpha;
        Array layers;
        for (const std::string_view layer : fallback.layers) {
            layers.push_back(String(std::string(layer).c_str()));
        }
        entry["layers"] = layers;
        entry["provenance"] = provenance_label(fallback.provenance);
        entry["note"] = String(std::string(fallback.note).c_str());
        fallbacks.push_back(entry);
    }
    result["fallbacks"] = fallbacks;

    Array atlases;
    for (const just_godot::JcParticleAtlas &atlas : just_godot::jc_particle_atlas_table()) {
        Dictionary entry;
        entry["name"] = String(std::string(atlas.name).c_str());
        entry["record_id"] = static_cast<int64_t>(atlas.record_id);
        entry["width"] = static_cast<int64_t>(atlas.width);
        entry["height"] = static_cast<int64_t>(atlas.height);
        entry["columns"] = static_cast<int64_t>(atlas.columns);
        entry["rows"] = static_cast<int64_t>(atlas.rows);
        entry["frame_count"] =
            static_cast<int64_t>(just_godot::jc_particle_atlas_frame_count(atlas));
        entry["additive"] = atlas.additive;
        entry["identity_provenance"] = provenance_label(atlas.identity_provenance);
        entry["blend_provenance"] = provenance_label(atlas.blend_provenance);
        entry["blend_evidence"] = String(std::string(atlas.blend_evidence).c_str());
        atlases.push_back(entry);
    }
    result["atlases"] = atlases;

    Array events;
    for (std::size_t i = 0; i < just_godot::kJcParticleEventCount; ++i) {
        const auto event = static_cast<just_godot::JcParticleEvent>(i);
        Dictionary entry;
        entry["event"] = String(just_godot::jc_particle_event_name(event));
        entry["behaviour"] = String(just_godot::jc_particle_behaviour_name(
            just_godot::jc_particle_behaviour_for_event(event)));
        entry["atlas_record"] = static_cast<int64_t>(just_godot::jc_particle_event_atlas(event));
        events.push_back(entry);
    }
    result["events"] = events;

    Dictionary census;
    census["catalog_resources"] = static_cast<int64_t>(plan.census.catalog_resources);
    census["documents"] = static_cast<int64_t>(plan.census.documents);
    census["documents_named"] = static_cast<int64_t>(plan.census.documents_named);
    census["documents_matched"] = static_cast<int64_t>(plan.census.documents_matched);
    census["documents_unmatched"] = static_cast<int64_t>(plan.census.documents_unmatched);
    census["duplicate_names"] = static_cast<int64_t>(plan.census.duplicate_names);
    census["effects"] = static_cast<int64_t>(plan.census.effects);
    census["sub_effects"] = static_cast<int64_t>(plan.census.sub_effects);
    Dictionary behaviours;
    for (std::size_t i = 0; i < just_godot::kJcParticleBehaviourCount; ++i) {
        behaviours[String(just_godot::jc_particle_behaviour_name(
            static_cast<just_godot::JcParticleBehaviour>(i)))] =
            static_cast<int64_t>(plan.census.behaviour_counts[i]);
    }
    census["behaviours"] = behaviours;
    census["atlas_resolved"] = static_cast<int64_t>(plan.census.atlas_resolved);
    census["atlas_missing"] = static_cast<int64_t>(plan.census.atlas_missing);
    census["decal_effects"] = static_cast<int64_t>(plan.census.decal_effects);
    census["animated_effects"] = static_cast<int64_t>(plan.census.animated_effects);
    census["additive_effects"] = static_cast<int64_t>(plan.census.additive_effects);
    census["fallback_effects"] = static_cast<int64_t>(plan.census.fallback_effects);
    census["fallback_kinds"] = static_cast<int64_t>(plan.census.fallback_kinds);
    census["catalog_hash"] = static_cast<int64_t>(plan.catalog_hash);
    census["documents_hash"] = static_cast<int64_t>(plan.documents_hash);
    result["census"] = census;

    result["hash"] = static_cast<int64_t>(plan.hash);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCGameBridge::particle_atlas_texture(int64_t record_id, const String &source_name) {
    // The atlas identity table (section 5.9) is shared with the water contact
    // particles: the same content-service DDS path resolves any of the 13.
    return water_particle_texture(record_id, source_name);
}

Dictionary JCGameBridge::hud_plan() {
    // W9.1: the HUD data/art plan over the opened content service (pure table
    // plus decoded gui_pc.bl records, .abc metrics and art dispositions).
    return jc_hud_plan_report(content_.get());
}

Dictionary JCGameBridge::hud_art() {
    // W9.1: decoded HUD textures and bitmap fonts (placeholders on a miss).
    // Main-thread resource creation at this boundary only.
    return jc_hud_art_report(content_.get());
}

Dictionary JCGameBridge::frontend_plan() {
    // W11.2: the nine-page front-end plan over the opened content service
    // (shipped frontend_pc.bl anchors joined with frontend.csv).
    return jc_frontend_plan_report(content_.get());
}

Dictionary JCGameBridge::frontend_art() {
    // W11.2: shipped front-end textures and the two bitmap fonts built from
    // their .abc sidecars. Main-thread resource creation at this boundary.
    return jc_frontend_art_report(content_.get());
}

Dictionary JCGameBridge::frontend_navigate(const Dictionary &state, const String &event,
                                           int64_t dynamic_rows) {
    // W11.2: one navigator event over the pure page graph (stateless: the
    // caller owns the state Dictionary).
    return jc_frontend_navigate_report(state, event, dynamic_rows);
}

PackedStringArray JCGameBridge::list_missions() {
    // W12.1: the full shipped catalog in table order (sorted by id), then the
    // explicitly registered ids the table does not carry (bridge map order,
    // deterministic).
    PackedStringArray ids;
    for (const just_godot::ShippedMissionRecord &record : just_godot::jc_shipped_missions()) {
        ids.push_back(String(record.id.c_str()));
    }
    for (const auto &[mission_id, payload] : missions_) {
        (void)payload;
        if (shipped_catalog_.find(mission_id) == nullptr) {
            ids.push_back(String(mission_id.c_str()));
        }
    }
    return ids;
}

Array JCGameBridge::mission_catalog() {
    // W12.1: one row per catalog entry, in list_missions() order. The attach
    // fields are the W1.2 mission-scoped attach table (cheap table lookup;
    // the full world mapping stays in build_mission_world).
    Array rows;
    for (const just_godot::ShippedMissionRecord &record : just_godot::jc_shipped_missions()) {
        Dictionary row;
        row["id"] = string_from_view(record.id);
        row["display_name"] = string_from_view(record.display_name);
        row["archive_name"] = string_from_view(record.archive_name);
        row["category"] = String(just_godot::jc_mission_category_name(record.category));
        row["registered"] = missions_.contains(record.id);
        const std::optional<just_godot::MissionWorldAttach> attach =
            just_godot::jc_mission_attach_plan(record.id);
        row["attach_scoped"] = attach.has_value();
        Array extras;
        if (attach.has_value()) {
            for (const std::string &extra : attach->extra_world_specs) {
                extras.push_back(string_from_view(extra));
            }
        }
        row["extra_world_specs"] = extras;
        rows.push_back(row);
    }
    for (const auto &[mission_id, payload] : missions_) {
        (void)payload;
        if (shipped_catalog_.find(mission_id) != nullptr) {
            continue;
        }
        Dictionary row;
        row["id"] = String(mission_id.c_str());
        row["display_name"] = String(mission_id.c_str());
        row["archive_name"] = String();
        row["category"] = String("registered");
        row["registered"] = true;
        row["attach_scoped"] = false;
        Array extras;
        row["extra_world_specs"] = extras;
        rows.push_back(row);
    }
    return rows;
}

Array JCGameBridge::frontend_mission_rows() {
    // The reference Mission Select catalog (menu.cpp menu_missions): every
    // shipped mission that parses with at least one objective, category
    // Mission/Activity/Area, sorted by (category, id). The label is the
    // reference row text: id, objective and trigger counts and the resolved
    // scene entry (or the labelled SCENE UNRESOLVED fallback).
    Array rows;
    if (content_ == nullptr) {
        return rows;
    }
    const std::shared_ptr<just_godot::ArchiveReader> &reader = content_->archive_reader();
    if (reader == nullptr) {
        return rows;
    }
    auto indexed = just_godot::jc_build_world_archive_index(*reader);
    if (!indexed.has_value()) {
        return rows;
    }
    std::vector<just_godot::MissionBloPayload> payloads;
    payloads.reserve(indexed.value().blobs.size());
    for (const BlobEntry &blob : indexed.value().blobs) {
        payloads.push_back(
            just_godot::MissionBloPayload{blob.first, std::span<const std::uint8_t>(blob.second)});
    }
    // The reference parses the scene inventory once (build_scene_index) and
    // scores every mission against it; index once here too.
    const just_godot::MissionSceneIndex scene_index =
        just_godot::jc_build_mission_scene_index(payloads);
    struct PlayableRow {
        int category = 0;
        std::string id;
        std::string label;
    };
    std::vector<PlayableRow> playable;
    for (const just_godot::ShippedMissionRecord &record : just_godot::jc_shipped_missions()) {
        if (record.category != just_godot::MissionCategory::mission &&
            record.category != just_godot::MissionCategory::activity &&
            record.category != just_godot::MissionCategory::area) {
            continue;
        }
        // Read through the shipped catalog directly (no session registration),
        // so this report never mutates the bridge's mission map.
        auto resolved = shipped_catalog_.resolve_mission(record.id, *reader);
        if (!resolved.has_value()) {
            continue;
        }
        auto parsed = just_godot::jc_parse_mission(
            std::span<const std::uint8_t>(resolved.value().data(), resolved.value().size()),
            "mission");
        if (!parsed.has_value()) {
            continue;
        }
        const just_godot::MissionDefinition &mission = parsed.value();
        // The reference counts only typable objectives: a CObjective root
        // with a non-empty objective key (mission.cpp skips the rest).
        std::size_t objectives = 0;
        for (const std::size_t object_index : mission.objects_of_class("CObjective")) {
            const just_godot::MissionObject &object = mission.objects[object_index];
            if (!object.objective.has_value()) {
                continue;
            }
            const std::optional<std::string> &key = object.objective->objective_key;
            if (key.has_value() && !key->empty()) {
                ++objectives;
            }
        }
        if (objectives == 0) {
            continue;
        }
        const std::size_t triggers = mission.objects_of_class("CTrigger").size();
        std::string scene("SCENE UNRESOLVED");
        const std::vector<just_godot::MissionVec3> positions =
            just_godot::jc_collect_mission_positions(mission);
        const just_godot::MissionSceneMatch match =
            just_godot::jc_nearest_scene(scene_index, positions);
        if (match.resolved) {
            scene = match.entry;
        }
        PlayableRow row;
        row.category = static_cast<int>(record.category);
        row.id = record.id;
        row.label = record.id + "  " + std::to_string(objectives) + " OBJ  " +
                    std::to_string(triggers) + " TRG  " + scene;
        playable.push_back(std::move(row));
    }
    std::stable_sort(playable.begin(), playable.end(),
                     [](const PlayableRow &left, const PlayableRow &right) {
                         if (left.category != right.category) {
                             return left.category < right.category;
                         }
                         return left.id < right.id;
                     });
    for (const PlayableRow &row : playable) {
        Dictionary entry;
        entry["id"] = String(row.id.c_str());
        entry["label"] = String(row.label.c_str());
        rows.push_back(entry);
    }
    return rows;
}

String JCGameBridge::frontend_next_mission(const PackedStringArray &mission_ids,
                                           const String &current) {
    // W11.5: natural campaign order (A1M2 before A1M10), wrapping.
    std::vector<std::string> ids;
    ids.reserve(static_cast<std::size_t>(mission_ids.size()));
    for (int i = 0; i < mission_ids.size(); ++i) {
        ids.push_back(std::string(mission_ids[i].utf8().get_data()));
    }
    return String(
        just_godot::jc_frontend_next_mission(ids, std::string(current.utf8().get_data())).c_str());
}

Dictionary JCGameBridge::minimap_state(const Dictionary &snapshot) {
    // W9.4: minimap plan + one composed frame from the caller snapshot.
    return jc_minimap_report(content_.get(), snapshot);
}

// --- W10 audio: bank library, stream construction and player bridge --------------

namespace {

// The Godot bus names of the director's four bus channels (plan section 8.1:
// Master root plus SFX/Music/Dialogue).
const char *jc_audio_bus_text(just_godot::JCAudioBus bus) {
    switch (bus) {
    case just_godot::JCAudioBus::master:
        return "Master";
    case just_godot::JCAudioBus::sfx:
        return "SFX";
    case just_godot::JCAudioBus::music:
        return "Music";
    case just_godot::JCAudioBus::dialogue:
        return "Dialogue";
    }
    return "Master";
}

// 2D player node names per bus; the main.tscn Audio node already carries
// Sfx/Music/Dialogue children, reused when present.
const char *jc_audio_player_name(just_godot::JCAudioBus bus) {
    switch (bus) {
    case just_godot::JCAudioBus::master:
        return "Master";
    case just_godot::JCAudioBus::sfx:
        return "Sfx";
    case just_godot::JCAudioBus::music:
        return "Music";
    case just_godot::JCAudioBus::dialogue:
        return "Dialogue";
    }
    return "Master";
}

just_godot::JCAudioBus jc_audio_bus_from_text(std::string_view text) {
    if (text == "music") {
        return just_godot::JCAudioBus::music;
    }
    if (text == "dialogue") {
        return just_godot::JCAudioBus::dialogue;
    }
    if (text == "master") {
        return just_godot::JCAudioBus::master;
    }
    return just_godot::JCAudioBus::sfx;
}

const just_godot::JCAudioVoice *find_voice(const just_godot::JCAudioDirector &director,
                                           std::uint64_t voice_id) {
    for (const just_godot::JCAudioVoice &voice : director.voices()) {
        if (voice.voice_id == voice_id) {
            return &voice;
        }
    }
    return nullptr;
}

bool ends_with_case_insensitive(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) {
        return false;
    }
    text.remove_prefix(text.size() - suffix.size());
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        char a = text[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

} // namespace

void JCGameBridge::ensure_audio() {
    if (audio_director_ != nullptr) {
        return;
    }
    // The library is frozen here: the provider's spans point at audio_sabs_/
    // audio_sobs_ (reserved in the constructor, so no later push_back moves
    // an element the span covers). Empty spans are valid: every lookup is a
    // structured miss until banks load.
    audio_provider_ = std::make_unique<just_godot::JCBankSoundProvider>(audio_sabs_, audio_sobs_);
    audio_director_ = std::make_unique<just_godot::JCAudioDirector>(*audio_provider_);
    audio_clips_ = std::make_unique<just_godot::JCAudioClipCache>();
    audio_locked_ = true;
    if (session_ != nullptr) {
        session_->attach_audio_director(audio_director_.get());
    }
}

Dictionary JCGameBridge::audio_bank_census() {
    Dictionary result;
    std::size_t samples = 0;
    std::size_t bytes = 0;
    for (const just_godot::SabBank &bank : audio_sabs_) {
        samples += bank.descriptors.size();
        bytes += bank.bytes.size();
    }
    std::size_t objects = 0;
    std::size_t playable = 0;
    std::size_t sob_bytes = 0;
    std::map<std::uint32_t, std::size_t> slots;
    for (const just_godot::SobFile &sob : audio_sobs_) {
        objects += sob.objects.size();
        for (const just_godot::SobObject &object : sob.objects) {
            if (!object.is_playable()) {
                continue;
            }
            ++playable;
            for (const just_godot::SobSoundItem &item : object.sounds) {
                slots[item.bank_slot] += 1;
            }
        }
        for (const std::string &name : sob.names) {
            sob_bytes += name.size();
        }
    }
    for (const just_godot::SabBank &bank : audio_sabs_) {
        slots[bank.header.bank_slot] += 1;
    }
    result["locked"] = audio_locked_;
    result["sab_banks"] = static_cast<int64_t>(audio_sabs_.size());
    result["sob_files"] = static_cast<int64_t>(audio_sobs_.size());
    result["samples"] = static_cast<int64_t>(samples);
    result["bytes"] = static_cast<int64_t>(bytes);
    result["sob_name_bytes"] = static_cast<int64_t>(sob_bytes);
    result["objects"] = static_cast<int64_t>(objects);
    result["playable_objects"] = static_cast<int64_t>(playable);
    result["slots"] = static_cast<int64_t>(slots.size());
    return result;
}

Dictionary JCGameBridge::add_audio_bank_bytes(const std::string &label,
                                              std::span<const std::uint8_t> bytes) {
    Dictionary result;
    result["disposition"] = String("error");
    result["kind"] = String();
    result["label"] = string_from_view(label);
    result["bytes"] = static_cast<int64_t>(bytes.size());
    result["sab_banks"] = static_cast<int64_t>(audio_sabs_.size());
    result["sob_files"] = static_cast<int64_t>(audio_sobs_.size());
    result["samples"] = static_cast<int64_t>(0);
    result["objects"] = static_cast<int64_t>(0);
    result["playable_objects"] = static_cast<int64_t>(0);
    if (audio_locked_) {
        return with_error(result, bridge_error("audio: the bank library is locked (the audio "
                                               "director already exists; load banks before "
                                               "start_mission or audio_play)"));
    }
    if (bytes.size() < 4) {
        return with_error(result, bridge_error("audio: '" + label + "' is shorter than a magic"));
    }
    const bool is_sab = std::memcmp(bytes.data(), "CSW2", 4) == 0;
    const bool is_sob = std::memcmp(bytes.data(), "CTF2", 4) == 0;
    if (!is_sab && !is_sob) {
        return with_error(result, bridge_error("audio: '" + label + "' is neither CSW2 nor CTF2"));
    }
    if (is_sab) {
        if (audio_sabs_.size() >= 512) {
            return with_error(result, bridge_error("audio: the .sab library is full (512 banks)"));
        }
        audio_sab_bytes_.emplace_back(bytes.begin(), bytes.end());
        just_godot::JCResult<just_godot::SabBank> parsed =
            just_godot::jc_parse_sab_bank(audio_sab_bytes_.back(), label);
        if (!parsed.has_value()) {
            audio_sab_bytes_.pop_back(); // 1:1 payload <-> parsed record
            return with_error(result, parsed.error());
        }
        audio_sabs_.push_back(std::move(parsed.value()));
        result["kind"] = String("sab");
        result["samples"] = static_cast<int64_t>(audio_sabs_.back().descriptors.size());
        result["bank_slot"] = static_cast<int64_t>(audio_sabs_.back().header.bank_slot);
    } else {
        if (audio_sobs_.size() >= 256) {
            return with_error(result, bridge_error("audio: the .sob library is full (256 files)"));
        }
        audio_sob_bytes_.emplace_back(bytes.begin(), bytes.end());
        just_godot::JCResult<just_godot::SobFile> parsed =
            just_godot::jc_parse_sob_file(audio_sob_bytes_.back(), label);
        if (!parsed.has_value()) {
            audio_sob_bytes_.pop_back();
            return with_error(result, parsed.error());
        }
        audio_sobs_.push_back(std::move(parsed.value()));
        result["kind"] = String("sob");
        std::size_t playable = 0;
        for (const just_godot::SobObject &object : audio_sobs_.back().objects) {
            if (object.is_playable()) {
                ++playable;
            }
        }
        result["objects"] = static_cast<int64_t>(audio_sobs_.back().objects.size());
        result["playable_objects"] = static_cast<int64_t>(playable);
    }
    result["disposition"] = String("ok");
    result["sab_banks"] = static_cast<int64_t>(audio_sabs_.size());
    result["sob_files"] = static_cast<int64_t>(audio_sobs_.size());
    return result;
}

Dictionary JCGameBridge::audio_load_bank(const String &name) {
    Dictionary result;
    result["disposition"] = String("error");
    if (content_ == nullptr) {
        return with_error(result, bridge_error("audio_load_bank: no content service is open"));
    }
    const std::string label = string_to_view(name);
    auto resolved = content_->resolve(label);
    if (!resolved.has_value()) {
        return with_error(result, resolved.error());
    }
    if (!resolved.value().has_value()) {
        result["disposition"] = String("miss");
        result["label"] = name;
        result["error"] = Dictionary();
        return result;
    }
    return add_audio_bank_bytes(label, *resolved.value());
}

Dictionary JCGameBridge::audio_load_sobs() {
    Dictionary result;
    result["disposition"] = String("error");
    result["loaded"] = static_cast<int64_t>(0);
    result["skipped"] = static_cast<int64_t>(0);
    if (content_ == nullptr) {
        return with_error(result, bridge_error("audio_load_sobs: no content service is open"));
    }
    const std::shared_ptr<just_godot::ArchiveReader> reader = content_->archive_reader();
    if (reader == nullptr) {
        return with_error(result, bridge_error("audio_load_sobs: the archive reader is gone"));
    }
    std::int64_t loaded = 0;
    std::int64_t skipped = 0;
    // Deterministic walk: pc.tab record order, then SARC entry order.
    for (const just_godot::PcTabRecord &record : reader->table().records()) {
        auto entries = reader->list_sarc(record);
        if (!entries.has_value()) {
            continue; // non-SARC or unreadable record: skipped like the .blo inventory
        }
        for (const just_godot::SarcEntry &entry : entries.value()) {
            if (!ends_with_case_insensitive(entry.name, ".sob")) {
                continue;
            }
            auto bytes = reader->read_entry(record, entry.name);
            if (!bytes.has_value()) {
                ++skipped;
                continue;
            }
            Dictionary added = add_audio_bank_bytes(entry.name, bytes.value());
            if (static_cast<String>(added.get(StringName("disposition"), Variant())) ==
                String("ok")) {
                ++loaded;
            } else {
                ++skipped;
            }
        }
    }
    result["disposition"] = String("ok");
    result["loaded"] = loaded;
    result["skipped"] = skipped;
    result["error"] = Dictionary();
    return result;
}

Dictionary JCGameBridge::audio_inject_bank(const String &label, const PackedByteArray &bytes) {
    return add_audio_bank_bytes(string_to_view(label), byte_span(bytes));
}

Dictionary JCGameBridge::audio_attach(Node *audio_root, Node *world_root) {
    Dictionary result;
    result["disposition"] = String("ok");
    result["two_d"] = static_cast<int64_t>(0);
    result["three_d"] = static_cast<int64_t>(0);
    if (audio_2d_root_ != nullptr || audio_3d_root_ != nullptr) {
        if (audio_root != audio_2d_root_ || world_root != audio_3d_root_) {
            return with_error(result, bridge_error("audio_attach: already attached to other "
                                                   "nodes (one binding per bridge lifetime)"));
        }
        result["two_d"] = static_cast<int64_t>(audio_2d_players_.size());
        result["three_d"] = static_cast<int64_t>(audio_3d_players_.size());
        return result;
    }
    audio_2d_root_ = audio_root;
    audio_3d_root_ = world_root;
    // The four bus channels (Master root plus SFX/Music/Dialogue). The
    // AudioServer owns them; adding a missing bus is the documented Godot
    // mapping of the director's bus enum.
    if (audio_2d_root_ != nullptr) {
        AudioServer *server = AudioServer::get_singleton();
        for (const just_godot::JCAudioBus bus :
             {just_godot::JCAudioBus::master, just_godot::JCAudioBus::sfx,
              just_godot::JCAudioBus::music, just_godot::JCAudioBus::dialogue}) {
            const StringName bus_name(jc_audio_bus_text(bus));
            if (server->get_bus_index(bus_name) >= 0) {
                continue;
            }
            server->add_bus();
            const int index = server->get_bus_count() - 1;
            server->set_bus_name(index, bus_name);
        }
    }
    // 2D players: reuse the scene's Sfx/Music/Dialogue children when they are
    // AudioStreamPlayers, create the rest (Master) on demand.
    for (const just_godot::JCAudioBus bus :
         {just_godot::JCAudioBus::master, just_godot::JCAudioBus::sfx,
          just_godot::JCAudioBus::music, just_godot::JCAudioBus::dialogue}) {
        if (audio_2d_root_ == nullptr) {
            break;
        }
        Node *candidate = audio_2d_root_->get_node_or_null(NodePath(jc_audio_player_name(bus)));
        AudioStreamPlayer *player = Object::cast_to<AudioStreamPlayer>(candidate);
        if (player == nullptr) {
            player = memnew(AudioStreamPlayer);
            player->set_name(jc_audio_player_name(bus));
            audio_2d_root_->add_child(player);
        }
        player->set_bus(StringName(jc_audio_bus_text(bus)));
        audio_2d_players_[static_cast<int>(bus)] = player;
    }
    // 3D pool: bounded (16) AudioStreamPlayer3D nodes under the world root.
    if (audio_3d_root_ != nullptr) {
        for (int index = 0; index < 16; ++index) {
            auto *player = memnew(AudioStreamPlayer3D);
            player->set_name(String("JCAudio3D") + String::num_int64(index));
            audio_3d_root_->add_child(player);
            audio_3d_players_.push_back(player);
            audio_3d_active_.push_back(0);
        }
    }
    result["two_d"] = static_cast<int64_t>(audio_2d_players_.size());
    result["three_d"] = static_cast<int64_t>(audio_3d_players_.size());
    return result;
}

Ref<AudioStreamWAV> JCGameBridge::stream_for_voice(const just_godot::JCAudioVoice &voice) {
    if (audio_clips_ == nullptr || audio_provider_ == nullptr ||
        voice.bank_slot == just_godot::kJcNoBankSlot) {
        return {};
    }
    const std::string key =
        "slot:" + std::to_string(voice.bank_slot) + ":" + std::to_string(voice.sample_index);
    just_godot::JCAudioPlayRequest request;
    request.bank_slot = voice.bank_slot;
    request.sample_index = voice.sample_index;
    // Always go through the clip cache (it owns the hit/miss accounting and
    // the PCM copy); the stream map below is the outer Godot-resource cache.
    just_godot::JCResult<const just_godot::JCAudioClip *> clip =
        audio_clips_->get(*audio_provider_, *audio_provider_, request);
    if (!clip.has_value()) {
        return {};
    }
    const auto cached = audio_streams_.find(key);
    if (cached != audio_streams_.end()) {
        return cached->second;
    }
    Ref<AudioStreamWAV> stream;
    stream.instantiate();
    stream->set_format(AudioStreamWAV::FORMAT_16_BITS);
    stream->set_mix_rate(static_cast<int32_t>(clip.value()->rate));
    stream->set_stereo(clip.value()->channels == 2);
    PackedByteArray data;
    data.resize(static_cast<int64_t>(clip.value()->pcm.size()));
    if (!clip.value()->pcm.empty()) {
        std::memcpy(data.ptrw(), clip.value()->pcm.data(), clip.value()->pcm.size());
    }
    stream->set_data(data);
    if (voice.loops) {
        // The shipped banks store no loop points (docs section 9): the whole
        // sample loops, the documented native loop range until decoded.
        stream->set_loop_mode(AudioStreamWAV::LOOP_FORWARD);
        stream->set_loop_begin(0);
        stream->set_loop_end(static_cast<int32_t>(clip.value()->frames));
    }
    audio_streams_.emplace(key, stream);
    return stream;
}

Dictionary JCGameBridge::start_voice_playback(const just_godot::JCAudioVoice &voice) {
    Dictionary outcome;
    outcome["started"] = false;
    outcome["queued"] = false;
    outcome["skipped"] = false;
    if (voice.dimension == just_godot::JCAudioDimension::ui_2d) {
        const int bus = static_cast<int>(voice.bus);
        const auto player = audio_2d_players_.find(bus);
        if (player == audio_2d_players_.end() || player->second == nullptr) {
            outcome["skipped"] = true;
            return outcome;
        }
        const auto active = audio_2d_active_.find(bus);
        if (active != audio_2d_active_.end()) {
            if (voice.bus == just_godot::JCAudioBus::music) {
                // Music start/switch replaces the current track (the W5.6
                // realizer rule: never layer two music voices).
                retire_voice(active->second);
            } else {
                // Dialogue (and 2D SFX) queue FIFO behind the active voice.
                audio_2d_queue_[bus].push_back(voice.voice_id);
                outcome["queued"] = true;
                return outcome;
            }
        }
        const Ref<AudioStreamWAV> stream = stream_for_voice(voice);
        if (!stream.is_valid()) {
            outcome["skipped"] = true;
            return outcome;
        }
        AudioStreamPlayer *target = player->second;
        target->set_stream(stream);
        target->set_bus(StringName(jc_audio_bus_text(voice.bus)));
        if (target->is_inside_tree()) {
            target->play();
        }
        audio_2d_active_[bus] = voice.voice_id;
        outcome["started"] = true;
        return outcome;
    }
    // world_3d: take a free pool slot, else queue FIFO. Without an attached
    // world root there is no pool: the voice is a labelled skip, never an
    // unbounded queue.
    if (audio_3d_active_.empty()) {
        outcome["skipped"] = true;
        return outcome;
    }
    int slot = -1;
    for (std::size_t index = 0; index < audio_3d_active_.size(); ++index) {
        if (audio_3d_active_[index] == 0) {
            slot = static_cast<int>(index);
            break;
        }
    }
    if (slot < 0) {
        audio_3d_queue_.push_back(voice.voice_id);
        outcome["queued"] = true;
        return outcome;
    }
    const Ref<AudioStreamWAV> stream = stream_for_voice(voice);
    if (!stream.is_valid()) {
        outcome["skipped"] = true;
        return outcome;
    }
    AudioStreamPlayer3D *player = audio_3d_players_[static_cast<std::size_t>(slot)];
    player->set_stream(stream);
    player->set_bus(StringName(jc_audio_bus_text(voice.bus)));
    // Decoded attenuation record -> Godot parameters (native mapping,
    // documented): min distance -> unit size, max distance -> max distance,
    // inverse-distance model. The decoded rolloff has no Godot parameter and
    // stays unmapped (reported, never invented).
    player->set_unit_size(voice.attenuation.min_distance);
    player->set_max_distance(voice.attenuation.max_distance);
    player->set_attenuation_model(AudioStreamPlayer3D::ATTENUATION_INVERSE_DISTANCE);
    const auto position = audio_voice_positions_.find(voice.voice_id);
    player->set_position(position != audio_voice_positions_.end() ? position->second
                                                                  : audio_listener_.get_origin());
    if (player->is_inside_tree()) {
        player->play();
    }
    audio_3d_active_[static_cast<std::size_t>(slot)] = voice.voice_id;
    outcome["started"] = true;
    return outcome;
}

void JCGameBridge::retire_voice(std::uint64_t voice_id) {
    if (voice_id == 0) {
        return;
    }
    bool retired = false;
    for (auto &entry : audio_2d_active_) {
        if (entry.second != voice_id) {
            continue;
        }
        const auto player = audio_2d_players_.find(entry.first);
        if (player != audio_2d_players_.end() && player->second != nullptr) {
            player->second->stop();
            player->second->set_stream(Ref<AudioStreamWAV>());
        }
        entry.second = 0;
        retired = true;
        break;
    }
    for (std::size_t index = 0; index < audio_3d_active_.size(); ++index) {
        if (audio_3d_active_[index] != voice_id) {
            continue;
        }
        audio_3d_players_[index]->stop();
        audio_3d_players_[index]->set_stream(Ref<AudioStreamWAV>());
        audio_3d_active_[index] = 0;
        retired = true;
        break;
    }
    audio_voice_positions_.erase(voice_id);
    if (retired) {
        pump_audio_queues();
    }
}

void JCGameBridge::pump_audio_queues() {
    if (audio_director_ == nullptr) {
        return;
    }
    // 2D: per bus, start queued voices while one is not active.
    for (auto &entry : audio_2d_queue_) {
        std::deque<std::uint64_t> &queue = entry.second;
        while (!queue.empty()) {
            const auto active = audio_2d_active_.find(entry.first);
            if (active != audio_2d_active_.end() && active->second != 0) {
                break;
            }
            const std::uint64_t voice_id = queue.front();
            queue.pop_front();
            const just_godot::JCAudioVoice *voice = find_voice(*audio_director_, voice_id);
            if (voice == nullptr) {
                continue; // retired while queued: drop, never play stale
            }
            start_voice_playback(*voice);
        }
    }
    // 3D: start queued voices while a pool slot is free.
    while (!audio_3d_queue_.empty()) {
        bool free_slot = false;
        for (const std::uint64_t active : audio_3d_active_) {
            if (active == 0) {
                free_slot = true;
                break;
            }
        }
        if (!free_slot) {
            break;
        }
        const std::uint64_t voice_id = audio_3d_queue_.front();
        audio_3d_queue_.pop_front();
        const just_godot::JCAudioVoice *voice = find_voice(*audio_director_, voice_id);
        if (voice == nullptr) {
            continue;
        }
        start_voice_playback(*voice);
    }
}

Dictionary JCGameBridge::audio_play(const Dictionary &request) {
    ensure_audio();
    Dictionary result;
    result["disposition"] = String("error");
    result["voice_id"] = static_cast<int64_t>(0);
    result["sound_name"] = String();
    result["bus"] = String();
    result["dimension"] = String();
    result["rate"] = static_cast<int64_t>(0);
    result["channels"] = static_cast<int64_t>(0);
    result["frames"] = static_cast<int64_t>(0);
    result["duration_ticks"] = static_cast<int64_t>(0);
    result["stream"] = Variant();
    result["player"] = Variant();
    result["poll"] = Dictionary();

    just_godot::JCAudioPlayRequest play;
    const Variant name_value = request.get(StringName("name"), Variant());
    if (name_value.get_type() == Variant::STRING) {
        play.name = string_to_view(static_cast<String>(name_value));
    }
    const Variant slot_value = request.get(StringName("bank_slot"), Variant());
    if (slot_value.get_type() == Variant::INT) {
        const int64_t slot = static_cast<int64_t>(slot_value);
        if (slot >= 0 && slot <= 0xffffffffll) {
            play.bank_slot = static_cast<std::uint32_t>(slot);
        }
    }
    const Variant sample_value = request.get(StringName("sample_index"), Variant());
    if (sample_value.get_type() == Variant::INT && static_cast<int64_t>(sample_value) >= 0) {
        play.sample_index = static_cast<std::uint32_t>(static_cast<int64_t>(sample_value));
    }
    const Variant bus_value = request.get(StringName("bus"), Variant());
    if (bus_value.get_type() == Variant::STRING) {
        play.bus = jc_audio_bus_from_text(string_to_view(static_cast<String>(bus_value)));
    }
    const Variant priority_value = request.get(StringName("priority"), Variant());
    if (priority_value.get_type() == Variant::INT) {
        play.priority = static_cast<int>(static_cast<int64_t>(priority_value));
    }
    const Variant loop_value = request.get(StringName("loop"), Variant());
    if (loop_value.get_type() == Variant::BOOL) {
        play.loop = static_cast<bool>(loop_value);
    }
    const Variant dimension_value = request.get(StringName("dimension"), Variant());
    if (dimension_value.get_type() == Variant::STRING) {
        const std::string text = string_to_view(static_cast<String>(dimension_value));
        play.dimension = text == "ui_2d" ? just_godot::JCAudioDimension::ui_2d
                                         : just_godot::JCAudioDimension::world_3d;
    }
    const Variant attenuation_value = request.get(StringName("attenuation"), Variant());
    if (attenuation_value.get_type() == Variant::DICTIONARY) {
        const Dictionary attenuation = static_cast<Dictionary>(attenuation_value);
        just_godot::JCAudioAttenuation values;
        values.min_distance = static_cast<float>(dict_number_field(attenuation, "min"));
        values.max_distance = static_cast<float>(dict_number_field(attenuation, "max"));
        values.rolloff = static_cast<float>(dict_number_field(attenuation, "rolloff"));
        play.attenuation = values;
    }
    const Variant position_value = request.get(StringName("position"), Variant());
    if (position_value.get_type() == Variant::VECTOR3) {
        // Stored only after the play succeeds (the voice id is the key).
    }

    const just_godot::JCResult<just_godot::JCAudioVoice> played = audio_director_->play(play);
    if (!played.has_value()) {
        result["disposition"] =
            String(played.error().code == just_godot::JCErrorCode::out_of_range ? "miss" : "error");
        result["error"] = make_error_dictionary(played.error());
        return result;
    }
    const just_godot::JCAudioVoice &voice = played.value();
    if (position_value.get_type() == Variant::VECTOR3) {
        audio_voice_positions_[voice.voice_id] = static_cast<Vector3>(position_value);
    }
    result["disposition"] = String("ok");
    result["voice_id"] = static_cast<int64_t>(voice.voice_id);
    result["sound_name"] = string_from_view(voice.sound_name);
    result["bus"] = String(jc_audio_bus_text(voice.bus));
    result["dimension"] = String(just_godot::jc_audio_dimension_name(voice.dimension));
    result["rate"] = static_cast<int64_t>(voice.rate);
    result["channels"] = static_cast<int64_t>(voice.channels);
    result["frames"] = static_cast<int64_t>(voice.frames);
    result["duration_ticks"] = static_cast<int64_t>(voice.duration_ticks);
    result["error"] = Dictionary();
    // Flush this play's events (and any queued behind them) immediately so the
    // returned player is the live one. The stream is read back from the
    // assigned player, so the clip cache sees exactly one lookup per started
    // voice. The poll result rides along so callers can see skipped/queued/
    // retired counts for this play.
    result["poll"] = audio_poll();
    bool assigned = false;
    for (const auto &entry : audio_2d_active_) {
        if (entry.second == voice.voice_id) {
            const auto player = audio_2d_players_.find(entry.first);
            if (player != audio_2d_players_.end() && player->second != nullptr) {
                result["player"] = player->second;
                result["stream"] = player->second->get_stream();
                assigned = true;
            }
        }
    }
    for (std::size_t index = 0; index < audio_3d_active_.size(); ++index) {
        if (audio_3d_active_[index] == voice.voice_id) {
            result["player"] = audio_3d_players_[index];
            result["stream"] = audio_3d_players_[index]->get_stream();
            assigned = true;
        }
    }
    if (!assigned) {
        // No player (no roots attached, or the voice queued): still expose the
        // shared stream the voice would play; this is the one clip-cache
        // lookup for this voice.
        const Ref<AudioStreamWAV> stream = stream_for_voice(voice);
        if (stream.is_valid()) {
            result["stream"] = stream;
        }
    }
    return result;
}

Dictionary JCGameBridge::audio_poll() {
    ensure_audio();
    Dictionary result;
    result["disposition"] = String("ok");
    std::int64_t started = 0;
    std::int64_t retired = 0;
    std::int64_t queued = 0;
    std::int64_t skipped = 0;
    std::int64_t lost = 0;
    const std::vector<just_godot::JCAudioEvent> &log = audio_director_->event_log();
    const std::uint64_t emitted = audio_director_->events_emitted();
    if (!log.empty() && log.front().sequence > audio_event_cursor_) {
        // The retained window compacted past our cursor: events were lost.
        // Stop every player so stale voices cannot keep sounding, then start
        // over from the retained window.
        lost = static_cast<int64_t>(log.front().sequence - audio_event_cursor_);
        for (auto &entry : audio_2d_active_) {
            const auto player = audio_2d_players_.find(entry.first);
            if (player != audio_2d_players_.end() && player->second != nullptr) {
                player->second->stop();
                player->second->set_stream(Ref<AudioStreamWAV>());
            }
            entry.second = 0;
        }
        for (std::size_t index = 0; index < audio_3d_active_.size(); ++index) {
            audio_3d_players_[index]->stop();
            audio_3d_players_[index]->set_stream(Ref<AudioStreamWAV>());
            audio_3d_active_[index] = 0;
        }
        audio_event_cursor_ = log.front().sequence;
    }
    for (const just_godot::JCAudioEvent &event : log) {
        if (event.sequence < audio_event_cursor_) {
            continue;
        }
        switch (event.kind) {
        case just_godot::JCAudioEventKind::voice_started: {
            const just_godot::JCAudioVoice *voice = find_voice(*audio_director_, event.voice_id);
            if (voice == nullptr) {
                ++skipped;
                break;
            }
            const Dictionary outcome = start_voice_playback(*voice);
            if (static_cast<bool>(outcome.get(StringName("started"), Variant()))) {
                ++started;
            } else if (static_cast<bool>(outcome.get(StringName("queued"), Variant()))) {
                ++queued;
            } else {
                ++skipped;
            }
            break;
        }
        case just_godot::JCAudioEventKind::voice_completed:
        case just_godot::JCAudioEventKind::voice_reclaimed:
        case just_godot::JCAudioEventKind::voice_stopped:
            retire_voice(event.voice_id);
            ++retired;
            break;
        default:
            break; // cue events carry no player state
        }
        audio_event_cursor_ = event.sequence + 1;
    }
    if (audio_event_cursor_ < emitted) {
        audio_event_cursor_ = emitted;
    }
    result["started"] = started;
    result["retired"] = retired;
    result["queued"] = queued;
    result["skipped"] = skipped;
    result["lost"] = lost;
    std::int64_t active_2d = 0;
    for (const auto &entry : audio_2d_active_) {
        if (entry.second != 0) {
            ++active_2d;
        }
    }
    std::int64_t active_3d = 0;
    for (const std::uint64_t active : audio_3d_active_) {
        if (active != 0) {
            ++active_3d;
        }
    }
    std::int64_t queued_total = static_cast<int64_t>(audio_3d_queue_.size());
    for (const auto &entry : audio_2d_queue_) {
        queued_total += static_cast<int64_t>(entry.second.size());
    }
    result["active_2d"] = active_2d;
    result["active_3d"] = active_3d;
    result["queued_total"] = queued_total;
    return result;
}

Dictionary JCGameBridge::audio_stop_all() {
    ensure_audio();
    Dictionary result;
    result["disposition"] = String("ok");
    std::int64_t stopped = 0;
    std::vector<std::uint64_t> ids;
    ids.reserve(audio_director_->voices().size());
    for (const just_godot::JCAudioVoice &voice : audio_director_->voices()) {
        ids.push_back(voice.voice_id);
    }
    for (const std::uint64_t id : ids) {
        if (!audio_director_->stop_voice(id).empty()) {
            ++stopped;
        }
    }
    for (auto &entry : audio_2d_queue_) {
        entry.second.clear();
    }
    audio_3d_queue_.clear();
    audio_poll();
    result["stopped"] = stopped;
    return result;
}

Dictionary JCGameBridge::audio_set_listener(const Transform3D &transform) {
    audio_listener_ = transform;
    Dictionary result;
    const Vector3 origin = transform.get_origin();
    result["x"] = origin.x;
    result["y"] = origin.y;
    result["z"] = origin.z;
    return result;
}

Dictionary JCGameBridge::audio_state() {
    ensure_audio();
    Dictionary result;
    Dictionary director;
    director["tick"] = static_cast<int64_t>(audio_director_->tick());
    director["voices"] = static_cast<int64_t>(audio_director_->voice_count());
    director["play_count"] = static_cast<int64_t>(audio_director_->play_count());
    director["completed_count"] = static_cast<int64_t>(audio_director_->completed_count());
    director["reclaimed_count"] = static_cast<int64_t>(audio_director_->reclaimed_count());
    director["stopped_count"] = static_cast<int64_t>(audio_director_->stopped_count());
    director["events_emitted"] = static_cast<int64_t>(audio_director_->events_emitted());
    director["state_hash"] = static_cast<int64_t>(audio_director_->state_hash());
    result["director"] = director;
    Dictionary cache;
    cache["size"] = static_cast<int64_t>(audio_clips_->size());
    cache["hits"] = static_cast<int64_t>(audio_clips_->hits());
    cache["misses"] = static_cast<int64_t>(audio_clips_->misses());
    result["cache"] = cache;
    result["streams"] = static_cast<int64_t>(audio_streams_.size());
    Dictionary players;
    players["two_d"] = static_cast<int64_t>(audio_2d_players_.size());
    players["three_d"] = static_cast<int64_t>(audio_3d_players_.size());
    std::int64_t music_active = 0;
    const auto music = audio_2d_active_.find(static_cast<int>(just_godot::JCAudioBus::music));
    if (music != audio_2d_active_.end() && music->second != 0) {
        music_active = 1;
    }
    players["music"] = music_active;
    result["players"] = players;
    Dictionary queues;
    std::int64_t two_d = 0;
    for (const auto &entry : audio_2d_queue_) {
        two_d += static_cast<int64_t>(entry.second.size());
    }
    queues["two_d"] = two_d;
    queues["three_d"] = static_cast<int64_t>(audio_3d_queue_.size());
    result["queues"] = queues;
    result["event_cursor"] = static_cast<int64_t>(audio_event_cursor_);
    Dictionary listener;
    const Vector3 origin = audio_listener_.get_origin();
    listener["x"] = origin.x;
    listener["y"] = origin.y;
    listener["z"] = origin.z;
    result["listener"] = listener;
    result["mappings_registered"] = static_cast<int64_t>(audio_mappings_registered_);
    return result;
}

std::size_t JCGameBridge::register_mission_audio_mappings() {
    if (session_ == nullptr || audio_sobs_.empty()) {
        return 0;
    }
    std::size_t registered = 0;
    // First name wins across files (the provider's own first-match rule).
    std::map<std::string, bool> seen;
    for (const just_godot::SobFile &sob : audio_sobs_) {
        for (std::size_t index = 0; index < sob.objects.size(); ++index) {
            if (index >= sob.names.size()) {
                continue;
            }
            const just_godot::SobObject &object = sob.objects[index];
            const std::string &name = sob.names[index];
            if (name.empty() || !object.is_playable() || object.sounds.empty()) {
                continue;
            }
            if (seen.contains(name)) {
                continue;
            }
            seen[name] = true;
            just_godot::JCWorldCommandAudioMapping mapping;
            mapping.sound = name;
            mapping.resolve_by_name = true; // key A: the .sob object name
            // Native routing heuristic until the .sob category flag is
            // decoded: mission_* lines are dialogue, MUSIC_* assets are music
            // (start_music forces the Music bus anyway), everything else SFX.
            if (name.rfind("mission_", 0) == 0) {
                mapping.bus = just_godot::JCAudioBus::dialogue;
            } else if (name.rfind("MUSIC_", 0) == 0) {
                mapping.bus = just_godot::JCAudioBus::music;
            } else {
                mapping.bus = just_godot::JCAudioBus::sfx;
            }
            const just_godot::JCResult<std::size_t> added =
                session_->register_audio_mapping(mapping);
            if (added.has_value()) {
                ++registered;
            }
        }
    }
    return registered;
}

void JCGameBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("boot", "install_root"), &JCGameBridge::boot);
    ClassDB::bind_method(D_METHOD("register_mission", "mission_id", "payload"),
                         &JCGameBridge::register_mission);
    ClassDB::bind_method(D_METHOD("start_mission", "mission_id"), &JCGameBridge::start_mission);
    ClassDB::bind_method(D_METHOD("start_mission_bytes", "payload"),
                         &JCGameBridge::start_mission_bytes);
    ClassDB::bind_method(D_METHOD("step_input", "frame"), &JCGameBridge::step_input);
    ClassDB::bind_method(D_METHOD("step_input_dict", "frame"), &JCGameBridge::step_input);
    ClassDB::bind_method(D_METHOD("step_input_bytes", "frame"), &JCGameBridge::step_input_bytes);
    ClassDB::bind_method(D_METHOD("run_replay", "frames"), &JCGameBridge::run_replay);
    ClassDB::bind_method(D_METHOD("snapshot"), &JCGameBridge::snapshot);
    ClassDB::bind_method(D_METHOD("set_mission_text", "bytes"), &JCGameBridge::set_mission_text);
    ClassDB::bind_method(D_METHOD("state_hash"), &JCGameBridge::state_hash);
    ClassDB::bind_method(D_METHOD("diagnostics_report"), &JCGameBridge::diagnostics_report);
    ClassDB::bind_method(D_METHOD("diagnostics_set_enabled", "enabled"),
                         &JCGameBridge::diagnostics_set_enabled);
    ClassDB::bind_method(D_METHOD("diagnostics_note", "counter", "delta"),
                         &JCGameBridge::diagnostics_note);
    ClassDB::bind_method(D_METHOD("diagnostics_set_phase_wall_ms", "phase", "milliseconds"),
                         &JCGameBridge::diagnostics_set_phase_wall_ms);
    // W11.1 FMV seam.
    ClassDB::bind_method(D_METHOD("movie_state"), &JCGameBridge::movie_state);
    ClassDB::bind_method(D_METHOD("movie_finish", "skipped"), &JCGameBridge::movie_finish);
    ClassDB::bind_method(D_METHOD("flow_state"), &JCGameBridge::flow_state);
    ClassDB::bind_method(D_METHOD("booted"), &JCGameBridge::booted);
    ClassDB::bind_method(D_METHOD("content_open", "root"), &JCGameBridge::content_open);
    ClassDB::bind_method(D_METHOD("content_ready"), &JCGameBridge::content_ready);
    ClassDB::bind_method(D_METHOD("content_resolve", "name"), &JCGameBridge::content_resolve);
    ClassDB::bind_method(D_METHOD("content_resolve_record", "id"),
                         &JCGameBridge::content_resolve_record);
    ClassDB::bind_method(D_METHOD("content_resolve_sarc_entry", "id", "entry_name"),
                         &JCGameBridge::content_resolve_sarc_entry);
    ClassDB::bind_method(D_METHOD("content_has", "name"), &JCGameBridge::content_has);
    ClassDB::bind_method(D_METHOD("content_cache_key"), &JCGameBridge::content_cache_key);
    ClassDB::bind_method(D_METHOD("content_info"), &JCGameBridge::content_info);
    ClassDB::bind_method(D_METHOD("water_detail_texture"), &JCGameBridge::water_detail_texture);
    ClassDB::bind_method(
        D_METHOD("water_clipmap_plan", "eye_x", "eye_y", "eye_z", "level_m", "scene_origin_y"),
        &JCGameBridge::water_clipmap_plan, DEFVAL(0.0));
    ClassDB::bind_method(D_METHOD("water_particle_texture", "record_id", "source_name"),
                         &JCGameBridge::water_particle_texture);
    ClassDB::bind_method(D_METHOD("load_terrain_global"), &JCGameBridge::load_terrain_global);
    ClassDB::bind_method(
        D_METHOD("load_terrain_for_rect", "first_x", "first_z", "last_x", "last_z"),
        &JCGameBridge::load_terrain_for_rect);
    ClassDB::bind_method(D_METHOD("build_mission_world", "mission_id"),
                         &JCGameBridge::build_mission_world);
    ClassDB::bind_method(D_METHOD("realize_pending_spawns", "parent"),
                         &JCGameBridge::realize_pending_spawns, DEFVAL(nullptr));
    ClassDB::bind_method(D_METHOD("configure_combat", "weapon_ids"),
                         &JCGameBridge::configure_combat);
    // W6.4 AI content.
    ClassDB::bind_method(D_METHOD("load_fsm", "name"), &JCGameBridge::load_fsm);
    ClassDB::bind_method(D_METHOD("load_bfsm", "name"), &JCGameBridge::load_bfsm);
    ClassDB::bind_method(D_METHOD("load_ai_graph", "name"), &JCGameBridge::load_ai_graph);
    ClassDB::bind_method(D_METHOD("start_streaming", "parent"), &JCGameBridge::start_streaming,
                         DEFVAL(nullptr));
    ClassDB::bind_method(D_METHOD("stop_streaming"), &JCGameBridge::stop_streaming);
    ClassDB::bind_method(D_METHOD("streaming_bridge"), &JCGameBridge::streaming_bridge);
    ClassDB::bind_method(D_METHOD("save_slot", "slot", "label"), &JCGameBridge::save_slot,
                         DEFVAL(String()));
    ClassDB::bind_method(D_METHOD("load_slot", "slot"), &JCGameBridge::load_slot);
    ClassDB::bind_method(D_METHOD("list_slots"), &JCGameBridge::list_slots);
    ClassDB::bind_method(D_METHOD("delete_slot", "slot"), &JCGameBridge::delete_slot);
    ClassDB::bind_method(D_METHOD("configure_save_directory", "directory"),
                         &JCGameBridge::configure_save_directory);
    ClassDB::bind_method(D_METHOD("save_directory"), &JCGameBridge::save_directory);
    ClassDB::bind_method(D_METHOD("menu_action", "action"), &JCGameBridge::menu_action);
    ClassDB::bind_method(D_METHOD("set_substates", "mask"), &JCGameBridge::set_substates);

    ClassDB::bind_static_method(
        "JCGameBridge",
        D_METHOD("pack_input_frame", "move_x", "move_z", "look_pitch", "look_yaw", "action_bits"),
        &JCGameBridge::pack_input_frame);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("unpack_input_frame", "bytes"),
                                &JCGameBridge::unpack_input_frame);
    // W11.1 FMV manifest/timing exposure.
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("fmv_manifest_summary", "metadata_json"),
                                &JCGameBridge::fmv_manifest_summary);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("fmv_mission_steps", "duration_seconds"),
                                &JCGameBridge::fmv_mission_steps);
    ClassDB::bind_static_method(
        "JCGameBridge",
        D_METHOD("fmv_frame_due_wall_time", "frame", "fps_num", "fps_den", "wall_start"),
        &JCGameBridge::fmv_frame_due_wall_time);
    ClassDB::bind_static_method("JCGameBridge",
                                D_METHOD("fmv_decode_next", "frames_decoded", "frame_count"),
                                &JCGameBridge::fmv_decode_next);
    ClassDB::bind_static_method("JCGameBridge",
                                D_METHOD("camera_desired_position", "player_reference",
                                         "yaw_radians", "pitch_radians", "first_person"),
                                &JCGameBridge::camera_desired_position);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("camera_constants"),
                                &JCGameBridge::camera_constants);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("weapon_fire_sound_name", "sound_fire_id"),
                                &JCGameBridge::weapon_fire_sound_name);
    // W6.4 AI content decoders over caller-supplied bytes.
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("decode_fsm", "bytes", "name"),
                                &JCGameBridge::decode_fsm);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("decode_bfsm", "bytes", "name"),
                                &JCGameBridge::decode_bfsm);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("decode_ai_graph", "bytes", "name"),
                                &JCGameBridge::decode_ai_graph);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("material_plan"),
                                &JCGameBridge::material_plan);
    ClassDB::bind_static_method(
        "JCGameBridge",
        D_METHOD("prop_batch_plan_report", "families", "lod_levels", "distances",
                 "max_instances_per_batch", "max_batches", "triangle_counts"),
        &JCGameBridge::prop_batch_plan_report, DEFVAL(1024), DEFVAL(0), DEFVAL(PackedInt64Array()));
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("material_pass_policy_report"),
                                &JCGameBridge::material_pass_policy_report);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("terrain_render_report"),
                                &JCGameBridge::terrain_render_report);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("sky_setup_report"),
                                &JCGameBridge::sky_setup_report);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("water_render_report"),
                                &JCGameBridge::water_render_report);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("shadow_render_report"),
                                &JCGameBridge::shadow_render_report);
    ClassDB::bind_method(D_METHOD("vegetation_plan_report", "anchor_x", "anchor_z"),
                         &JCGameBridge::vegetation_plan_report, DEFVAL(0.0f), DEFVAL(0.0f));
    ClassDB::bind_method(D_METHOD("particle_plan_report", "include_documents"),
                         &JCGameBridge::particle_plan_report, DEFVAL(false));
    ClassDB::bind_method(D_METHOD("particle_atlas_texture", "record_id", "source_name"),
                         &JCGameBridge::particle_atlas_texture);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("shadow_follow_centre", "eye"),
                                &JCGameBridge::shadow_follow_centre);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("shadow_receiver_uv", "world"),
                                &JCGameBridge::shadow_receiver_uv);
    ClassDB::bind_method(D_METHOD("hud_plan"), &JCGameBridge::hud_plan);
    ClassDB::bind_method(D_METHOD("hud_art"), &JCGameBridge::hud_art);
    // W11.2/W11.5 front end.
    ClassDB::bind_method(D_METHOD("frontend_plan"), &JCGameBridge::frontend_plan);
    ClassDB::bind_method(D_METHOD("frontend_art"), &JCGameBridge::frontend_art);
    ClassDB::bind_method(D_METHOD("frontend_navigate", "state", "event", "dynamic_rows"),
                         &JCGameBridge::frontend_navigate, DEFVAL(0));
    ClassDB::bind_method(D_METHOD("list_missions"), &JCGameBridge::list_missions);
    ClassDB::bind_method(D_METHOD("mission_catalog"), &JCGameBridge::mission_catalog);
    ClassDB::bind_method(D_METHOD("frontend_mission_rows"), &JCGameBridge::frontend_mission_rows);
    ClassDB::bind_static_method("JCGameBridge",
                                D_METHOD("frontend_next_mission", "mission_ids", "current"),
                                &JCGameBridge::frontend_next_mission);
    ClassDB::bind_method(D_METHOD("minimap_state", "snapshot"), &JCGameBridge::minimap_state);
    // W10 audio.
    ClassDB::bind_method(D_METHOD("audio_load_bank", "name"), &JCGameBridge::audio_load_bank);
    ClassDB::bind_method(D_METHOD("audio_load_sobs"), &JCGameBridge::audio_load_sobs);
    ClassDB::bind_method(D_METHOD("audio_inject_bank", "label", "bytes"),
                         &JCGameBridge::audio_inject_bank);
    ClassDB::bind_method(D_METHOD("audio_bank_census"), &JCGameBridge::audio_bank_census);
    ClassDB::bind_method(D_METHOD("audio_attach", "audio_root", "world_root"),
                         &JCGameBridge::audio_attach);
    ClassDB::bind_method(D_METHOD("audio_play", "request"), &JCGameBridge::audio_play);
    ClassDB::bind_method(D_METHOD("audio_poll"), &JCGameBridge::audio_poll);
    ClassDB::bind_method(D_METHOD("audio_stop_all"), &JCGameBridge::audio_stop_all);
    ClassDB::bind_method(D_METHOD("audio_set_listener", "transform"),
                         &JCGameBridge::audio_set_listener);
    ClassDB::bind_method(D_METHOD("audio_state"), &JCGameBridge::audio_state);
}

} // namespace godot
