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
// Typed scope (this step). Only the well-documented A1M1 classes are decoded
// beyond the common fields: CObjective (objective key plus add/complete/force/
// next event lists), CTrigger (enable list, start-enabled flag, action/event
// token lists), the spawn points CAgentSpawnPoint/CVehicleSpawnPoint/
// CObjectSpawnPoint (transform, `.ee` template, spawn trigger, roads,
// spawned/destroy/killed event lists), CDialog (sound, start/finish/stop/
// abort/action token lists), CTimerObject (listened/fired/start-by-name
// tokens, delay, repeat), CMusicObject (asset, start, stop/switch), CRelay
// (in/out/extra enable/extra disable), CGuiCounterObject (target, add/remove
// events, complete, reset, enable union), CNamedPoint (W4.4: display name +
// Matrix4x3 translation), CTeleport (W5.3: event list, enabled flag, position),
// CGuiFMVObject (play/stop/skip and start/end event lists), CSequencerObject,
// CCyclical, CActionIcon, CDistanceTrigger, CDayCycle, CForcePulse,
// CRelationControl, CFactionRelationSetter, CGroupSpawner, CGrenadeManager,
// CCreationMsg, CGuiMapIcon, CItemDropHandler, CParticleObject, CDamageableObject
// and CSimpleRigidObject (W5.3 token/state lists). Every field not listed above
// keeps its objects raw: fields stay in the retained root tree and are never
// guessed into typed members (docs/implementation-plan.md section 13.1).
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

// CDialog fields (docs section 8.2). The sound id 0xa2731689 is shared with
// CMusicObject's asset (both name a sound/Sfx asset); the start id 0xb22eaffd
// is shared with CMusicObject's start list and the abort id 0x60470680 with
// CMusicObject's stop/switch list. The ids are the same hashes; the typed
// structs stay separate because the per-class meaning differs.
inline constexpr std::uint32_t kDialogSoundId = 0xA2731689u;  // sound asset name
inline constexpr std::uint32_t kDialogStartId = 0xB22EAFFDu;  // start tokens
inline constexpr std::uint32_t kDialogFinishId = 0x33D2C5F5u; // finish tokens
inline constexpr std::uint32_t kDialogStopId = 0xE6D85C43u;   // stop tokens
inline constexpr std::uint32_t kDialogAbortId = 0x60470680u;  // abort tokens
inline constexpr std::uint32_t kDialogActionId = 0xE9B2E8B7u; // action tokens

// CTimerObject fields (docs section 8.2). Delay is a Float32 (seconds) and
// repeat an Int32 flag; both stay undecoded when shipped with another type.
inline constexpr std::uint32_t kTimerListenId = 0xDB362651u;      // listened event
inline constexpr std::uint32_t kTimerFireId = 0x2B42CEE8u;        // fired event
inline constexpr std::uint32_t kTimerStartByNameId = 0xFF09AF02u; // start-by-name command
inline constexpr std::uint32_t kTimerDelayId = 0xEB84C689u;       // delay seconds (f32)
inline constexpr std::uint32_t kTimerRepeatId = 0xEFCECEE4u;      // repeat flag (i32)

// CMusicObject fields (docs section 8.2). Asset reuses kDialogSoundId
// (0xa2731689) and start reuses kDialogStartId (0xb22eaffd); the display name
// is the common kDisplayId (0xb8fbd88e) already decoded on MissionObject. Fade,
// volume and priority fields are deliberately not decoded (docs section 8.2 and
// implementation-plan.md section 8.1: original crossfade/volume semantics are
// unknown until decoded), so they stay raw in the retained tree.
inline constexpr std::uint32_t kMusicStopSwitchId = 0x60470680u; // stop/switch tokens

// CRelay fields (docs section 8.2.1). The two "extra" lists are the authored
// 0x39e82511 / 0x884ed8bb event lists; the runtime executes only in -> out.
inline constexpr std::uint32_t kRelayInId = 0x285A76D3u;           // in events
inline constexpr std::uint32_t kRelayOutId = 0x5A648587u;          // out events
inline constexpr std::uint32_t kRelayExtraEnableId = 0x39E82511u;  // extra enable list
inline constexpr std::uint32_t kRelayExtraDisableId = 0x884ED8BBu; // extra disable list

// CGuiCounterObject fields (docs section 8.2.1). Target is an Int32 count. The
// complete field is the deduplicated union of 0x36dc4813 and the common event
// id 0xcd4ec2fa (kEventId); the enable field is the deduplicated union of the
// trigger enable id 0xc9094354 (kTriggerEnableId) and 0x5a71c04d. The integer
// 0x77903d90 is deliberately not decoded (docs section 8.2.1 / jcause N9.9: it
// is 0 wherever 0x0ba4c1ac is the operative target).
inline constexpr std::uint32_t kCounterTargetId = 0x0BA4C1ACu;       // target count (i32)
inline constexpr std::uint32_t kCounterAddEventsId = 0xAD012E9Fu;    // add events
inline constexpr std::uint32_t kCounterRemoveEventsId = 0x5EA4AB77u; // remove events
inline constexpr std::uint32_t kCounterCompleteId = 0x36DC4813u;     // complete events (a)
inline constexpr std::uint32_t kCounterCompleteBId = 0xCD4EC2FAu; // complete events (b) == kEventId
inline constexpr std::uint32_t kCounterCompleteCId = 0xC5E891E0u; // complete events (c)
inline constexpr std::uint32_t kCounterResetId = 0x6F33B1D4u;     // reset events
inline constexpr std::uint32_t kCounterEnableBId =
    0x5A71C04Du; // enable union (b); (a) is kTriggerEnableId

// W5.3 per-class VM fields (docs section 8.2.1/8.3; ids evidenced by the
// shipped A1M1 objects and the jcause remaster decoders N2.6/N9.11/N9.12/
// N10.19). Every id below is read only from the class named in its comment;
// a wrongly typed variant stays raw in the retained tree.
//
// CTeleport (N2.6/N10.5): event list 0x52A130EB; enabled reuses the trigger
// start-enabled flag 0xEE2CC81D; the transform is the common 0x0ACAEFB1.
inline constexpr std::uint32_t kTeleportEventsId = 0x52A130EBu;
// CGuiFMVObject (N2.6): play 0xA21112EE, stop 0x334CECAC, start events
// 0x10CD1D6B, end events 0x235549F0, skip/stop event 0x884ED8BB, starts-enabled
// 0xEE2CC81D.
inline constexpr std::uint32_t kMoviePlayId = 0xA21112EEu;
inline constexpr std::uint32_t kMovieStopId = 0x334CECACu;
inline constexpr std::uint32_t kMovieStartEventsId = 0x10CD1D6Bu;
inline constexpr std::uint32_t kMovieEndEventsId = 0x235549F0u;
inline constexpr std::uint32_t kMovieSkipEventId = 0x884ED8BBu;
// CSequencerObject (N2.6/N9.12): start command 0xFF09AF02, events fired when
// the sequence ends 0xD8EA41E0, another event list 0xC0974A84, authored
// `.seq` file 0xEA402ACF.
inline constexpr std::uint32_t kSequencerStartId = 0xFF09AF02u;
inline constexpr std::uint32_t kSequencerEndEventsId = 0xD8EA41E0u;
inline constexpr std::uint32_t kSequencerEventsId = 0xC0974A84u;
inline constexpr std::uint32_t kSequencerFileId = 0xEA402ACFu;
// CCyclical (N9.11): advance/next event 0xDB9E820F, authored start index
// 0x525A07D4 (i32), loop flag 0xB1937830 (i32), stop/disable list 0xCD4EC2FA
// (the common event id), starts-enabled 0xEE2CC81D and the six entry slots in
// their evidenced fixed order.
inline constexpr std::uint32_t kCyclicalNextId = 0xDB9E820Fu;
inline constexpr std::uint32_t kCyclicalIndexId = 0x525A07D4u;
inline constexpr std::uint32_t kCyclicalFlagId = 0xB1937830u;
inline constexpr std::uint32_t kCyclicalStopId = 0xCD4EC2FAu; // the common event id
inline constexpr std::uint32_t kCyclicalEntryIds[6] = {
    0xA183A371u, 0xFD737A22u, 0x24E90E44u, 0x9C1AD7C3u, 0xFACC4D2Bu, 0xB0631E3Bu,
};
// CActionIcon (N10.19): show 0x39E82511 (alt 0x46C35D75), hide 0x884ED8BB,
// action token 0xDDC426CA.
inline constexpr std::uint32_t kActionIconShowId = 0x39E82511u;
inline constexpr std::uint32_t kActionIconShowAltId = 0x46C35D75u;
inline constexpr std::uint32_t kActionIconHideId = 0x884ED8BBu;
inline constexpr std::uint32_t kActionIconTokenId = 0xDDC426CAu;
// CDistanceTrigger: enable 0x39E82511, disable 0x884ED8BB, action 0x3C6FD3B1,
// linked object 0xC3A589BC, starts-enabled 0xEE2CC81D. W5.2 geometry/range
// fields (A1M1 root 952 `DTrigger_Sheldon`, the only shipped A1M1 instance):
// range 0x87F9D3FF (Float32 75), watched source 0xCF61424B ("rico_position"),
// reset/counterpart list 0xC840638C ("a1m1_fail_mission_dialogues_disable").
// The range is decoded as the distance value it carries; the comparison
// polarity and the reset list's meaning are native interpretations
// (mission_runtime.hpp).
inline constexpr std::uint32_t kDistanceEnableId = 0x39E82511u;
inline constexpr std::uint32_t kDistanceDisableId = 0x884ED8BBu;
inline constexpr std::uint32_t kDistanceActionId = 0x3C6FD3B1u;
inline constexpr std::uint32_t kDistanceLinkedObjectId = 0xC3A589BCu;
inline constexpr std::uint32_t kDistanceRangeId = 0x87F9D3FFu;   // Float32 range
inline constexpr std::uint32_t kDistanceWatchedId = 0xCF61424Bu; // watched source
inline constexpr std::uint32_t kDistanceResetId = 0xC840638Cu;   // reset tokens
// CDamageableObject / CSimpleRigidObject actor visibility lists (native
// interpretation, W5.3): hide 0x0DE66400, visibility 0x96190716. The
// CSimpleRigidObject show list is 0xB050349A (jcause mission.cpp kSimpleRigidShow,
// start_simple_rigid_token).
inline constexpr std::uint32_t kActorHideEventsId = 0x0DE66400u;
inline constexpr std::uint32_t kActorVisibilityEventsId = 0x96190716u;
inline constexpr std::uint32_t kActorShowEventsId = 0xB050349Au;
// CDayCycle event 0x5FAC4D4E; CForcePulse event 0xA2B6588C.
inline constexpr std::uint32_t kDayCycleEventId = 0x5FAC4D4Eu;
inline constexpr std::uint32_t kForcePulseEventId = 0xA2B6588Cu;
// CRelationControl start 0x13754E38, assure 0xD188B594; CFactionRelationSetter
// start 0x0DFA1F55.
inline constexpr std::uint32_t kRelationStartId = 0x13754E38u;
inline constexpr std::uint32_t kRelationAssureId = 0xD188B594u;
inline constexpr std::uint32_t kFactionRelationStartId = 0x0DFA1F55u;
// CGroupSpawner event ids (jcause mission.cpp:277 kGroupEnable 0xA929A733 and
// :276 kGroupDisable 0x0A109E9A; start_spawner_token consumes both). The air
// enter/exit lists (0x2FD7D6FF / 0xF065238C, mission.cpp:278-279) are decoded
// by the reference but not consumed by its runtime, so they stay raw here.
// CGrenadeManager enable 0x4BB13F7F / disable 0xC4FD1D2E; CCreationMsg fire
// list 0xA1290A9B; CGuiMapIcon event 0x884ED8BB; CItemDropHandler enable
// 0xC9094354 (the generic enable id).
inline constexpr std::uint32_t kGroupSpawnerEnableId = 0xA929A733u;
inline constexpr std::uint32_t kGroupSpawnerEventId = 0x0A109E9Au;
inline constexpr std::uint32_t kGrenadeEnableId = 0x4BB13F7Fu;
inline constexpr std::uint32_t kGrenadeDisableId = 0xC4FD1D2Eu;
inline constexpr std::uint32_t kCreationMsgFireId = 0xA1290A9Bu;
inline constexpr std::uint32_t kMapIconEventId = 0x884ED8BBu;
// CParticleObject event 0x9F65015D.
inline constexpr std::uint32_t kParticleEventId = 0x9F65015Du;

// CTimerObject alternate start list 0x64CCAD30 (jcause mission.cpp:139
// kTimerAltStart; merged into the start list only when it adds a new token).
inline constexpr std::uint32_t kTimerAltStartId = 0x64CCAD30u;

// CItemPickup field ids (jcause mission.cpp:179-187, guest CItemPickup
// deserializer 0x778840): model `.lod`, weapon/display name, pickup event list
// fired at pickup (guest 0x77a6ad), pickup-enabled flag and item type
// (1 weapon / 4 special key item). The transform is the common 0x0ACAEFB1.
inline constexpr std::uint32_t kItemPickupModelId = 0xC4C33843u;
inline constexpr std::uint32_t kItemPickupWeaponNameId = 0xEC164522u;
inline constexpr std::uint32_t kItemPickupSendOnPickupId = 0x1FBCF81Cu;
inline constexpr std::uint32_t kItemPickupEnabledId = 0x9A9D9A7Fu;
inline constexpr std::uint32_t kItemPickupTypeId = 0xAAE1437Bu;

// CTrain / CTrainWagon fields (jcause mission.cpp:191-210; ids evidenced by the
// shipped A2M12 "TrainManager" and A2M8 "CTrain1" records). Speed 0/1/2 and
// forward/backward/stop/reset are consumed commands; stopped is fired when the
// speed reaches zero. The wagon token names a wagon on its parent train.
inline constexpr std::uint32_t kTrainSpeed0Id = 0xB288E796u;
inline constexpr std::uint32_t kTrainSpeed1Id = 0xE223C34Cu;
inline constexpr std::uint32_t kTrainSpeed2Id = 0x1C2B74ABu;
inline constexpr std::uint32_t kTrainForwardId = 0x48F13AC0u;
inline constexpr std::uint32_t kTrainBackwardId = 0xC62028DEu;
inline constexpr std::uint32_t kTrainResetId = 0x86F942A1u;
inline constexpr std::uint32_t kTrainStopId = 0xEDA21733u;
inline constexpr std::uint32_t kTrainStoppedId = 0xE3E2D956u;
inline constexpr std::uint32_t kTrainSplineFileId = 0xDC9DBC54u;
inline constexpr std::uint32_t kTrainWagonTokenId = 0x8CD92036u;
inline constexpr std::uint32_t kTrainWagonArcId = 0xB5849867u;

// CSplineAnimation fields (jcause mission.cpp:211-226): start 0xDB8CB24A,
// speed1 0xEEAB4E29, speed0 0xFCB2C792, speed2 0x6CADA75B, abort 0x3E7F2ABE,
// end 0x84F825C5, spline file 0x892256FE. start/speed/abort are consumed
// commands; end is fired when the animation completes.
inline constexpr std::uint32_t kSplineAnimStartId = 0xDB8CB24Au;
inline constexpr std::uint32_t kSplineAnimSpeed1Id = 0xEEAB4E29u;
inline constexpr std::uint32_t kSplineAnimSpeed0Id = 0xFCB2C792u;
inline constexpr std::uint32_t kSplineAnimSpeed2Id = 0x6CADA75Bu;
inline constexpr std::uint32_t kSplineAnimAbortId = 0x3E7F2ABEu;
inline constexpr std::uint32_t kSplineAnimEndId = 0x84F825C5u;
inline constexpr std::uint32_t kSplineAnimFileId = 0x892256FEu;

// CCameraSequence fields (jcause mission.cpp:97-103, 1697-1727): the start
// token 0x1115F6A1 is consumed as a sequencer start, 0xE4059A5C / 0xEDF54CB3
// are the start/end event lists and 0x83726842 the authored float duration.
inline constexpr std::uint32_t kCameraSequenceStartId = 0x1115F6A1u;
inline constexpr std::uint32_t kCameraSequenceDurationId = 0x83726842u;
inline constexpr std::uint32_t kCameraSequenceStartEventsId = 0xE4059A5Cu;
inline constexpr std::uint32_t kCameraSequenceEndEventsId = 0xEDF54CB3u;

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

// Decoded CTrigger volume (W5.2): the common 0x0ACAEFB1 Matrix4x3 interpreted
// as an oriented box. Provenance: jcause N2.4 (docs/jc2026-remaster.md
// "Triggers.") and remaster/gameplay/mission.hpp: the three basis rows are the
// axes, their length is the DIAMETER (the `50m`/`200m`/`1000m` triggers have
// X/Z row lengths 100/400/2000), so half_extents = length(row) * 0.5, and the
// translation row (values 9..11) is the centre. No separate shape-kind variant
// is evidenced: every shipped CTrigger with a transform is this OBB.
struct MissionTriggerVolume {
    MissionVec3 centre{};
    MissionVec3 axis_x{1.0f, 0.0f, 0.0f};
    MissionVec3 axis_y{0.0f, 1.0f, 0.0f};
    MissionVec3 axis_z{0.0f, 0.0f, 1.0f};
    MissionVec3 half_extents{};
};

// Derives the OBB from a decoded Matrix4x3. Returns nullopt when any basis row
// is degenerate (length at or below MissionTransform::kMissionForwardMinLength):
// such a volume never contains a point, so it is not guessed into a shape.
std::optional<MissionTriggerVolume> mission_trigger_volume(const MissionTransform &transform);

// Typed CTrigger fields (docs section 8.2.1). `enable_tokens` is the 0xc9094354
// list; `starts_enabled` is the authored 0xee2cc81d flag (nullopt when the
// field is absent or not an integer); `action_tokens`/`event_tokens` are the
// common action/event command strings tokenized for this class. `volume` is
// the decoded geometry derived from the common transform (nullopt when the
// transform is absent or degenerate).
struct MissionTriggerFields {
    std::vector<std::string> enable_tokens;     // 0xC909 4354
    std::optional<bool> starts_enabled;         // 0xEE2C C81D
    std::vector<std::string> action_tokens;     // common action id
    std::vector<std::string> event_tokens;      // common event id (0xcd4ec2fa)
    std::optional<MissionTriggerVolume> volume; // common 0x0ACAEFB1 OBB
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

// Typed CDialog fields (docs section 8.2). `sound` is the `.sob` sound-object
// name (also the mission CSV text key). The runtime acts on start and finish
// (the two with a verified trigger path); stop, abort and action are decoded
// and kept for the report. Absent token lists stay empty; a wrongly typed
// variant is not coerced and stays raw.
struct MissionDialogFields {
    std::optional<std::string> sound;       // 0xA273 1689 text asset name
    std::vector<std::string> start_tokens;  // 0xB22E AFFD
    std::vector<std::string> finish_tokens; // 0x33D2 C5F5
    std::vector<std::string> stop_tokens;   // 0xE6D8 5C43
    std::vector<std::string> abort_tokens;  // 0x6047 0680
    std::vector<std::string> action_tokens; // 0xE9B2 E8B7
};

// Typed CTimerObject fields (docs section 8.2). `listen_tokens` are the events
// that start the timer (0xdb362651); `fire_tokens` the events it fires
// (0x2b42cee8); `start_by_name_tokens` the raw start-by-name command split into
// tokens (0xff09af02). `delay_seconds` decodes only from a Float32 variant and
// `repeat` only from an Int32 variant; either stays nullopt when absent or
// wrongly typed. Repeat is decoded but the runtime treats a timer as one-shot
// (docs section 8.3: "timers (delay/fire/repeat as one-shot)").
struct MissionTimerFields {
    std::vector<std::string> listen_tokens;        // 0xDB36 2651
    std::vector<std::string> fire_tokens;          // 0x2B42 CEE8
    std::vector<std::string> start_by_name_tokens; // 0xFF09 AF02
    // CGuiTimerWindow shares every timer id; 0xDB362651 is its stop list (not a
    // listen list) and 0x64CCAD30 its alternate start list, which the reference
    // skips for a GUI window (jcause mission.cpp:1218-1260).
    std::vector<std::string> stop_tokens; // CGuiTimerWindow only: 0xDB36 2651
    bool gui_window = false;              // typed from CGuiTimerWindow, not CTimerObject
    std::optional<float> delay_seconds;   // 0xEB84 C689 (f32)
    std::optional<bool> repeat;           // 0xEFCE CEE4 (i32 != 0)
};

// Typed CMusicObject fields (docs section 8.2). `asset` is the Sfx asset name
// (0xa2731689, the same id as CDialog sound); `start_tokens` select the asset
// (0xb22eaffd); `stop_switch_tokens` clear it when they name the active one
// (0x60470680). The display name is the common 0xb8fbd88e field already decoded
// on MissionObject::display. Fade/volume/priority are not decoded (left raw).
struct MissionMusicFields {
    std::optional<std::string> asset;            // 0xA273 1689 text asset name
    std::vector<std::string> start_tokens;       // 0xB22E AFFD
    std::vector<std::string> stop_switch_tokens; // 0x6047 0680
};

// Typed CRelay fields (docs section 8.2.1). `in_tokens` are the listened
// events (0x285a76d3) and `out_tokens` the fired events (0x5a648587); the
// runtime executes the in -> out rule once, gated by the relay enable state.
// `extra_enable_tokens` (0x39e82511) and `extra_disable_tokens` (0x884ed8bb)
// are the two further authored event lists, decoded and consumed as the relay
// enable/disable inputs (jcause N2.6). The authored start flag (0xee2cc81d) is
// not decoded for relays: the native state defaults to enabled.
struct MissionRelayFields {
    std::vector<std::string> in_tokens;            // 0x285A 76D3
    std::vector<std::string> out_tokens;           // 0x5A64 8587
    std::vector<std::string> extra_enable_tokens;  // 0x39E8 2511
    std::vector<std::string> extra_disable_tokens; // 0x884E D8BB
};

// Typed CGuiCounterObject fields (docs section 8.2.1). `target` is the Int32
// count at 0x0ba4c1ac. `add_events` (0xad012e9f) count up and `remove_events`
// (0x5ea4ab77) count down; the two lists are not interchangeable (jcause N9.9).
// `complete_events` is the deduplicated union of 0x36dc4813 and the common
// event id 0xcd4ec2fa; `reset_events` the 0x6f33b1d4 list; `enable_events` the
// deduplicated union of 0xc9094354 and 0x5a71c04d that arms a disabled counter.
struct MissionCounterFields {
    std::optional<std::int32_t> target;       // 0x0BA4 C1AC (i32)
    std::vector<std::string> add_events;      // 0xAD01 2E9F
    std::vector<std::string> remove_events;   // 0x5EA4 AB77
    std::vector<std::string> complete_events; // 0x36DC 4813 + 0xCD4E C2FA
    std::vector<std::string> reset_events;    // 0x6F33 B1D4
    std::vector<std::string> enable_events;   // 0xC909 4354 + 0x5A71 C04D
};

// Typed CTeleport fields (W5.3; docs section 8.2.1/8.3, jcause N2.6/N10.5).
// `event_tokens` is the 0x52A130EB list: a matching event fires the teleport
// once (idempotent, jcause start_teleport_token). `enabled` is the authored
// 0xEE2CC81D flag (default true, like jcause). `position` is the common
// Matrix4x3 translation when the object ships one; without a transform the
// teleport can never fire (no position to move to).
struct MissionTeleportFields {
    std::vector<std::string> event_tokens; // 0x52A1 30EB
    bool enabled = true;                   // 0xEE2C C81D != 0
    bool has_transform = false;            // common 0x0ACA EFB1 present and Matrix4x3
    MissionVec3 position{};                // transform translation (values 9..11)
};

// Typed CGuiFMVObject fields (W5.3; docs section 8.2.1/8.3, jcause N2.6).
// play 0xA21112EE queues the movie, stop 0x334CECAC / skip 0x884ED8BB end it;
// start 0x10CD1D6B / end 0x235549F0 event lists are produced when the movie
// starts/ends. `starts_enabled` is the authored 0xEE2CC81D flag.
struct MissionMovieFields {
    std::vector<std::string> play_tokens;        // 0xA211 12EE
    std::vector<std::string> stop_tokens;        // 0x334C ECAC
    std::vector<std::string> start_event_tokens; // 0x10CD 1D6B
    std::vector<std::string> end_event_tokens;   // 0x2355 49F0
    std::vector<std::string> skip_event_tokens;  // 0x884E D8BB
    bool starts_enabled = true;                  // 0xEE2C C81D
};

// Typed CSequencerObject fields (W5.3 disposition; docs section 8.3, jcause
// N2.6/N9.12). The `.seq` timeline runtime is W5.4; this VM records the start
// command and keeps the authored lists so the sequencer step can consume
// them. `start_tokens` is the 0xFF09AF02 command split into tokens.
struct MissionSequencerFields {
    std::vector<std::string> start_tokens;       // 0xFF09 AF02
    std::vector<std::string> start_event_tokens; // 0xC097 4A84
    std::vector<std::string> end_event_tokens;   // 0xD8EA 41E0
    std::optional<std::string> sequence_file;    // 0xEA40 2ACF
};

// Typed CCyclical fields (W5.3; docs section 8.3, jcause N9.11). An event
// cycler: the 0xDB9E820F advance token fires entries[cursor] and advances;
// 0xCD4EC2FA disables it. `loop_flag` (0xB1937830) selects wrap (nonzero) or
// stop at the end (native reading of jcause's documented opt-in semantics).
struct MissionCyclicalFields {
    std::vector<std::vector<std::string>> entries; // six slots, authored order
    std::vector<std::string> next_tokens;          // 0xDB9E 820F
    std::vector<std::string> stop_tokens;          // 0xCD4E C2FA
    bool starts_enabled = false;                   // 0xEE2C C81D
    std::int32_t start_index = 0;                  // 0x525A 07D4 (i32)
    std::int32_t loop_flag = 0;                    // 0xB193 7830 (i32)
};

// Typed CActionIcon fields (W5.3; docs section 8.2.1/8.3, jcause N10.19).
// show tokens 0x39E82511 + 0x46C35D75, hide 0x884ED8BB, action 0xDDC426CA.
struct MissionActionIconFields {
    std::vector<std::string> show_tokens;    // 0x39E8 2511 + 0x46C3 5D75
    std::vector<std::string> hide_tokens;    // 0x884E D8BB
    std::optional<std::string> action_token; // 0xDDC4 26CA (verbatim command text)
    std::vector<std::string> action_tokens;  // 0xDDC4 26CA split into tokens
};

// Typed CDistanceTrigger fields (docs section 8.3; W5.2 sampling). enable
// 0x39E82511, disable 0x884ED8BB, action 0x3C6FD3B1, linked object 0xC3A589BC,
// starts-enabled 0xEE2CC81D, range 0x87F9D3FF (Float32 metres; nullopt when the
// variant is absent or not Float32), watched 0xCF61424B (the source object the
// distance is measured against; A1M1 authors "rico_position") and reset tokens
// 0xC840638C (the counterpart list of the action; A1M1 authors the
// fail-dialogues disable).
struct MissionDistanceTriggerFields {
    std::vector<std::string> enable_tokens;   // 0x39E8 2511
    std::vector<std::string> disable_tokens;  // 0x884E D8BB
    std::vector<std::string> action_tokens;   // 0x3C6F D3B1
    std::optional<std::string> linked_object; // 0xC3A5 89BC
    std::optional<bool> starts_enabled;       // 0xEE2C C81D
    std::optional<float> range;               // 0x87F9 D3FF (f32 metres)
    std::optional<std::string> watched;       // 0xCF61 424B
    std::vector<std::string> reset_tokens;    // 0xC840 638C
};

// Actor visibility token lists on CDamageableObject / CSimpleRigidObject
// (W5.3 native interpretation: hide -> enable_actor false, visibility ->
// enable_actor true; a token in both lists is treated as hide).
struct MissionActorVisibilityFields {
    std::vector<std::string> hide_tokens;       // 0x0DE6 6400
    std::vector<std::string> visibility_tokens; // 0x9619 0716
    std::vector<std::string> show_tokens;       // 0xB050 349A (CSimpleRigidObject only)
};

// Typed CItemPickup fields (jcause mission.cpp:179-187; guest CItemPickup
// deserializer 0x778840). The pickup event list is fired by the world layer
// when the item is collected; this VM indexes it as a recognized class token
// (inert disposition: collection needs proximity, a world-layer concern).
struct MissionItemPickupFields {
    std::optional<std::string> model;        // 0xC4C3 3843 `.lod` reference
    std::optional<std::string> weapon_name;  // 0xEC16 4522
    std::vector<std::string> send_on_pickup; // 0x1FBC F81C events fired at pickup
    std::optional<bool> enabled;             // 0x9A9D 9A7F pickup-enabled flag
    std::optional<std::int32_t> type;        // 0xAAE1 437B (1 weapon / 4 key item)
};

// Typed CTrain fields (jcause mission.cpp:191-210 and start_train_token).
// Speed 0/1/2, forward/backward, stop and reset are consumed commands; the
// stopped token is fired when the speed reaches zero. Motion is world-layer.
struct MissionTrainFields {
    std::vector<std::string> speed0_tokens;   // 0xB288 E796
    std::vector<std::string> speed1_tokens;   // 0xE223 C34C
    std::vector<std::string> speed2_tokens;   // 0x1C2B 74AB
    std::vector<std::string> forward_tokens;  // 0x48F1 3AC0
    std::vector<std::string> backward_tokens; // 0xC620 28DE
    std::vector<std::string> stop_tokens;     // 0xEDA2 1733
    std::vector<std::string> stopped_tokens;  // 0xE3E2 D956 (fired)
    std::vector<std::string> reset_tokens;    // 0x86F9 42A1
    std::optional<std::string> spline_file;   // 0xDC9D BC54
};

// Typed CTrainWagon fields (jcause mission.cpp:191-210): the wagon token the
// train's speed tokens key and the authored arc offset (Float32).
struct MissionTrainWagonFields {
    std::optional<std::string> token; // 0x8CD9 2036
    std::optional<float> arc;         // 0xB584 9867 (f32)
};

// Typed CSplineAnimation fields (jcause mission.cpp:211-226 and
// start_spline_anim_token). Start/speed0/1/2 and abort are consumed commands;
// end is fired on completion. The spline file names the `.rds` path.
struct MissionSplineAnimationFields {
    std::optional<std::string> start_token;  // 0xDB8C B24A
    std::vector<std::string> speed0_tokens;  // 0xFCB2 C792
    std::optional<std::string> speed1_token; // 0xEEAB 4E29
    std::vector<std::string> speed2_tokens;  // 0x6CAD A75B
    std::vector<std::string> abort_tokens;   // 0x3E7F 2ABE
    std::vector<std::string> end_tokens;     // 0x84F8 25C5 (fired)
    std::optional<std::string> spline_file;  // 0x8922 56FE
};

// A decoded event list for classes whose VM meaning is a documented inert
// disposition in this seam (W5.3): the tokens are recognized and recorded,
// never invented into a runtime effect. `tokens` is the union of the class's
// decoded event lists in id order, de-duplicated.
struct MissionEventListFields {
    std::vector<std::string> tokens;
};

// Typed relation-control token lists (CRelationControl / CFactionRelationSetter;
// W5.3 inert disposition until the W6 faction model). `start_tokens` are the
// 0x13754E38 / 0x0DFA1F55 lists, `assure_tokens` the 0xD188B594 list.
struct MissionRelationFields {
    std::vector<std::string> start_tokens;
    std::vector<std::string> assure_tokens;
};

// Typed CNamedPoint fields (docs section 2.8; jcause remaster
// gameplay/mission.hpp MissionNamedPoint + mission.cpp CNamedPoint decode —
// the same matching rules are mirrored here). A1M1 ships 20 CNamedPoint
// roots; `m1_land_point` is the authored parachute landing position the
// original uses to place Rico on the beach (evidence, not a teleport). The
// shipped object carries the display name (kDisplayId 0xB8FBD88E) and a
// Matrix4x3 (kTransformId 0x0ACA EFB1); only the translation (values 9..11)
// is the point position. Provenance: decoded.
struct MissionNamedPoint {
    std::string name;             // kDisplayId text; the class name when absent
    MissionTransform transform{}; // the shipped 0x0ACA EFB1 Matrix4x3 (position = values 9..11)
    bool has_transform = false;   // false when the Matrix4x3 variant is absent or wrongly typed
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
    std::optional<MissionDialogFields> dialog;       // CDialog only
    std::optional<MissionTimerFields> timer;         // CTimerObject only
    std::optional<MissionMusicFields> music;         // CMusicObject only
    std::optional<MissionRelayFields> relay;         // CRelay only
    std::optional<MissionCounterFields> counter;     // CGuiCounterObject only
    std::optional<MissionNamedPoint> named_point;    // CNamedPoint only

    // W5.3 per-class VM fields (each comment names the owning class).
    std::optional<MissionTeleportFields> teleport;                // CTeleport
    std::optional<MissionMovieFields> movie;                      // CGuiFMVObject
    std::optional<MissionSequencerFields> sequencer;              // CSequencerObject
    std::optional<MissionCyclicalFields> cyclical;                // CCyclical
    std::optional<MissionActionIconFields> action_icon;           // CActionIcon
    std::optional<MissionDistanceTriggerFields> distance_trigger; // CDistanceTrigger
    std::optional<MissionActorVisibilityFields> actor_visibility; // CDamageableObject /
                                                                  // CSimpleRigidObject
    std::optional<MissionEventListFields> day_cycle;              // CDayCycle
    std::optional<MissionEventListFields> force_pulse;            // CForcePulse
    std::optional<MissionEventListFields> group_spawner;          // CGroupSpawner
    std::optional<MissionEventListFields> grenade_manager;        // CGrenadeManager
    std::optional<MissionEventListFields> creation_msg;           // CCreationMsg
    std::optional<MissionEventListFields> map_icon;               // CGuiMapIcon
    std::optional<MissionEventListFields> item_drop;              // CItemDropHandler
    std::optional<MissionEventListFields> particle;               // CParticleObject
    std::optional<MissionRelationFields> relation_control;        // CRelationControl
    std::optional<MissionRelationFields> faction_relation_setter; // CFactionRelationSetter
    std::optional<MissionItemPickupFields> item_pickup;           // CItemPickup
    std::optional<MissionTrainFields> train;                      // CTrain
    std::optional<MissionTrainWagonFields> train_wagon;           // CTrainWagon
    std::optional<MissionSplineAnimationFields> spline_animation; // CSplineAnimation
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
    // Every CNamedPoint in root order (W4.4; A1M1 ships 20). Deterministic:
    // same bytes -> same order; the census row counts the same roots.
    std::vector<MissionNamedPoint> named_points;
    std::string source;
    JCProvenance provenance = JCProvenance::decoded;

    // First named point whose name equals `name` (exact, case-sensitive);
    // nullptr when absent. Names are not guaranteed unique in shipped data
    // (the same holds for CInterestPoint in the jcause reference), so a
    // caller must state its tie-break; this returns the FIRST root-order hit.
    const MissionNamedPoint *find_named_point(std::string_view name) const;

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
