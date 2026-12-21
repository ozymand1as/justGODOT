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
#include <set>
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

Bytes var_float(float value) {
    Bytes bytes;
    push_u8(bytes, 2); // type 2: Float32
    push_f32(bytes, value);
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

TEST_CASE("mission reader decodes CNamedPoint display name and transform", "[mission]") {
    // A CNamedPoint with a display name and a Matrix4x3: the name is the
    // kDisplayId text and the position is the Matrix4x3 translation (values
    // 9..11). Mirrors the shipped m1_land_point shape (docs section 2.8).
    std::array<float, 12> matrix = spawn_matrix({0.0f, 0.0f, 1.0f}, {100.0f, 50.0f, -200.0f});
    Bytes bytes;
    append(bytes, mission_root({
                      class_field("CNamedPoint"),
                      HashedField{mission_property::kDisplayId, var_string("m1_land_point")},
                      HashedField{mission_property::kTransformId, var_matrix4x3(matrix)},
                  }));
    // A second CNamedPoint WITHOUT a display name: the name falls back to the
    // class name. A third WITHOUT a transform: has_transform stays false.
    append(bytes, mission_root({class_field("CNamedPoint")}));
    std::array<float, 12> second = spawn_matrix({1.0f, 0.0f, 0.0f}, {5.0f, 6.0f, 7.0f});
    append(bytes, mission_root({
                      class_field("CNamedPoint"),
                      HashedField{mission_property::kDisplayId, var_string("beach_marker")},
                      HashedField{mission_property::kTransformId, var_matrix4x3(second)},
                  }));

    auto parsed = jc_parse_mission(span_of(bytes), "named.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();

    REQUIRE(mission.named_points.size() == 3);
    REQUIRE(mission.objects_of_class("CNamedPoint") == std::vector<std::size_t>{0, 1, 2});

    // Root order is preserved; the census counts the same roots.
    REQUIRE(mission.class_census.size() == 1);
    REQUIRE(mission.class_census[0].class_name == "CNamedPoint");
    REQUIRE(mission.class_census[0].count == 3);

    // First: display name + transform position.
    const MissionNamedPoint &first = mission.named_points[0];
    REQUIRE(first.name == "m1_land_point");
    REQUIRE(first.has_transform);
    REQUIRE(first.transform.position.x == 100.0f);
    REQUIRE(first.transform.position.y == 50.0f);
    REQUIRE(first.transform.position.z == -200.0f);

    // Second: no display name -> the class-name fallback.
    const MissionNamedPoint &second_point = mission.named_points[1];
    REQUIRE(second_point.name == "CNamedPoint");
    REQUIRE_FALSE(second_point.has_transform);

    // Third: display name + transform.
    const MissionNamedPoint &third = mission.named_points[2];
    REQUIRE(third.name == "beach_marker");
    REQUIRE(third.has_transform);
    REQUIRE(third.transform.position.x == 5.0f);
    REQUIRE(third.transform.position.y == 6.0f);
    REQUIRE(third.transform.position.z == 7.0f);

    // find_named_point: exact, case-sensitive, first root-order hit.
    REQUIRE(mission.find_named_point("m1_land_point") == &mission.named_points[0]);
    REQUIRE(mission.find_named_point("beach_marker") == &mission.named_points[2]);
    REQUIRE(mission.find_named_point("CNamedPoint") == &mission.named_points[1]);
    REQUIRE(mission.find_named_point("M1_LAND_POINT") == nullptr);
    REQUIRE(mission.find_named_point("nope") == nullptr);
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

TEST_CASE("mission reader decodes CTrigger volume geometry from the common transform",
          "[mission]") {
    Bytes bytes;
    // Basis rows of length 10/20/30 are diameters: half extents 5/10/15.
    const std::array<float, 12> matrix = {10.0f, 0.0f, 0.0f,  0.0f,   20.0f,  0.0f,
                                          0.0f,  0.0f, 30.0f, 100.0f, 200.0f, 300.0f};
    append(bytes, mission_root({
                      class_field("CTrigger"),
                      HashedField{mission_property::kTransformId, var_matrix4x3(matrix)},
                  }));
    // No transform: no volume, never guessed.
    append(bytes, mission_root({class_field("CTrigger")}));
    // Degenerate basis row: no volume.
    const std::array<float, 12> degenerate = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                                              0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    append(bytes, mission_root({
                      class_field("CTrigger"),
                      HashedField{mission_property::kTransformId, var_matrix4x3(degenerate)},
                  }));

    auto parsed = jc_parse_mission(span_of(bytes), "trigger_volume.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();

    REQUIRE(mission.objects[0].trigger->volume.has_value());
    const MissionTriggerVolume &volume = *mission.objects[0].trigger->volume;
    REQUIRE(volume.centre.x == 100.0f);
    REQUIRE(volume.centre.y == 200.0f);
    REQUIRE(volume.centre.z == 300.0f);
    REQUIRE(volume.half_extents.x == 5.0f);
    REQUIRE(volume.half_extents.y == 10.0f);
    REQUIRE(volume.half_extents.z == 15.0f);
    REQUIRE(volume.axis_x.x == 1.0f);
    REQUIRE(volume.axis_y.y == 1.0f);
    REQUIRE(volume.axis_z.z == 1.0f);
    // The common transform is still decoded beside the derived volume.
    REQUIRE(mission.objects[0].transform.has_value());

    REQUIRE_FALSE(mission.objects[1].trigger->volume.has_value());
    REQUIRE_FALSE(mission.objects[2].trigger->volume.has_value());
}

TEST_CASE("mission reader decodes CDistanceTrigger range, watched object and reset list",
          "[mission]") {
    Bytes bytes;
    append(bytes,
           mission_root({
               class_field("CDistanceTrigger"),
               HashedField{mission_property::kDistanceEnableId, var_string("dt_en")},
               HashedField{mission_property::kDistanceDisableId, var_string("dt_dis")},
               HashedField{mission_property::kDistanceActionId, var_string("dt_act")},
               HashedField{mission_property::kDistanceLinkedObjectId, var_string("a1m1_sheldon")},
               HashedField{mission_property::kTriggerStartEnabledId, var_i32(1)},
               HashedField{mission_property::kDistanceRangeId, var_float(75.0f)},
               HashedField{mission_property::kDistanceWatchedId, var_string("rico_position")},
               HashedField{mission_property::kDistanceResetId, var_string("dt_reset_a dt_reset_b")},
           }));
    // Wrongly typed range stays raw: nullopt, never coerced.
    append(bytes, mission_root({
                      class_field("CDistanceTrigger"),
                      HashedField{mission_property::kDistanceRangeId, var_i32(75)},
                  }));

    auto parsed = jc_parse_mission(span_of(bytes), "distance_trigger.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();

    const MissionDistanceTriggerFields &fields = *mission.objects[0].distance_trigger;
    REQUIRE(fields.enable_tokens == std::vector<std::string>{"dt_en"});
    REQUIRE(fields.disable_tokens == std::vector<std::string>{"dt_dis"});
    REQUIRE(fields.action_tokens == std::vector<std::string>{"dt_act"});
    REQUIRE(fields.linked_object == "a1m1_sheldon");
    REQUIRE(fields.starts_enabled == true);
    REQUIRE(fields.range.has_value());
    REQUIRE(*fields.range == 75.0f);
    REQUIRE(fields.watched == "rico_position");
    REQUIRE(fields.reset_tokens == std::vector<std::string>{"dt_reset_a", "dt_reset_b"});

    REQUIRE_FALSE(mission.objects[1].distance_trigger->range.has_value());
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

TEST_CASE("mission reader decodes CDialog sound and token lists", "[mission]") {
    Bytes bytes;
    // Full dialog: sound asset plus all five token lists.
    append(bytes,
           mission_root({
               class_field("CDialog"),
               HashedField{mission_property::kDialogSoundId, var_string("mission_sheldon_m01_47")},
               HashedField{mission_property::kDialogStartId,
                           var_string("a1m1_info_show a1m1_rico_exit_sheldons_car")},
               HashedField{mission_property::kDialogFinishId, var_string("a1m1_objective01_add")},
               HashedField{mission_property::kDialogStopId,
                           var_string("roadblock_event_stop A1M1_fmvoutro_play sheldon_killed")},
               HashedField{mission_property::kDialogAbortId, var_string("sheldon_killed")},
               HashedField{mission_property::kDialogActionId,
                           var_string("a1m1_action roadblock_event_drive")},
           }));
    // Sound-only dialog: every token list stays empty; nothing is invented.
    append(bytes, mission_root({
                      class_field("CDialog"),
                      HashedField{mission_property::kDialogSoundId, var_string("quiet_line")},
                  }));
    // Wrongly typed sound: an integer is not coerced to a string; the start
    // list still decodes and the bad variant stays raw in the tree.
    append(bytes, mission_root({
                      class_field("CDialog"),
                      HashedField{mission_property::kDialogSoundId, var_i32(5)},
                      HashedField{mission_property::kDialogStartId, var_string("evt_start")},
                  }));
    auto parsed = jc_parse_mission(span_of(bytes), "dialog.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    const MissionObject &full = mission.objects[0];
    REQUIRE(full.dialog.has_value());
    REQUIRE_FALSE(full.objective.has_value());
    REQUIRE(full.dialog->sound == "mission_sheldon_m01_47");
    REQUIRE(full.dialog->start_tokens ==
            std::vector<std::string>{"a1m1_info_show", "a1m1_rico_exit_sheldons_car"});
    REQUIRE(full.dialog->finish_tokens == std::vector<std::string>{"a1m1_objective01_add"});
    REQUIRE(full.dialog->stop_tokens == std::vector<std::string>{"roadblock_event_stop",
                                                                 "A1M1_fmvoutro_play",
                                                                 "sheldon_killed"});
    REQUIRE(full.dialog->abort_tokens == std::vector<std::string>{"sheldon_killed"});
    REQUIRE(full.dialog->action_tokens ==
            std::vector<std::string>{"a1m1_action", "roadblock_event_drive"});
    // start/finish (runtime-acted) stay distinct from stop/abort/action.
    const MissionObject &sound_only = mission.objects[1];
    REQUIRE(sound_only.dialog.has_value());
    REQUIRE(sound_only.dialog->sound == "quiet_line");
    REQUIRE(sound_only.dialog->start_tokens.empty());
    REQUIRE(sound_only.dialog->finish_tokens.empty());
    REQUIRE(sound_only.dialog->stop_tokens.empty());
    REQUIRE(sound_only.dialog->abort_tokens.empty());
    REQUIRE(sound_only.dialog->action_tokens.empty());
    // Wrongly typed sound: not coerced; the start list still decodes.
    const MissionObject &bad_sound = mission.objects[2];
    REQUIRE(bad_sound.dialog.has_value());
    REQUIRE_FALSE(bad_sound.dialog->sound.has_value());
    REQUIRE(bad_sound.dialog->start_tokens == std::vector<std::string>{"evt_start"});
    REQUIRE(mission.roots[2].find_hashed_child_recursive(0x1FF2AF9AU) != nullptr);
    REQUIRE(mission.objects_of_class("CDialog") == std::vector<std::size_t>{0, 1, 2});
}

TEST_CASE("mission reader decodes CTimerObject delay, repeat and token lists", "[mission]") {
    Bytes bytes;
    // Full timer: listened/fired/start-by-name tokens, f32 delay, i32 repeat.
    append(bytes,
           mission_root({
               class_field("CTimerObject"),
               HashedField{mission_property::kTimerListenId, var_string("a1m1_50m_enter")},
               HashedField{mission_property::kTimerFireId,
                           var_string("a1m1_sheldon_game_m01_38_a_show")},
               HashedField{mission_property::kTimerStartByNameId, var_string("a1m01_jeep_explode")},
               HashedField{mission_property::kTimerDelayId, var_float(1.0f)},
               HashedField{mission_property::kTimerRepeatId, var_i32(1)},
           }));
    // repeat=0 decodes false; an absent delay stays nullopt, never guessed.
    append(bytes, mission_root({
                      class_field("CTimerObject"),
                      HashedField{mission_property::kTimerRepeatId, var_i32(0)},
                  }));
    // Wrongly typed delay (integer) and repeat (string): neither is coerced.
    append(bytes, mission_root({
                      class_field("CTimerObject"),
                      HashedField{mission_property::kTimerDelayId, var_i32(3)},
                      HashedField{mission_property::kTimerRepeatId, var_string("yes")},
                  }));
    auto parsed = jc_parse_mission(span_of(bytes), "timer.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    const MissionObject &full = mission.objects[0];
    REQUIRE(full.timer.has_value());
    REQUIRE(full.timer->listen_tokens == std::vector<std::string>{"a1m1_50m_enter"});
    REQUIRE(full.timer->fire_tokens == std::vector<std::string>{"a1m1_sheldon_game_m01_38_a_show"});
    REQUIRE(full.timer->start_by_name_tokens == std::vector<std::string>{"a1m01_jeep_explode"});
    REQUIRE(full.timer->delay_seconds.has_value());
    REQUIRE(*full.timer->delay_seconds == 1.0f);
    REQUIRE(full.timer->repeat == true);
    const MissionObject &one_shot = mission.objects[1];
    REQUIRE(one_shot.timer.has_value());
    REQUIRE(one_shot.timer->repeat == false);
    REQUIRE_FALSE(one_shot.timer->delay_seconds.has_value());
    REQUIRE(one_shot.timer->listen_tokens.empty());
    // Wrongly typed delay/repeat stay nullopt; nothing is coerced.
    const MissionObject &bad = mission.objects[2];
    REQUIRE(bad.timer.has_value());
    REQUIRE_FALSE(bad.timer->delay_seconds.has_value());
    REQUIRE_FALSE(bad.timer->repeat.has_value());
    REQUIRE(mission.class_census.size() == 1);
    REQUIRE(mission.class_census[0].class_name == "CTimerObject");
    REQUIRE(mission.class_census[0].count == 3);
}

TEST_CASE("mission reader decodes CMusicObject asset, start and stop", "[mission]") {
    Bytes bytes;
    append(
        bytes,
        mission_root({
            class_field("CMusicObject"),
            HashedField{mission_property::kDialogSoundId, var_string("MUSIC_ACTION_HIGH_01")},
            HashedField{mission_property::kDialogStartId,
                        var_string("a1m1_action roadblock_event_drive")},
            HashedField{mission_property::kMusicStopSwitchId, var_string("roadblock_event_stop")},
            HashedField{mission_property::kDisplayId, var_string("Action_Music")},
        }));
    // Asset-less music object: asset nullopt, lists empty.
    append(bytes, mission_root({class_field("CMusicObject")}));
    // Wrongly typed asset: an integer is not coerced to a string; the start
    // list still decodes and the bad variant stays raw.
    append(bytes, mission_root({
                      class_field("CMusicObject"),
                      HashedField{mission_property::kDialogSoundId, var_i32(9)},
                      HashedField{mission_property::kDialogStartId, var_string("evt_play")},
                  }));
    auto parsed = jc_parse_mission(span_of(bytes), "music.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    const MissionObject &full = mission.objects[0];
    REQUIRE(full.music.has_value());
    REQUIRE(full.music->asset == "MUSIC_ACTION_HIGH_01");
    REQUIRE(full.music->start_tokens ==
            std::vector<std::string>{"a1m1_action", "roadblock_event_drive"});
    REQUIRE(full.music->stop_switch_tokens == std::vector<std::string>{"roadblock_event_stop"});
    // The display name is the common 0xb8fbd88e field already on the object.
    REQUIRE(full.display == "Action_Music");
    const MissionObject &empty_music = mission.objects[1];
    REQUIRE(empty_music.music.has_value());
    REQUIRE_FALSE(empty_music.music->asset.has_value());
    REQUIRE(empty_music.music->start_tokens.empty());
    REQUIRE(empty_music.music->stop_switch_tokens.empty());
    const MissionObject &bad_asset = mission.objects[2];
    REQUIRE(bad_asset.music.has_value());
    REQUIRE_FALSE(bad_asset.music->asset.has_value());
    REQUIRE(bad_asset.music->start_tokens == std::vector<std::string>{"evt_play"});
    REQUIRE(mission.objects_of_class("CMusicObject") == std::vector<std::size_t>{0, 1, 2});
}

TEST_CASE("mission reader decodes CRelay in, out and extra lists", "[mission]") {
    Bytes bytes;
    append(bytes, mission_root({
                      class_field("CRelay"),
                      HashedField{mission_property::kRelayInId,
                                  var_string("a1m1_rico_exit bridge_event_end")},
                      HashedField{mission_property::kRelayOutId, var_string("a1m1_info_show")},
                      HashedField{mission_property::kRelayExtraEnableId,
                                  var_string("bridge_event_end a1m1_initiate_roadblock")},
                      HashedField{mission_property::kRelayExtraDisableId,
                                  var_string("bridge_event_start sheldon_killed")},
                  }));
    // Partial relay: only in/out; the extra lists stay empty.
    append(bytes, mission_root({
                      class_field("CRelay"),
                      HashedField{mission_property::kRelayInId, var_string("evt_in")},
                      HashedField{mission_property::kRelayOutId, var_string("evt_out")},
                  }));
    // Wrongly typed in: an integer is not coerced; out still decodes.
    append(bytes, mission_root({
                      class_field("CRelay"),
                      HashedField{mission_property::kRelayInId, var_i32(1)},
                      HashedField{mission_property::kRelayOutId, var_string("evt_out")},
                  }));
    auto parsed = jc_parse_mission(span_of(bytes), "relay.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    const MissionObject &full = mission.objects[0];
    REQUIRE(full.relay.has_value());
    REQUIRE(full.relay->in_tokens ==
            std::vector<std::string>{"a1m1_rico_exit", "bridge_event_end"});
    REQUIRE(full.relay->out_tokens == std::vector<std::string>{"a1m1_info_show"});
    REQUIRE(full.relay->extra_enable_tokens ==
            std::vector<std::string>{"bridge_event_end", "a1m1_initiate_roadblock"});
    REQUIRE(full.relay->extra_disable_tokens ==
            std::vector<std::string>{"bridge_event_start", "sheldon_killed"});
    const MissionObject &partial = mission.objects[1];
    REQUIRE(partial.relay.has_value());
    REQUIRE(partial.relay->in_tokens == std::vector<std::string>{"evt_in"});
    REQUIRE(partial.relay->out_tokens == std::vector<std::string>{"evt_out"});
    REQUIRE(partial.relay->extra_enable_tokens.empty());
    REQUIRE(partial.relay->extra_disable_tokens.empty());
    const MissionObject &bad_in = mission.objects[2];
    REQUIRE(bad_in.relay.has_value());
    REQUIRE(bad_in.relay->in_tokens.empty());
    REQUIRE(bad_in.relay->out_tokens == std::vector<std::string>{"evt_out"});
    REQUIRE(mission.objects_of_class("CRelay") == std::vector<std::size_t>{0, 1, 2});
}

TEST_CASE("mission reader decodes CGuiCounterObject target, events and unions", "[mission]") {
    Bytes bytes;
    // Full counter: target, add/remove lists, complete (both ids, with a
    // duplicate), reset, and the enable union (both ids, with a duplicate).
    append(bytes,
           mission_root({
               class_field("CGuiCounterObject"),
               HashedField{mission_property::kCounterTargetId, var_i32(7)},
               HashedField{mission_property::kCounterAddEventsId,
                           var_string("a1m1_jeep_beach_assault2_killed")},
               HashedField{mission_property::kCounterRemoveEventsId, var_string("a1m1_jeep_far")},
               HashedField{mission_property::kCounterCompleteId, var_string("evt_complete_a")},
               HashedField{mission_property::kCounterCompleteBId,
                           var_string("evt_complete_b evt_complete_a")},
               HashedField{mission_property::kCounterResetId, var_string("evt_reset")},
               HashedField{mission_property::kTriggerEnableId, var_string("evt_arm_a")},
               HashedField{mission_property::kCounterEnableBId, var_string("evt_arm_b evt_arm_a")},
           }));
    // Wrongly typed target: a string is not coerced to an integer.
    append(bytes, mission_root({
                      class_field("CGuiCounterObject"),
                      HashedField{mission_property::kCounterTargetId, var_string("7")},
                  }));
    // Absent fields: a counter with only its class field decodes empty.
    append(bytes, mission_root({class_field("CGuiCounterObject")}));
    auto parsed = jc_parse_mission(span_of(bytes), "counter.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    const MissionObject &full = mission.objects[0];
    REQUIRE(full.counter.has_value());
    REQUIRE(full.counter->target.has_value());
    REQUIRE(*full.counter->target == 7);
    REQUIRE(full.counter->add_events ==
            std::vector<std::string>{"a1m1_jeep_beach_assault2_killed"});
    REQUIRE(full.counter->remove_events == std::vector<std::string>{"a1m1_jeep_far"});
    // complete is the deduplicated union of 0x36dc4813 and 0xcd4ec2fa.
    REQUIRE(full.counter->complete_events ==
            std::vector<std::string>{"evt_complete_a", "evt_complete_b"});
    REQUIRE(full.counter->reset_events == std::vector<std::string>{"evt_reset"});
    // enable is the deduplicated union of 0xc9094354 and 0x5a71c04d.
    REQUIRE(full.counter->enable_events == std::vector<std::string>{"evt_arm_a", "evt_arm_b"});
    // Wrongly typed target: not coerced; stays nullopt.
    const MissionObject &bad = mission.objects[1];
    REQUIRE(bad.counter.has_value());
    REQUIRE_FALSE(bad.counter->target.has_value());
    REQUIRE(bad.counter->add_events.empty());
    // Absent fields: target nullopt and every list empty; nothing invented.
    const MissionObject &absent = mission.objects[2];
    REQUIRE(absent.counter.has_value());
    REQUIRE_FALSE(absent.counter->target.has_value());
    REQUIRE(absent.counter->add_events.empty());
    REQUIRE(absent.counter->remove_events.empty());
    REQUIRE(absent.counter->complete_events.empty());
    REQUIRE(absent.counter->reset_events.empty());
    REQUIRE(absent.counter->enable_events.empty());
    REQUIRE(mission.objects_of_class("CGuiCounterObject") == std::vector<std::size_t>{0, 1, 2});
}

TEST_CASE("mission reader decodes the W14.19 class field set", "[mission]") {
    Bytes bytes;
    // CGuiTimerWindow shares the timer ids: 0xdb362651 is the stop list and
    // 0x64ccad30 the alternate start list the reference skips for a window.
    append(bytes, mission_root({
                      class_field("CGuiTimerWindow"),
                      HashedField{mission_property::kTimerListenId, var_string("win_stop")},
                      HashedField{mission_property::kTimerStartByNameId, var_string("win_start")},
                      HashedField{mission_property::kTimerFireId, var_string("win_fire")},
                      HashedField{mission_property::kTimerAltStartId, var_string("win_alt")},
                  }));
    // CCounter shares the counter ids; 0xc5e891e0 joins the complete union.
    append(bytes, mission_root({
                      class_field("CCounter"),
                      HashedField{mission_property::kCounterAddEventsId, var_string("add_a")},
                      HashedField{mission_property::kCounterCompleteId, var_string("done_a")},
                      HashedField{mission_property::kCounterCompleteCId, var_string("done_c")},
                  }));
    // CGroupSpawner: enable 0xa929a733 then disable 0x0a109e9a, de-duplicated.
    append(bytes, mission_root({
                      class_field("CGroupSpawner"),
                      HashedField{mission_property::kGroupSpawnerEventId, var_string("grp_dis")},
                      HashedField{mission_property::kGroupSpawnerEnableId,
                                  var_string("grp_en grp_shared")},
                      HashedField{mission_property::kGroupSpawnerEventId, var_string("grp_shared")},
                  }));
    append(
        bytes,
        mission_root({
            class_field("CItemPickup"),
            HashedField{mission_property::kItemPickupModelId, var_string("general\\bag.lod")},
            HashedField{mission_property::kItemPickupWeaponNameId, var_string("Rocket Launcher")},
            HashedField{mission_property::kItemPickupSendOnPickupId,
                        var_string("pickup_a pickup_b")},
            HashedField{mission_property::kItemPickupEnabledId, var_i32(1)},
            HashedField{mission_property::kItemPickupTypeId, var_i32(4)},
        }));
    append(bytes, mission_root({
                      class_field("CTrain"),
                      HashedField{mission_property::kTrainSpeed2Id, var_string("speed2")},
                      HashedField{mission_property::kTrainForwardId, var_string("forward")},
                      HashedField{mission_property::kTrainStoppedId, var_string("stopped")},
                      HashedField{mission_property::kTrainSplineFileId,
                                  var_string("A2M12_TrainSpline.rds")},
                  }));
    append(bytes, mission_root({
                      class_field("CTrainWagon"),
                      HashedField{mission_property::kTrainWagonTokenId, var_string("wagon_01")},
                      HashedField{mission_property::kTrainWagonArcId, var_float(12.5f)},
                  }));
    append(bytes, mission_root({
                      class_field("CSplineAnimation"),
                      HashedField{mission_property::kSplineAnimStartId, var_string("sp_start")},
                      HashedField{mission_property::kSplineAnimSpeed0Id, var_string("sp_slow")},
                      HashedField{mission_property::kSplineAnimSpeed1Id, var_string("sp_mid")},
                      HashedField{mission_property::kSplineAnimEndId, var_string("sp_end")},
                  }));
    // CSimpleRigidObject carries the show list; CDamageableObject does not.
    append(bytes, mission_root({
                      class_field("CSimpleRigidObject"),
                      HashedField{mission_property::kActorShowEventsId, var_string("rigid_show")},
                  }));
    append(bytes, mission_root({
                      class_field("CDamageableObject"),
                      HashedField{mission_property::kActorShowEventsId, var_string("dmg_show")},
                  }));
    // CActionIcon action command string splits into tokens.
    append(bytes, mission_root({
                      class_field("CActionIcon"),
                      HashedField{mission_property::kActionIconTokenId, var_string("act_a act_b")},
                  }));
    // CCameraSequence decodes as a sequencer (start command + event lists).
    append(bytes,
           mission_root({
               class_field("CCameraSequence"),
               HashedField{mission_property::kCameraSequenceStartId, var_string("cam_start")},
               HashedField{mission_property::kCameraSequenceStartEventsId, var_string("cam_begin")},
               HashedField{mission_property::kCameraSequenceEndEventsId, var_string("cam_end")},
           }));

    auto parsed = jc_parse_mission(span_of(bytes), "w1419.bl");
    REQUIRE(parsed);
    const MissionDefinition &mission = parsed.value();
    REQUIRE(mission.class_census.size() == 11);

    const MissionObject &window = mission.objects[0];
    REQUIRE(window.timer.has_value());
    REQUIRE(window.timer->gui_window);
    REQUIRE(window.timer->listen_tokens.empty());
    REQUIRE(window.timer->stop_tokens == std::vector<std::string>{"win_stop"});
    REQUIRE(window.timer->start_by_name_tokens == std::vector<std::string>{"win_start"});
    REQUIRE(window.timer->fire_tokens == std::vector<std::string>{"win_fire"});

    const MissionObject &counter = mission.objects[1];
    REQUIRE(counter.counter.has_value());
    REQUIRE(counter.counter->add_events == std::vector<std::string>{"add_a"});
    REQUIRE(counter.counter->complete_events == std::vector<std::string>{"done_a", "done_c"});

    const MissionObject &group = mission.objects[2];
    REQUIRE(group.group_spawner.has_value());
    REQUIRE(group.group_spawner->tokens ==
            std::vector<std::string>{"grp_en", "grp_shared", "grp_dis"});

    const MissionObject &pickup = mission.objects[3];
    REQUIRE(pickup.item_pickup.has_value());
    REQUIRE(pickup.item_pickup->model == "general\\bag.lod");
    REQUIRE(pickup.item_pickup->weapon_name == "Rocket Launcher");
    REQUIRE(pickup.item_pickup->send_on_pickup == std::vector<std::string>{"pickup_a", "pickup_b"});
    REQUIRE(pickup.item_pickup->enabled == true);
    REQUIRE(pickup.item_pickup->type == 4);

    const MissionObject &train = mission.objects[4];
    REQUIRE(train.train.has_value());
    REQUIRE(train.train->speed2_tokens == std::vector<std::string>{"speed2"});
    REQUIRE(train.train->forward_tokens == std::vector<std::string>{"forward"});
    REQUIRE(train.train->stopped_tokens == std::vector<std::string>{"stopped"});
    REQUIRE(train.train->spline_file == "A2M12_TrainSpline.rds");

    const MissionObject &wagon = mission.objects[5];
    REQUIRE(wagon.train_wagon.has_value());
    REQUIRE(wagon.train_wagon->token == "wagon_01");
    REQUIRE(wagon.train_wagon->arc.has_value());
    REQUIRE(*wagon.train_wagon->arc == 12.5f);

    const MissionObject &spline = mission.objects[6];
    REQUIRE(spline.spline_animation.has_value());
    REQUIRE(spline.spline_animation->start_token == "sp_start");
    REQUIRE(spline.spline_animation->speed0_tokens == std::vector<std::string>{"sp_slow"});
    REQUIRE(spline.spline_animation->speed1_token == "sp_mid");
    REQUIRE(spline.spline_animation->end_tokens == std::vector<std::string>{"sp_end"});

    REQUIRE(mission.objects[7].actor_visibility.has_value());
    REQUIRE(mission.objects[7].actor_visibility->show_tokens ==
            std::vector<std::string>{"rigid_show"});
    REQUIRE(mission.objects[8].actor_visibility.has_value());
    REQUIRE(mission.objects[8].actor_visibility->show_tokens.empty());

    const MissionObject &icon = mission.objects[9];
    REQUIRE(icon.action_icon.has_value());
    REQUIRE(icon.action_icon->action_token == "act_a act_b");
    REQUIRE(icon.action_icon->action_tokens == std::vector<std::string>{"act_a", "act_b"});

    const MissionObject &camera = mission.objects[10];
    REQUIRE(camera.sequencer.has_value());
    REQUIRE(camera.sequencer->start_tokens == std::vector<std::string>{"cam_start"});
    REQUIRE(camera.sequencer->start_event_tokens == std::vector<std::string>{"cam_begin"});
    REQUIRE(camera.sequencer->end_event_tokens == std::vector<std::string>{"cam_end"});
}

TEST_CASE("mission reader preserves unknown classes and fields raw", "[mission]") {
    Bytes bytes;
    {
        // A class outside the decoded set with an unknown hashed id, a no-value
        // section and a tag section: nothing beyond the class name may be typed.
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
        push_u16(inner, 7);
        push_ascii(inner, "Scanner");
        push_u16(inner, 5); // type 5: hashed variants
        push_u16(inner, 2);
        push_u32(inner, mission_property::kClassId);
        append(inner, var_string("CStealthScanner"));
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

    const MissionObject &unknown_obj = mission.objects[0];
    REQUIRE(unknown_obj.class_name == "CStealthScanner");
    // No typed struct is populated for an undecoded class, old or new.
    REQUIRE_FALSE(unknown_obj.objective.has_value());
    REQUIRE_FALSE(unknown_obj.trigger.has_value());
    REQUIRE_FALSE(unknown_obj.spawn.has_value());
    REQUIRE_FALSE(unknown_obj.dialog.has_value());
    REQUIRE_FALSE(unknown_obj.timer.has_value());
    REQUIRE_FALSE(unknown_obj.music.has_value());
    REQUIRE_FALSE(unknown_obj.relay.has_value());
    REQUIRE_FALSE(unknown_obj.counter.has_value());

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
            std::string(section.tag.begin(), section.tag.end()) == "Scanner") {
            found_tag = true;
        }
    }
    REQUIRE(found_tag);

    // The `inst` stub root stays untyped but retained.
    REQUIRE_FALSE(mission.objects[1].class_name.has_value());
    REQUIRE_FALSE(mission.roots[1].sections.empty());

    // Census counts the undecoded class once; untyped roots are not counted.
    REQUIRE(mission.class_census.size() == 1);
    REQUIRE(mission.class_census[0].class_name == "CStealthScanner");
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
    // Newly decoded classes (docs sections 8.2 and 8.2.1): the A1M1 census.
    REQUIRE(census_count("CDialog") == 40U);
    REQUIRE(census_count("CTimerObject") == 49U);
    REQUIRE(census_count("CMusicObject") == 9U);
    REQUIRE(census_count("CRelay") == 13U);
    REQUIRE(census_count("CGuiCounterObject") == 6U);

    // The newly decoded classes recover sensible values (docs section 8.2):
    // every CDialog carries its sound asset and nearly all carry start tokens;
    // every CMusicObject names a real Sfx music asset; every timer decodes a
    // delay and 17 carry the repeat flag (docs: "17 set, treated one-shot").
    std::size_t dialog_with_sound = 0;
    std::size_t dialog_with_start = 0;
    for (std::size_t index : mission.objects_of_class("CDialog")) {
        const MissionObject &object = mission.objects[index];
        REQUIRE(object.dialog.has_value());
        if (object.dialog->sound.has_value() && !object.dialog->sound->empty()) {
            ++dialog_with_sound;
        }
        if (!object.dialog->start_tokens.empty()) {
            ++dialog_with_start;
        }
    }
    INFO("CDialog with sound: " << dialog_with_sound
                                << "/40, with start tokens: " << dialog_with_start << "/40");
    REQUIRE(dialog_with_sound == 40U);
    REQUIRE(dialog_with_start == 39U);

    std::size_t music_with_asset = 0;
    std::set<std::string> music_assets;
    for (std::size_t index : mission.objects_of_class("CMusicObject")) {
        const MissionObject &object = mission.objects[index];
        REQUIRE(object.music.has_value());
        if (object.music->asset.has_value() && !object.music->asset->empty()) {
            ++music_with_asset;
            music_assets.insert(*object.music->asset);
        }
    }
    REQUIRE(music_with_asset == 9U);
    INFO("distinct music assets: " << music_assets.size());
    for (const std::string &asset : music_assets) {
        INFO("  music asset: " << asset);
    }
    // The 9 A1M1 music objects name the documented real Sfx assets.
    for (const char *expected :
         {"MUSIC_ACTION_HIGH_01", "MUSIC_ACTION_LOW_01", "MUSIC_SKYDIVE_01", "MUSIC_MENU_01",
          "MUSIC_SEXY_02", "MUSIC_MISSION_COMPLETE_01", "MUSIC_MISSION_FAILED_01"}) {
        REQUIRE(music_assets.count(expected) == 1U);
    }

    std::size_t timer_with_delay = 0;
    std::size_t timer_repeat = 0;
    for (std::size_t index : mission.objects_of_class("CTimerObject")) {
        const MissionObject &object = mission.objects[index];
        REQUIRE(object.timer.has_value());
        if (object.timer->delay_seconds.has_value()) {
            ++timer_with_delay;
        }
        if (object.timer->repeat.has_value() && *object.timer->repeat) {
            ++timer_repeat;
        }
    }
    INFO("CTimerObject with delay: " << timer_with_delay << "/49, repeat set: " << timer_repeat
                                     << "/49");
    REQUIRE(timer_with_delay == 49U);
    REQUIRE(timer_repeat == 17U);

    // Relays and counters decode for every shipped object; every counter
    // carries its integer target.
    for (std::size_t index : mission.objects_of_class("CRelay")) {
        REQUIRE(mission.objects[index].relay.has_value());
    }
    for (std::size_t index : mission.objects_of_class("CGuiCounterObject")) {
        const MissionObject &object = mission.objects[index];
        REQUIRE(object.counter.has_value());
        REQUIRE(object.counter->target.has_value());
    }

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

    // W4.4 CNamedPoint decode (docs section 2.8; decoded provenance). A1M1
    // ships 20 CNamedPoint roots; the census row counts the same roots and the
    // typed list carries them in root order. `m1_land_point` is the authored
    // parachute landing position the original uses to place Rico on the beach
    // (evidence, not a teleport): (14695.2646, 71.3822, -13800.5420).
    REQUIRE(census_count("CNamedPoint") == 20U);
    REQUIRE(mission.named_points.size() == 20U);
    const MissionNamedPoint *land_point = mission.find_named_point("m1_land_point");
    REQUIRE(land_point != nullptr);
    REQUIRE(land_point->name == "m1_land_point");
    REQUIRE(land_point->has_transform);
    INFO("m1_land_point: (" << land_point->transform.position.x << ", "
                            << land_point->transform.position.y << ", "
                            << land_point->transform.position.z << ")");
    REQUIRE(land_point->transform.position.x == Catch::Approx(14695.2646f).margin(0.001f));
    REQUIRE(land_point->transform.position.y == Catch::Approx(71.3822f).margin(0.001f));
    REQUIRE(land_point->transform.position.z == Catch::Approx(-13800.5420f).margin(0.001f));

    // Every named point decodes a name (the display text or the class-name
    // fallback) and a transform; the list is deterministic (reparse -> same
    // root-order names).
    std::size_t named_with_transform = 0;
    std::vector<std::string> named_names;
    for (const MissionNamedPoint &point : mission.named_points) {
        REQUIRE_FALSE(point.name.empty());
        if (point.has_transform) {
            ++named_with_transform;
        }
        named_names.push_back(point.name);
    }
    INFO("CNamedPoint with transform: " << named_with_transform << "/20");
    auto reparsed = jc_parse_mission(payload.value(), matches.front().name);
    REQUIRE(reparsed.has_value());
    std::vector<std::string> reparsed_names;
    for (const MissionNamedPoint &point : reparsed.value().named_points) {
        reparsed_names.push_back(point.name);
    }
    REQUIRE(reparsed_names == named_names);

    // The objective text lives in the mission CSV (`#D#key#D#,#D#English#D#`
    // rows). A typed CSV reader now exists (mission_csv.cpp, exercised by the
    // corpus case in test_mission_csv.cpp); this test-local scan independently
    // verifies the documented English text.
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
