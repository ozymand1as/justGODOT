#include "archive/archive_reader.hpp"
#include "mission/mission_reader.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace just_godot;

namespace {

using Bytes = std::vector<std::uint8_t>;

// --- Synthetic Raw Property builders (same idiom as the archive tests) ------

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

void push_f32(Bytes &bytes, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    push_u32(bytes, bits);
}

void push_ascii(Bytes &bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::uint8_t>(character));
    }
}

void append(Bytes &bytes, std::span<const std::uint8_t> other) {
    bytes.insert(bytes.end(), other.begin(), other.end());
}

// Variant payloads: string (type 3), i32 (type 1), Vector3 (type 5) and
// Matrix4x3 (type 8).
Bytes var_string(std::string_view text) {
    Bytes bytes;
    push_u8(bytes, 3);
    push_u16(bytes, text.size());
    push_ascii(bytes, text);
    return bytes;
}

Bytes var_i32(std::int32_t value) {
    Bytes bytes;
    push_u8(bytes, 1);
    push_u32(bytes, static_cast<std::uint32_t>(value));
    return bytes;
}

Bytes var_vector3(std::array<float, 3> values) {
    Bytes bytes;
    push_u8(bytes, 5);
    for (const float value : values) {
        push_f32(bytes, value);
    }
    return bytes;
}

Bytes var_matrix4x3(std::array<float, 12> values) {
    Bytes bytes;
    push_u8(bytes, 8);
    for (const float value : values) {
        push_f32(bytes, value);
    }
    return bytes;
}

// One hashed variant entry: numeric id plus encoded variant.
struct HashedField {
    std::uint32_t id = 0;
    Bytes variant;
};

// Builds a root node whose fields live in one hashed child node, mirroring
// the shipped mission layout (fields are nested one level below the root, so
// only recursive lookups find them). `nest == false` puts the fields directly
// on the root.
Bytes mission_root(const std::vector<HashedField> &fields, bool nest = true) {
    Bytes inner;
    push_u8(inner, 1);  // section_count
    push_u16(inner, 5); // type 5: hashed variants
    push_u16(inner, static_cast<std::uint32_t>(fields.size()));
    for (const HashedField &field : fields) {
        push_u32(inner, field.id);
        append(inner, field.variant);
    }
    if (!nest) {
        return inner;
    }
    Bytes outer;
    push_u8(outer, 1);  // section_count
    push_u16(outer, 4); // type 4: hashed children
    push_u16(outer, 1);
    push_u32(outer, 0x1FF2AF9AU); // arbitrary hashed child id
    append(outer, inner);
    return outer;
}

// A tag-only root like the shipped `inst` stub roots.
Bytes tag_only_root(std::string_view tag) {
    Bytes bytes;
    push_u8(bytes, 1);  // section_count
    push_u16(bytes, 3); // type 3: ASCII tag
    push_u16(bytes, static_cast<std::uint32_t>(tag.size()));
    push_ascii(bytes, tag);
    return bytes;
}

std::span<const std::uint8_t> span_of(const Bytes &bytes) {
    return std::span<const std::uint8_t>(bytes.data(), bytes.size());
}

// pi/2 as a float; yaw of forward (1, 0, 0) is atan2(1, 0).
constexpr float kHalfPi = 1.5707964f;

// --- Mission field helpers ---------------------------------------------------

HashedField class_field(std::string_view class_name) {
    return HashedField{mission_property::kClassId, var_string(class_name)};
}

// A spawn transform with a chosen forward row and position; the remaining
// floats carry distinguishable values so retention can be asserted.
std::array<float, 12> spawn_matrix(std::array<float, 3> forward, std::array<float, 3> position) {
    std::array<float, 12> values{};
    values[0] = forward[0];
    values[1] = forward[1];
    values[2] = forward[2];
    values[3] = 0.0f;
    values[4] = 1.0f;
    values[5] = 0.0f;
    values[6] = -forward[2];
    values[7] = 0.0f;
    values[8] = forward[0];
    values[9] = position[0];
    values[10] = position[1];
    values[11] = position[2];
    return values;
}

} // namespace

TEST_CASE("mission reader types every root by the class field", "[mission]") {
    Bytes bytes;
    append(bytes, mission_root({class_field("CTrigger")}));
    append(bytes, mission_root({class_field("CObjective")}));
    append(bytes, mission_root({class_field("CFooBar")}));
    append(bytes, tag_only_root("inst"));

    auto parsed = jc_parse_mission(span_of(bytes), "typing.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    REQUIRE(mission.roots.size() == 4);
    REQUIRE(mission.objects.size() == 4);
    REQUIRE(mission.source == "typing.bl");

    REQUIRE(mission.objects[0].class_name == "CTrigger");
    REQUIRE(mission.objects[1].class_name == "CObjective");
    REQUIRE(mission.objects[2].class_name == "CFooBar");
    REQUIRE_FALSE(mission.objects[3].class_name.has_value());

    // Census counts typed roots in first-seen order; untyped roots are not
    // counted.
    REQUIRE(mission.class_census.size() == 3);
    REQUIRE(mission.class_census[0].class_name == "CTrigger");
    REQUIRE(mission.class_census[0].count == 1);
    REQUIRE(mission.class_census[1].class_name == "CObjective");
    REQUIRE(mission.class_census[2].class_name == "CFooBar");

    // Only core classes receive typed structs: CTrigger and CObjective do,
    // the unknown CFooBar does not.
    REQUIRE(mission.objects[0].trigger.has_value());
    REQUIRE_FALSE(mission.objects[0].objective.has_value());
    REQUIRE(mission.objects[1].objective.has_value());
    REQUIRE_FALSE(mission.objects[1].trigger.has_value());
    REQUIRE_FALSE(mission.objects[2].objective.has_value());
    REQUIRE_FALSE(mission.objects[2].trigger.has_value());
    REQUIRE_FALSE(mission.objects[2].spawn.has_value());

    // Lookup helpers filter by class in root order.
    REQUIRE(mission.objects_of_class("CTrigger") == std::vector<std::size_t>{0});
    REQUIRE(mission.objects_of_class("CNope").empty());
    REQUIRE(mission.find_objective("anything") == nullptr);
}

TEST_CASE("mission reader decodes common core fields", "[mission]") {
    std::array<float, 12> matrix = spawn_matrix({0.0f, 0.0f, 1.0f}, {10.0f, 20.0f, 30.0f});
    const Bytes fields = mission_root({
        class_field("CTrigger"),
        HashedField{mission_property::kLevelId, var_string("InGame1-Roadblock_01")},
        HashedField{mission_property::kDisplayId, var_string("SheldonsCarTrigger (Trigger)")},
        HashedField{mission_property::kActionId, var_string("a1m1_close_to_sheldon")},
        HashedField{mission_property::kEventId, var_string("evt_a evt_b")},
        HashedField{mission_property::kTransformId, var_matrix4x3(matrix)},
        HashedField{mission_property::kMarkerId, var_vector3({1.5f, 2.5f, 3.5f})},
        HashedField{mission_property::kIconId, var_string("icon_objective")},
        HashedField{mission_property::kLinkId, var_string("SheldonsCarTrigger")},
    });
    Bytes bytes;
    append(bytes, fields);

    auto parsed = jc_parse_mission(span_of(bytes), "common.bl");
    REQUIRE(parsed);
    const MissionObject &object = parsed.value().objects[0];

    REQUIRE(object.level == "InGame1-Roadblock_01");
    REQUIRE(object.display == "SheldonsCarTrigger (Trigger)");
    REQUIRE(object.action_text == "a1m1_close_to_sheldon");
    REQUIRE(object.event_text == "evt_a evt_b");
    REQUIRE(object.icon == "icon_objective");
    REQUIRE(object.link == "SheldonsCarTrigger");

    REQUIRE(object.marker.has_value());
    REQUIRE(object.marker->x == 1.5f);
    REQUIRE(object.marker->y == 2.5f);
    REQUIRE(object.marker->z == 3.5f);

    REQUIRE(object.transform.has_value());
    const MissionTransform &transform = *object.transform;
    for (std::size_t index = 0; index < 12; ++index) {
        REQUIRE(transform.values[index] == matrix[index]);
    }
    REQUIRE(transform.position.x == 10.0f);
    REQUIRE(transform.position.y == 20.0f);
    REQUIRE(transform.position.z == 30.0f);
    // forward = normalize(values 0..2) = (0, 0, 1); yaw = atan2(0, 1) = 0.
    REQUIRE(transform.forward.x == 0.0f);
    REQUIRE(transform.forward.y == 0.0f);
    REQUIRE(transform.forward.z == 1.0f);
    REQUIRE(transform.yaw == 0.0f);
}

TEST_CASE("mission reader decodes CObjective key and event lists", "[mission]") {
    const Bytes bytes = [] {
        Bytes bytes;
        append(bytes,
               mission_root({
                   class_field("CObjective"),
                   HashedField{mission_property::kObjectiveKeyId, var_string("OBJECTIVE_TEST_a")},
                   HashedField{mission_property::kObjectiveAddId,
                               var_string("evt_add_1  evt_add_2\tevt_add_3")},
                   HashedField{mission_property::kObjectiveCompleteId, var_string("evt_done")},
                   HashedField{mission_property::kObjectiveForceId,
                               var_string("evt_force_1 evt_force_2")},
                   HashedField{mission_property::kObjectiveNextId, var_string("evt_next")},
               }));
        // A second objective without force/next lists: absent lists stay empty.
        append(bytes,
               mission_root({
                   class_field("CObjective"),
                   HashedField{mission_property::kObjectiveKeyId, var_string("OBJECTIVE_TEST_b")},
               }));
        return bytes;
    }();

    auto parsed = jc_parse_mission(span_of(bytes), "objective.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();

    const MissionObject &first = mission.objects[0];
    REQUIRE(first.objective.has_value());
    REQUIRE(first.objective->objective_key == "OBJECTIVE_TEST_a");
    // Command strings split on space, tab, CR and LF; consecutive delimiters
    // produce no empty tokens.
    REQUIRE(first.objective->add_tokens ==
            std::vector<std::string>{"evt_add_1", "evt_add_2", "evt_add_3"});
    REQUIRE(first.objective->complete_tokens == std::vector<std::string>{"evt_done"});
    REQUIRE(first.objective->force_tokens ==
            std::vector<std::string>{"evt_force_1", "evt_force_2"});
    REQUIRE(first.objective->next_tokens == std::vector<std::string>{"evt_next"});

    const MissionObject &second = mission.objects[1];
    REQUIRE(second.objective.has_value());
    REQUIRE(second.objective->objective_key == "OBJECTIVE_TEST_b");
    REQUIRE(second.objective->add_tokens.empty());
    REQUIRE(second.objective->complete_tokens.empty());
    REQUIRE(second.objective->force_tokens.empty());
    REQUIRE(second.objective->next_tokens.empty());

    REQUIRE(mission.find_objective("OBJECTIVE_TEST_a") == &first);
    REQUIRE(mission.find_objective("OBJECTIVE_TEST_b") == &second);
    REQUIRE(mission.find_objective("OBJECTIVE_TEST_c") == nullptr);
    // Keys are exact and case-sensitive; no case folding is invented.
    REQUIRE(mission.find_objective("objective_test_a") == nullptr);

    REQUIRE(mission.objects_of_class("CObjective") == std::vector<std::size_t>{0, 1});
}

TEST_CASE("mission reader decodes CTrigger enable, start-enabled and action/events", "[mission]") {
    Bytes bytes;
    // Enabled-at-start trigger with full gating fields.
    append(bytes,
           mission_root({
               class_field("CTrigger"),
               HashedField{mission_property::kTriggerEnableId, var_string("evt_en_1 evt_en_2")},
               HashedField{mission_property::kTriggerStartEnabledId, var_i32(1)},
               HashedField{mission_property::kActionId, var_string("act_1 act_2")},
               HashedField{mission_property::kEventId, var_string("evt_done_1")},
           }));
    // Explicitly disabled at start.
    append(bytes, mission_root({
                      class_field("CTrigger"),
                      HashedField{mission_property::kTriggerStartEnabledId, var_i32(0)},
                  }));
    // No start-enabled field at all: the flag stays nullopt, never guessed.
    append(bytes, mission_root({class_field("CTrigger")}));

    auto parsed = jc_parse_mission(span_of(bytes), "trigger.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();

    const MissionObject &enabled = mission.objects[0];
    REQUIRE(enabled.trigger.has_value());
    REQUIRE(enabled.trigger->enable_tokens == std::vector<std::string>{"evt_en_1", "evt_en_2"});
    REQUIRE(enabled.trigger->starts_enabled == true);
    REQUIRE(enabled.trigger->action_tokens == std::vector<std::string>{"act_1", "act_2"});
    REQUIRE(enabled.trigger->event_tokens == std::vector<std::string>{"evt_done_1"});
    // The common raw strings stay available beside the token lists.
    REQUIRE(enabled.action_text == "act_1 act_2");
    REQUIRE(enabled.event_text == "evt_done_1");

    REQUIRE(mission.objects[1].trigger.has_value());
    REQUIRE(mission.objects[1].trigger->starts_enabled == false);
    REQUIRE(mission.objects[1].trigger->enable_tokens.empty());

    REQUIRE(mission.objects[2].trigger.has_value());
    REQUIRE_FALSE(mission.objects[2].trigger->starts_enabled.has_value());

    REQUIRE(mission.class_census.size() == 1);
    REQUIRE(mission.class_census[0].class_name == "CTrigger");
    REQUIRE(mission.class_census[0].count == 3);
}

TEST_CASE("mission reader decodes spawn point transforms, templates and spawn triggers",
          "[mission]") {
    Bytes bytes;
    // Agent spawn: forward row (0, 0, 1) -> yaw 0; no spawn trigger -> present
    // from level load.
    append(bytes,
           mission_root({
               class_field("CAgentSpawnPoint"),
               HashedField{mission_property::kTransformId,
                           var_matrix4x3(spawn_matrix({0.0f, 0.0f, 1.0f},
                                                      {14694.705f, 71.658f, -13808.998f}))},
               HashedField{mission_property::kLevelId, var_string("InGame1-Roadblock_01")},
               HashedField{mission_property::kDisplayId, var_string("Sheldon")},
               HashedField{mission_property::kSpawnTemplateId,
                           var_string("Exported\\AgentTypes\\Key_Characters\\KEY_Sheldon.ee")},
               HashedField{mission_property::kSpawnRoadId,
                           var_string("sheldons_vehicle=sheldons_car")},
               HashedField{mission_property::kSpawnDestroyEventsId,
                           var_string("a1m1_die_sheldon_die exit_vehicle_enabled")},
               HashedField{mission_property::kSpawnKilledEventsId, var_string("sheldon_killed")},
           }));
    // Vehicle spawn: forward row (1, 0, 0) -> yaw pi/2; nonempty spawn
    // trigger -> deferred until those events.
    append(bytes,
           mission_root({
               class_field("CVehicleSpawnPoint"),
               HashedField{mission_property::kTransformId,
                           var_matrix4x3(spawn_matrix({1.0f, 0.0f, 0.0f},
                                                      {13164.793f, 71.743f, -14814.727f}))},
               HashedField{
                   mission_property::kSpawnTemplateId,
                   var_string("exported\\vehicletypes\\missions\\m1_lave_028_jeep3_and_driver.ee")},
               HashedField{mission_property::kSpawnTriggerId,
                           var_string("follow_sheldon_01 follow_sheldon_02")},
               HashedField{mission_property::kSpawnPatrolRoadId,
                           var_string("patrol_road=Jeep_Beach_stalker")},
               HashedField{mission_property::kSpawnSpawnedEventsId, var_string("a1m1_jeep_close")},
           }));
    // Degenerate forward row: never guessed; the shipped floats still survive.
    append(bytes,
           mission_root({
               class_field("CAgentSpawnPoint"),
               HashedField{mission_property::kTransformId,
                           var_matrix4x3(spawn_matrix({0.0f, 0.0f, 0.0f}, {1.0f, 2.0f, 3.0f}))},
           }));

    auto parsed = jc_parse_mission(span_of(bytes), "spawn.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();

    const MissionObject &agent = mission.objects[0];
    REQUIRE(agent.spawn.has_value());
    REQUIRE(agent.spawn->template_reference ==
            "Exported\\AgentTypes\\Key_Characters\\KEY_Sheldon.ee");
    REQUIRE(agent.spawn->road == "sheldons_vehicle=sheldons_car");
    REQUIRE_FALSE(agent.spawn->patrol_road.has_value());
    REQUIRE(agent.spawn->destroy_tokens ==
            std::vector<std::string>{"a1m1_die_sheldon_die", "exit_vehicle_enabled"});
    REQUIRE(agent.spawn->killed_tokens == std::vector<std::string>{"sheldon_killed"});
    REQUIRE(agent.spawn->spawn_trigger_tokens.empty());
    REQUIRE_FALSE(agent.spawn->deferred);

    REQUIRE(agent.transform.has_value());
    REQUIRE(agent.transform->position.x == 14694.705f);
    REQUIRE(agent.transform->position.y == 71.658f);
    REQUIRE(agent.transform->position.z == -13808.998f);
    REQUIRE(agent.transform->forward.x == 0.0f);
    REQUIRE(agent.transform->forward.y == 0.0f);
    REQUIRE(agent.transform->forward.z == 1.0f);
    REQUIRE(agent.transform->yaw == 0.0f);

    const MissionObject &vehicle = mission.objects[1];
    REQUIRE(vehicle.spawn.has_value());
    REQUIRE(vehicle.spawn->template_reference ==
            "exported\\vehicletypes\\missions\\m1_lave_028_jeep3_and_driver.ee");
    REQUIRE(vehicle.spawn->spawn_trigger_tokens ==
            std::vector<std::string>{"follow_sheldon_01", "follow_sheldon_02"});
    REQUIRE(vehicle.spawn->deferred);
    REQUIRE(vehicle.spawn->patrol_road == "patrol_road=Jeep_Beach_stalker");
    REQUIRE_FALSE(vehicle.spawn->road.has_value());
    REQUIRE(vehicle.spawn->spawned_tokens == std::vector<std::string>{"a1m1_jeep_close"});

    REQUIRE(vehicle.transform.has_value());
    REQUIRE(vehicle.transform->position.x == 13164.793f);
    REQUIRE(vehicle.transform->position.y == 71.743f);
    REQUIRE(vehicle.transform->position.z == -14814.727f);
    REQUIRE(vehicle.transform->forward.x == 1.0f);
    REQUIRE(vehicle.transform->forward.y == 0.0f);
    REQUIRE(vehicle.transform->forward.z == 0.0f);
    REQUIRE(vehicle.transform->yaw == Catch::Approx(kHalfPi).margin(1e-6f));

    const MissionObject &degenerate = mission.objects[2];
    REQUIRE(degenerate.spawn.has_value());
    REQUIRE(degenerate.transform.has_value());
    REQUIRE(degenerate.transform->forward.x == 0.0f);
    REQUIRE(degenerate.transform->forward.y == 0.0f);
    REQUIRE(degenerate.transform->forward.z == 0.0f);
    REQUIRE(degenerate.transform->yaw == 0.0f);
    REQUIRE(degenerate.transform->position.x == 1.0f);
    REQUIRE(degenerate.transform->position.z == 3.0f);

    // Common fields decode for spawn points too (level/display/class ids).
    REQUIRE(agent.level == "InGame1-Roadblock_01");
    REQUIRE(agent.display == "Sheldon");

    REQUIRE(mission.objects_of_class("CAgentSpawnPoint") == std::vector<std::size_t>{0, 2});
    REQUIRE(mission.objects_of_class("CVehicleSpawnPoint") == std::vector<std::size_t>{1});
}

TEST_CASE("mission reader preserves unknown classes and fields raw", "[mission]") {
    Bytes bytes;
    {
        // A non-core class with an unknown hashed id, a no-value section and a
        // tag section: nothing beyond the class name may be typed.
        Bytes root;
        push_u8(root, 2);  // section_count
        push_u16(root, 0); // type 0: no-value entries
        push_u16(root, 3);
        push_u16(root, 4); // type 4: hashed children
        push_u16(root, 1);
        push_u32(root, 0x11223344);
        Bytes inner;
        push_u8(inner, 2);  // section_count
        push_u16(inner, 3); // type 3: tag
        push_u16(inner, 6);
        push_ascii(inner, "Dialog");
        push_u16(inner, 5); // type 5: hashed variants
        push_u16(inner, 2);
        push_u32(inner, mission_property::kClassId);
        append(inner, var_string("CDialog"));
        push_u32(inner, 0xDEADBEEFU); // unknown id, never interpreted
        append(inner, var_i32(42));
        append(root, inner);
        append(bytes, root);
    }
    append(bytes, tag_only_root("inst"));

    auto parsed = jc_parse_mission(span_of(bytes), "raw.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    REQUIRE(mission.objects.size() == 2);

    const MissionObject &dialog = mission.objects[0];
    REQUIRE(dialog.class_name == "CDialog");
    REQUIRE_FALSE(dialog.objective.has_value());
    REQUIRE_FALSE(dialog.trigger.has_value());
    REQUIRE_FALSE(dialog.spawn.has_value());

    // The raw remainder keeps every authored element: the unknown hashed id,
    // the tag and the no-value section all survive in the retained tree.
    const RawPropertyNode &root = mission.roots[0];
    REQUIRE(root.find_hashed_child_recursive(0x11223344) != nullptr);
    const RawPropertyNode *inner = root.find_hashed_child_recursive(0x11223344);
    REQUIRE(inner != nullptr);
    REQUIRE(inner->find_hashed_variant_recursive(0xDEADBEEFU) != nullptr);
    const RawPropertyVariant *unknown = inner->find_hashed_variant_recursive(0xDEADBEEFU);
    REQUIRE(unknown != nullptr);
    REQUIRE(unknown->type == RawPropertyVariantType::Int32);
    REQUIRE(unknown->int32_value == 42);
    bool found_tag = false;
    for (const RawPropertySection &section : inner->sections) {
        if (section.type == RawPropertySectionType::Tag &&
            std::string(section.tag.begin(), section.tag.end()) == "Dialog") {
            found_tag = true;
        }
    }
    REQUIRE(found_tag);

    // The `inst` stub root stays untyped but retained.
    REQUIRE_FALSE(mission.objects[1].class_name.has_value());
    REQUIRE_FALSE(mission.roots[1].sections.empty());

    // Census counts CDialog once; untyped roots are not counted.
    REQUIRE(mission.class_census.size() == 1);
    REQUIRE(mission.class_census[0].class_name == "CDialog");
    REQUIRE(mission.class_census[0].count == 1);
}

TEST_CASE("mission reader does not guess a wrongly typed class field", "[mission]") {
    // The class id carries an integer instead of a string: no class is typed
    // and nothing is coerced; the variant stays raw in the tree.
    const Bytes bytes = mission_root({
        HashedField{mission_property::kClassId, var_i32(7)},
        HashedField{mission_property::kLevelId, var_string("Level_X")},
    });

    auto parsed = jc_parse_mission(span_of(bytes), "wrong_type.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    REQUIRE(mission.objects.size() == 1);
    REQUIRE_FALSE(mission.objects[0].class_name.has_value());
    REQUIRE(mission.class_census.empty());
    // The common level string still decodes; the bad class variant stays raw.
    REQUIRE(mission.objects[0].level == "Level_X");
    REQUIRE(mission.roots[0].find_hashed_child_recursive(0x1FF2AF9AU) != nullptr);
}

TEST_CASE("mission reader rejects truncated and malformed payloads", "[mission]") {
    Bytes bytes;
    append(bytes, mission_root({class_field("CTrigger")}));
    append(bytes,
           mission_root({class_field("CObjective"),
                         HashedField{mission_property::kObjectiveKeyId, var_string("KEY")}}));
    const std::size_t complete_size = bytes.size();
    REQUIRE(complete_size > 8);

    // Truncation inside the second root fails with a structured error that
    // keeps the source label and an offset inside the input.
    for (std::size_t cut : {std::size_t(1), std::size_t(5), complete_size - 3, complete_size - 1}) {
        CAPTURE(cut);
        Bytes truncated(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(cut));
        auto parsed = jc_parse_mission(span_of(truncated), "truncated.bl");
        REQUIRE_FALSE(parsed.has_value());
        REQUIRE(parsed.error().code == JCErrorCode::malformed);
        REQUIRE(parsed.error().source == "truncated.bl");
        // The latched offset is the failed read's start, at or before the cut.
        REQUIRE(parsed.error().offset <= cut);
        REQUIRE_FALSE(parsed.error().reason.empty());
    }

    // An unknown section type is rejected as unsupported, carrying the raw
    // value; nothing is guessed.
    {
        Bytes bad;
        push_u8(bad, 1);   // section_count
        push_u16(bad, 99); // unknown section type
        push_u16(bad, 0);
        auto parsed = jc_parse_mission(span_of(bad), "bad_section.bl");
        REQUIRE_FALSE(parsed.has_value());
        REQUIRE(parsed.error().code == JCErrorCode::unsupported);
        REQUIRE(parsed.error().source == "bad_section.bl");
    }

    // An unknown variant type is rejected the same way.
    {
        Bytes bad;
        push_u8(bad, 1);  // section_count
        push_u16(bad, 5); // type 5: hashed variants
        push_u16(bad, 1);
        push_u32(bad, mission_property::kClassId);
        push_u8(bad, 77); // unknown variant type
        auto parsed = jc_parse_mission(span_of(bad), "bad_variant.bl");
        REQUIRE_FALSE(parsed.has_value());
        REQUIRE(parsed.error().code == JCErrorCode::unsupported);
        REQUIRE(parsed.error().source == "bad_variant.bl");
    }

    // An empty input is a valid, empty mission.
    auto empty = jc_parse_mission({}, "empty.bl");
    REQUIRE(empty);
    REQUIRE(empty.value().roots.empty());
    REQUIRE(empty.value().objects.empty());
    REQUIRE(empty.value().class_census.empty());
}

// --- Optional corpus check (opt-in via JC_GAME_ROOT) --------------------------

TEST_CASE("corpus: a1m1_mission.bl census when JC_GAME_ROOT is set", "[mission][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is read-only throughout; nothing is written or committed.
    // Enabled only when JC_GAME_ROOT is set; it skips itself otherwise.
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
    INFO("game root: " << dir.string());

    // The A1M1 mission container is pc.tab record 998045223 (docs section
    // 8.1); the mission payload is its `.bl` entry, 191,940 bytes.
    const std::vector<SarcMatch> matches = reader.value().find_entries("a1m1_mission.bl");
    REQUIRE_FALSE(matches.empty());
    REQUIRE(matches.front().record.id == 998045223U);
    auto payload = reader.value().read_entry(matches.front().record, matches.front().name);
    REQUIRE(payload);
    REQUIRE(payload.value().size() == 191940U);

    auto parsed = jc_parse_mission(payload.value(), matches.front().name);
    if (!parsed.has_value()) {
        INFO(parsed.error().format());
    }
    REQUIRE(parsed.has_value());
    const MissionDefinition &mission = parsed.value();
    INFO("roots: " << mission.roots.size());
    REQUIRE(mission.roots.size() == 956U);

    // Recover the full class census (docs section 8.1) and report it.
    INFO("class census:");
    for (const MissionClassCount &row : mission.class_census) {
        INFO("  " << row.count << "  " << row.class_name);
    }
    auto census_count = [&](std::string_view class_name) {
        for (const MissionClassCount &row : mission.class_census) {
            if (row.class_name == class_name) {
                return row.count;
            }
        }
        return std::size_t{0};
    };
    REQUIRE(census_count("CObjective") == 5U);
    REQUIRE(census_count("CTrigger") == 117U);
    REQUIRE(census_count("CAgentSpawnPoint") == 31U);
    REQUIRE(census_count("CVehicleSpawnPoint") == 27U);

    // The first A1M1 objective (docs section 8.1): OBJECTIVE_M01_1_a =
    // "Meet with Sheldon in El Rosario" at marker (14694.705, 71.658,
    // -13808.998). The marker decodes from the mission `.bl` marker field.
    const MissionObject *objective = mission.find_objective("OBJECTIVE_M01_1_a");
    REQUIRE(objective != nullptr);
    REQUIRE(objective->objective.has_value());
    REQUIRE(objective->marker.has_value());
    REQUIRE(objective->marker->x == Catch::Approx(14694.705f).margin(0.02f));
    REQUIRE(objective->marker->y == Catch::Approx(71.658f).margin(0.02f));
    REQUIRE(objective->marker->z == Catch::Approx(-13808.998f).margin(0.02f));
    INFO("objective key: " << *objective->objective->objective_key);
    INFO("marker: (" << objective->marker->x << ", " << objective->marker->y << ", "
                     << objective->marker->z << ")");

    // The objective text lives in the mission CSV (`#D#key#D#,#D#English#D#`
    // rows), which this step does not decode as a typed asset; the test-local
    // scan below verifies the documented English text without inventing a
    // reader for it.
    const std::vector<SarcMatch> csv_matches = reader.value().find_entries("a1m1_mission.csv");
    REQUIRE_FALSE(csv_matches.empty());
    auto csv = reader.value().read_entry(csv_matches.front().record, csv_matches.front().name);
    REQUIRE(csv);
    const std::string csv_text(csv.value().begin(), csv.value().end());
    const std::string key_marker = "#D#objective_m01_1_a#D#,#D#";
    const std::size_t key_at = csv_text.find(key_marker);
    REQUIRE(key_at != std::string::npos);
    const std::size_t text_start = key_at + key_marker.size();
    const std::size_t text_end = csv_text.find("#D#", text_start);
    REQUIRE(text_end != std::string::npos);
    const std::string english = csv_text.substr(text_start, text_end - text_start);
    INFO("objective text: " << english);
    REQUIRE(english == "Meet with Sheldon in El Rosario");
}
