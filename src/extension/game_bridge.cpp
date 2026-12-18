#include "extension/game_bridge.hpp"

#include "extension/game_content.hpp"

#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <utility>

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

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing half: JCGameBridge — the Variant boundary over JCGameSession.
// ---------------------------------------------------------------------------
namespace godot {
namespace {

using just_godot::JCGameEvent;
using just_godot::JCGameFlowState;
using just_godot::JCGameSnapshot;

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
// see the class comment).
Dictionary snapshot_dictionary(const JCGameSnapshot &snapshot) {
    Dictionary player;
    player["position"] = float_array(snapshot.player.position);
    player["velocity"] = float_array(snapshot.player.velocity);
    player["grounded"] = snapshot.player.grounded;
    player["stepped_up"] = snapshot.player.stepped_up;
    player["snapped_down"] = snapshot.player.snapped_down;
    player["blocked"] = snapshot.player.blocked;

    Dictionary result;
    result["tick"] = static_cast<int64_t>(snapshot.tick);
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(snapshot.flow));
    result["substates"] = static_cast<int64_t>(snapshot.substates);
    result["player"] = player;
    result["mission_active"] = snapshot.mission_active;
    result["mission_state_hash"] = static_cast<int64_t>(snapshot.mission_state_hash);
    result["objectives_active"] = static_cast<int64_t>(snapshot.objectives_active);
    result["objectives_satisfied"] = static_cast<int64_t>(snapshot.objectives_satisfied);
    result["current_objective_key"] = string_from_view(snapshot.current_objective_key);
    result["actors"] = static_cast<int64_t>(snapshot.actors);
    result["chunk_live"] = static_cast<int64_t>(snapshot.chunk_live);
    result["checkpoints_served"] = static_cast<int64_t>(snapshot.checkpoints_served);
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

} // namespace

JCGameBridge::JCGameBridge() = default;
JCGameBridge::~JCGameBridge() = default;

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

Dictionary JCGameBridge::start_mission(const String &mission_id) {
    Dictionary result = flow_result(session_.get());
    if (session_ == nullptr) {
        return with_error(result, bridge_error("start_mission: boot() has not run"));
    }
    const std::string id = string_to_view(mission_id);
    const auto entry = missions_.find(id);
    if (entry == missions_.end()) {
        // A miss is a structured error naming the id — never fabricated.
        just_godot::JCError error{just_godot::JCErrorCode::out_of_range, "game_bridge", 0,
                                  "unknown mission id '" + id + "' (register_mission first)"};
        return with_error(result, error);
    }
    auto parsed = just_godot::jc_parse_mission(
        std::span<const std::uint8_t>(entry->second.data(), entry->second.size()), "mission");
    if (!parsed.has_value()) {
        // Unreachable for registered bytes (registration parsed them), but
        // total per the contract.
        return with_error(result, parsed.error());
    }
    auto started = session_->start_mission(std::move(parsed.value()));
    if (!started.has_value()) {
        return with_error(result, started.error());
    }
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(started.value()));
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
    auto started = session_->start_mission(std::move(parsed.value()));
    if (!started.has_value()) {
        return with_error(result, started.error());
    }
    result["flow"] = string_from_view(just_godot::jc_game_flow_state_name(started.value()));
    result["disposition"] = String("ok");
    return result;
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

int64_t JCGameBridge::state_hash() {
    return session_ != nullptr ? static_cast<int64_t>(session_->state_hash()) : 0;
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

String JCGameBridge::content_cache_key() {
    return content_ != nullptr ? string_from_view(content_->cache_key_text()) : String();
}

Dictionary JCGameBridge::content_info() {
    return jc_game_content_info_dictionary(content_.get());
}

Dictionary JCGameBridge::not_wired_result(const char *operation) const {
    Dictionary result;
    result["disposition"] = String("error");
    result["not_wired"] = true;
    result["flow"] =
        session_ != nullptr
            ? string_from_view(just_godot::jc_game_flow_state_name(session_->flow_state()))
            : String();
    just_godot::JCError error{just_godot::JCErrorCode::unsupported, "game_bridge", 0,
                              std::string("not_wired: ") + operation +
                                  " needs the save-slot surface, which is not wired yet "
                                  "(the session exposes the checkpoint service, not file slots; "
                                  "owner: W1.1 content service + save integration)"};
    result["error"] = make_error_dictionary(error);
    return result;
}

Dictionary JCGameBridge::save_slot(int64_t slot) {
    (void)slot; // recorded intent only; never fabricated into a write.
    return not_wired_result("save_slot");
}

Dictionary JCGameBridge::load_slot(int64_t slot) {
    (void)slot;
    return not_wired_result("load_slot");
}

Dictionary JCGameBridge::list_slots() {
    return not_wired_result("list_slots");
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

Dictionary JCGameBridge::build_snapshot_dictionary() const {
    JCGameSnapshot snapshot;
    if (session_ == nullptr) {
        // Zeroed snapshot with flow "" (the no-session convention).
        snapshot.flow = JCGameFlowState::Boot;
        Dictionary result = snapshot_dictionary(snapshot);
        result["flow"] = String();
        return result;
    }
    snapshot.tick = session_->tick();
    snapshot.flow = session_->flow_state();
    snapshot.substates = session_->substates();
    snapshot.player = session_->player_state();
    snapshot.mission_active = session_->mission() != nullptr;
    if (const just_godot::MissionRuntime *mission = session_->mission()) {
        snapshot.mission_state_hash = mission->state_hash();
        for (const just_godot::MissionObjectiveState &objective : mission->objectives()) {
            if (objective.status == just_godot::MissionObjectiveStatus::active) {
                ++snapshot.objectives_active;
            } else {
                ++snapshot.objectives_satisfied;
            }
        }
        const auto current = mission->current_objective();
        if (current.has_value()) {
            snapshot.current_objective_key = mission->objectives()[current.value()].key;
        }
    }
    snapshot.actors = session_->entity_registry().size();
    // chunk_live: the bridge attaches no chunk streamer yet (labelled: 0 is
    // the honest count, not a missing read).
    snapshot.chunk_live = 0;
    snapshot.checkpoints_served = session_->checkpoint_service().checkpoints().size();
    snapshot.state_hash = session_->state_hash();
    return snapshot_dictionary(snapshot);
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
    ClassDB::bind_method(D_METHOD("state_hash"), &JCGameBridge::state_hash);
    ClassDB::bind_method(D_METHOD("flow_state"), &JCGameBridge::flow_state);
    ClassDB::bind_method(D_METHOD("booted"), &JCGameBridge::booted);
    ClassDB::bind_method(D_METHOD("content_open", "root"), &JCGameBridge::content_open);
    ClassDB::bind_method(D_METHOD("content_ready"), &JCGameBridge::content_ready);
    ClassDB::bind_method(D_METHOD("content_resolve", "name"), &JCGameBridge::content_resolve);
    ClassDB::bind_method(D_METHOD("content_has", "name"), &JCGameBridge::content_has);
    ClassDB::bind_method(D_METHOD("content_cache_key"), &JCGameBridge::content_cache_key);
    ClassDB::bind_method(D_METHOD("content_info"), &JCGameBridge::content_info);
    ClassDB::bind_method(D_METHOD("save_slot", "slot"), &JCGameBridge::save_slot);
    ClassDB::bind_method(D_METHOD("load_slot", "slot"), &JCGameBridge::load_slot);
    ClassDB::bind_method(D_METHOD("list_slots"), &JCGameBridge::list_slots);
    ClassDB::bind_method(D_METHOD("menu_action", "action"), &JCGameBridge::menu_action);

    ClassDB::bind_static_method(
        "JCGameBridge",
        D_METHOD("pack_input_frame", "move_x", "move_z", "look_pitch", "look_yaw", "action_bits"),
        &JCGameBridge::pack_input_frame);
    ClassDB::bind_static_method("JCGameBridge", D_METHOD("unpack_input_frame", "bytes"),
                                &JCGameBridge::unpack_input_frame);
}

} // namespace godot
