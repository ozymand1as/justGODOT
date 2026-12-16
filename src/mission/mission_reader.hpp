#pragma once

#include "archive/raw_property_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// Mission definition reader (docs/decoding-reference.md sections 8.1, 8.2.1
// and 2.8; docs/implementation-plan.md sections 3.2, 6.3 and M6).
//
// A mission `.bl` is a Raw Property payload: a list of root nodes consumed
// until EOF. This reader parses it with the archive-layer Raw Property reader
// (jc_parse_root_list) and then interprets each root into a typed mission
// object. It is pure CPU: no Godot types, no engine state, no hidden globals.
//
// Class typing. Every root is typed by its `class` hashed variant
// (id kClassId, docs section 8.1 "class"); the variant is a string whose text
// is the class name (CTrigger, CObjective, CAgentSpawnPoint,
// CVehicleSpawnPoint, ...). The field lives in the root's subtree, so every
// lookup is recursive (current node, then named children, then hashed
// children, depth-first) exactly like the Raw Property recursive lookups.
// Roots without a class variant are preserved as untyped objects; in the
// shipped A1M1 mission these are `inst` tag stub roots.
//
// Typed scope (this step). Only the core A1M1 classes are decoded beyond the
// common fields: CObjective (objective key plus add/complete/force/next
// event lists), CTrigger (enable list, start-enabled flag, action/event
// token lists) and the spawn points CAgentSpawnPoint/CVehicleSpawnPoint
// (transform, `.ee` template, spawn trigger, roads, spawned/destroy/killed
// event lists). Dialog, timer, music, relay, counter, cyclical, sequencer,
// teleport, particle and every other class keep their objects raw: their
// fields stay in the retained root tree and are never guessed into typed
// members (docs/implementation-plan.md section 13.1).
//
// Common fields. The section 8.1 core ids are decoded for every object when
// the hashed variant is present with the documented variant type:
// transform (Matrix4x3), level, display, class, action, event (strings),
// marker (Vector3), icon and link (strings). A variant of an unexpected type
// is not coerced; it stays raw in the retained tree.
//
// Raw retention. MissionDefinition keeps the complete parsed root tree, so
// every no-value entry, tag, named entry, unknown hashed id and undecoded
// field survives byte-for-byte; typed members are an interpretation layered
// over it, never a replacement. Hash ids stay numeric.
//
// Caps and bounds come from the Raw Property reader (node depth, string and
// array limits, structured malformed/unsupported errors with source offset
// and reason). This layer allocates only from already-parsed data.

// Section 8.1/2.8 hashed property ids, decimal and hex as documented. The
// names are not stored in the files; the ids are hashes of the original
// property names and stay numeric everywhere (docs section 1.3).
namespace mission_property {

// Common core ids (docs section 8.1).
inline constexpr std::uint32_t kTransformId = 181071793;          // 0x0ACA EFB1, Matrix4x3
inline constexpr std::uint32_t kLevelId = 1803395037;             // 0x6B7D 9FDD
inline constexpr std::uint32_t kDisplayId = 3103512718;           // 0xB8FB D88E
inline constexpr std::uint32_t kClassId = 4019264788;             // 0xEF91 1D14
inline constexpr std::uint32_t kActionId = 4131874686;            // 0xF647 677E
inline constexpr std::uint32_t kEventId = 3444491002;             // 0xCD4E C2FA
inline constexpr std::uint32_t kObjectiveKeyId = 2804470155;      // 0xA728 D18B
inline constexpr std::uint32_t kObjectiveAddId = 3089924544;      // 0xB82C 81C0
inline constexpr std::uint32_t kObjectiveCompleteId = 1590075717; // 0x5EC6 A145
inline constexpr std::uint32_t kMarkerId = 3475199520;            // 0xCF23 5620, Vector3
inline constexpr std::uint32_t kIconId = 2995049322;              // 0xB284 D36A
inline constexpr std::uint32_t kLinkId = 3282405820;              // 0xC3A5 89BC

// CObjective extra event lists (docs section 8.2.1).
inline constexpr std::uint32_t kObjectiveForceId = 0x20200F3Eu; // 538971966
inline constexpr std::uint32_t kObjectiveNextId = 0x43677192u;  // 1130852754

// CTrigger gating (docs section 8.2.1). The action/event token lists use the
// common kActionId/kEventId fields (0xcd4ec2fa family).
inline constexpr std::uint32_t kTriggerEnableId = 0xC9094354u;       // 3372827476
inline constexpr std::uint32_t kTriggerStartEnabledId = 0xEE2CC81Du; // 3995912221

// Spawn point fields (docs section 2.8). Level, display, class and transform
// reuse the common ids above (0x6b7d9fdd, 0xb8fbd88e, 0xef911d14,
// 0x0acaefb1).
inline constexpr std::uint32_t kSpawnTemplateId = 0x8EB5AFF2u;      // `.ee` template
inline constexpr std::uint32_t kSpawnTriggerId = 0x6D9A2C64u;       // spawn/deferred event
inline constexpr std::uint32_t kSpawnRoadId = 0x656F71ECu;          // road
inline constexpr std::uint32_t kSpawnPatrolRoadId = 0x21E6CCEDu;    // patrol road
inline constexpr std::uint32_t kSpawnSpawnedEventsId = 0x53D9223Du; // spawned events
inline constexpr std::uint32_t kSpawnDestroyEventsId = 0x3E760696u; // destroy/explode events
inline constexpr std::uint32_t kSpawnKilledEventsId = 0x606AD651u;  // killed/done events

} // namespace mission_property

// A 3-component float position/direction in decoded space.
struct MissionVec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// Decoded Matrix4x3 spawn transform (docs sections 2.8 and 1.3 matrix
// warning). `values` keeps all 12 floats in shipped order; the derived
// members apply the class-specific spawn interpretation and nothing else:
// position = values 9..11, forward = normalize(values 0..2),
// yaw = atan2(forward.x, forward.z). A degenerate forward row (length at or
// below kMissionForwardMinLength) is not guessed: forward stays zero and
// yaw stays zero while `values` still carries the shipped floats.
struct MissionTransform {
    static inline constexpr float kMissionForwardMinLength = 1e-6f;

    std::array<float, 12> values{}; // all 12 floats in shipped order
    MissionVec3 position{};         // values 9..11
    MissionVec3 forward{};          // normalize(values 0..2); zero when degenerate
    float yaw = 0.0f;               // atan2(forward.x, forward.z); 0 when degenerate
};

// Typed CObjective fields (docs sections 8.1 and 8.2.1). Event lists are
// command strings split on space, tab, CR and LF (raw_property_split_command);
// authored order is preserved and empty lists stay empty.
struct MissionObjectiveFields {
    std::optional<std::string> objective_key; // 0xA728 D18B text key
    std::vector<std::string> add_tokens;      // 0xB82C 81C0
    std::vector<std::string> complete_tokens; // 0x5EC6 A145
    std::vector<std::string> force_tokens;    // 0x2020 0F3E (opt-in extras)
    std::vector<std::string> next_tokens;     // 0x4367 7192 (opt-in extras)
};

// Typed CTrigger fields (docs section 8.2.1). `enable_tokens` is the 0xc9094354
// list; `starts_enabled` is the authored 0xee2cc81d flag (nullopt when the
// field is absent or not an integer); `action_tokens`/`event_tokens` are the
// common action/event command strings tokenized for this class.
struct MissionTriggerFields {
    std::vector<std::string> enable_tokens; // 0xC909 4354
    std::optional<bool> starts_enabled;     // 0xEE2C C81D
    std::vector<std::string> action_tokens; // common action id
    std::vector<std::string> event_tokens;  // common event id (0xcd4ec2fa)
};

// Typed spawn point fields shared by CAgentSpawnPoint and CVehicleSpawnPoint
// (docs section 2.8). `spawn_trigger_tokens` is the 0x6d9a2c64 event list:
// empty means the actor is present from level load; nonempty means it is
// deferred until one of those events fires (`deferred` records that rule).
// `road`/`patrol_road` keep their authored strings verbatim (the `key=value`
// syntax inside them is not decoded here). spawned/destroy/killed are
// command-string token lists.
struct MissionSpawnFields {
    std::optional<std::string> template_reference; // 0x8EB5 AFF2 `.ee`
    std::vector<std::string> spawn_trigger_tokens; // 0x6D9A 2C64
    bool deferred = false;                         // !spawn_trigger_tokens.empty()
    std::optional<std::string> road;               // 0x656F 71EC
    std::optional<std::string> patrol_road;        // 0x21E6 CCED
    std::vector<std::string> spawned_tokens;       // 0x53D9 223D
    std::vector<std::string> destroy_tokens;       // 0x3E76 0696
    std::vector<std::string> killed_tokens;        // 0x606A D651
};

// One decoded mission object. Exactly one MissionObject exists per Raw
// Property root, in root order (`root_index` addresses both
// MissionDefinition::roots and MissionDefinition::objects). Typed per-class
// members are populated only for the core classes named in their comments;
// every other class — and every undecoded field — remains raw in the
// retained root tree.
struct MissionObject {
    std::size_t root_index = 0;

    // Class typing (docs section 8.1): the kClassId string variant, found
    // recursively in the root's subtree. nullopt for untyped roots (the
    // shipped `inst` stub roots).
    std::optional<std::string> class_name;

    // Common core fields (docs section 8.1), decoded for every class when
    // present with the documented type; otherwise nullopt and raw.
    std::optional<std::string> level;
    std::optional<std::string> display;
    std::optional<std::string> action_text;    // raw action string
    std::optional<std::string> event_text;     // raw event string
    std::optional<MissionTransform> transform; // Matrix4x3
    std::optional<MissionVec3> marker;         // Vector3 position
    std::optional<std::string> icon;
    std::optional<std::string> link;

    // Core-class typed fields.
    std::optional<MissionObjectiveFields> objective; // CObjective only
    std::optional<MissionTriggerFields> trigger;     // CTrigger only
    std::optional<MissionSpawnFields> spawn;         // CAgentSpawnPoint /
                                                     // CVehicleSpawnPoint only
};

// One class census row: a class name and the number of roots typed with it.
struct MissionClassCount {
    std::string class_name;
    std::size_t count = 0;
};

// Immutable decoded mission definition (docs/implementation-plan.md 6.3).
// `roots` retains the complete parsed Raw Property tree (the raw remainder of
// every object); `objects` interprets the core fields on top of it;
// `class_census` counts typed roots in first-seen order (docs section 8.1
// census). `source` labels errors and provenance; parsed shipped data is
// labeled decoded.
struct MissionDefinition {
    std::vector<RawPropertyNode> roots;
    std::vector<MissionObject> objects; // one per root, same order
    std::vector<MissionClassCount> class_census;
    std::string source;
    JCProvenance provenance = JCProvenance::decoded;

    // Indices of objects whose class field equals `class_name`, in root
    // order; empty when the class is absent. Linear scan, deterministic.
    std::vector<std::size_t> objects_of_class(std::string_view class_name) const;

    // First object whose CObjective key equals `objective_key` (exact,
    // case-sensitive); nullptr when no typed objective carries the key.
    const MissionObject *find_objective(std::string_view objective_key) const;
};

// Parses a complete mission `.bl` payload. Inputs: `bytes` is the whole
// Raw Property payload, `source` labels errors (byte offsets are into
// `bytes`). Outputs: on success a MissionDefinition with one object per root
// and the retained raw tree; an empty input yields an empty definition.
// Errors: any malformed/unsupported Raw Property error from the underlying
// reader (truncation, bad section/variant types, cap violations), reported
// with the same source label and offset; nothing is returned on failure.
JCResult<MissionDefinition> jc_parse_mission(std::span<const std::uint8_t> bytes,
                                             std::string_view source = "mission");

} // namespace just_godot
