#include "extension/mission_bridge.hpp"

#include "mission/mission_reader.hpp"

#include <godot_cpp/variant/char_string.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Pure session seam (no Godot types): see mission_bridge.hpp for the contract.
// ---------------------------------------------------------------------------

namespace just_godot {

JCMissionLoadOutcome JCMissionSession::load_mission(std::span<const std::uint8_t> bytes,
                                                    std::string_view source) {
    // Parse first; the session only changes state on success. Any previous
    // mission (definition + runtime) is dropped up front so a failed load
    // leaves a clean, unloaded session instead of a stale mixture.
    definition_.reset();
    runtime_.reset();

    JCResult<MissionDefinition> parsed = jc_parse_mission(bytes, source);
    if (!parsed.has_value()) {
        JCMissionLoadOutcome outcome;
        outcome.ok = false;
        outcome.error = std::move(parsed.error());
        return outcome;
    }

    definition_ = std::make_unique<MissionDefinition>(std::move(parsed.value()));
    runtime_ = std::make_unique<MissionRuntime>(*definition_);

    JCMissionLoadOutcome outcome;
    outcome.ok = true;
    outcome.object_count = definition_->objects.size();
    outcome.objective_count = definition_->objects_of_class("CObjective").size();
    return outcome;
}

std::uint64_t JCMissionSession::tick() const noexcept {
    return runtime_ != nullptr ? runtime_->tick() : 0;
}

std::vector<WorldCommand> JCMissionSession::start_level() {
    return runtime_ != nullptr ? runtime_->start_level() : std::vector<WorldCommand>{};
}

std::vector<WorldCommand> JCMissionSession::advance(std::uint64_t ticks) {
    return runtime_ != nullptr ? runtime_->advance(ticks) : std::vector<WorldCommand>{};
}

std::vector<WorldCommand> JCMissionSession::process_token(const MissionToken &token) {
    return runtime_ != nullptr ? runtime_->process(token) : std::vector<WorldCommand>{};
}

std::uint64_t JCMissionSession::state_hash() const noexcept {
    return runtime_ != nullptr ? runtime_->state_hash() : 0;
}

const MissionUnhandledReport &JCMissionSession::unhandled_report() const noexcept {
    return runtime_ != nullptr ? runtime_->unhandled_report() : unloaded_report_;
}

void JCMissionSession::reset() {
    if (definition_ != nullptr) {
        runtime_ = std::make_unique<MissionRuntime>(*definition_);
    }
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing bridge: owns one session and maps its values to/from Godot
// Dictionaries. No Godot type appears above this line.
// ---------------------------------------------------------------------------

namespace godot {

namespace {

// Keep the pure-seam names unqualified in this translation unit only.
using just_godot::jc_error_code_name;
using just_godot::jc_world_command_kind_name;
using just_godot::JCMissionLoadOutcome;
using just_godot::MissionToken;
using just_godot::MissionUnhandledReport;
using just_godot::WorldCommand;

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

std::string string_from_godot(const String &value) {
    // Keep the CharString buffer alive past the pointer: get_data() points
    // into the temporary returned by utf8() otherwise.
    const CharString utf8 = value.utf8();
    const char *data = utf8.get_data();
    return data != nullptr ? std::string(data) : std::string();
}

// One WorldCommand as a Dictionary with the mission_tokens.hpp fields: kind
// (stable lowercase name), tick, sequence, subject, source_object and the W5.3
// additive payload (has_position, position as Vector3, enabled).
Dictionary world_command_to_dict(const WorldCommand &command) {
    Dictionary dict;
    dict["kind"] = string_from_view(jc_world_command_kind_name(command.kind));
    dict["tick"] = static_cast<int64_t>(command.tick);
    dict["sequence"] = static_cast<int64_t>(command.sequence);
    dict["subject"] = string_from_view(command.subject);
    dict["source_object"] = static_cast<int64_t>(command.source_object);
    dict["has_position"] = command.has_position;
    dict["position"] = Vector3(command.position_x, command.position_y, command.position_z);
    dict["enabled"] = command.enabled;
    return dict;
}

Array world_commands_to_array(const std::vector<WorldCommand> &commands) {
    Array array;
    for (const WorldCommand &command : commands) {
        array.push_back(world_command_to_dict(command));
    }
    return array;
}

// Reads one MissionToken field from a Dictionary. Missing or wrongly typed
// keys read as ""/0; negative integers clamp to 0 (the VM fields are
// unsigned). Unknown keys are ignored.
String token_string_field(const Dictionary &token, const StringName &key) {
    const Variant value = token.get(key, Variant());
    return value.get_type() == Variant::STRING ? static_cast<String>(value) : String();
}

int64_t token_int_field(const Dictionary &token, const StringName &key) {
    const Variant value = token.get(key, Variant());
    if (value.get_type() != Variant::INT) {
        return 0;
    }
    const int64_t number = value;
    return number < 0 ? 0 : number;
}

MissionToken dict_to_token(const Dictionary &token) {
    MissionToken out;
    out.text = string_from_godot(token_string_field(token, "text"));
    out.origin = string_from_godot(token_string_field(token, "origin"));
    out.sequence = static_cast<uint64_t>(token_int_field(token, "sequence"));
    out.tick = static_cast<uint64_t>(token_int_field(token, "tick"));
    return out;
}

// The unhandled report as {tokens: Array[Dictionary], counts: Dictionary}.
// Each token Dictionary carries the four MissionToken fields plus `system`;
// counts come from the runtime's ordered std::map, so both outputs iterate in
// a fixed, deterministic order.
Dictionary unhandled_report_to_dict(const MissionUnhandledReport &report) {
    Dictionary dict;
    Array tokens;
    for (const auto &entry : report.tokens) {
        Dictionary token;
        token["text"] = string_from_view(entry.token.text);
        token["origin"] = string_from_view(entry.token.origin);
        token["sequence"] = static_cast<int64_t>(entry.token.sequence);
        token["tick"] = static_cast<int64_t>(entry.token.tick);
        token["system"] = string_from_view(entry.system);
        tokens.push_back(token);
    }
    Dictionary counts;
    for (const auto &[system, count] : report.counts_by_system) {
        counts[string_from_view(system)] = static_cast<int64_t>(count);
    }
    dict["tokens"] = tokens;
    dict["counts"] = counts;
    return dict;
}

} // namespace

void JCMissionBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("load_mission", "bytes"), &JCMissionBridge::load_mission);
    ClassDB::bind_method(D_METHOD("start_level"), &JCMissionBridge::start_level);
    ClassDB::bind_method(D_METHOD("advance", "ticks"), &JCMissionBridge::advance);
    ClassDB::bind_method(D_METHOD("process_token", "token"), &JCMissionBridge::process_token);
    ClassDB::bind_method(D_METHOD("state_hash"), &JCMissionBridge::state_hash);
    ClassDB::bind_method(D_METHOD("unhandled_report"), &JCMissionBridge::unhandled_report);
    ClassDB::bind_method(D_METHOD("reset"), &JCMissionBridge::reset);
}

Dictionary JCMissionBridge::load_mission(const PackedByteArray &bytes) {
    const std::span<const std::uint8_t> input =
        bytes.size() > 0
            ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
            : std::span<const std::uint8_t>{};
    const JCMissionLoadOutcome outcome = session_.load_mission(input);

    Dictionary result;
    result["object_count"] = static_cast<int64_t>(outcome.object_count);
    result["objective_count"] = static_cast<int64_t>(outcome.objective_count);
    result["error"] = Dictionary();
    if (!outcome.ok) {
        // Structured jc_parse_mission failure; same shape as the other
        // bridges' error dictionaries ({code, source, offset, reason,
        // formatted}). The session is unloaded; never a crash.
        result["disposition"] = String("error");
        Dictionary error_info;
        error_info["code"] = string_from_view(jc_error_code_name(outcome.error.code));
        error_info["source"] = string_from_view(outcome.error.source);
        error_info["offset"] = static_cast<int64_t>(outcome.error.offset);
        error_info["reason"] = string_from_view(outcome.error.reason);
        error_info["formatted"] = string_from_view(outcome.error.format());
        result["error"] = error_info;
        return result;
    }
    result["disposition"] = String("ok");
    return result;
}

Array JCMissionBridge::start_level() {
    return world_commands_to_array(session_.start_level());
}

Array JCMissionBridge::advance(int64_t ticks) {
    // Negative ticks clamp to zero: the VM clock is unsigned (plan 6.1).
    const uint64_t steps = ticks < 0 ? 0 : static_cast<uint64_t>(ticks);
    return world_commands_to_array(session_.advance(steps));
}

Array JCMissionBridge::process_token(const Dictionary &token) {
    return world_commands_to_array(session_.process_token(dict_to_token(token)));
}

int64_t JCMissionBridge::state_hash() const {
    // Canonical 64-bit VM hash; the bit pattern is preserved, so the signed
    // int64 reading may be negative. Stability and equality are the contract.
    return static_cast<int64_t>(session_.state_hash());
}

Dictionary JCMissionBridge::unhandled_report() const {
    return unhandled_report_to_dict(session_.unhandled_report());
}

void JCMissionBridge::reset() {
    session_.reset();
}

} // namespace godot
