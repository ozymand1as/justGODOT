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
constexpr std::string_view kClassDialog = "CDialog";
constexpr std::string_view kClassTimerObject = "CTimerObject";
constexpr std::string_view kClassMusicObject = "CMusicObject";
constexpr std::string_view kClassRelay = "CRelay";
constexpr std::string_view kClassGuiCounterObject = "CGuiCounterObject";
constexpr std::string_view kClassCounter = "CCounter";
constexpr std::string_view kClassGuiTimerWindow = "CGuiTimerWindow";
constexpr std::string_view kClassNamedPoint = "CNamedPoint";
constexpr std::string_view kClassObjectSpawnPoint = "CObjectSpawnPoint";
constexpr std::string_view kClassTeleport = "CTeleport";
constexpr std::string_view kClassMovie = "CGuiFMVObject";
constexpr std::string_view kClassSequencer = "CSequencerObject";
constexpr std::string_view kClassCyclical = "CCyclical";
constexpr std::string_view kClassActionIcon = "CActionIcon";
constexpr std::string_view kClassDistanceTrigger = "CDistanceTrigger";
constexpr std::string_view kClassSimpleRigid = "CSimpleRigidObject";
constexpr std::string_view kClassDamageable = "CDamageableObject";
constexpr std::string_view kClassDayCycle = "CDayCycle";
constexpr std::string_view kClassForcePulse = "CForcePulse";
constexpr std::string_view kClassRelationControl = "CRelationControl";
constexpr std::string_view kClassFactionRelationSetter = "CFactionRelationSetter";
constexpr std::string_view kClassGroupSpawner = "CGroupSpawner";
constexpr std::string_view kClassGrenadeManager = "CGrenadeManager";
constexpr std::string_view kClassCreationMsg = "CCreationMsg";
constexpr std::string_view kClassMapIcon = "CGuiMapIcon";
constexpr std::string_view kClassItemDropHandler = "CItemDropHandler";
constexpr std::string_view kClassParticle = "CParticleObject";
constexpr std::string_view kClassItemPickup = "CItemPickup";
constexpr std::string_view kClassTrain = "CTrain";
constexpr std::string_view kClassTrainWagon = "CTrainWagon";
constexpr std::string_view kClassSplineAnimation = "CSplineAnimation";
constexpr std::string_view kClassCameraSequence = "CCameraSequence";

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

// Int32 payload at `id`, or nullopt when absent or not an integer. A wrongly
// typed variant is never coerced; it stays raw in the retained tree.
std::optional<std::int32_t> optional_int32(const RawPropertyNode &root, std::uint32_t id) {
    const RawPropertyVariant *variant = find_variant(root, id);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Int32) {
        return std::nullopt;
    }
    return variant->int32_value;
}

// Float32 payload at `id`, or nullopt when absent or not a float. A wrongly
// typed variant is never coerced; it stays raw in the retained tree.
std::optional<float> optional_float32(const RawPropertyNode &root, std::uint32_t id) {
    const RawPropertyVariant *variant = find_variant(root, id);
    if (variant == nullptr || variant->type != RawPropertyVariantType::Float32) {
        return std::nullopt;
    }
    return variant->float32_value;
}

// Appends every token of `extra` that is not already present in `base`,
// preserving first-seen order. Used for the documented deduplicated unions
// (counter complete and enable lists). The raw tree keeps each authored variant
// untouched either way; this only shapes the typed union member.
void append_unique(std::vector<std::string> &base, const std::vector<std::string> &extra) {
    for (const std::string &token : extra) {
        bool seen = false;
        for (const std::string &existing : base) {
            if (existing == token) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            base.push_back(token);
        }
    }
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
    // W5.2 geometry: the same common Matrix4x3 the object carries, interpreted
    // as the trigger OBB (row length is the diameter; jcause N2.4).
    if (const std::optional<MissionTransform> transform = decode_transform(root)) {
        fields.volume = mission_trigger_volume(*transform);
    }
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

// Typed CDialog fields (docs section 8.2). Sound is the `.sob` sound-object
// name; start/finish are the runtime-acted lists, stop/abort/action are decoded
// and kept for the report. Missing lists stay empty; nothing is invented.
MissionDialogFields decode_dialog(const RawPropertyNode &root) {
    MissionDialogFields fields;
    fields.sound = optional_string(root, mission_property::kDialogSoundId);
    fields.start_tokens = token_list(root, mission_property::kDialogStartId);
    fields.finish_tokens = token_list(root, mission_property::kDialogFinishId);
    fields.stop_tokens = token_list(root, mission_property::kDialogStopId);
    fields.abort_tokens = token_list(root, mission_property::kDialogAbortId);
    fields.action_tokens = token_list(root, mission_property::kDialogActionId);
    return fields;
}

// Typed CTimerObject fields (docs section 8.2). Delay decodes only from a
// Float32 and repeat only from an Int32; either stays nullopt when absent or
// wrongly typed. Repeat is decoded but the runtime treats the timer as
// one-shot (docs section 8.3).
MissionTimerFields decode_timer(const RawPropertyNode &root, bool gui_window) {
    MissionTimerFields fields;
    fields.gui_window = gui_window;
    // A GUI timer window shares every timer id: 0xdb362651 is its stop list,
    // not a listen list, and its command field 0xff09af02 starts it (jcause
    // mission.cpp:1218-1260).
    if (gui_window) {
        fields.stop_tokens = token_list(root, mission_property::kTimerListenId);
    } else {
        fields.listen_tokens = token_list(root, mission_property::kTimerListenId);
        // 0x64ccad30 is a second start list; merge only tokens the listen and
        // command fields do not already carry (reference rule, mission.cpp:1249).
        for (const std::string &token : token_list(root, mission_property::kTimerAltStartId)) {
            bool seen = false;
            for (const std::string &existing : fields.listen_tokens) {
                if (existing == token) {
                    seen = true;
                    break;
                }
            }
            for (const std::string &existing :
                 token_list(root, mission_property::kTimerStartByNameId)) {
                if (existing == token) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                fields.listen_tokens.push_back(token);
            }
        }
    }
    fields.fire_tokens = token_list(root, mission_property::kTimerFireId);
    fields.start_by_name_tokens = token_list(root, mission_property::kTimerStartByNameId);
    fields.delay_seconds = optional_float32(root, mission_property::kTimerDelayId);
    if (const std::optional<std::int32_t> repeat =
            optional_int32(root, mission_property::kTimerRepeatId)) {
        fields.repeat = *repeat != 0;
    }
    return fields;
}

// Typed CMusicObject fields (docs section 8.2). Asset reuses the dialog sound
// id and start reuses the dialog start id; the display name is the common
// 0xb8fbd88e field already on MissionObject::display. Fade/volume/priority are
// not decoded and stay raw.
MissionMusicFields decode_music(const RawPropertyNode &root) {
    MissionMusicFields fields;
    fields.asset = optional_string(root, mission_property::kDialogSoundId);
    fields.start_tokens = token_list(root, mission_property::kDialogStartId);
    fields.stop_switch_tokens = token_list(root, mission_property::kMusicStopSwitchId);
    return fields;
}

// Typed CRelay fields (docs section 8.2.1). In/out are the unambiguous
// listened/fired lists; the two extra lists are decoded and kept for the
// report. Missing lists stay empty.
MissionRelayFields decode_relay(const RawPropertyNode &root) {
    MissionRelayFields fields;
    fields.in_tokens = token_list(root, mission_property::kRelayInId);
    fields.out_tokens = token_list(root, mission_property::kRelayOutId);
    fields.extra_enable_tokens = token_list(root, mission_property::kRelayExtraEnableId);
    fields.extra_disable_tokens = token_list(root, mission_property::kRelayExtraDisableId);
    return fields;
}

// Typed CGuiCounterObject fields (docs section 8.2.1). Target decodes only from
// an Int32. Complete is the deduplicated union of 0x36dc4813 and the common
// event id; enable is the deduplicated union of the trigger enable id and
// 0x5a71c04d. Add and remove lists stay separate (not interchangeable). The
// integer 0x77903d90 is deliberately not decoded.
MissionCounterFields decode_counter(const RawPropertyNode &root) {
    MissionCounterFields fields;
    fields.target = optional_int32(root, mission_property::kCounterTargetId);
    fields.add_events = token_list(root, mission_property::kCounterAddEventsId);
    fields.remove_events = token_list(root, mission_property::kCounterRemoveEventsId);
    fields.complete_events = token_list(root, mission_property::kCounterCompleteId);
    append_unique(fields.complete_events, token_list(root, mission_property::kCounterCompleteBId));
    append_unique(fields.complete_events, token_list(root, mission_property::kCounterCompleteCId));
    fields.reset_events = token_list(root, mission_property::kCounterResetId);
    fields.enable_events = token_list(root, mission_property::kTriggerEnableId);
    append_unique(fields.enable_events, token_list(root, mission_property::kCounterEnableBId));
    return fields;
}

// W5.3 per-class VM decodes. Each reads only the ids documented in
// mission_reader.hpp for its class; absent or wrongly typed variants stay raw
// in the retained tree (never coerced).

// Int flag at `id` (nonzero = true); `fallback` when absent or not an Int32.
bool int_flag(const RawPropertyNode &root, std::uint32_t id, bool fallback) {
    const std::optional<std::int32_t> value = optional_int32(root, id);
    return value.has_value() ? *value != 0 : fallback;
}

// Union of several token lists in id order, de-duplicated (first-seen order).
std::vector<std::string> token_union(const RawPropertyNode &root,
                                     std::initializer_list<std::uint32_t> ids) {
    std::vector<std::string> tokens;
    for (const std::uint32_t id : ids) {
        append_unique(tokens, token_list(root, id));
    }
    return tokens;
}

MissionTeleportFields decode_teleport(const RawPropertyNode &root) {
    MissionTeleportFields fields;
    fields.event_tokens = token_list(root, mission_property::kTeleportEventsId);
    fields.enabled = int_flag(root, mission_property::kTriggerStartEnabledId, true);
    if (const std::optional<MissionTransform> transform = decode_transform(root)) {
        fields.has_transform = true;
        fields.position = transform->position;
    }
    return fields;
}

MissionMovieFields decode_movie(const RawPropertyNode &root) {
    MissionMovieFields fields;
    fields.play_tokens = token_list(root, mission_property::kMoviePlayId);
    fields.stop_tokens = token_list(root, mission_property::kMovieStopId);
    fields.start_event_tokens = token_list(root, mission_property::kMovieStartEventsId);
    fields.end_event_tokens = token_list(root, mission_property::kMovieEndEventsId);
    fields.skip_event_tokens = token_list(root, mission_property::kMovieSkipEventId);
    fields.starts_enabled = int_flag(root, mission_property::kTriggerStartEnabledId, true);
    return fields;
}

MissionSequencerFields decode_sequencer(const RawPropertyNode &root) {
    MissionSequencerFields fields;
    fields.start_tokens = token_list(root, mission_property::kSequencerStartId);
    fields.start_event_tokens = token_list(root, mission_property::kSequencerEventsId);
    fields.end_event_tokens = token_list(root, mission_property::kSequencerEndEventsId);
    fields.sequence_file = optional_string(root, mission_property::kSequencerFileId);
    return fields;
}

// CCameraSequence is decoded as a sequencer by the reference (mission.cpp:1697):
// 0x1115f6a1 is the start command, 0xe4059a5c / 0xedf54cb3 the start/end event
// lists. The authored float duration stays raw in this seam.
MissionSequencerFields decode_camera_sequence(const RawPropertyNode &root) {
    MissionSequencerFields fields;
    fields.start_tokens = token_list(root, mission_property::kCameraSequenceStartId);
    fields.start_event_tokens = token_list(root, mission_property::kCameraSequenceStartEventsId);
    fields.end_event_tokens = token_list(root, mission_property::kCameraSequenceEndEventsId);
    return fields;
}

MissionCyclicalFields decode_cyclical(const RawPropertyNode &root) {
    MissionCyclicalFields fields;
    for (const std::uint32_t id : mission_property::kCyclicalEntryIds) {
        std::vector<std::string> entry = token_list(root, id);
        if (!entry.empty()) {
            fields.entries.push_back(std::move(entry));
        }
    }
    fields.next_tokens = token_list(root, mission_property::kCyclicalNextId);
    fields.stop_tokens = token_list(root, mission_property::kCyclicalStopId);
    fields.starts_enabled = int_flag(root, mission_property::kTriggerStartEnabledId, false);
    fields.start_index = optional_int32(root, mission_property::kCyclicalIndexId).value_or(0);
    fields.loop_flag = optional_int32(root, mission_property::kCyclicalFlagId).value_or(0);
    return fields;
}

MissionActionIconFields decode_action_icon(const RawPropertyNode &root) {
    MissionActionIconFields fields;
    fields.show_tokens = token_union(
        root, {mission_property::kActionIconShowId, mission_property::kActionIconShowAltId});
    fields.hide_tokens = token_list(root, mission_property::kActionIconHideId);
    fields.action_token = optional_string(root, mission_property::kActionIconTokenId);
    if (fields.action_token.has_value()) {
        // The field is a command string: index and feed its tokens, not the
        // whole text (shipped A3M17 carries three tokens in one value).
        fields.action_tokens = raw_property_split_command(*fields.action_token);
    }
    return fields;
}

MissionDistanceTriggerFields decode_distance_trigger(const RawPropertyNode &root) {
    MissionDistanceTriggerFields fields;
    fields.enable_tokens = token_list(root, mission_property::kDistanceEnableId);
    fields.disable_tokens = token_list(root, mission_property::kDistanceDisableId);
    fields.action_tokens = token_list(root, mission_property::kDistanceActionId);
    fields.linked_object = optional_string(root, mission_property::kDistanceLinkedObjectId);
    if (const std::optional<std::int32_t> enabled =
            optional_int32(root, mission_property::kTriggerStartEnabledId)) {
        fields.starts_enabled = *enabled != 0;
    }
    // W5.2 range/source/reset fields: the range decodes only from a Float32
    // variant (A1M1 root 952 carries 75); the other two only from strings.
    if (const RawPropertyVariant *range = find_variant(root, mission_property::kDistanceRangeId);
        range != nullptr && range->type == RawPropertyVariantType::Float32) {
        fields.range = range->float32_value;
    }
    fields.watched = optional_string(root, mission_property::kDistanceWatchedId);
    fields.reset_tokens = token_list(root, mission_property::kDistanceResetId);
    return fields;
}

MissionActorVisibilityFields decode_actor_visibility(const RawPropertyNode &root,
                                                     bool include_show) {
    MissionActorVisibilityFields fields;
    fields.hide_tokens = token_list(root, mission_property::kActorHideEventsId);
    fields.visibility_tokens = token_list(root, mission_property::kActorVisibilityEventsId);
    if (include_show) {
        // CSimpleRigidObject only (jcause kSimpleRigidShow, start_simple_rigid_token).
        fields.show_tokens = token_list(root, mission_property::kActorShowEventsId);
    }
    return fields;
}

MissionItemPickupFields decode_item_pickup(const RawPropertyNode &root) {
    MissionItemPickupFields fields;
    fields.model = optional_string(root, mission_property::kItemPickupModelId);
    fields.weapon_name = optional_string(root, mission_property::kItemPickupWeaponNameId);
    fields.send_on_pickup = token_list(root, mission_property::kItemPickupSendOnPickupId);
    if (const std::optional<std::int32_t> enabled =
            optional_int32(root, mission_property::kItemPickupEnabledId)) {
        fields.enabled = *enabled != 0;
    }
    fields.type = optional_int32(root, mission_property::kItemPickupTypeId);
    return fields;
}

MissionTrainFields decode_train(const RawPropertyNode &root) {
    MissionTrainFields fields;
    fields.speed0_tokens = token_list(root, mission_property::kTrainSpeed0Id);
    fields.speed1_tokens = token_list(root, mission_property::kTrainSpeed1Id);
    fields.speed2_tokens = token_list(root, mission_property::kTrainSpeed2Id);
    fields.forward_tokens = token_list(root, mission_property::kTrainForwardId);
    fields.backward_tokens = token_list(root, mission_property::kTrainBackwardId);
    fields.stop_tokens = token_list(root, mission_property::kTrainStopId);
    fields.stopped_tokens = token_list(root, mission_property::kTrainStoppedId);
    fields.reset_tokens = token_list(root, mission_property::kTrainResetId);
    fields.spline_file = optional_string(root, mission_property::kTrainSplineFileId);
    return fields;
}

MissionTrainWagonFields decode_train_wagon(const RawPropertyNode &root) {
    MissionTrainWagonFields fields;
    fields.token = optional_string(root, mission_property::kTrainWagonTokenId);
    fields.arc = optional_float32(root, mission_property::kTrainWagonArcId);
    return fields;
}

MissionSplineAnimationFields decode_spline_animation(const RawPropertyNode &root) {
    MissionSplineAnimationFields fields;
    fields.start_token = optional_string(root, mission_property::kSplineAnimStartId);
    fields.speed0_tokens = token_list(root, mission_property::kSplineAnimSpeed0Id);
    fields.speed1_token = optional_string(root, mission_property::kSplineAnimSpeed1Id);
    fields.speed2_tokens = token_list(root, mission_property::kSplineAnimSpeed2Id);
    fields.abort_tokens = token_list(root, mission_property::kSplineAnimAbortId);
    fields.end_tokens = token_list(root, mission_property::kSplineAnimEndId);
    fields.spline_file = optional_string(root, mission_property::kSplineAnimFileId);
    return fields;
}

MissionEventListFields decode_event_union(const RawPropertyNode &root,
                                          std::initializer_list<std::uint32_t> ids) {
    return MissionEventListFields{token_union(root, ids)};
}

MissionRelationFields decode_relation(const RawPropertyNode &root, std::uint32_t start_id) {
    MissionRelationFields fields;
    fields.start_tokens = token_list(root, start_id);
    fields.assure_tokens = token_list(root, mission_property::kRelationAssureId);
    return fields;
}

// Typed CNamedPoint fields (W4.4; docs section 2.8). Mirrors the jcause
// remaster's mission.cpp CNamedPoint decode exactly: the display name comes
// from the common kDisplayId (0xB8FBD88E) string variant and the position is
// the kTransformId (0x0ACA EFB1) Matrix4x3 translation (values 9..11, via
// decode_transform); an absent display name falls back to the class name, and
// a missing/wrongly typed Matrix4x3 leaves has_transform false (the shipped
// floats stay raw in the retained tree either way).
MissionNamedPoint decode_named_point(const RawPropertyNode &root, std::string_view class_name) {
    MissionNamedPoint point;
    point.name = optional_string(root, mission_property::kDisplayId).value_or(std::string());
    if (point.name.empty()) {
        point.name = std::string(class_name);
    }
    if (const std::optional<MissionTransform> transform = decode_transform(root)) {
        point.transform = *transform;
        point.has_transform = true;
    }
    return point;
}

} // namespace

std::optional<MissionTriggerVolume> mission_trigger_volume(const MissionTransform &transform) {
    MissionTriggerVolume volume;
    volume.centre = transform.position;
    MissionVec3 *const axes[3] = {&volume.axis_x, &volume.axis_y, &volume.axis_z};
    float *const extents[3] = {&volume.half_extents.x, &volume.half_extents.y,
                               &volume.half_extents.z};
    for (int row = 0; row < 3; ++row) {
        const float x = transform.values[3 * row + 0];
        const float y = transform.values[3 * row + 1];
        const float z = transform.values[3 * row + 2];
        const float length = std::sqrt(x * x + y * y + z * z);
        if (length <= MissionTransform::kMissionForwardMinLength) {
            return std::nullopt; // degenerate row: never inside, never guessed
        }
        *axes[row] = MissionVec3{x / length, y / length, z / length};
        *extents[row] = length * 0.5f;
    }
    return volume;
}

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
            } else if (class_name == kClassDialog) {
                object.dialog = decode_dialog(root);
            } else if (class_name == kClassTimerObject) {
                object.timer = decode_timer(root, false);
            } else if (class_name == kClassGuiTimerWindow) {
                object.timer = decode_timer(root, true);
            } else if (class_name == kClassMusicObject) {
                object.music = decode_music(root);
            } else if (class_name == kClassRelay) {
                object.relay = decode_relay(root);
            } else if (class_name == kClassGuiCounterObject || class_name == kClassCounter) {
                object.counter = decode_counter(root);
            } else if (class_name == kClassNamedPoint) {
                object.named_point = decode_named_point(root, class_name);
                definition.named_points.push_back(*object.named_point);
            } else if (class_name == kClassObjectSpawnPoint) {
                object.spawn = decode_spawn(root); // same decoded ids as agent/vehicle
            } else if (class_name == kClassTeleport) {
                object.teleport = decode_teleport(root);
            } else if (class_name == kClassMovie) {
                object.movie = decode_movie(root);
            } else if (class_name == kClassSequencer) {
                object.sequencer = decode_sequencer(root);
            } else if (class_name == kClassCyclical) {
                object.cyclical = decode_cyclical(root);
            } else if (class_name == kClassActionIcon) {
                object.action_icon = decode_action_icon(root);
            } else if (class_name == kClassDistanceTrigger) {
                object.distance_trigger = decode_distance_trigger(root);
            } else if (class_name == kClassSimpleRigid) {
                object.actor_visibility = decode_actor_visibility(root, true);
            } else if (class_name == kClassDamageable) {
                object.actor_visibility = decode_actor_visibility(root, false);
            } else if (class_name == kClassDayCycle) {
                object.day_cycle = decode_event_union(root, {mission_property::kDayCycleEventId});
            } else if (class_name == kClassForcePulse) {
                object.force_pulse =
                    decode_event_union(root, {mission_property::kForcePulseEventId});
            } else if (class_name == kClassRelationControl) {
                object.relation_control = decode_relation(root, mission_property::kRelationStartId);
            } else if (class_name == kClassFactionRelationSetter) {
                object.faction_relation_setter =
                    decode_relation(root, mission_property::kFactionRelationStartId);
            } else if (class_name == kClassGroupSpawner) {
                object.group_spawner =
                    decode_event_union(root, {mission_property::kGroupSpawnerEnableId,
                                              mission_property::kGroupSpawnerEventId});
            } else if (class_name == kClassGrenadeManager) {
                object.grenade_manager =
                    decode_event_union(root, {mission_property::kGrenadeEnableId,
                                              mission_property::kGrenadeDisableId});
            } else if (class_name == kClassCreationMsg) {
                object.creation_msg =
                    decode_event_union(root, {mission_property::kCreationMsgFireId});
            } else if (class_name == kClassMapIcon) {
                object.map_icon = decode_event_union(root, {mission_property::kMapIconEventId});
            } else if (class_name == kClassItemDropHandler) {
                object.item_drop = decode_event_union(root, {mission_property::kTriggerEnableId});
            } else if (class_name == kClassParticle) {
                object.particle = decode_event_union(root, {mission_property::kParticleEventId});
            } else if (class_name == kClassItemPickup) {
                object.item_pickup = decode_item_pickup(root);
            } else if (class_name == kClassTrain) {
                object.train = decode_train(root);
            } else if (class_name == kClassTrainWagon) {
                object.train_wagon = decode_train_wagon(root);
            } else if (class_name == kClassSplineAnimation) {
                object.spline_animation = decode_spline_animation(root);
            } else if (class_name == kClassCameraSequence) {
                object.sequencer = decode_camera_sequence(root);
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

const MissionNamedPoint *MissionDefinition::find_named_point(std::string_view name) const {
    for (const MissionNamedPoint &point : named_points) {
        if (point.name == name) {
            return &point;
        }
    }
    return nullptr;
}

} // namespace just_godot
