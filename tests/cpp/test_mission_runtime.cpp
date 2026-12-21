// Mission VM seam tests (docs/implementation-plan.md 6.3/9.3, M6;
// docs/decoding-reference.md 8.3). All synthetic: in-memory MissionDefinitions
// plus one reader->VM integration case built from Raw Property bytes. CI-safe
// (no corpus, no JC_GAME_ROOT, no wall clock, no randomness).
//
// Provenance note: these tests pin the NATIVE reimplementation's documented
// semantics (see mission_runtime.hpp), not original-engine parity.

#include "mission/mission_runtime.hpp"

#include "archive/archive_reader.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// --- synthetic mission builders (in-memory; no Raw Property bytes) -----------

MissionDefinition make_definition(std::vector<MissionObject> objects) {
    MissionDefinition definition;
    definition.objects = std::move(objects);
    definition.source = "synthetic.bl";
    return definition;
}

MissionObject make_object(std::size_t root_index, std::string_view class_name,
                          std::string_view display = {}) {
    MissionObject object;
    object.root_index = root_index;
    object.class_name = std::string(class_name);
    if (!display.empty()) {
        object.display = std::string(display);
    }
    return object;
}

MissionObject make_objective(std::size_t index, std::string_view key,
                             std::vector<std::string> add_tokens,
                             std::vector<std::string> complete_tokens = {},
                             std::vector<std::string> force_tokens = {},
                             std::vector<std::string> next_tokens = {}) {
    MissionObject object = make_object(index, "CObjective", "Objective" + std::to_string(index));
    MissionObjectiveFields fields;
    fields.objective_key = std::string(key);
    fields.add_tokens = std::move(add_tokens);
    fields.complete_tokens = std::move(complete_tokens);
    fields.force_tokens = std::move(force_tokens);
    fields.next_tokens = std::move(next_tokens);
    object.objective = std::move(fields);
    return object;
}

// Axis-aligned box volume: rows of length 10 => half-extent 5 on every axis,
// centred on `centre`. Rows are exactly representable in float.
MissionTransform make_box_volume(MissionVec3 centre) {
    MissionTransform transform;
    transform.values[0] = 10.0f;
    transform.values[4] = 10.0f;
    transform.values[8] = 10.0f;
    transform.values[9] = centre.x;
    transform.values[10] = centre.y;
    transform.values[11] = centre.z;
    transform.position = centre;
    return transform;
}

MissionObject make_trigger(std::size_t index, std::vector<std::string> enable_tokens,
                           std::optional<bool> starts_enabled = std::nullopt,
                           std::vector<std::string> action_tokens = {},
                           std::vector<std::string> event_tokens = {},
                           std::optional<MissionTransform> transform = std::nullopt) {
    MissionObject object = make_object(index, "CTrigger", "Trigger" + std::to_string(index));
    MissionTriggerFields fields;
    fields.enable_tokens = std::move(enable_tokens);
    fields.starts_enabled = starts_enabled;
    fields.action_tokens = std::move(action_tokens);
    fields.event_tokens = std::move(event_tokens);
    object.trigger = std::move(fields);
    object.transform = transform;
    return object;
}

MissionObject make_distance_trigger(std::size_t index, std::optional<std::string> linked_object,
                                    std::optional<float> range,
                                    std::vector<std::string> enable_tokens = {},
                                    std::vector<std::string> disable_tokens = {},
                                    std::vector<std::string> action_tokens = {},
                                    std::vector<std::string> reset_tokens = {},
                                    std::optional<bool> starts_enabled = std::nullopt,
                                    std::optional<MissionTransform> transform = std::nullopt) {
    MissionObject object =
        make_object(index, "CDistanceTrigger", "DTrigger" + std::to_string(index));
    MissionDistanceTriggerFields fields;
    fields.enable_tokens = std::move(enable_tokens);
    fields.disable_tokens = std::move(disable_tokens);
    fields.action_tokens = std::move(action_tokens);
    fields.linked_object = std::move(linked_object);
    fields.starts_enabled = starts_enabled;
    fields.range = range;
    fields.reset_tokens = std::move(reset_tokens);
    object.distance_trigger = std::move(fields);
    object.transform = transform;
    return object;
}

MissionObject make_timer(std::size_t index, std::vector<std::string> listen_tokens,
                         std::vector<std::string> fire_tokens,
                         std::optional<float> delay_seconds = std::nullopt,
                         std::optional<bool> repeat = std::nullopt,
                         std::vector<std::string> start_by_name_tokens = {}) {
    MissionObject object = make_object(index, "CTimerObject", "Timer" + std::to_string(index));
    MissionTimerFields fields;
    fields.listen_tokens = std::move(listen_tokens);
    fields.fire_tokens = std::move(fire_tokens);
    fields.delay_seconds = delay_seconds;
    fields.repeat = repeat;
    fields.start_by_name_tokens = std::move(start_by_name_tokens);
    object.timer = std::move(fields);
    return object;
}

MissionObject make_relay(std::size_t index, std::vector<std::string> in_tokens,
                         std::vector<std::string> out_tokens,
                         std::vector<std::string> extra_enable_tokens = {},
                         std::vector<std::string> extra_disable_tokens = {}) {
    MissionObject object = make_object(index, "CRelay", "Relay" + std::to_string(index));
    MissionRelayFields fields;
    fields.in_tokens = std::move(in_tokens);
    fields.out_tokens = std::move(out_tokens);
    fields.extra_enable_tokens = std::move(extra_enable_tokens);
    fields.extra_disable_tokens = std::move(extra_disable_tokens);
    object.relay = std::move(fields);
    return object;
}

MissionObject make_counter(std::size_t index, std::optional<std::int32_t> target,
                           std::vector<std::string> add_events,
                           std::vector<std::string> remove_events = {},
                           std::vector<std::string> complete_events = {},
                           std::vector<std::string> reset_events = {},
                           std::vector<std::string> enable_events = {}) {
    MissionObject object =
        make_object(index, "CGuiCounterObject", "Counter" + std::to_string(index));
    MissionCounterFields fields;
    fields.target = target;
    fields.add_events = std::move(add_events);
    fields.remove_events = std::move(remove_events);
    fields.complete_events = std::move(complete_events);
    fields.reset_events = std::move(reset_events);
    fields.enable_events = std::move(enable_events);
    object.counter = std::move(fields);
    return object;
}

MissionObject make_dialog(std::size_t index, std::optional<std::string> sound,
                          std::vector<std::string> start_tokens,
                          std::vector<std::string> finish_tokens = {},
                          std::vector<std::string> stop_tokens = {},
                          std::vector<std::string> abort_tokens = {},
                          std::vector<std::string> action_tokens = {}) {
    MissionObject object = make_object(index, "CDialog", "Dialog" + std::to_string(index));
    MissionDialogFields fields;
    fields.sound = std::move(sound);
    fields.start_tokens = std::move(start_tokens);
    fields.finish_tokens = std::move(finish_tokens);
    fields.stop_tokens = std::move(stop_tokens);
    fields.abort_tokens = std::move(abort_tokens);
    fields.action_tokens = std::move(action_tokens);
    object.dialog = std::move(fields);
    return object;
}

MissionObject make_music(std::size_t index, std::optional<std::string> asset,
                         std::vector<std::string> start_tokens,
                         std::vector<std::string> stop_switch_tokens = {}) {
    MissionObject object = make_object(index, "CMusicObject", "Music" + std::to_string(index));
    MissionMusicFields fields;
    fields.asset = std::move(asset);
    fields.start_tokens = std::move(start_tokens);
    fields.stop_switch_tokens = std::move(stop_switch_tokens);
    object.music = std::move(fields);
    return object;
}

MissionObject make_spawn(std::size_t index, std::string_view class_name,
                         std::optional<std::string> template_reference,
                         std::vector<std::string> spawn_trigger_tokens) {
    MissionObject object = make_object(index, class_name, "Spawn" + std::to_string(index));
    MissionSpawnFields fields;
    fields.template_reference = std::move(template_reference);
    fields.spawn_trigger_tokens = std::move(spawn_trigger_tokens);
    fields.deferred = !fields.spawn_trigger_tokens.empty();
    object.spawn = std::move(fields);
    return object;
}

MissionToken make_token(std::string_view text) {
    MissionToken token;
    token.text = std::string(text);
    return token;
}

// --- Raw Property byte builders for the reader->VM integration case ----------
// (same idiom as test_mission_reader.cpp; string fields only).

using Bytes = std::vector<std::uint8_t>;

void push_u8(Bytes &bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void push_u16(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
}

void push_u32(Bytes &bytes, std::uint32_t value) {
    push_u8(bytes, value);
    push_u8(bytes, value >> 8);
    push_u8(bytes, value >> 16);
    push_u8(bytes, value >> 24);
}

void push_ascii(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

Bytes var_string(std::string_view text) {
    Bytes bytes;
    push_u8(bytes, 3); // variant type 3: string
    push_u16(bytes, static_cast<std::uint32_t>(text.size()));
    push_ascii(bytes, text);
    return bytes;
}

struct HashedField {
    std::uint32_t id = 0;
    Bytes variant;
};

// A root node whose fields live in one hashed child node, mirroring the
// shipped mission layout.
Bytes mission_root(const std::vector<HashedField> &fields) {
    Bytes inner;
    push_u8(inner, 1);  // section_count
    push_u16(inner, 5); // type 5: hashed variants
    push_u16(inner, static_cast<std::uint32_t>(fields.size()));
    for (const HashedField &field : fields) {
        push_u32(inner, field.id);
        inner.insert(inner.end(), field.variant.begin(), field.variant.end());
    }
    Bytes outer;
    push_u8(outer, 1);  // section_count
    push_u16(outer, 4); // type 4: hashed children
    push_u16(outer, 1);
    push_u32(outer, 0x1FF2AF9AU); // arbitrary hashed child id
    outer.insert(outer.end(), inner.begin(), inner.end());
    return outer;
}

std::span<const std::uint8_t> span_of(const Bytes &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

void append_root(Bytes &bytes, const Bytes &root) {
    bytes.insert(bytes.end(), root.begin(), root.end());
}

// Every command emitted so far must carry a strictly increasing sequence.
void require_increasing_sequence(const std::vector<WorldCommand> &commands) {
    std::uint64_t previous = 0;
    for (std::size_t index = 0; index < commands.size(); ++index) {
        if (index == 0) {
            previous = commands[index].sequence;
            continue;
        }
        REQUIRE(commands[index].sequence > previous);
        previous = commands[index].sequence;
    }
}

} // namespace

TEST_CASE("world command kinds have stable names and value equality", "[mission][runtime]") {
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::spawn_agent)) ==
            "spawn_agent");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::spawn_vehicle)) ==
            "spawn_vehicle");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::spawn_object)) ==
            "spawn_object");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::enable_actor)) ==
            "enable_actor");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::play_audio)) ==
            "play_audio");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::show_hud)) == "show_hud");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::set_invulnerability)) ==
            "set_invulnerability");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::set_blindness)) ==
            "set_blindness");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::teleport)) == "teleport");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::queue_movie)) ==
            "queue_movie");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::capture_checkpoint)) ==
            "capture_checkpoint");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::start_music)) ==
            "start_music");
    REQUIRE(std::string_view(jc_world_command_kind_name(WorldCommandKind::stop_music)) ==
            "stop_music");

    WorldCommand first;
    first.kind = WorldCommandKind::play_audio;
    first.subject = "sob_x";
    WorldCommand second = first;
    REQUIRE(first == second);
    second.subject = "sob_y";
    REQUIRE_FALSE(first == second);

    MissionToken token_a{"evt", "origin", 3, 7};
    MissionToken token_b = token_a;
    REQUIRE(token_a == token_b);
    token_b.tick = 8;
    REQUIRE_FALSE(token_a == token_b);
}

TEST_CASE("ASCII token matching folds only ASCII case", "[mission][runtime]") {
    REQUIRE(jc_token_equals_ascii_ci("add_case", "ADD_CASE"));
    REQUIRE(jc_token_equals_ascii_ci("", ""));
    REQUIRE(jc_token_equals_ascii_ci("A_z-09", "a_Z-09"));
    REQUIRE_FALSE(jc_token_equals_ascii_ci("add_case", "add_cas"));
    REQUIRE_FALSE(jc_token_equals_ascii_ci("add_case", "add_case "));

    // Bytes outside ASCII never fold (no locale-dependent tolower).
    const std::string upper_a_grave("\xC0", 1);
    const std::string lower_a_grave("\xE0", 1);
    REQUIRE(jc_token_equals_ascii_ci(upper_a_grave, upper_a_grave));
    REQUIRE_FALSE(jc_token_equals_ascii_ci(upper_a_grave, lower_a_grave));

    REQUIRE(jc_token_fold_ascii_ci("AbC-9_y") == "abc-9_y");
    REQUIRE(jc_token_fold_ascii_ci(upper_a_grave + "Z") == upper_a_grave + "z");
}

TEST_CASE("runtime indexes decoded objects and starts from authored state", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"add_a"}), make_trigger(1, {"en_t1"}, true),
        make_trigger(2, {}, std::nullopt), make_timer(3, {"listen_t"}, {"fire_t"}),
        make_relay(4, {"relay_in"}, {"relay_out"}), make_counter(5, 2, {"c_add"}),
        make_dialog(6, "sob_a", {"d_start"}), make_music(7, "MUSIC_A", {"m_start"}),
        make_spawn(8, "CAgentSpawnPoint", "agent_a.ee", {}),         // present
        make_spawn(9, "CVehicleSpawnPoint", "vehicle_a.ee", {"go"}), // deferred
        make_object(10, "CObjectSpawnPoint"),                        // no decoded fields
    });
    MissionRuntime runtime(definition);

    // One row per decoded object of a handled class, in root order.
    REQUIRE(runtime.triggers().size() == 2);
    REQUIRE(runtime.triggers()[0].enabled == true);  // starts_enabled authored
    REQUIRE(runtime.triggers()[1].enabled == false); // absent flag => disabled
    REQUIRE(runtime.timers().size() == 1);
    REQUIRE(runtime.relays().size() == 1);
    REQUIRE(runtime.counters().size() == 1);
    REQUIRE(runtime.counters()[0].enabled == false); // native: starts disarmed
    REQUIRE(runtime.dialogs().size() == 1);
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::idle);
    REQUIRE(runtime.spawns().size() == 2); // CObjectSpawnPoint carries none
    REQUIRE(runtime.spawns()[0].kind == WorldCommandKind::spawn_agent);
    REQUIRE(runtime.spawns()[0].deferred == false);
    REQUIRE(runtime.spawns()[1].kind == WorldCommandKind::spawn_vehicle);
    REQUIRE(runtime.spawns()[1].deferred == true);
    REQUIRE(runtime.objectives().empty()); // objectives appear on first add
    REQUIRE(runtime.tick() == 0);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // Present spawns fire at level load, in root order, once.
    const std::vector<WorldCommand> level_commands = runtime.start_level();
    REQUIRE(level_commands.size() == 1);
    REQUIRE(level_commands[0].kind == WorldCommandKind::spawn_agent);
    REQUIRE(level_commands[0].subject == "agent_a.ee");
    REQUIRE(level_commands[0].source_object == 8);
    REQUIRE(runtime.spawned_actors().size() == 1);
    REQUIRE(runtime.spawned_actors()[0].template_reference == "agent_a.ee");
    REQUIRE(runtime.spawned_actors()[0].source_object == 8);

    // Idempotent: a second start_level changes nothing.
    REQUIRE(runtime.start_level().empty());
    REQUIRE(runtime.spawned_actors().size() == 1);

    // Garbage tokens are total: retained, counted, never crash.
    MissionRuntime garbage(definition);
    REQUIRE(garbage.process(make_token("")).size() == 0);
    REQUIRE(garbage.process(MissionToken{std::string(4096, 'x'), "weird\x01origin", 9, 3}).size() ==
            0);
    REQUIRE(garbage.unhandled_report().tokens.size() == 2);
    REQUIRE(garbage.unhandled_report().counts_by_system.at("unknown") == 2);
}

TEST_CASE("objectives add, complete, force and next", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_A", {"add_a"}, {"done_a"}, {"force_a"}, {"next_a"}),
        make_objective(1, "OBJ_B", {"add_b"}, {"done_b"}, {"force_b"}, {"next_b"}),
        make_objective(2, "OBJ_C", {}, {"done_c"}), // never added
    });
    MissionRuntime runtime(definition);

    // add activates and makes current; re-add is idempotent.
    REQUIRE(runtime.process(make_token("add_a")).empty());
    REQUIRE(runtime.objectives().size() == 1);
    REQUIRE(runtime.objectives()[0].key == "OBJ_A");
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::active);
    REQUIRE(runtime.objectives()[0].added_tick == 0);
    REQUIRE(runtime.current_objective() == 0);

    runtime.advance(10);
    runtime.process(make_token("add_a"));
    REQUIRE(runtime.objectives().size() == 1);
    REQUIRE(runtime.objectives()[0].added_tick == 0);

    // add_b: most recently added active objective is current.
    runtime.process(make_token("add_b"));
    REQUIRE(runtime.objectives().size() == 2);
    REQUIRE(runtime.current_objective() == 1);

    // next_a advances past A without completing it (native interpretation).
    runtime.process(make_token("next_a"));
    REQUIRE(runtime.current_objective() == 1);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::active);
    // next_b has no later active objective => no current.
    runtime.process(make_token("next_b"));
    REQUIRE_FALSE(runtime.current_objective().has_value());
    // next on a non-active objective is handled-rejected.
    runtime.advance(5);
    runtime.process(make_token("next_a"));
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::active);

    // done_a completes A: status, tick, last-completed; current falls back to B.
    runtime.process(make_token("done_a"));
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.objectives()[0].completed_tick == 15);
    REQUIRE(runtime.last_completed_objective() == 0);
    REQUIRE(runtime.current_objective() == 1);

    // Re-complete is idempotent: completed_tick does not move.
    runtime.advance(20);
    runtime.process(make_token("done_a"));
    REQUIRE(runtime.objectives()[0].completed_tick == 15);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // force on a completed objective is handled-rejected (only active can force).
    runtime.process(make_token("force_a"));
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);

    // force on the active B works.
    runtime.process(make_token("force_b"));
    REQUIRE(runtime.objectives()[1].status == MissionObjectiveStatus::force_completed);
    REQUIRE(runtime.objectives()[1].completed_tick == 35);
    REQUIRE(runtime.last_completed_objective() == 1);
    REQUIRE_FALSE(runtime.current_objective().has_value());

    // complete on a never-added objective is handled-rejected, not unhandled.
    runtime.process(make_token("done_c"));
    REQUIRE(runtime.objectives().size() == 2);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    require_increasing_sequence(runtime.process(make_token("add_a"))); // idempotent, empty
}

TEST_CASE("triggers enable, disable and fire by volume", "[mission][runtime]") {
    // T1: volume half-extent 5 at origin, entering fires the action list
    // (act_t1); the 0xcd4ec2fa event list (evt_t1) is its disable list
    // (jcause N2.4: the event list is never fired on entry).
    // T2: starts enabled, no volume => never fires.
    // T3: degenerate (zero) rows => never inside. T4: no transform => never fires.
    const MissionTransform box = make_box_volume({0.0f, 0.0f, 0.0f});
    MissionTransform degenerate; // all rows zero
    const MissionDefinition definition = make_definition({
        make_trigger(0, {"en_t1"}, std::nullopt, {"act_t1"}, {"evt_t1"}, box),
        make_trigger(1, {}, true, {}, {}, std::nullopt),
        make_trigger(2, {"en_t3"}, true, {}, {}, degenerate),
        make_trigger(3, {"en_t4"}, true, {}, {}, std::nullopt),
        make_dialog(4, "sob_t", {"act_t1"}),
        make_counter(5, std::nullopt, {"act_t1"}, {}, {}, {}, {"en_c"}),
    });
    MissionRuntime runtime(definition);

    // Disabled trigger: sampling inside does not fire and does not set inside.
    runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE(runtime.triggers()[0].inside == false);
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::idle);

    // Enable via enable_tokens; then entering the volume fires.
    runtime.process(make_token("en_t1"));
    REQUIRE(runtime.triggers()[0].enabled == true);
    runtime.process(make_token("en_c")); // arm the counter so act_t1 counts
    const std::vector<WorldCommand> fired = runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE(runtime.triggers()[0].inside == true);
    REQUIRE(fired.size() == 1); // play_audio for the dialog; counter emits none
    REQUIRE(fired[0].kind == WorldCommandKind::play_audio);
    REQUIRE(fired[0].subject == "sob_t");
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
    REQUIRE(runtime.counters()[0].count == 1);

    // Inside boundary counts as inside: (5,0,0) with half-extent 5.
    REQUIRE(runtime.sample_triggers({5.0f, 0.0f, 0.0f}).empty());
    REQUIRE(runtime.triggers()[0].inside == true);
    // Re-sampling inside does not re-fire.
    REQUIRE(runtime.sample_triggers({1.0f, 1.0f, 1.0f}).empty());
    REQUIRE(runtime.counters()[0].count == 1);

    // Outside clears inside; re-entering fires again (entry transitions only).
    runtime.sample_triggers({50.0f, 0.0f, 0.0f});
    REQUIRE(runtime.triggers()[0].inside == false);
    runtime.sample_triggers({6.0f, 0.0f, 0.0f}); // outside (half-extent 5)
    REQUIRE(runtime.triggers()[0].inside == false);
    REQUIRE(runtime.counters()[0].count == 1);
    runtime.sample_triggers({4.0f, 0.0f, 0.0f}); // inside again => refire
    REQUIRE(runtime.triggers()[0].inside == true);
    REQUIRE(runtime.counters()[0].count == 2);

    // The event list disables the trigger (the decoded consumer): leaving and
    // re-entering a disabled trigger never fires it again.
    runtime.sample_triggers({50.0f, 0.0f, 0.0f});
    runtime.process(make_token("evt_t1"));
    REQUIRE(runtime.triggers()[0].enabled == false);
    runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE(runtime.triggers()[0].inside == false);
    REQUIRE(runtime.counters()[0].count == 2);
    // The same token enables and disables: enable applies first (gate order).
    REQUIRE(runtime.process(make_token("en_t1")).empty());
    REQUIRE(runtime.triggers()[0].enabled == true);

    // Degenerate and transform-less triggers never fire, even when enabled.
    runtime.process(make_token("en_t3"));
    runtime.process(make_token("en_t4"));
    runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE(runtime.triggers()[2].inside == false);
    REQUIRE(runtime.triggers()[3].inside == false);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("trigger sampling uses the decoded volume and a rotated OBB", "[mission][runtime]") {
    // Decoded volume only (no common transform on the object): the sampling
    // path reads MissionTriggerFields::volume. Axes are permuted so the test
    // proves the OBB projection, not an axis-aligned shortcut.
    MissionObject trigger = make_trigger(0, {}, true, {"act_v"}, {}, std::nullopt);
    MissionTriggerVolume volume;
    volume.centre = {10.0f, 0.0f, 0.0f};
    volume.axis_x = {0.0f, 0.0f, 1.0f}; // half extent 2 along world Z
    volume.axis_y = {0.0f, 1.0f, 0.0f}; // half extent 3 along world Y
    volume.axis_z = {1.0f, 0.0f, 0.0f}; // half extent 4 along world X
    volume.half_extents = {2.0f, 3.0f, 4.0f};
    trigger.trigger->volume = volume;
    const MissionDefinition definition =
        make_definition({std::move(trigger), make_dialog(1, "sob_v", {"act_v"})});
    MissionRuntime runtime(definition);

    // Outside along the rotated X axis (world Z > 2).
    REQUIRE(runtime.sample_triggers({10.0f, 0.0f, 2.5f}).empty());
    REQUIRE_FALSE(runtime.triggers()[0].inside);
    // Boundary corner (|z|=2, |y|=3, |x-10|=4) counts as inside.
    const std::vector<WorldCommand> fired = runtime.sample_triggers({14.0f, 3.0f, 2.0f});
    REQUIRE(runtime.triggers()[0].inside);
    REQUIRE(fired.size() == 1);
    REQUIRE(fired[0].kind == WorldCommandKind::play_audio);
    REQUIRE(fired[0].subject == "sob_v");
    // Inside is not a new edge.
    REQUIRE(runtime.sample_triggers({10.0f, 0.0f, 0.0f}).empty());
}

TEST_CASE("distance triggers sample range edges, toggle and re-arm", "[mission][runtime]") {
    MissionObject target = make_object(0, "CSimpleRigidObject", "target_actor");
    target.transform = make_box_volume({0.0f, 0.0f, 0.0f});
    const MissionDefinition definition = make_definition({
        std::move(target),
        make_distance_trigger(1, "target_actor", 10.0f, {"dt_en"}, {"dt_dis"}, {"dt_act"},
                              {"dt_reset"}, true),
        make_counter(2, std::nullopt, {"dt_act"}, {}, {}, {}, {"ctr_en"}),
        make_dialog(3, "sob_reset", {"dt_reset"}),
    });
    MissionRuntime runtime(definition);
    REQUIRE(runtime.distance_triggers().size() == 1);
    REQUIRE(runtime.distance_triggers()[0].enabled == true); // starts_enabled
    runtime.process(make_token("ctr_en"));                   // arm the counter

    // Within range: no edge, no command.
    REQUIRE(runtime.sample_triggers({0.0f, 0.0f, 0.0f}).empty());
    REQUIRE(runtime.distance_triggers()[0].outside == false);

    // Leaving the range fires the action list (the counter counts it).
    REQUIRE(runtime.sample_triggers({11.0f, 0.0f, 0.0f}).empty());
    REQUIRE(runtime.distance_triggers()[0].outside == true);
    REQUIRE(runtime.counters()[0].count == 1);

    // Staying outside is not a new edge.
    runtime.sample_triggers({20.0f, 0.0f, 0.0f});
    REQUIRE(runtime.counters()[0].count == 1);

    // The boundary (distance == range) counts as inside: reset fires.
    const std::vector<WorldCommand> reset = runtime.sample_triggers({10.0f, 0.0f, 0.0f});
    REQUIRE(runtime.distance_triggers()[0].outside == false);
    REQUIRE(reset.size() == 1);
    REQUIRE(reset[0].kind == WorldCommandKind::play_audio);
    REQUIRE(reset[0].subject == "sob_reset");

    // Re-armed: leaving again fires the action again.
    runtime.sample_triggers({11.0f, 0.0f, 0.0f});
    REQUIRE(runtime.counters()[0].count == 2);

    // Disabled rows are not sampled.
    runtime.process(make_token("dt_dis"));
    REQUIRE(runtime.distance_triggers()[0].enabled == false);
    runtime.sample_triggers({0.0f, 0.0f, 0.0f}); // ignored
    REQUIRE(runtime.distance_triggers()[0].outside == true);
    runtime.sample_triggers({50.0f, 0.0f, 0.0f});
    REQUIRE(runtime.counters()[0].count == 2);

    // Re-enable: the next inside sample resets, then leaving fires again.
    runtime.process(make_token("dt_en"));
    REQUIRE(runtime.distance_triggers()[0].enabled == true);
    runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE(runtime.distance_triggers()[0].outside == false);
    runtime.sample_triggers({11.0f, 0.0f, 0.0f});
    REQUIRE(runtime.counters()[0].count == 3);
}

TEST_CASE("distance trigger resolves its target and needs a decoded range", "[mission][runtime]") {
    // The linked object does not resolve: the trigger's own transform is the
    // fallback target. The second row has no decoded range: it never fires.
    const MissionDefinition definition = make_definition({
        make_distance_trigger(0, "missing_actor", 5.0f, {}, {}, {"dt_hit"}, {}, true,
                              make_box_volume({100.0f, 0.0f, 0.0f})),
        make_dialog(1, "sob_hit", {"dt_hit"}),
        make_distance_trigger(2, std::nullopt, std::nullopt, {}, {}, {"dt_none"}, {}, true),
    });
    MissionRuntime runtime(definition);

    REQUIRE(runtime.sample_triggers({100.0f, 0.0f, 0.0f}).empty()); // within, no edge
    const std::vector<WorldCommand> fired = runtime.sample_triggers({106.0f, 0.0f, 0.0f});
    REQUIRE(fired.size() == 1);
    REQUIRE(fired[0].subject == "sob_hit");
    // No range: never fires even far away.
    REQUIRE(runtime.sample_triggers({1000.0f, 0.0f, 0.0f}).empty());
}

TEST_CASE("timer delay fires once and repeat stays one-shot", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_timer(0, {"start_t"}, {"fire_t"}, 1.0f, true), // repeat authored
        make_dialog(1, "sob_t", {"fire_t"}),
    });
    MissionRuntime runtime(definition);

    // Listening starts the timer: deadline = tick + llround(1.0 * 120) = 120.
    runtime.process(make_token("start_t"));
    REQUIRE(runtime.timers()[0].started == true);
    REQUIRE(runtime.timers()[0].deadline_tick == 120);

    // Not yet due at 119 ticks; due at exactly 120 (one-shot fire).
    REQUIRE(runtime.advance(119).empty());
    REQUIRE(runtime.timers()[0].fired == false);
    const std::vector<WorldCommand> commands = runtime.advance(1);
    REQUIRE(runtime.timers()[0].fired == true);
    REQUIRE(commands.size() == 1); // fire_t chained into the dialog start
    REQUIRE(commands[0].kind == WorldCommandKind::play_audio);

    // Past the deadline: no re-fire even though repeat is authored.
    REQUIRE(runtime.advance(1000).empty());
    REQUIRE(runtime.timers()[0].fired == true);

    // Re-listening after fire is idempotent (one-shot, 8.2/8.3).
    runtime.process(make_token("start_t"));
    REQUIRE(runtime.timers()[0].deadline_tick == 120);
    REQUIRE(runtime.timers()[0].fired == true);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("timers without a delay fire on the next clock step, in root order",
          "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_timer(0, {"start_both"}, {"fire_0"}, std::nullopt, std::nullopt),
        make_timer(1, {"start_both"}, {"fire_1"}, std::nullopt, std::nullopt),
        make_dialog(2, "sob_0", {"fire_0"}),
        make_dialog(3, "sob_1", {"fire_1"}),
    });
    MissionRuntime runtime(definition);

    runtime.process(make_token("start_both"));
    REQUIRE(runtime.timers()[0].deadline_tick == 0);
    REQUIRE(runtime.timers()[1].deadline_tick == 0);

    // Both due at the current tick: fire in root order, commands in order.
    const std::vector<WorldCommand> commands = runtime.advance(0);
    REQUIRE(commands.size() == 2);
    REQUIRE(commands[0].subject == "sob_0");
    REQUIRE(commands[1].subject == "sob_1");
    REQUIRE(runtime.timers()[0].fired == true);
    REQUIRE(runtime.timers()[1].fired == true);
}

TEST_CASE("chained zero-delay timers fire within the same advance", "[mission][runtime]") {
    // Timer 0 fires "chain_mid", which starts timer 1 (no delay => deadline
    // already reached); timer 1 fires the dialog start. One advance(0) call
    // must run the whole chain.
    const MissionDefinition definition = make_definition({
        make_timer(0, {"chain_start"}, {"chain_mid"}, 0.0f, std::nullopt),
        make_timer(1, {"chain_mid"}, {"chain_end"}, std::nullopt, std::nullopt),
        make_dialog(2, "sob_chain", {"chain_end"}),
    });
    MissionRuntime runtime(definition);

    runtime.process(make_token("chain_start"));
    REQUIRE(runtime.timers()[0].deadline_tick == 0);

    const std::vector<WorldCommand> commands = runtime.advance(0);
    REQUIRE(commands.size() == 1);
    REQUIRE(commands[0].kind == WorldCommandKind::play_audio);
    REQUIRE(commands[0].subject == "sob_chain");
    REQUIRE(runtime.timers()[0].fired == true);
    REQUIRE(runtime.timers()[1].fired == true);
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("relay in fires out once and extra lists toggle the enable state", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_relay(0, {"relay_in"}, {"relay_out"}, {"en_extra"}, {"dis_extra"}),
        make_objective(1, "OBJ_R", {"o_add"}, {"relay_out"}),
    });
    MissionRuntime runtime(definition);

    runtime.process(make_token("o_add"));
    REQUIRE(runtime.process(make_token("relay_in")).empty());

    // One-shot in -> out: out token chained into the objective completion.
    REQUIRE(runtime.relays()[0].enabled == true); // native default
    REQUIRE(runtime.relays()[0].out_fired == true);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.objectives()[0].completed_tick == 0);

    // Extra enable/disable tokens toggle the enable state (W14.8, reference
    // CRelay): handled, never reported as missing vocabulary.
    REQUIRE(runtime.process(make_token("dis_extra")).empty());
    REQUIRE(runtime.relays()[0].enabled == false);
    REQUIRE(runtime.process(make_token("en_extra")).empty());
    REQUIRE(runtime.relays()[0].enabled == true);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // Re-firing the same in token: handled, never re-applied (8.3).
    runtime.advance(10);
    REQUIRE(runtime.process(make_token("relay_in")).empty());
    REQUIRE(runtime.objectives()[0].completed_tick == 0);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("relay enable state gates the one-shot out list", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_relay(0, {"relay_in"}, {"relay_out"}, {"en_extra"}, {"dis_extra"}),
        make_objective(1, "OBJ_R", {"o_add"}, {"relay_out"}),
    });
    MissionRuntime runtime(definition);
    runtime.process(make_token("o_add"));

    // Disabled before any in token: inert (no out, not even fired).
    REQUIRE(runtime.process(make_token("dis_extra")).empty());
    REQUIRE(runtime.relays()[0].enabled == false);
    REQUIRE(runtime.process(make_token("relay_in")).empty());
    REQUIRE(runtime.relays()[0].out_fired == false);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::active);

    // Enable, then the in token fires normally.
    REQUIRE(runtime.process(make_token("en_extra")).empty());
    REQUIRE(runtime.process(make_token("relay_in")).empty());
    REQUIRE(runtime.relays()[0].out_fired == true);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);

    // Re-enable after a fire is inert: out_fired stays set, no second out.
    REQUIRE(runtime.process(make_token("dis_extra")).empty());
    REQUIRE(runtime.process(make_token("en_extra")).empty());
    REQUIRE(runtime.process(make_token("relay_in")).empty());
    REQUIRE(runtime.objectives()[0].completed_tick == 0);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("relay applies enable, in/out, then disable for one token", "[mission][runtime]") {
    // A3M19 `Explode(relay)` shape: the in token is also the disable token.
    // The out list must fire on that event, then the relay goes disabled.
    const MissionDefinition definition = make_definition({
        make_relay(0, {"boom"}, {"relay_out"}, {}, {"boom"}),
        make_objective(1, "OBJ_R", {"o_add"}, {"relay_out"}),
        make_objective(2, "OBJ_S", {"s_add"}, {"relay_out"}),
    });
    MissionRuntime runtime(definition);
    runtime.process(make_token("o_add"));
    runtime.process(make_token("s_add"));
    REQUIRE(runtime.process(make_token("boom")).empty());
    REQUIRE(runtime.relays()[0].out_fired == true);
    REQUIRE(runtime.relays()[0].enabled == false);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.objectives()[1].status == MissionObjectiveStatus::completed);

    // A second event is inert: disabled and already fired.
    REQUIRE(runtime.process(make_token("boom")).empty());
    REQUIRE(runtime.objectives()[0].completed_tick == 0);
    REQUIRE(runtime.objectives()[1].completed_tick == 0);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("relay enable precedes the in check for one token", "[mission][runtime]") {
    // The reference order enables first: a token in both lists fires even if
    // the relay was disabled before it.
    const MissionDefinition definition = make_definition({
        make_relay(0, {"both"}, {"relay_out"}, {"both"}, {"off"}),
        make_objective(1, "OBJ_R", {"o_add"}, {"relay_out"}),
    });
    MissionRuntime runtime(definition);
    runtime.process(make_token("o_add"));
    runtime.process(make_token("off"));
    REQUIRE(runtime.relays()[0].enabled == false);
    REQUIRE(runtime.process(make_token("both")).empty());
    REQUIRE(runtime.relays()[0].out_fired == true);
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
}

TEST_CASE("counter counts, completes, resets and arms", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_counter(0, 2, {"c_add"}, {"c_rem"}, {"c_done"}, {"c_reset"}, {"c_en"}),
        make_counter(1, std::nullopt, {"d_add"}, {}, {"d_done"}, {}, {}), // no target
    });
    MissionRuntime runtime(definition);

    // Disarmed: counting is ignored (documented, handled, not unhandled).
    runtime.process(make_token("c_add"));
    REQUIRE(runtime.counters()[0].count == 0);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // Enable arms; add counts up; remove counts down; floor at zero.
    runtime.process(make_token("c_en"));
    REQUIRE(runtime.counters()[0].enabled == true);
    runtime.process(make_token("c_add"));
    REQUIRE(runtime.counters()[0].count == 1);
    runtime.process(make_token("c_rem"));
    REQUIRE(runtime.counters()[0].count == 0);
    runtime.process(make_token("c_rem")); // floor at zero
    REQUIRE(runtime.counters()[0].count == 0);

    // Reaching the target completes.
    runtime.process(make_token("c_add"));
    runtime.process(make_token("c_add"));
    REQUIRE(runtime.counters()[0].count == 2);
    REQUIRE(runtime.counters()[0].completed == true);
    runtime.process(make_token("c_add")); // overshoot stays completed
    REQUIRE(runtime.counters()[0].completed == true);

    // Reset re-arms completion; the counter can complete again.
    runtime.process(make_token("c_reset"));
    REQUIRE(runtime.counters()[0].count == 0);
    REQUIRE(runtime.counters()[0].completed == false);
    runtime.process(make_token("c_add"));
    runtime.process(make_token("c_add"));
    REQUIRE(runtime.counters()[0].completed == true);

    // complete_events complete an armed counter directly.
    runtime.process(make_token("c_reset"));
    runtime.process(make_token("c_done"));
    REQUIRE(runtime.counters()[0].completed == true);
    REQUIRE(runtime.counters()[0].count == 0);

    // A counter without a target never auto-completes; its complete event
    // still works while disarmed-rejected... (disarmed: rejected).
    runtime.process(make_token("d_add"));
    REQUIRE(runtime.counters()[1].count == 0); // disarmed => ignored
    runtime.process(make_token("d_done"));     // disarmed => rejected
    REQUIRE(runtime.counters()[1].completed == false);
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("dialog start, finish, stop, abort and action", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_dialog(0, "sob_line", {"d_start"}, {"d_finish"}, {"d_stop"}, {"d_abort"},
                    {"d_action"}),
        make_dialog(1, std::nullopt, {"d2_start"}, {"d2_finish"}), // no sound asset
        make_dialog(2, "sob_idle", {"d3_start"}, {"d3_finish"}, {}, {"d3_abort"}),
    });
    MissionRuntime runtime(definition);

    // start activates and plays the sound asset.
    const std::vector<WorldCommand> started = runtime.process(make_token("d_start"));
    REQUIRE(started.size() == 1);
    REQUIRE(started[0].kind == WorldCommandKind::play_audio);
    REQUIRE(started[0].subject == "sob_line");
    REQUIRE(started[0].source_object == 0);
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
    REQUIRE(runtime.dialogs()[0].started_tick == 0);

    // Re-start is idempotent: no re-emit, started_tick does not move.
    runtime.advance(10);
    REQUIRE(runtime.process(make_token("d_start")).empty());
    REQUIRE(runtime.dialogs()[0].started_tick == 0);

    // action is recognized with no runtime effect: the dialog stays active.
    runtime.process(make_token("d_action"));
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // stop ends an active dialog (native: same finished transition as finish).
    runtime.process(make_token("d_stop"));
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::finished);
    REQUIRE(runtime.dialogs()[0].finished_tick == 10);

    // finish/abort on an already finished dialog are handled-rejected.
    runtime.advance(10);
    runtime.process(make_token("d_finish"));
    runtime.process(make_token("d_abort"));
    REQUIRE(runtime.dialogs()[0].finished_tick == 10);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // finish on an idle dialog is handled-rejected.
    runtime.process(make_token("d3_finish"));
    REQUIRE(runtime.dialogs()[2].status == MissionDialogStatus::idle);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // abort ends an ACTIVE dialog too (native: same transition as stop).
    runtime.process(make_token("d3_start"));
    REQUIRE(runtime.dialogs()[2].status == MissionDialogStatus::active);
    runtime.process(make_token("d3_abort"));
    REQUIRE(runtime.dialogs()[2].status == MissionDialogStatus::finished);

    // A dialog without a sound asset still activates, with no command, and
    // finishes normally.
    REQUIRE(runtime.process(make_token("d2_start")).empty());
    REQUIRE(runtime.dialogs()[1].status == MissionDialogStatus::active);
    runtime.process(make_token("d2_finish"));
    REQUIRE(runtime.dialogs()[1].status == MissionDialogStatus::finished);
}

TEST_CASE("music start, switch and stop by asset", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_music(0, "MUSIC_A", {"m1_start"}, {"m_stop"}),
        make_music(1, "MUSIC_B", {"m2_start"}, {"MUSIC_B"}), // stop names its asset
        make_music(2, std::nullopt, {"m3_start"}),           // no asset
    });
    MissionRuntime runtime(definition);

    // start selects the asset and emits start_music.
    std::vector<WorldCommand> commands = runtime.process(make_token("m1_start"));
    REQUIRE(commands.size() == 1);
    REQUIRE(commands[0].kind == WorldCommandKind::start_music);
    REQUIRE(commands[0].subject == "MUSIC_A");
    REQUIRE(commands[0].source_object == 0);
    REQUIRE(runtime.current_music().has_value());
    REQUIRE(runtime.current_music()->first == 0);
    REQUIRE(runtime.current_music()->second == "MUSIC_A");

    // Starting the current asset again is idempotent.
    REQUIRE(runtime.process(make_token("m1_start")).empty());

    // Starting another asset switches.
    commands = runtime.process(make_token("m2_start"));
    REQUIRE(commands.size() == 1);
    REQUIRE(commands[0].subject == "MUSIC_B");
    REQUIRE(runtime.current_music()->second == "MUSIC_B");

    // A stop token that does not name the active asset: no effect.
    REQUIRE(runtime.process(make_token("m_stop")).empty());
    REQUIRE(runtime.current_music()->second == "MUSIC_B");

    // A stop token naming the active asset clears it (8.2).
    commands = runtime.process(make_token("MUSIC_B"));
    REQUIRE(commands.size() == 1);
    REQUIRE(commands[0].kind == WorldCommandKind::stop_music);
    REQUIRE(commands[0].subject == "MUSIC_B");
    REQUIRE_FALSE(runtime.current_music().has_value());

    // Stop with nothing playing: no effect. A music object without an asset:
    // documented no-op.
    REQUIRE(runtime.process(make_token("m_stop")).empty());
    REQUIRE(runtime.process(make_token("m3_start")).empty());
    REQUIRE_FALSE(runtime.current_music().has_value());
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("spawn cues: present at load, deferred on trigger, one actor each",
          "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_spawn(0, "CVehicleSpawnPoint", "vehicle_brown.ee", {}),      // present
        make_spawn(1, "CAgentSpawnPoint", std::nullopt, {"spawn_agent"}), // deferred, no template
    });
    MissionRuntime runtime(definition);

    // Present spawn fires at level load; the deferred one waits for its event.
    const std::vector<WorldCommand> level = runtime.start_level();
    REQUIRE(level.size() == 1);
    REQUIRE(level[0].kind == WorldCommandKind::spawn_vehicle);
    REQUIRE(level[0].subject == "vehicle_brown.ee");
    REQUIRE(runtime.spawned_actors().size() == 1);

    // Deferred spawn fires when its trigger event arrives; empty template is
    // carried verbatim as an empty subject.
    const std::vector<WorldCommand> deferred = runtime.process(make_token("spawn_agent"));
    REQUIRE(deferred.size() == 1);
    REQUIRE(deferred[0].kind == WorldCommandKind::spawn_agent);
    REQUIRE(deferred[0].subject.empty());
    REQUIRE(deferred[0].source_object == 1);
    REQUIRE(runtime.spawned_actors().size() == 2);
    REQUIRE(runtime.spawned_actors()[1].template_reference.empty());
    REQUIRE(runtime.spawned_actors()[1].tick == 0);

    // Bookkeeping order is emission order; re-trigger is idempotent.
    runtime.advance(5);
    REQUIRE(runtime.process(make_token("spawn_agent")).empty());
    REQUIRE(runtime.spawned_actors().size() == 2);
    REQUIRE(runtime.spawns()[1].spawned == true);
    REQUIRE(runtime.unhandled_report().tokens.empty());
    require_increasing_sequence(level);
}

TEST_CASE("unhandled tokens are retained in full and counted by system", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_U", {"handled_u"}),
        make_timer(1, {}, {}, std::nullopt, std::nullopt, {"start_by_name_u"}),
        // d_start_u is the handled start token; d_stop_u the handled stop.
        make_dialog(2, "sob_u", {"d_start_u"}, {}, {"d_stop_u"}),
        make_relay(3, {"relay_in_u"}, {"nowhere_u"}),
    });
    MissionRuntime runtime(definition);

    // A handled token never lands in the report...
    runtime.process(make_token("handled_u"));
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // ...even when the same token sits in several handled lists.
    const std::vector<WorldCommand> dialog_started = runtime.process(make_token("d_start_u"));
    REQUIRE(dialog_started.size() == 1);
    REQUIRE(dialog_started[0].kind == WorldCommandKind::play_audio);
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // Unknown token: retained verbatim and complete (never truncated).
    const std::string long_text(5000, 'q');
    runtime.process(make_token(long_text));
    REQUIRE(runtime.unhandled_report().tokens.size() == 1);
    REQUIRE(runtime.unhandled_report().tokens[0].token.text == long_text);
    REQUIRE(runtime.unhandled_report().tokens[0].token.text.size() == 5000);
    REQUIRE(runtime.unhandled_report().tokens[0].system == "unknown");

    // start-by-name starts the timer (handled like a listen token).
    runtime.process(make_token("start_by_name_u"));
    REQUIRE(runtime.timers()[0].started);
    // stop finishes the active dialog (handled).
    runtime.process(make_token("d_stop_u"));
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::finished);
    // Synthesized tokens that match nothing are reported too, with their origin.
    runtime.process(make_token("relay_in_u"));

    const MissionUnhandledReport &report = runtime.unhandled_report();
    REQUIRE(report.tokens.size() == 2);
    REQUIRE(report.tokens[0].token.text == long_text);
    REQUIRE(report.tokens[1].token.text == "nowhere_u"); // relay out to nowhere
    REQUIRE(report.tokens[1].system == "unknown");
    REQUIRE(report.tokens[1].token.origin == "Relay3"); // producer display name
    REQUIRE(report.counts_by_system.at("unknown") == 2);
    REQUIRE(report.counts_by_system.size() == 1);
}

TEST_CASE("idempotence: satisfied lists are handled, never re-applied", "[mission][runtime]") {
    // One object per handled category; every token is idempotent on replay.
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_I", {"i_add"}, {"i_done"}),
        make_trigger(1, {"i_en"}, true),
        make_timer(2, {"i_listen"}, {"i_done"}, 1.0f, true),
        make_relay(3, {"i_relay_in"}, {"i_done"}),
        make_counter(4, std::nullopt, {}, {}, {}, {}, {"i_en_c"}),
        make_dialog(5, "sob_i", {"i_d_start"}, {"i_d_finish"}),
        make_music(6, "MUSIC_I", {"i_m_start"}),
        make_spawn(7, "CAgentSpawnPoint", "agent_i.ee", {"i_spawn"}),
    });
    MissionRuntime runtime(definition);
    runtime.start_level(); // nothing present here (the spawn is deferred)
    REQUIRE(runtime.start_level().empty());

    runtime.process(make_token("i_add"));
    runtime.process(make_token("i_en"));
    runtime.process(make_token("i_listen"));
    runtime.process(make_token("i_relay_in")); // fires i_done => completes objective
    runtime.process(make_token("i_en_c"));
    runtime.process(make_token("i_d_start"));
    runtime.process(make_token("i_d_finish"));
    runtime.process(make_token("i_m_start"));
    runtime.process(make_token("i_spawn"));
    runtime.advance(120); // timer fires i_done once (already satisfied => no-op)
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);

    const std::uint64_t hash_before = runtime.state_hash();

    // Replay every token: all recognized (handled), none re-applied.
    REQUIRE(runtime.process(make_token("i_add")).empty());
    REQUIRE(runtime.process(make_token("i_en")).empty());
    REQUIRE(runtime.process(make_token("i_listen")).empty());
    REQUIRE(runtime.process(make_token("i_relay_in")).empty());
    REQUIRE(runtime.process(make_token("i_en_c")).empty());
    REQUIRE(runtime.process(make_token("i_d_start")).empty());
    REQUIRE(runtime.process(make_token("i_d_finish")).empty());
    REQUIRE(runtime.process(make_token("i_m_start")).empty());
    REQUIRE(runtime.process(make_token("i_spawn")).empty());

    REQUIRE(runtime.state_hash() == hash_before);
    REQUIRE(runtime.unhandled_report().tokens.empty());
    REQUIRE(runtime.spawned_actors().size() == 1);
    REQUIRE(runtime.objectives()[0].completed_tick.value() == 0);
}

TEST_CASE("determinism: identical inputs produce identical commands and hashes",
          "[mission][runtime]") {
    auto build = [] {
        return make_definition({
            make_objective(0, "OBJ_D", {"d_add"}, {"d_done"}),
            make_trigger(1, {"d_en"}, std::nullopt, {"d_act"}, {"d_evt"},
                         make_box_volume({0.0f, 0.0f, 0.0f})),
            make_timer(2, {"d_listen"}, {"d_done"}, 0.5f, std::nullopt),
            make_relay(3, {"d_relay"}, {"d_done"}),
            make_dialog(4, "sob_d", {"d_start"}),
            make_music(5, "MUSIC_D", {"d_music"}),
            make_spawn(6, "CAgentSpawnPoint", "agent_d.ee", {"d_spawn"}),
            make_counter(7, 1, {"d_count"}),
        });
    };
    auto run = [](const MissionDefinition &definition) {
        MissionRuntime runtime(definition);
        std::vector<std::vector<WorldCommand>> all_commands;
        std::vector<std::uint64_t> hashes;
        auto record = [&](std::vector<WorldCommand> commands) {
            all_commands.push_back(std::move(commands));
            hashes.push_back(runtime.state_hash());
        };
        record(runtime.start_level());
        record(runtime.process(make_token("d_add")));
        record(runtime.process(make_token("d_en")));
        record(runtime.sample_triggers({0.0f, 0.0f, 0.0f})); // d_evt -> ? d_act -> ?
        record(runtime.process(make_token("d_relay")));
        record(runtime.process(make_token("d_listen")));
        record(runtime.advance(60)); // 0.5 s => 60 ticks => timer fires d_done
        record(runtime.process(make_token("d_start")));
        record(runtime.process(make_token("d_music")));
        record(runtime.process(make_token("d_spawn")));
        record(runtime.process(make_token("d_count")));
        record(runtime.process(make_token("d_done"))); // idempotent re-complete
        record(runtime.process(make_token("totally_unknown")));
        return std::pair<std::vector<std::vector<WorldCommand>>, std::vector<std::uint64_t>>{
            std::move(all_commands), std::move(hashes)};
    };

    const MissionDefinition definition = build();
    const auto first = run(definition);
    const auto second = run(build()); // fresh definition, identical inputs

    REQUIRE(first.second == second.second); // every step hash matches
    REQUIRE(first.first.size() == second.first.size());
    for (std::size_t step = 0; step < first.first.size(); ++step) {
        REQUIRE(first.first[step] == second.first[step]);
    }

    // A divergent input sequence diverges in the final hash.
    MissionRuntime diverged(definition);
    diverged.start_level();
    diverged.process(make_token("d_add"));
    diverged.process(make_token("d_done")); // extra token the reference never saw
    REQUIRE(diverged.state_hash() != first.second.back());

    // Documented: state_hash covers STATE, not history. Two tokens with
    // disjoint effects commute: the final state (and hash) is identical in
    // either order.
    MissionRuntime commutative(definition);
    commutative.process(make_token("d_music"));
    commutative.process(make_token("d_start"));
    MissionRuntime commutative_reverse(definition);
    commutative_reverse.process(make_token("d_start"));
    commutative_reverse.process(make_token("d_music"));
    REQUIRE(commutative.state_hash() == commutative_reverse.state_hash());
}

TEST_CASE("W14.B1 case-variant tokens match decoded lists ASCII case-insensitively",
          "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        // 0, 1: objective add/complete/force/next lists.
        make_objective(0, "OBJ_A", {"add_a"}, {"done_a"}, {"force_a"}, {"next_a"}),
        make_objective(1, "OBJ_B", {"add_b"}, {"done_b"}, {"force_b"}, {"next_b"}),
        // 2: trigger enable / action / disable lists.
        make_trigger(2, {"en_trig"}, false, {"ACT_TRIG"}, {"evt_trig"},
                     make_box_volume({0.0f, 0.0f, 0.0f})),
        // 3: dialog consumes the variant action token.
        make_dialog(3, "sob_trig", {"act_trig"}),
        // 4: relay in/out and extra lists; out token case differs from consumer.
        make_relay(4, {"relay_in"}, {"RELAY_OUT"}, {"extra_en"}, {"extra_dis"}),
        make_objective(5, "OBJ_R", {"obj_add"}, {"relay_out"}),
        // 6: timer listen list and fire token case; 7 consumes the fire token.
        make_timer(6, {"timer_listen"}, {"TIMER_FIRE"}, 0.5f, std::nullopt),
        make_dialog(7, "sob_timer", {"timer_fire"}),
        // 8: timer started by name via its start_by_name list.
        make_timer(8, {}, {}, std::nullopt, std::nullopt, {"timer_start_name"}),
        // 9..11: dialog event lists.
        make_dialog(9, "sob_dialog", {"d_start"}, {"d_finish"}, {"d_stop"}, {"d_abort"},
                    {"d_action"}),
        make_dialog(10, "sob_dialog2", {"d2_start"}, {"d2_finish"}, {"d2_stop"}, {"d2_abort"}),
        make_dialog(11, "sob_dialog3", {"d3_start"}, {"d3_finish"}, {"d3_stop"}, {"d3_abort"}),
        // 12: music start list and stop token naming the active asset.
        make_music(12, "MUSIC_CI", {"m_start"}, {"MUSIC_CI"}),
    });
    MissionRuntime runtime(definition);

    // Objective add / next / complete / force case variants.
    REQUIRE(runtime.process(make_token("ADD_A")).empty());
    REQUIRE(runtime.process(make_token("ADD_B")).empty());
    REQUIRE(runtime.objectives().size() == 2);
    REQUIRE(runtime.current_objective() == 1);
    REQUIRE(runtime.process(make_token("NEXT_B")).empty());
    REQUIRE_FALSE(runtime.current_objective().has_value());
    REQUIRE(runtime.process(make_token("DONE_A")).empty());
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.process(make_token("FORCE_B")).empty());
    REQUIRE(runtime.objectives()[1].status == MissionObjectiveStatus::force_completed);

    // Trigger enable list variant, then the variant action token reaches the
    // dialog list; the event list variant disables the trigger.
    REQUIRE(runtime.process(make_token("EN_TRIG")).empty());
    REQUIRE(runtime.triggers()[0].enabled);
    const std::vector<WorldCommand> fired = runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE(fired.size() == 1);
    REQUIRE(fired[0].kind == WorldCommandKind::play_audio);
    REQUIRE(fired[0].subject == "sob_trig");
    REQUIRE(runtime.dialogs()[0].status == MissionDialogStatus::active);
    REQUIRE(runtime.process(make_token("EVT_TRIG")).empty());
    REQUIRE_FALSE(runtime.triggers()[0].enabled);

    // Relay in variant; variant out token completes the objective; extra
    // enable/disable list variants are handled inputs.
    REQUIRE(runtime.process(make_token("OBJ_ADD")).empty());
    REQUIRE(runtime.process(make_token("RELAY_IN")).empty());
    REQUIRE(runtime.relays()[0].out_fired);
    REQUIRE(runtime.objectives()[2].status == MissionObjectiveStatus::completed);
    REQUIRE(runtime.process(make_token("EXTRA_EN")).empty());
    REQUIRE(runtime.process(make_token("EXTRA_DIS")).empty());

    // Timer listen and start-by-name variants; the uppercase fire token fires
    // into the lowercase dialog list.
    REQUIRE(runtime.process(make_token("TIMER_LISTEN")).empty());
    REQUIRE(runtime.timers()[0].started);
    REQUIRE(runtime.timers()[0].deadline_tick == 60);
    REQUIRE(runtime.process(make_token("TIMER_START_NAME")).empty());
    REQUIRE(runtime.timers()[1].started);
    const std::vector<WorldCommand> timed = runtime.advance(60);
    REQUIRE(timed.size() == 1);
    REQUIRE(timed[0].kind == WorldCommandKind::play_audio);
    REQUIRE(timed[0].subject == "sob_timer");
    REQUIRE(runtime.dialogs()[1].status == MissionDialogStatus::active);

    // Dialog start / finish / stop / abort / action variants.
    REQUIRE(runtime.process(make_token("D_START")).size() == 1);
    REQUIRE(runtime.dialogs()[2].status == MissionDialogStatus::active);
    REQUIRE(runtime.process(make_token("D_ACTION")).empty());
    REQUIRE(runtime.dialogs()[2].status == MissionDialogStatus::active);
    REQUIRE(runtime.process(make_token("D_FINISH")).empty());
    REQUIRE(runtime.dialogs()[2].status == MissionDialogStatus::finished);
    REQUIRE(runtime.process(make_token("D2_START")).size() == 1);
    REQUIRE(runtime.process(make_token("D2_STOP")).empty());
    REQUIRE(runtime.dialogs()[3].status == MissionDialogStatus::finished);
    REQUIRE(runtime.process(make_token("D3_START")).size() == 1);
    REQUIRE(runtime.process(make_token("D3_ABORT")).empty());
    REQUIRE(runtime.dialogs()[4].status == MissionDialogStatus::finished);

    // Music start list variant, then a stop variant naming the active asset.
    const std::vector<WorldCommand> music_on = runtime.process(make_token("M_START"));
    REQUIRE(music_on.size() == 1);
    REQUIRE(music_on[0].kind == WorldCommandKind::start_music);
    REQUIRE(music_on[0].subject == "MUSIC_CI");
    REQUIRE(runtime.current_music().has_value());
    const std::vector<WorldCommand> music_off = runtime.process(make_token("music_ci"));
    REQUIRE(music_off.size() == 1);
    REQUIRE(music_off[0].kind == WorldCommandKind::stop_music);
    REQUIRE(music_off[0].subject == "MUSIC_CI");
    REQUIRE_FALSE(runtime.current_music().has_value());

    // Global engine-event rows and the object-scoped {GUID}::event form.
    REQUIRE(jc_global_mission_event_system("Activate_Wanted") == "wanted");
    REQUIRE(jc_global_mission_event_system("{12345678-9ABC-DEF0-1234-56789ABCDEF0}::Off") ==
            "object_event");
    REQUIRE(runtime.process(make_token("ACTIVATE_WANTED")).empty());
    REQUIRE(runtime.process(make_token("activate_wanted")).empty());
    REQUIRE(runtime.process(make_token("{12345678-9ABC-DEF0-1234-56789ABCDEF0}::Off")).empty());
    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("W14.B1 native global state rows keep exact spelling", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({});
    MissionRuntime runtime(definition);

    // The three documented checkpoint request spellings are distinct rows.
    const std::vector<WorldCommand> lower = runtime.process(make_token("memorysave"));
    REQUIRE(lower.size() == 1);
    REQUIRE(lower[0].kind == WorldCommandKind::capture_checkpoint);
    REQUIRE(lower[0].subject == "memorysave");
    const std::vector<WorldCommand> corpus = runtime.process(make_token("MemorySave"));
    REQUIRE(corpus.size() == 1);
    REQUIRE(corpus[0].kind == WorldCommandKind::capture_checkpoint);
    REQUIRE(corpus[0].subject == "MemorySave");
    const std::vector<WorldCommand> delayed = runtime.process(make_token("delayedmemorysave"));
    REQUIRE(delayed.size() == 1);
    REQUIRE(delayed[0].kind == WorldCommandKind::capture_checkpoint);
    REQUIRE(delayed[0].subject == "delayedmemorysave");
    REQUIRE(runtime.unhandled_report().tokens.empty());

    // Variants of the exception row and of every native global row stay
    // unhandled; they never alias a different documented spelling.
    REQUIRE(runtime.process(make_token("MEMORYSAVE")).empty());
    REQUIRE(runtime.process(make_token("Memorysave")).empty());
    REQUIRE(runtime.process(make_token("SHOW_HUD")).empty());
    REQUIRE(runtime.unhandled_report().tokens.size() == 3);
    REQUIRE(runtime.unhandled_report().tokens[0].token.text == "MEMORYSAVE");
    REQUIRE(runtime.unhandled_report().tokens[1].token.text == "Memorysave");
    REQUIRE(runtime.unhandled_report().tokens[2].token.text == "SHOW_HUD");

    // Exact global state tokens still work.
    REQUIRE(runtime.process(make_token("hide_hud")).size() == 1);
    REQUIRE_FALSE(runtime.globals().hud_visible);
}

TEST_CASE("W14.B1 case-variant token matching is deterministic across runs", "[mission][runtime]") {
    auto build = [] {
        return make_definition({
            make_objective(0, "OBJ_CASE_D", {"add_d"}, {"done_d"}),
            make_trigger(1, {"en_d"}, false, {"act_d"}, {"evt_d"},
                         make_box_volume({0.0f, 0.0f, 0.0f})),
            make_dialog(2, "sob_d", {"act_d"}),
            make_timer(3, {"listen_d"}, {"DONE_D"}, 0.5f, std::nullopt),
            make_relay(4, {"relay_d"}, {"DONE_D"}),
            make_music(5, "MUSIC_D", {"music_d"}, {"MUSIC_D"}),
        });
    };
    auto run = [](const MissionDefinition &definition) {
        MissionRuntime runtime(definition);
        std::vector<std::vector<WorldCommand>> all_commands;
        std::vector<std::uint64_t> hashes;
        auto record = [&](std::vector<WorldCommand> commands) {
            all_commands.push_back(std::move(commands));
            hashes.push_back(runtime.state_hash());
        };
        record(runtime.process(make_token("ADD_D")));
        record(runtime.process(make_token("EN_D")));
        record(runtime.sample_triggers({0.0f, 0.0f, 0.0f}));
        record(runtime.process(make_token("EVT_D")));
        record(runtime.process(make_token("LISTEN_D")));
        record(runtime.advance(60));
        record(runtime.process(make_token("RELAY_D")));
        record(runtime.process(make_token("MUSIC_D")));
        record(runtime.process(make_token("music_d")));
        record(runtime.process(make_token("DONE_D")));
        record(runtime.process(make_token("MEMORYSAVE"))); // exact-row variant: unhandled
        record(runtime.process(make_token("{12345678-9ABC-DEF0-1234-56789ABCDEF0}::off")));
        return std::pair<std::vector<std::vector<WorldCommand>>, std::vector<std::uint64_t>>{
            std::move(all_commands), std::move(hashes)};
    };

    const auto first = run(build());
    const auto second = run(build());
    REQUIRE(first.second == second.second);
    REQUIRE(first.first == second.first);
    REQUIRE_FALSE(first.first.empty());
}

TEST_CASE("VM runs on a definition parsed from Raw Property bytes", "[mission][runtime]") {
    Bytes bytes;
    append_root(bytes,
                mission_root({
                    HashedField{mission_property::kClassId, var_string("CObjective")},
                    HashedField{mission_property::kObjectiveKeyId, var_string("OBJ_P")},
                    HashedField{mission_property::kObjectiveAddId, var_string("p_add")},
                    HashedField{mission_property::kObjectiveCompleteId, var_string("p_done")},
                }));
    append_root(bytes, mission_root({
                           HashedField{mission_property::kClassId, var_string("CRelay")},
                           HashedField{mission_property::kDisplayId, var_string("PRelay")},
                           HashedField{mission_property::kRelayInId, var_string("p_relay_in")},
                           HashedField{mission_property::kRelayOutId, var_string("p_done")},
                       }));
    append_root(bytes, mission_root({
                           HashedField{mission_property::kClassId, var_string("CDialog")},
                           HashedField{mission_property::kDialogSoundId, var_string("sob_p")},
                           HashedField{mission_property::kDialogStartId, var_string("p_start")},
                       }));

    auto parsed = jc_parse_mission(span_of(bytes), "runtime_integration.bl");
    REQUIRE(parsed);
    MissionRuntime runtime(parsed.value());

    runtime.process(make_token("p_add"));
    REQUIRE(runtime.objectives().size() == 1);
    REQUIRE(runtime.objectives()[0].key == "OBJ_P");

    // Relay in -> out chains the completion through the decoded token lists.
    REQUIRE(runtime.process(make_token("p_relay_in")).empty());
    REQUIRE(runtime.objectives()[0].status == MissionObjectiveStatus::completed);

    const std::vector<WorldCommand> dialog_commands = runtime.process(make_token("p_start"));
    REQUIRE(dialog_commands.size() == 1);
    REQUIRE(dialog_commands[0].kind == WorldCommandKind::play_audio);
    REQUIRE(dialog_commands[0].subject == "sob_p");

    REQUIRE(runtime.unhandled_report().tokens.empty());
}

TEST_CASE("state_hash is stable and diagnosable per subsystem", "[mission][runtime]") {
    const MissionDefinition definition = make_definition({
        make_objective(0, "OBJ_H", {"h_add"}),
        make_music(1, "MUSIC_H", {"h_music"}),
        make_dialog(2, "sob_h", {"h_dialog"}),
    });
    const MissionRuntime fresh(definition);

    // Queries do not mutate: the hash is stable across calls.
    const std::uint64_t hash_again = fresh.state_hash();
    REQUIRE(fresh.state_hash() == hash_again);

    // Two runtimes over equal definitions start with equal hashes.
    const MissionRuntime other(definition);
    REQUIRE(fresh.state_hash() == other.state_hash());
    REQUIRE(fresh.subsystem_hashes() == other.subsystem_hashes());

    // Section names are stable and ordered (W5.3 sections appended at the
    // tail: teleports, movies, sequencers, cyclicals, class_tokens, globals;
    // W5.5 appends sequencer_end and W5.2 appends distance_triggers last).
    const auto sections = fresh.subsystem_hashes();
    static constexpr const char *kExpected[] = {
        "clock",     "objectives",   "triggers",  "timers",        "relays",
        "counters",  "dialogs",      "music",     "spawns",        "spawned",
        "pending",   "unhandled",    "teleports", "movies",        "sequencers",
        "cyclicals", "class_tokens", "globals",   "sequencer_end", "distance_triggers"};
    REQUIRE(sections.size() == 20);
    for (std::size_t index = 0; index < sections.size(); ++index) {
        REQUIRE(sections[index].first == kExpected[index]);
    }

    // A music-only change moves exactly the music section (plus the clock,
    // which carries the emission counters) — the first divergent subsystem
    // is diagnosable (plan 9.3).
    MissionRuntime runtime(definition);
    const auto before = runtime.subsystem_hashes();
    runtime.process(make_token("h_music"));
    const auto after = runtime.subsystem_hashes();
    std::size_t differing = 0;
    for (std::size_t index = 0; index < before.size(); ++index) {
        REQUIRE(before[index].first == after[index].first);
        if (before[index].second != after[index].second) {
            ++differing;
            REQUIRE((after[index].first == "music" || after[index].first == "clock"));
        }
    }
    REQUIRE(differing == 2);
    REQUIRE(runtime.state_hash() != fresh.state_hash());
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------
//
// W5.3: drives the real A1M1 mission through start_level + a deterministic
// authored-token-surface walk (every token list the mission reader exposes, in
// root order and fixed field order) + 600 fixed ticks. This is a VM surface
// measurement, not a played route: the M0 route figure (45) came from a
// different scripted playthrough. The gate is the ceiling below plus full
// determinism across two identical runs.

TEST_CASE("corpus: A1M1 VM token surface when JC_GAME_ROOT is set", "[mission][runtime][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);
    auto parsed = jc_parse_mission(payload.value(), matches.front().name);
    REQUIRE(parsed.has_value());
    const MissionDefinition &definition = parsed.value();

    struct SurfaceRun {
        std::vector<WorldCommand> log;
        std::uint64_t state_hash = 0;
        std::size_t unhandled = 0;
        std::map<std::string, std::size_t> unhandled_systems;
        bool operator==(const SurfaceRun &other) const {
            return log == other.log && state_hash == other.state_hash;
        }
    };

    auto run = [&definition]() {
        SurfaceRun result;
        MissionRuntime runtime(definition);
        std::uint64_t sequence = 0;
        auto append = [&result](const std::vector<WorldCommand> &commands) {
            result.log.insert(result.log.end(), commands.begin(), commands.end());
        };
        auto feed = [&](const std::string &text) {
            MissionToken token;
            token.text = text;
            token.origin = "corpus";
            token.sequence = sequence++;
            token.tick = runtime.tick();
            append(runtime.process(token));
        };
        auto feed_list = [&](const std::vector<std::string> &list) {
            for (const std::string &text : list) {
                feed(text);
            }
        };

        append(runtime.start_level());
        for (const MissionObject &object : definition.objects) {
            if (object.objective.has_value()) {
                feed_list(object.objective->add_tokens);
                feed_list(object.objective->complete_tokens);
                feed_list(object.objective->force_tokens);
                feed_list(object.objective->next_tokens);
            }
            if (object.trigger.has_value()) {
                feed_list(object.trigger->enable_tokens);
                feed_list(object.trigger->action_tokens);
                feed_list(object.trigger->event_tokens);
            }
            if (object.spawn.has_value()) {
                feed_list(object.spawn->spawn_trigger_tokens);
                feed_list(object.spawn->spawned_tokens);
                feed_list(object.spawn->destroy_tokens);
                feed_list(object.spawn->killed_tokens);
            }
            if (object.dialog.has_value()) {
                feed_list(object.dialog->start_tokens);
                feed_list(object.dialog->finish_tokens);
                feed_list(object.dialog->stop_tokens);
                feed_list(object.dialog->abort_tokens);
                feed_list(object.dialog->action_tokens);
            }
            if (object.timer.has_value()) {
                feed_list(object.timer->listen_tokens);
                feed_list(object.timer->fire_tokens);
                feed_list(object.timer->start_by_name_tokens);
                feed_list(object.timer->stop_tokens);
            }
            if (object.music.has_value()) {
                feed_list(object.music->start_tokens);
                feed_list(object.music->stop_switch_tokens);
            }
            if (object.relay.has_value()) {
                feed_list(object.relay->in_tokens);
                feed_list(object.relay->out_tokens);
                feed_list(object.relay->extra_enable_tokens);
                feed_list(object.relay->extra_disable_tokens);
            }
            if (object.counter.has_value()) {
                feed_list(object.counter->enable_events);
                feed_list(object.counter->add_events);
                feed_list(object.counter->remove_events);
                feed_list(object.counter->complete_events);
                feed_list(object.counter->reset_events);
            }
            if (object.teleport.has_value()) {
                feed_list(object.teleport->event_tokens);
            }
            if (object.movie.has_value()) {
                feed_list(object.movie->play_tokens);
                feed_list(object.movie->stop_tokens);
                feed_list(object.movie->skip_event_tokens);
            }
            if (object.sequencer.has_value()) {
                feed_list(object.sequencer->start_tokens);
            }
            if (object.cyclical.has_value()) {
                feed_list(object.cyclical->next_tokens);
                feed_list(object.cyclical->stop_tokens);
            }
            if (object.action_icon.has_value()) {
                feed_list(object.action_icon->show_tokens);
                feed_list(object.action_icon->hide_tokens);
                feed_list(object.action_icon->action_tokens);
            }
            if (object.distance_trigger.has_value()) {
                feed_list(object.distance_trigger->enable_tokens);
                feed_list(object.distance_trigger->disable_tokens);
                feed_list(object.distance_trigger->action_tokens);
            }
            if (object.actor_visibility.has_value()) {
                feed_list(object.actor_visibility->hide_tokens);
                feed_list(object.actor_visibility->visibility_tokens);
                feed_list(object.actor_visibility->show_tokens);
            }
            auto feed_events = [&feed_list](const std::optional<MissionEventListFields> &fields) {
                if (fields.has_value()) {
                    feed_list(fields->tokens);
                }
            };
            feed_events(object.day_cycle);
            feed_events(object.force_pulse);
            feed_events(object.group_spawner);
            feed_events(object.grenade_manager);
            feed_events(object.creation_msg);
            feed_events(object.map_icon);
            feed_events(object.item_drop);
            feed_events(object.particle);
            auto feed_relation = [&feed_list](const std::optional<MissionRelationFields> &fields) {
                if (fields.has_value()) {
                    feed_list(fields->start_tokens);
                    feed_list(fields->assure_tokens);
                }
            };
            feed_relation(object.relation_control);
            feed_relation(object.faction_relation_setter);
            if (object.item_pickup.has_value()) {
                feed_list(object.item_pickup->send_on_pickup);
            }
            if (object.train.has_value()) {
                feed_list(object.train->speed0_tokens);
                feed_list(object.train->speed1_tokens);
                feed_list(object.train->speed2_tokens);
                feed_list(object.train->forward_tokens);
                feed_list(object.train->backward_tokens);
                feed_list(object.train->stop_tokens);
                feed_list(object.train->reset_tokens);
            }
            if (object.spline_animation.has_value()) {
                if (object.spline_animation->start_token.has_value()) {
                    feed(*object.spline_animation->start_token);
                }
                feed_list(object.spline_animation->speed0_tokens);
                if (object.spline_animation->speed1_token.has_value()) {
                    feed(*object.spline_animation->speed1_token);
                }
                feed_list(object.spline_animation->speed2_tokens);
                feed_list(object.spline_animation->abort_tokens);
            }
        }
        for (int tick = 0; tick < 600; ++tick) {
            append(runtime.advance(1));
        }
        result.state_hash = runtime.state_hash();
        result.unhandled = runtime.unhandled_report().tokens.size();
        result.unhandled_systems = runtime.unhandled_report().counts_by_system;
        return result;
    };

    const SurfaceRun first = run();
    const SurfaceRun second = run();
    // Determinism: identical authored surface -> identical command stream and
    // identical canonical VM hash.
    REQUIRE(first == second);

    // The A1M1 ceiling after W14.19: only the unknown retention path remains
    // (44 for this authored-surface walk; 49 after W12.3, 77 after W12.2, 154
    // after W5.3). W12.3 lowered the trigger disable list (0xcd4ec2fa) and the
    // relay extra lists to consumed inputs. W14.B1 (ASCII case-insensitive
    // matching) left this A1M1 surface unchanged: it carries no case-variant
    // token. W14.19 split the CActionIcon action command into tokens and typed
    // CGuiTimerWindow/CCounter/CTrain/CSplineAnimation/CItemPickup; A1M1's
    // remaining 44 are producer-only events with no decoded consumer.
    // Monotone: never raise.
    constexpr std::size_t kA1M1UnhandledCeiling = 44;
    INFO("A1M1 unhandled: " << first.unhandled);
    REQUIRE(first.unhandled <= kA1M1UnhandledCeiling);
    REQUIRE(first.unhandled_systems.size() == 1);
    REQUIRE(first.unhandled_systems.at("unknown") == first.unhandled);

    // Spawn kinds: the object spawn point is a first-class VM spawn.
    bool saw_agent = false;
    bool saw_vehicle = false;
    bool saw_object = false;
    bool saw_start_teleport = false;
    for (const WorldCommand &command : first.log) {
        if (command.kind == WorldCommandKind::spawn_agent) {
            saw_agent = true;
        } else if (command.kind == WorldCommandKind::spawn_vehicle) {
            saw_vehicle = true;
        } else if (command.kind == WorldCommandKind::spawn_object) {
            saw_object = true;
        } else if (command.kind == WorldCommandKind::teleport &&
                   command.subject == "a1m1_start_teleport") {
            saw_start_teleport = true;
            // N10.5 decoded start teleport position.
            REQUIRE(command.has_position);
            REQUIRE(command.position_x == Catch::Approx(15920.541f).epsilon(1e-4));
            REQUIRE(command.position_y == Catch::Approx(929.603f).epsilon(1e-4));
            REQUIRE(command.position_z == Catch::Approx(-13804.529f).epsilon(1e-4));
        }
    }
    REQUIRE(saw_agent);
    REQUIRE(saw_vehicle);
    REQUIRE(saw_object);
    REQUIRE(saw_start_teleport);
}

// W5.2 acceptance: real A1M1 geometry and the trigger-1 entry edge. Trigger 1
// is the second CTrigger in root order (`mission_complete (Trigger)`).
TEST_CASE("corpus: A1M1 trigger 1 fires when the player enters its volume",
          "[mission][runtime][corpus]") {
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run this test");
        return;
    }
    std::filesystem::path dir(root);
    if (std::filesystem::exists(dir / "Archives" / "pc.tab")) {
        dir /= "Archives";
    }
    auto reader = ArchiveReader::open_directory(dir);
    REQUIRE(reader);
    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);
    auto parsed = jc_parse_mission(payload.value(), matches.front().name);
    REQUIRE(parsed.has_value());
    const MissionDefinition &definition = parsed.value();

    MissionRuntime runtime(definition);
    REQUIRE(runtime.triggers().size() == definition.objects_of_class("CTrigger").size());
    REQUIRE(runtime.triggers().size() == 117);
    REQUIRE(runtime.distance_triggers().size() == 1);

    // Trigger 1 = `mission_complete (Trigger)`: 300/50/300 rows are diameters,
    // so the decoded half extents are 150/25/150 (jcause N2.4 evidence).
    const MissionObject &trigger1 = definition.objects[runtime.triggers()[1].object_index];
    REQUIRE(trigger1.display == "mission_complete (Trigger)");
    REQUIRE(trigger1.trigger->volume.has_value());
    const MissionTriggerVolume &volume = *trigger1.trigger->volume;
    REQUIRE(volume.half_extents.x == Catch::Approx(150.0f));
    REQUIRE(volume.half_extents.y == Catch::Approx(25.0f));
    REQUIRE(volume.half_extents.z == Catch::Approx(150.0f));

    // Far away: no entry, no fire.
    REQUIRE(runtime.sample_triggers({0.0f, 0.0f, 0.0f}).empty());
    REQUIRE_FALSE(runtime.triggers()[1].inside);

    // An interior point offset along the decoded X axis fires the authored
    // action list (exact-boundary containment is pinned by the synthetic OBB
    // test, where the axes are exact).
    const float offset = volume.half_extents.x * 0.5f;
    const MissionVec3 interior{volume.centre.x + volume.axis_x.x * offset,
                               volume.centre.y + volume.axis_x.y * offset,
                               volume.centre.z + volume.axis_x.z * offset};
    const std::vector<WorldCommand> fired = runtime.sample_triggers(interior);
    REQUIRE(runtime.triggers()[1].inside);
    REQUIRE_FALSE(fired.empty());
    bool saw_outro_movie = false;
    for (const WorldCommand &command : fired) {
        if (command.kind == WorldCommandKind::queue_movie &&
            command.subject == "A1M1_fmvoutro_relayed_play") {
            saw_outro_movie = true;
            REQUIRE(command.enabled == true);
        }
    }
    REQUIRE(saw_outro_movie);

    // Re-sampling inside is not a new entry edge.
    REQUIRE(runtime.sample_triggers(volume.centre).empty());

    // Leaving clears inside; re-entering fires again (entry edges).
    runtime.sample_triggers({0.0f, 0.0f, 0.0f});
    REQUIRE_FALSE(runtime.triggers()[1].inside);
    runtime.sample_triggers(volume.centre);
    REQUIRE(runtime.triggers()[1].inside);

    // Diameter evidence on the named 50/200/1000 m triggers: X/Z row length is
    // the diameter, so the decoded half extent is 50/200/1000.
    struct NamedExtent {
        const char *display;
        float half_extent;
    };
    const NamedExtent named[] = {
        {"50m (Trigger)", 50.0f}, {"200m_(Trigger)", 200.0f}, {"1000m_(Trigger)", 1000.0f}};
    for (const NamedExtent &entry : named) {
        INFO("trigger: " << entry.display);
        const MissionObject *found = nullptr;
        for (const MissionObject &object : definition.objects) {
            if (object.trigger.has_value() && object.display == entry.display &&
                object.trigger->volume.has_value()) {
                found = &object;
                break;
            }
        }
        REQUIRE(found != nullptr);
        REQUIRE(found->trigger->volume->half_extents.x == Catch::Approx(entry.half_extent));
        REQUIRE(found->trigger->volume->half_extents.z == Catch::Approx(entry.half_extent));
    }

    // The single A1M1 CDistanceTrigger decodes its authored 75 m range.
    const MissionObject &distance = definition.objects[runtime.distance_triggers()[0].object_index];
    REQUIRE(distance.display == "DTrigger_Sheldon");
    REQUIRE(distance.distance_trigger->range.has_value());
    REQUIRE(*distance.distance_trigger->range == 75.0f);
    REQUIRE(distance.distance_trigger->watched == "rico_position");
    REQUIRE(distance.distance_trigger->linked_object == "a1m1_sheldon");
    REQUIRE(runtime.distance_triggers()[0].enabled == false); // starts-enabled 0
}
