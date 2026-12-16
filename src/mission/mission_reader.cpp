#include "mission/mission_reader.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace just_godot {

namespace {

// Core class names typed by this reader (docs sections 8.1, 8.2.1 and 2.8).
// Every other class name stays a plain string on the object.
constexpr std::string_view kClassObjective = "CObjective";
constexpr std::string_view kClassTrigger = "CTrigger";
constexpr std::string_view kClassAgentSpawnPoint = "CAgentSpawnPoint";
constexpr std::string_view kClassVehicleSpawnPoint = "CVehicleSpawnPoint";

// Recursive hashed-variant lookup with the Raw Property order: current node
// first, then named children, then hashed children, each subtree depth-first.
// Returns nullptr when the id is absent; never descends into named variants
// (they are name-keyed, not id-keyed).
const RawPropertyVariant *find_variant(const RawPropertyNode &root, std::uint32_t id) {
    return root.find_hashed_variant_recursive(id);
}

// String payload of a variant when it is a byte string (type 3); nullopt for
// any other type. Absent fields are handled by the caller via find_variant.
std::optional<std::string> string_variant(const RawPropertyVariant &variant) {
    if (variant.type != RawPropertyVariantType::Bytes) {
        return std::nullopt;
    }
    return std::string(variant.byte_data.begin(), variant.byte_data.end());
}

// String variant text at `id`, or nullopt when absent or not a string. The
// raw tree keeps whatever was shipped either way.
std::optional<std::string> optional_string(const RawPropertyNode &root, std::uint32_t id) {
    const RawPropertyVariant *variant = find_variant(root, id);
    if (variant == nullptr) {
        return std::nullopt;
    }
    return string_variant(*variant);
}

// Command-string token list at `id`: the string variant split on space, tab,
// CR and LF (raw_property_split_command). Absent or non-string variants yield
// an empty list; authored token order is preserved.
std::vector<std::string> token_list(const RawPropertyNode &root, std::uint32_t id) {
    const std::optional<std::string> text = optional_string(root, id);
    if (!text.has_value()) {
        return {};
    }
    return raw_property_split_command(*text);
}

// Decodes the common transform field (docs sections 2.8 and 1.3): position =
// values 9..11, forward = normalize(values 0..2), yaw = atan2(forward.x,
// forward.z). Only a Matrix4x3 variant decodes; any other type or size stays
// raw. A degenerate forward row keeps zero forward and zero yaw (never
// guessed) while the shipped floats survive in `values`.
std::optional<MissionTransform> decode_transform(const RawPropertyNode &root) {
    const RawPropertyVariant *variant = find_variant(root, mission_property::kTransformId);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Matrix4x3 ||
        variant->float_values.size() != 12) {
        return std::nullopt;
    }
    MissionTransform transform;
    for (std::size_t index = 0; index < 12; ++index) {
        transform.values[index] = variant->float_values[index];
    }
    transform.position =
        MissionVec3{transform.values[9], transform.values[10], transform.values[11]};
    const float forward_x = transform.values[0];
    const float forward_y = transform.values[1];
    const float forward_z = transform.values[2];
    const float length =
        std::sqrt(forward_x * forward_x + forward_y * forward_y + forward_z * forward_z);
    if (length > MissionTransform::kMissionForwardMinLength) {
        transform.forward = MissionVec3{forward_x / length, forward_y / length, forward_z / length};
        transform.yaw = std::atan2(transform.forward.x, transform.forward.z);
    }
    return transform;
}

// Decodes the common marker field: a Vector3 variant (type 5) position. Any
// other type stays raw (nullopt).
std::optional<MissionVec3> decode_marker(const RawPropertyNode &root) {
    const RawPropertyVariant *variant = find_variant(root, mission_property::kMarkerId);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Vector3 ||
        variant->float_values.size() < 3) {
        return std::nullopt;
    }
    return MissionVec3{variant->float_values[0], variant->float_values[1],
                       variant->float_values[2]};
}

// Appends or bumps one census row; first-seen order is the row order.
void add_census_entry(std::vector<MissionClassCount> &census, std::string_view class_name) {
    for (MissionClassCount &row : census) {
        if (row.class_name == class_name) {
            ++row.count;
            return;
        }
    }
    census.push_back(MissionClassCount{std::string(class_name), 1});
}

// Typed CObjective fields: key plus the four event lists (docs sections 8.1
// and 8.2.1). Missing lists stay empty; nothing is invented.
MissionObjectiveFields decode_objective(const RawPropertyNode &root) {
    MissionObjectiveFields fields;
    fields.objective_key = optional_string(root, mission_property::kObjectiveKeyId);
    fields.add_tokens = token_list(root, mission_property::kObjectiveAddId);
    fields.complete_tokens = token_list(root, mission_property::kObjectiveCompleteId);
    fields.force_tokens = token_list(root, mission_property::kObjectiveForceId);
    fields.next_tokens = token_list(root, mission_property::kObjectiveNextId);
    return fields;
}

// Typed CTrigger fields: enable list, authored start-enabled flag and the
// action/event token lists (docs section 8.2.1). The start-enabled flag is
// nullopt unless the 0xee2cc81d variant is an integer.
MissionTriggerFields decode_trigger(const RawPropertyNode &root) {
    MissionTriggerFields fields;
    fields.enable_tokens = token_list(root, mission_property::kTriggerEnableId);
    if (const RawPropertyVariant *enabled =
            find_variant(root, mission_property::kTriggerStartEnabledId);
        enabled != nullptr && enabled->type == RawPropertyVariantType::Int32) {
        fields.starts_enabled = enabled->int32_value != 0;
    }
    fields.action_tokens = token_list(root, mission_property::kActionId);
    fields.event_tokens = token_list(root, mission_property::kEventId);
    return fields;
}

// Typed spawn point fields shared by agent and vehicle spawn points (docs
// section 2.8). The spawn trigger rule: empty list = present from level
// load; nonempty = deferred until one of those events fires.
MissionSpawnFields decode_spawn(const RawPropertyNode &root) {
    MissionSpawnFields fields;
    fields.template_reference = optional_string(root, mission_property::kSpawnTemplateId);
    fields.spawn_trigger_tokens = token_list(root, mission_property::kSpawnTriggerId);
    fields.deferred = !fields.spawn_trigger_tokens.empty();
    fields.road = optional_string(root, mission_property::kSpawnRoadId);
    fields.patrol_road = optional_string(root, mission_property::kSpawnPatrolRoadId);
    fields.spawned_tokens = token_list(root, mission_property::kSpawnSpawnedEventsId);
    fields.destroy_tokens = token_list(root, mission_property::kSpawnDestroyEventsId);
    fields.killed_tokens = token_list(root, mission_property::kSpawnKilledEventsId);
    return fields;
}

} // namespace

JCResult<MissionDefinition> jc_parse_mission(std::span<const std::uint8_t> bytes,
                                             std::string_view source) {
    auto parsed = raw_property_parse_root_list(bytes, source);
    if (!parsed.has_value()) {
        return JCResult<MissionDefinition>::err(std::move(parsed.error()));
    }

    MissionDefinition definition;
    definition.source = std::string(source);
    definition.roots = std::move(parsed.value());

    for (std::size_t index = 0; index < definition.roots.size(); ++index) {
        const RawPropertyNode &root = definition.roots[index];
        MissionObject object;
        object.root_index = index;

        if (const std::optional<std::string> class_name =
                optional_string(root, mission_property::kClassId)) {
            object.class_name = class_name;
        }
        object.level = optional_string(root, mission_property::kLevelId);
        object.display = optional_string(root, mission_property::kDisplayId);
        object.action_text = optional_string(root, mission_property::kActionId);
        object.event_text = optional_string(root, mission_property::kEventId);
        object.transform = decode_transform(root);
        object.marker = decode_marker(root);
        object.icon = optional_string(root, mission_property::kIconId);
        object.link = optional_string(root, mission_property::kLinkId);

        if (object.class_name.has_value()) {
            const std::string_view class_name = *object.class_name;
            if (class_name == kClassObjective) {
                object.objective = decode_objective(root);
            } else if (class_name == kClassTrigger) {
                object.trigger = decode_trigger(root);
            } else if (class_name == kClassAgentSpawnPoint ||
                       class_name == kClassVehicleSpawnPoint) {
                object.spawn = decode_spawn(root);
            }
            add_census_entry(definition.class_census, class_name);
        }

        definition.objects.push_back(std::move(object));
    }

    return JCResult<MissionDefinition>::ok(std::move(definition));
}

std::vector<std::size_t> MissionDefinition::objects_of_class(std::string_view class_name) const {
    std::vector<std::size_t> result;
    for (const MissionObject &object : objects) {
        if (object.class_name.has_value() && *object.class_name == class_name) {
            result.push_back(object.root_index);
        }
    }
    return result;
}

const MissionObject *MissionDefinition::find_objective(std::string_view objective_key) const {
    for (const MissionObject &object : objects) {
        if (!object.objective.has_value() || !object.objective->objective_key.has_value()) {
            continue;
        }
        if (*object.objective->objective_key == objective_key) {
            return &object;
        }
    }
    return nullptr;
}

} // namespace just_godot
