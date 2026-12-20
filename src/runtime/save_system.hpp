#pragma once
#include "core/jc_error.hpp"
#include "mission/mission_checkpoint.hpp" // mission-flow checkpoint blob capacity (W5.5)
#include "physics/ragdoll.hpp" // ragdoll warm-state record payload size (step 4 remainder)
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
namespace just_godot {
// ---------------------------------------------------------------------------
// Save system — docs/next-steps.md step 11 (SAVES + CHECKPOINTS, M12): the
// pure-C++, deterministic, engine-independent capture/serialize/validate/
// restore seam for the versioned native save/checkpoint format.
//
// Provenance (docs/implementation-plan.md section 1.3):
//  - The FORMAT ITSELF is a NATIVE REIMPLEMENTATION (labelled "native"): a
//    clean versioned container (small header + bounded little-endian records +
//    payload hash). The native remaster save format is named `JC26SAVE` in
//    docs/decoding-reference.md section 8.3 ("a native remaster format,
//    separate from the original game's JCSaves.sav"), but its byte layout is
//    NOT decoded anywhere in this repository, so byte-identity with the
//    original native v1 save layout is a documented FIDELITY TARGET, not a
//    claim: this seam defines the versioned format cleanly and never
//    fabricates a v1 layout.
//  - The ORIGINAL `JCSaves.sav` (profile chunk 0x4000, slot n at
//    n*0x14000+0x4000) is a DIFFERENT format (decoding-reference 13.18,
//    implementation-plan 10.11). This seam does NOT reinterpret it.
//  - The RECORD SET is synthetic in this increment: mission cursor, player
//    health/armour/ammo/weapon, spawn mask, agents/vehicles by stable index,
//    RNG state and checkpoint request records, typed as plain data. Hooking
//    the real player/physics/mission/actor systems into the record set is a
//    later integration (DEFERRED, docs/next-steps.md step 11); nothing here
//    claims decoded game-state parity.
//  - Checkpoint content model per docs/next-steps.md step 11: mission
//    cursors, player state, spawn masks, agents/vehicles by stable index,
//    AI/RNG/route state, checkpoint requests. Immediate vs delayed checkpoint
//    requests remain DISTINCT record kinds (kinds checkpoint_immediate /
//    checkpoint_delayed); fixed-step servicing of the recorded checkpoint
//    requests (the step-2 consumer sink) is a labelled native policy and a
//    separate DEFERRED service.
//
// Layering:
//  - Lives in src/runtime (jc_runtime) like the other seams (spawn_sink.hpp,
//    world_command_realizer.hpp): it is a runtime service seam composing
//    plain state records, with no dependency beyond jc_core (JCResult/
//    JCError). src/assets would be a wrong fit: it holds asset decoders over
//    shipped bytes, and this seam decodes no asset content.
//  - No Godot types, no wall clock, no randomness, no hidden globals, no
//    map-iteration-order dependence. Serialization is bit-exact: fixed
//    little-endian field order, floats by IEEE-754 bit pattern. Identical
//    record sets produce identical bytes and identical payload hashes.
//
// Format (all integers little-endian, header 32 bytes):
//   offset  size  field
//   0       4     magic "JCSV" (0x5653434A stored little-endian)
//   4       2     format_version (kSaveFormatVersion)
//   6       2     header_size (kSaveHeaderSize)
//   8       4     backend_id (kSaveBackendNative = 1; cross-backend
//                 restores fail closed with a named reason)
//   12      4     record_count (bounded by kSaveMaxRecordCount)
//   16      4     payload_size (bytes after the header; bounded by
//                 kSaveMaxPayloadSize)
//   20      8     payload_hash (FNV-1a over the payload bytes)
//   28      4     reserved (must be 0)
//   Payload = record_count records, each:
//     kind (u16) + schema_version (u16) + stable_id (u32) + payload_size
//     (u16) + payload bytes. The record walk must consume the payload
//     exactly: a record past the end is truncation; records ending before
//     the payload end are trailing bytes. Both reject before mutation.
//
// Checkpoint schema versioning: every record kind carries its OWN
// schema_version, appended independently of the format version and of other
// kinds' schemas. A reader accepts every schema version it knows for a kind
// (up to jc_record_kind_latest_schema_version), so old checkpoint schemas
// stay readable after new ones are appended. Checkpoint kinds start at v1
// (checkpoint_id only) and are at v2 (checkpoint_id + mission_tick) here;
// serialization writes the latest version.
//
// Validation first (before ANY state mutation): jc_deserialize_state_records
// validates the raw bytes end-to-end (magic, versions, truncation, excessive
// counts/sizes, hash, per-record kind/schema/size, duplicate identities,
// non-finite floats, trailing bytes) and only then produces records; a
// failure returns a JCError whose reason is the named
// JCStateValidationError and leaves every caller-visible state untouched.
// jc_apply_state_restore adds the restore gate (DEFAULT-OFF) and applies the
// decoded set to the target atomically: any failure (including a refused,
// unrequested restore) leaves the target untouched.
// ---------------------------------------------------------------------------
// Versioned-format constants (public so tooling/tests can inspect and build
// conforming buffers; the serializer/validator are the only writers).
inline constexpr std::uint32_t kSaveMagic = 0x5653434Au; // "JCSV"
inline constexpr std::uint16_t kSaveFormatVersion = 1;
inline constexpr std::uint16_t kSaveHeaderSize = 32;
// Backend labels. Only the native backend exists in this increment; a file
// stamped with another backend fails closed on restore ("backend-mismatch").
inline constexpr std::uint32_t kSaveBackendNative = 1;
// Hard bounds: anything above rejects as excessive before any mutation.
inline constexpr std::uint32_t kSaveMaxRecordCount = 4096;
inline constexpr std::uint32_t kSaveMaxPayloadSize = 1u << 20; // 1 MiB
// ---------------------------------------------------------------------------
// Typed record kinds. Checkpoint immediate vs delayed are DISTINCT kinds by
// design (docs/next-steps.md step 11); fixed-step servicing is a labelled
// native policy handled by the deferred checkpoint service.
enum class JCRecordKind : std::uint16_t {
    mission_cursor = 1,
    player_state,
    spawn_mask,
    agent_entry,
    vehicle_entry,
    rng_state,
    checkpoint_immediate,
    checkpoint_delayed,
    // Step 4 remainder (docs/next-steps.md "Physics simulation integration"):
    // one versioned ragdoll warm-state blob (the separate versioned data
    // structure of src/physics/ragdoll.hpp — never Jolt IDs/SaveState
    // streams). APPENDED after every earlier kind, so the existing kind
    // values (and every earlier serialized set) are unchanged; the record
    // payload is the fixed-size blob (magic + version + payload hash +
    // payload), which carries its own version tag and is cross-process
    // stable. Schema v1 = the blob of kJCRagdollWarmStateFormatVersion.
    ragdoll_warm_state,
    // W5.5 mission-flow checkpoint: one opaque fixed-size mission-flow blob
    // (mission_flow.hpp: MissionFlow::checkpoint_blob) carrying the flow
    // outcome bookkeeping and the full mission VM snapshot. APPENDED after
    // every earlier kind, so existing kind values and serialized sets are
    // unchanged. The blob is self-describing (magic "JCMF", version, payload
    // size, FNV hash) and validates itself on
    // MissionFlow::restore_checkpoint_blob; schema v1 = the current inner
    // format.
    mission_flow,
    // W11.6 session state: the fixed-tick clock, the session flow/sub-state
    // bytes, the player capsule state (position/velocity/flags) and the
    // phase-9 animation cursor, plus the phase-3 water runtime when one
    // exists. APPENDED after every earlier kind, so existing kind values and
    // serialized sets are unchanged. Schema v1 is the field list of
    // JCSessionStateRecord. Flight in progress and the W5.4 sequence players
    // are NOT carried (documented restore bounds: a restore drops them; the
    // mission flow blob restores the VM state that re-engages sequences).
    session_state,
    // W7.3 vehicle physics state: one record per driven vehicle. APPENDED
    // after every earlier kind, so existing kind values and serialized sets
    // are unchanged. Schema v1 is the field list of
    // JCVehiclePhysicsStateRecord (chassis COM pose, linear velocity and the
    // native RPM/clutch/gear checkpoint state). The Jolt body itself is not
    // serialized (never Jolt IDs/SaveState streams): a restore re-creates the
    // constraint on the next mount and applies this state.
    vehicle_physics_state,
    // W8.1 floating-body state: one record per active floating vehicle.
    // APPENDED after every earlier kind, so existing kind values and
    // serialized sets are unchanged. Schema v1 is the field list of
    // JCFloatingBodyStateRecord (COM pose, linear/angular velocity and the
    // decoded damping-tail value). The Jolt sea-chassis body is not
    // serialized: a restore applies the state to the re-created body.
    floating_body_state,
};
// Returns the stable lowercase name of a record kind; out-of-range values
// return "unknown". Deterministic and allocation-free.
const char *jc_record_kind_name(JCRecordKind kind) noexcept;
// Parses the exact name from jc_record_kind_name; nullopt for unknown names
// or out-of-range values.
std::optional<JCRecordKind> jc_record_kind_from_name(std::string_view name) noexcept;
// Latest schema version this reader knows for a kind (checkpoint kinds are at
// 2: v1 = checkpoint_id only, v2 adds mission_tick). Out-of-range kinds
// return 0. Appending a schema bumps only that kind's value; older versions
// remain accepted by the reader.
std::uint16_t jc_record_kind_latest_schema_version(JCRecordKind kind) noexcept;
// Exact payload size (bytes) of a record of a kind at a schema version; 0
// when the kind/schema combination is unknown (a validation rejection).
std::uint16_t jc_record_payload_size(JCRecordKind kind, std::uint16_t schema_version) noexcept;
// ---------------------------------------------------------------------------
// Named validation reasons. Every rejection carries one of these as its
// JCError reason (stable lowercase names), so failures are greppable and
// never silent.
enum class JCStateValidationError : std::uint8_t {
    none,
    bad_magic,              // header magic is not "JCSV"
    unknown_format_version, // header format_version not understood
    bad_header_size,        // header_size field not kSaveHeaderSize
    unknown_backend,        // header backend_id not a known backend label
    truncated_data,         // buffer ends mid-header, mid-record or mid-payload
    excessive_count,        // record_count above kSaveMaxRecordCount
    excessive_payload,      // payload_size above kSaveMaxPayloadSize
    hash_mismatch,          // payload hash does not match the header
    reserved_nonzero,       // reserved header field not zero
    unknown_record_kind,    // record kind not in JCRecordKind
    unknown_schema_version, // record schema version not known for its kind
    bad_record_size,        // record payload_size != the kind/schema size
    duplicate_identity,     // stable_id repeated within the set
    non_finite_value,       // NaN/Inf in a serialized float field
    trailing_bytes,         // records end before the payload end
    kind_payload_mismatch,  // record kind does not match its payload variant
};
// Returns the stable lowercase name of a validation reason; out-of-range
// values return "unknown". Deterministic and allocation-free.
const char *jc_validation_error_name(JCStateValidationError reason) noexcept;
// ---------------------------------------------------------------------------
// Record payload types (synthetic plain data; real game-state capture is a
// later integration). Field order is the serialization order.
struct JCMissionCursorRecord {
    std::uint32_t mission_id = 0;
    std::uint32_t cursor = 0;
};
struct JCPlayerStateRecord {
    float health = 0.0F;
    float armour = 0.0F;
    std::int32_t ammo = 0;
    std::uint16_t weapon = 0;
};
struct JCSpawnMaskRecord {
    std::uint64_t mask = 0;
};
struct JCAgentStateRecord {
    std::uint32_t stable_index = 0;
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float health = 0.0F;
};
struct JCVehicleStateRecord {
    std::uint32_t stable_index = 0;
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float speed = 0.0F;
};
struct JCRngStateRecord {
    std::uint64_t state = 0;
};
// Checkpoint request record. v1 payload = checkpoint_id only; v2 adds
// mission_tick (appended schema; v1 stays readable).
struct JCCheckpointRecord {
    std::uint32_t checkpoint_id = 0;
    std::uint32_t mission_tick = 0;
};
// Ragdoll warm-state record (step 4 remainder; docs/next-steps.md step 4
// "Ragdolls": warm state as separate versioned data — never Jolt IDs/
// SaveState streams). The payload is the complete versioned blob produced by
// jc_ragdoll_warm_state_serialize (magic "JCRW" + format version + payload
// size + FNV-1a payload hash + payload): self-contained, its own version tag
// and hash, cross-process stable. The record's stable_id carries the same
// ragdoll logical index (the blob's identity field) for lookup. Opaque fixed
// bytes: the save system's per-field finiteness validation does not apply —
// the blob format validates itself on jc_ragdoll_warm_state_deserialize, and
// JCPhysicsWorld::restore_ragdoll_warm_state gates the applied fields.
struct JCRagdollWarmStateRecord {
    std::array<std::uint8_t, kJCRagdollWarmStateBlobBytes> bytes{};
};
// Mission-flow checkpoint record (W5.5): the complete versioned mission-flow
// blob (magic "JCMF" + format version + payload size + FNV-1a payload hash +
// payload) produced by MissionFlow::checkpoint_blob. The payload is opaque to
// the save system (like the ragdoll warm state): it validates itself on
// MissionFlow::restore_checkpoint_blob, which also restores the mission VM
// snapshot inside it. `stable_id` addresses the record within the set.
struct JCMissionFlowRecord {
    std::array<std::uint8_t, kJCMissionCheckpointBlobBytes> bytes{};
};
// Session state record (W11.6): the values a fresh JCGameSession needs to
// continue an in-progress run deterministically. Field order is the
// serialization order (fixed little-endian; floats by IEEE-754 bits):
//   tick u64, flow u8, substates u8, player_flags u8, water_present u8,
//   position f32 x3, velocity f32 x3, anim_state u8, anim_time f32,
//   anim_tick u64, water_state u8, water_depth f32, water_submerged u8,
//   water_ticks u64.
// `player_flags` packs the JCPlayerState booleans (bit 0 grounded, bit 1
// stepped_up, bit 2 snapped_down, bit 3 blocked). Zeroed water fields mean
// "no water runtime". This is a native reimplementation of the session
// snapshot, not a decoded original save layout (see the file comment).
struct JCSessionStateRecord {
    std::uint64_t tick = 0;
    std::uint8_t flow = 0;
    std::uint8_t substates = 0;
    std::uint8_t player_flags = 0;
    std::uint8_t water_present = 0;
    std::array<float, 3> position{};
    std::array<float, 3> velocity{};
    std::uint8_t anim_state = 0;
    float anim_time = 0.0F;
    std::uint64_t anim_tick = 0;
    std::uint8_t water_state = 0;
    float water_depth = 0.0F;
    std::uint8_t water_submerged = 0;
    std::uint64_t water_ticks = 0;
};
// Vehicle physics state record (W7.3): one driven vehicle's dynamic state.
// Field order is the serialization order (fixed little-endian; floats by
// IEEE-754 bits): stable_index u32, position f32 x3, rotation f32 x4 (x/y/z/w),
// linear_velocity f32 x3, engine_rpm f32, clutch_slip_rpm f32,
// clutch_transmitted_torque f32, current_gear i32. The Jolt body is not
// serialized; a restore applies the pose/velocity/engine state to the
// re-created vehicle.
struct JCVehiclePhysicsStateRecord {
    std::uint32_t stable_index = 0;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 3> linear_velocity{};
    float engine_rpm = 0.0F;
    float clutch_slip_rpm = 0.0F;
    float clutch_transmitted_torque = 0.0F;
    std::int32_t current_gear = 0;
};
// Floating-body state record (W8.1): one floating vehicle's dynamic state.
// Field order is the serialization order (fixed little-endian; floats by
// IEEE-754 bits): stable_index u32, position f32 x3, rotation f32 x4
// (x/y/z/w), linear_velocity f32 x3, angular_velocity f32 x3, damp_val f32.
// The Jolt sea-chassis body is not serialized; a restore applies this state
// to the re-created body.
struct JCFloatingBodyStateRecord {
    std::uint32_t stable_index = 0;
    std::array<float, 3> position{};
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 3> linear_velocity{};
    std::array<float, 3> angular_velocity{};
    float damp_val = 0.0F;
};
using JCStateRecordPayload =
    std::variant<JCMissionCursorRecord, JCPlayerStateRecord, JCSpawnMaskRecord, JCAgentStateRecord,
                 JCVehicleStateRecord, JCRngStateRecord, JCCheckpointRecord,
                 JCRagdollWarmStateRecord, JCMissionFlowRecord, JCSessionStateRecord,
                 JCVehiclePhysicsStateRecord, JCFloatingBodyStateRecord>;
// One record: kind, a stable identity unique within the set (agents/
// vehicles/missions are addressed by stable index/id), and the typed payload.
struct JCStateRecord {
    JCRecordKind kind = JCRecordKind::mission_cursor;
    std::uint32_t stable_id = 0;
    JCStateRecordPayload payload;
};
// An ordered record set (vector order = serialization order; no hash
// containers, no iteration-order dependence).
using JCStateRecordSet = std::vector<JCStateRecord>;
// ---------------------------------------------------------------------------
// Capture/serialize: validates the record set FIRST (known kinds, unique
// stable identities, finite floats, bounded count) and only then writes
// deterministic little-endian bytes. Inputs: a record set. Outputs: the
// encoded file bytes. Errors: invalid_argument/malformed JCError carrying the
// named reason; on error no bytes are produced. Deterministic: identical
// record sets (same order, same fields) produce identical bytes and identical
// payload hashes.
JCResult<std::vector<std::uint8_t>> jc_serialize_state_records(const JCStateRecordSet &records);
// Load + validate + deserialize, in that order, on the raw bytes: every
// structural check (versions, truncation, excessive counts/sizes, hash,
// kinds, schemas, duplicate identities, non-finite floats, trailing bytes)
// runs BEFORE any record object is produced, so a rejected buffer cannot
// touch caller state. Inputs: the encoded bytes. Outputs: the decoded record
// set. Errors: malformed JCError whose reason is the named
// JCStateValidationError and whose offset names the failing byte position.
JCResult<JCStateRecordSet> jc_deserialize_state_records(const std::span<const std::uint8_t> bytes);
// Canonical 64-bit FNV-1a hash over the whole record set in fixed field
// order (kind, stable_id, payload fields; floats by IEEE-754 bit pattern,
// strings/ids length-prefixed). Same encoding rule as the other seams:
// deterministic, no hash-container iteration order. Used as the payload
// hash gate and for determinism tests.
std::uint64_t jc_state_set_hash(const JCStateRecordSet &records) noexcept;
// ---------------------------------------------------------------------------
// Restore gate: restore is EXPLICIT and DEFAULT-OFF (docs/next-steps.md step
// 11: death restore is the first route). expected_backend makes cross-
// backend restores fail closed; required_mission_id binds the restore to one
// mission (0 = no mission binding; when non-zero the set must carry a mission
// cursor record with exactly that mission id).
struct JCStateRestoreGate {
    bool restore_enabled = false;
    std::uint32_t expected_backend = kSaveBackendNative;
    std::uint32_t required_mission_id = 0;
};
// Extra named gate reasons layered on top of the format validation reasons.
enum class JCStateRestoreRefusal : std::uint8_t {
    restore_not_requested, // gate.restore_enabled == false (default OFF)
    backend_mismatch,      // file backend_id != gate.expected_backend
    mission_mismatch,      // mission cursor missing or id != required_mission_id
};
// Returns the stable lowercase name of a restore refusal; out-of-range
// values return "unknown". Deterministic and allocation-free.
const char *jc_restore_refusal_name(JCStateRestoreRefusal refusal) noexcept;
// Full restore seam: deserialize + validate the raw bytes, then apply the
// gate (refusals are named errors: restore_not_requested, backend_mismatch,
// mission_mismatch), then replace the target with the decoded set
// ATOMICALLY. Inputs: the target record set (replaced on success), the
// encoded bytes, the gate. Outputs: the number of records applied. Errors:
// every failure leaves the target byte-for-byte untouched (no partial
// apply, no mutation before validation). Deterministic.
JCResult<std::size_t> jc_apply_state_restore(JCStateRecordSet &target,
                                             const std::span<const std::uint8_t> bytes,
                                             const JCStateRestoreGate &gate);
// ---------------------------------------------------------------------------
// Save slots (W11.6): the file layer over the record format above. A slot is
// ONE file `<directory>/slot_<index>.jcsave`; the directory is supplied by the
// caller (the Godot bridge passes the globalized `user://` path, so slots
// always live outside the game installation; the C++ tests pass a temp dir).
// This layer never consults an install root, a wall clock or the environment.
//
// Slot file (little-endian, 40-byte prefix then the variable parts):
//   0  u32 magic "JCSL" (kSaveSlotMagic)
//   4  u16 slot format version (kSaveSlotFormatVersion)
//   6  u16 prefix size (kSaveSlotPrefixSize)
//   8  u32 slot index
//   12 u64 session tick (deterministic, from the saved session)
//   20 u32 record-set payload size
//   24 u64 record-set payload hash (the save system's payload hash)
//   32 u16 mission id size
//   34 u16 label size
//   36 u16 objective summary size
//   38 u16 reserved (must be 0)
//   40 mission id UTF-8 bytes, label UTF-8 bytes, objective UTF-8 bytes, then
//      the record-set payload (exactly the jc_serialize_state_records bytes).
// Metadata is deterministic session data supplied by the caller (mission,
// objective, label, tick); there is NO wall clock in the format. A slot file is
// written to `<file>.tmp` and renamed into place, so a crash never leaves a
// half-written slot under the final name.
//
// Provenance: the slot container is a NATIVE REIMPLEMENTATION like the record
// format (the native remaster save layout is not decoded in this repository;
// docs/decoding-reference.md section 8.3 names JC26SAVE only). Metadata is
// presentation/organisation data; the simulation never reads it back (the
// payload is the record set, validated independently).
// ---------------------------------------------------------------------------
inline constexpr std::uint32_t kSaveSlotMagic = 0x4C53434Au; // "JCSL"
inline constexpr std::uint16_t kSaveSlotFormatVersion = 1;
inline constexpr std::uint16_t kSaveSlotPrefixSize = 40;
inline constexpr std::uint32_t kSaveSlotMaxIndex = 9999;
inline constexpr std::uint16_t kSaveSlotMaxMissionBytes = 96;
inline constexpr std::uint16_t kSaveSlotMaxLabelBytes = 96;
inline constexpr std::uint16_t kSaveSlotMaxObjectiveBytes = 96;
// Named slot-file failure reasons (stable lowercase names carried in
// JCError::reason).
enum class JCSaveSlotError : std::uint8_t {
    none,
    invalid_directory,     // empty directory string
    invalid_slot,          // index outside [0, kSaveSlotMaxIndex]
    slot_not_found,        // no file for the index
    slot_read_failed,      // the file could not be read
    slot_write_failed,     // the file/directory could not be written
    bad_slot_magic,        // not a "JCSL" file
    unknown_slot_version,  // slot format version not understood
    bad_slot_prefix,       // prefix size field not kSaveSlotPrefixSize
    slot_truncated,        // file ends before the declared payload
    slot_trailing_bytes,   // bytes past the declared payload
    slot_hash_mismatch,    // payload hash does not match
    slot_index_mismatch,   // header slot index != file name index
    slot_metadata_invalid, // label/objective too long or reserved != 0
    slot_payload_invalid,  // the embedded record set failed validation
};
// Returns the stable lowercase name of a slot error; out-of-range "unknown".
const char *jc_save_slot_error_name(JCSaveSlotError reason) noexcept;
// One slot's metadata (all deterministic session data; no wall clock).
struct JCSaveSlotMetadata {
    std::uint32_t slot = 0;
    std::uint64_t tick = 0;
    std::string mission;
    std::string label;
    std::string objective;
};
// Value equality on all fields.
inline bool operator==(const JCSaveSlotMetadata &lhs, const JCSaveSlotMetadata &rhs) {
    return lhs.slot == rhs.slot && lhs.tick == rhs.tick && lhs.mission == rhs.mission &&
           lhs.label == rhs.label && lhs.objective == rhs.objective;
}
// Listing entry: metadata plus the validated payload identity.
struct JCSaveSlotEntry {
    JCSaveSlotMetadata metadata;
    std::uint32_t payload_size = 0;
    std::uint64_t payload_hash = 0;
};
// A loaded slot: metadata, the exact payload bytes and the decoded record set.
struct JCSaveSlotData {
    JCSaveSlotMetadata metadata;
    std::vector<std::uint8_t> payload;
    JCStateRecordSet records;
};
// Deterministic listing: valid slots ascending by index; files that exist but
// fail validation are reported by index (never silently dropped).
struct JCSaveSlotListing {
    std::vector<JCSaveSlotEntry> slots;
    std::vector<std::uint32_t> invalid_slots;
};
// The slot file store over one directory. Every method is deterministic and
// main-thread friendly; no hidden state beyond the directory string.
class JCSaveSlotStore {
public:
    // directory: the slot home (empty is rejected by every operation with
    // invalid_directory). The path is stored verbatim; the store never
    // normalizes it or walks outside it.
    explicit JCSaveSlotStore(std::string directory);
    const std::string &directory() const noexcept { return directory_; }
    // The file path of one slot index ("" when the index is out of range).
    // Pure string formatting for the caller's UI/debug output.
    std::string slot_path(std::uint32_t slot) const;
    // Lists the directory: every `slot_<n>.jcsave` file is validated fully
    // (prefix, metadata, payload hash, record-set deserialize) and sorted by
    // index; invalid files land in invalid_slots. A missing directory lists
    // as empty (not an error). Errors: invalid_directory (empty path) or
    // slot_read_failed (directory exists but cannot be iterated).
    JCResult<JCSaveSlotListing> list() const;
    // Writes one slot atomically (temp file + rename), creating the directory
    // when missing. Validates the metadata (index range, string bounds) and
    // the record set first. Errors: invalid_slot, slot_metadata_invalid,
    // the save system's validation reasons (slot_payload_invalid wrapper
    // keeps the inner reason), invalid_directory, slot_write_failed.
    JCResult<JCSaveSlotEntry> save(std::uint32_t slot, const JCSaveSlotMetadata &metadata,
                                   const JCStateRecordSet &records) const;
    // Loads one slot fully (metadata + payload + decoded records). Errors:
    // slot_not_found, slot_read_failed, and every slot-format/validation
    // reason; nothing is returned on failure.
    JCResult<JCSaveSlotData> load(std::uint32_t slot) const;
    // Reads only the validated metadata + payload identity of one slot (the
    // same validation as load, without keeping the records). Errors as load.
    JCResult<JCSaveSlotEntry> metadata(std::uint32_t slot) const;
    // Deletes one slot file. Outputs true when a file existed. Errors:
    // invalid_slot, invalid_directory, slot_read_failed (filesystem refusal).
    JCResult<bool> remove(std::uint32_t slot) const;
    // True when the slot file exists (no validation).
    bool exists(std::uint32_t slot) const;

private:
    std::string directory_;
};
} // namespace just_godot
