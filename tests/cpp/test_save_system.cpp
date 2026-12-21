// Save system tests (docs/next-steps.md step 11, SAVES + CHECKPOINTS M12):
// the versioned native save/checkpoint format + capture/serialize/validate/
// restore seam (src/runtime/save_system.hpp). Synthetic record sets only —
// no corpus, no Godot, no wall clock, no randomness, no original assets, no
// JCSaves.sav reinterpretation (it is a different format; decoding-reference
// 13.18). Covers: format round-trip, payload-hash determinism, validation
// rejection BEFORE mutation with named reasons (unknown version, truncation,
// excessive count, non-finite value, duplicate identity, unknown kind/schema,
// trailing bytes), appended + independently versioned checkpoint schemas (an
// older checkpoint schema still reads), the fidelity-target note for native
// v1 byte-identity (the native v1 layout is not decoded anywhere in this
// repo, so byte-identity is a target, never a claim), capture -> mutate ->
// restore == uninterrupted, and the DEFAULT-OFF restore gate (refusals are
// named and leave the target untouched).
#include "mission/mission_checkpoint.hpp"
#include "runtime/save_system.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>
using namespace just_godot;
namespace {
// Little-endian writers for hand-built rejection fixtures. Same field order
// as the serializer; test-local by design (the seam never shares writers).
void put_u16(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}
void put_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}
void put_u64(std::vector<std::uint8_t> &out, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}
// Test-local FNV-1a over the payload bytes (same encoding as the seam) so
// fixtures mutated after serialization can be re-stamped with a valid hash.
// The seam's hash is never exposed for mutation; fixtures need it to reach
// the deeper validation stages they target.
std::uint64_t fnv_payload_hash(const std::vector<std::uint8_t> &payload) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    const char section[] = "jc_save_payload";
    const std::uint64_t section_size = sizeof(section) - 1;
    // Length-prefixed as u64 (8 bytes, little-endian), then the bytes — the
    // exact mix_text encoding of the seam.
    for (int shift = 0; shift < 64; shift += 8) {
        hash ^= static_cast<std::uint8_t>((section_size >> shift) & 0xFFu);
        hash *= 0x100000003b3ull;
    }
    // Exactly section_size characters — never the NUL terminator.
    for (std::uint64_t index = 0; index < section_size; ++index) {
        hash ^= static_cast<std::uint8_t>(section[index]);
        hash *= 0x100000003b3ull;
    }
    for (const std::uint8_t byte : payload) {
        hash ^= byte;
        hash *= 0x100000003b3ull;
    }
    return hash;
}
// Re-stamp the header payload hash (offset 20, u64 LE) after mutating the
// payload region, so a fixture reaches the validation stage under test
// instead of failing early at the hash gate.
void repair_payload_hash(std::vector<std::uint8_t> &file) {
    REQUIRE(file.size() >= kSaveHeaderSize);
    const std::vector<std::uint8_t> payload(file.begin() + kSaveHeaderSize, file.end());
    const std::uint64_t hash = fnv_payload_hash(payload);
    for (int index = 0; index < 8; ++index) {
        file[kSaveHeaderSize - 12 + index] =
            static_cast<std::uint8_t>((hash >> (8 * index)) & 0xFFu);
    }
}
std::uint32_t read_u32(const std::vector<std::uint8_t> &file, std::size_t offset) {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(file[offset + index]) << (8 * index);
    }
    return value;
}
std::uint16_t read_u16(const std::vector<std::uint8_t> &file, std::size_t offset) {
    return static_cast<std::uint16_t>(file[offset] | (file[offset + 1] << 8));
}
// The synthetic record set used across the suite: one record of every kind
// with unique stable identities, finite floats and deterministic values.
JCStateRecordSet make_sample_set() {
    JCStateRecordSet records;
    JCStateRecord mission;
    mission.kind = JCRecordKind::mission_cursor;
    mission.stable_id = 100;
    mission.payload = JCMissionCursorRecord{7, 3};
    records.push_back(mission);
    JCStateRecord player;
    player.kind = JCRecordKind::player_state;
    player.stable_id = 1;
    player.payload = JCPlayerStateRecord{87.5F, 40.0F, 120, 3};
    records.push_back(player);
    JCStateRecord mask;
    mask.kind = JCRecordKind::spawn_mask;
    mask.stable_id = 200;
    mask.payload = JCSpawnMaskRecord{0xDEADBEEFCAFEBABEull};
    records.push_back(mask);
    JCStateRecord agent;
    agent.kind = JCRecordKind::agent_entry;
    agent.stable_id = 7;
    agent.payload = JCAgentStateRecord{7, 1.5F, -2.25F, 0.0F, 0.9F};
    records.push_back(agent);
    JCStateRecord vehicle;
    vehicle.kind = JCRecordKind::vehicle_entry;
    vehicle.stable_id = 8;
    vehicle.payload = JCVehicleStateRecord{8, 10.0F, 0.0F, -4.5F, 17.25F};
    records.push_back(vehicle);
    JCStateRecord rng;
    rng.kind = JCRecordKind::rng_state;
    rng.stable_id = 9;
    rng.payload = JCRngStateRecord{0x0123456789ABCDEFull};
    records.push_back(rng);
    JCStateRecord immediate;
    immediate.kind = JCRecordKind::checkpoint_immediate;
    immediate.stable_id = 10;
    immediate.payload = JCCheckpointRecord{42, 1200};
    records.push_back(immediate);
    JCStateRecord delayed;
    delayed.kind = JCRecordKind::checkpoint_delayed;
    delayed.stable_id = 11;
    delayed.payload = JCCheckpointRecord{43, 1500};
    records.push_back(delayed);
    return records;
}
std::vector<std::uint8_t> serialize_or_fail(const JCStateRecordSet &records) {
    const JCResult<std::vector<std::uint8_t>> result = jc_serialize_state_records(records);
    REQUIRE(result.has_value());
    return result.value();
}
bool record_sets_equal(const JCStateRecordSet &left, const JCStateRecordSet &right) {
    return left.size() == right.size() && jc_state_set_hash(left) == jc_state_set_hash(right);
}
} // namespace
TEST_CASE("Save system: format round-trip restores the original records") {
    const JCStateRecordSet original = make_sample_set();
    const std::vector<std::uint8_t> bytes = serialize_or_fail(original);
    // Header layout: magic, format version, header size.
    REQUIRE(read_u32(bytes, 0) == kSaveMagic);
    REQUIRE(read_u16(bytes, 4) == kSaveFormatVersion);
    REQUIRE(read_u16(bytes, 6) == kSaveHeaderSize);
    REQUIRE(read_u32(bytes, 8) == kSaveBackendNative);
    REQUIRE(read_u32(bytes, 12) == original.size());
    const JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(record_sets_equal(original, decoded.value()));
    // Spot-check every kind survives the round-trip field-exact.
    const JCStateRecordSet &restored = decoded.value();
    REQUIRE(std::get<JCMissionCursorRecord>(restored[0].payload).mission_id == 7);
    REQUIRE(std::get<JCMissionCursorRecord>(restored[0].payload).cursor == 3);
    const auto &player = std::get<JCPlayerStateRecord>(restored[1].payload);
    REQUIRE(player.health == 87.5F);
    REQUIRE(player.armour == 40.0F);
    REQUIRE(player.ammo == 120);
    REQUIRE(player.weapon == 3);
    REQUIRE(std::get<JCSpawnMaskRecord>(restored[2].payload).mask == 0xDEADBEEFCAFEBABEull);
    const auto &agent = std::get<JCAgentStateRecord>(restored[3].payload);
    REQUIRE(agent.stable_index == 7);
    REQUIRE(agent.y == -2.25F);
    REQUIRE(agent.health == 0.9F);
    const auto &vehicle = std::get<JCVehicleStateRecord>(restored[4].payload);
    REQUIRE(vehicle.speed == 17.25F);
    REQUIRE(std::get<JCRngStateRecord>(restored[5].payload).state == 0x0123456789ABCDEFull);
    REQUIRE(restored[6].kind == JCRecordKind::checkpoint_immediate);
    REQUIRE(std::get<JCCheckpointRecord>(restored[6].payload).checkpoint_id == 42);
    REQUIRE(std::get<JCCheckpointRecord>(restored[6].payload).mission_tick == 1200);
    REQUIRE(restored[7].kind == JCRecordKind::checkpoint_delayed);
    REQUIRE(std::get<JCCheckpointRecord>(restored[7].payload).checkpoint_id == 43);
}
TEST_CASE("Save system: serialization is deterministic and the payload hash is stable") {
    const JCStateRecordSet records = make_sample_set();
    const std::vector<std::uint8_t> first = serialize_or_fail(records);
    const std::vector<std::uint8_t> second = serialize_or_fail(records);
    REQUIRE(first == second);
    // The header carries the payload hash; identical records -> identical
    // bytes and identical hash.
    REQUIRE(read_u32(first, 16) == first.size() - kSaveHeaderSize);
    std::uint64_t hash_first = 0;
    std::uint64_t hash_second = 0;
    for (int index = 0; index < 8; ++index) {
        hash_first |= static_cast<std::uint64_t>(first[kSaveHeaderSize - 12 + index])
                      << (8 * index);
        hash_second |= static_cast<std::uint64_t>(second[kSaveHeaderSize - 12 + index])
                       << (8 * index);
    }
    REQUIRE(hash_first == hash_second);
    REQUIRE(hash_first != 0);
    // A changed record -> different bytes and a different payload hash.
    JCStateRecordSet changed = records;
    std::get<JCPlayerStateRecord>(changed[1].payload).health = 87.5001F;
    const std::vector<std::uint8_t> changed_bytes = serialize_or_fail(changed);
    REQUIRE(changed_bytes.size() == first.size());
    REQUIRE(changed_bytes != first);
    std::uint64_t changed_hash = 0;
    for (int index = 0; index < 8; ++index) {
        changed_hash |= static_cast<std::uint64_t>(changed_bytes[kSaveHeaderSize - 12 + index])
                        << (8 * index);
    }
    REQUIRE(changed_hash != hash_first);
    REQUIRE(jc_state_set_hash(changed) != jc_state_set_hash(records));
}
TEST_CASE("Save system: validation rejects before mutation, with named reasons") {
    const JCStateRecordSet records = make_sample_set();
    const std::vector<std::uint8_t> good = serialize_or_fail(records);
    // Unknown format version.
    {
        std::vector<std::uint8_t> bytes = good;
        bytes[4] = 2; // format_version = 2 (unknown)
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().code == JCErrorCode::malformed);
        REQUIRE(result.error().reason == "unknown_format_version");
    }
    // Bad magic.
    {
        std::vector<std::uint8_t> bytes = good;
        bytes[0] = 0x00;
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "bad_magic");
    }
    // Truncation: every prefix of the file below the full size is rejected.
    for (std::size_t size = 0; size < good.size(); ++size) {
        const std::vector<std::uint8_t> prefix(good.begin(), good.begin() + size);
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(prefix);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "truncated_data");
    }
    // Excessive count (checked before the payload is walked).
    {
        std::vector<std::uint8_t> bytes = good;
        for (int index = 0; index < 4; ++index) {
            bytes[12 + index] = static_cast<std::uint8_t>((0x00002000u >> (8 * index)) & 0xFFu);
        }
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "excessive_count");
    }
    // Excessive payload size.
    {
        std::vector<std::uint8_t> bytes = good;
        for (int index = 0; index < 4; ++index) {
            bytes[16 + index] =
                static_cast<std::uint8_t>(((kSaveMaxPayloadSize + 1u) >> (8 * index)) & 0xFFu);
        }
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "excessive_payload");
    }
    // Hash mismatch.
    {
        std::vector<std::uint8_t> bytes = good;
        bytes[kSaveHeaderSize - 12] ^= 0xFFu;
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "hash_mismatch");
    }
    // Unknown record kind (first record's kind field = 99).
    {
        std::vector<std::uint8_t> bytes = good;
        bytes[kSaveHeaderSize] = 99;
        repair_payload_hash(bytes);
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "unknown_record_kind");
    }
    // Unknown schema version for the kind (checkpoint record -> schema 3).
    {
        std::vector<std::uint8_t> bytes = good;
        // Walk to the checkpoint_immediate record: mission(10)+player(14)+
        // mask(8)+agent(20)+vehicle(20)+rng(8) payload bytes + 6 record
        // headers of 10 bytes each, then the 7th record header.
        const std::size_t record_start = kSaveHeaderSize + 6 * 10 + 8 + 14 + 8 + 20 + 20 + 8;
        bytes[record_start + 2] = 3; // schema_version = 3
        repair_payload_hash(bytes);
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "unknown_schema_version");
    }
    // Duplicate identity: patch the second record's stable_id to the first's.
    {
        std::vector<std::uint8_t> bytes = good;
        const std::size_t second_record = kSaveHeaderSize + 10 + 8; // after record 1
        for (int index = 0; index < 4; ++index) {
            bytes[second_record + 4 + index] =
                static_cast<std::uint8_t>((100u >> (8 * index)) & 0xFFu);
        }
        repair_payload_hash(bytes);
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "duplicate_identity");
    }
    // Non-finite value: patch the player's health float to NaN and re-stamp
    // the hash so validation reaches the float check.
    {
        std::vector<std::uint8_t> bytes = good;
        // NaN by IEEE-754 BIT PATTERN (never a float->int conversion).
        const float nan_value = std::numeric_limits<float>::quiet_NaN();
        std::uint32_t bits = 0;
        std::memcpy(&bits, &nan_value, sizeof(bits));
        // Player record payload starts after the first record header (10)
        // plus the mission payload (8): health is the first payload field.
        const std::size_t health_offset = kSaveHeaderSize + 10 + 8 + 2 + 2 + 4 + 2;
        for (int index = 0; index < 4; ++index) {
            bytes[health_offset + index] = static_cast<std::uint8_t>((bits >> (8 * index)) & 0xFFu);
        }
        repair_payload_hash(bytes);
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "non_finite_value");
    }
    // Trailing bytes past the declared payload.
    {
        std::vector<std::uint8_t> bytes = good;
        bytes.push_back(0x00);
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "trailing_bytes");
    }
    // Records ending before the payload end: shrink record_count (the walk
    // stops early; the rest of the payload is trailing bytes).
    {
        std::vector<std::uint8_t> bytes = good;
        for (int index = 0; index < 4; ++index) {
            bytes[12 + index] = static_cast<std::uint8_t>((7u >> (8 * index)) & 0xFFu);
        }
        const JCResult<JCStateRecordSet> result = jc_deserialize_state_records(bytes);
        REQUIRE_FALSE(result.has_value());
        REQUIRE(result.error().reason == "trailing_bytes");
    }
}
TEST_CASE("Save system: a rejected restore leaves the target untouched") {
    const JCStateRecordSet records = make_sample_set();
    const std::vector<std::uint8_t> good = serialize_or_fail(records);
    JCStateRecordSet target = make_sample_set();
    std::get<JCPlayerStateRecord>(target[1].payload).health = 1.0F; // diverged
    const std::uint64_t target_hash = jc_state_set_hash(target);
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    // Corrupt bytes: named failure, target byte-for-byte unchanged.
    std::vector<std::uint8_t> corrupt = good;
    corrupt[0] = 0x00; // bad magic
    const JCResult<std::size_t> refused = jc_apply_state_restore(target, corrupt, gate);
    REQUIRE_FALSE(refused.has_value());
    REQUIRE(refused.error().reason == "bad_magic");
    REQUIRE(jc_state_set_hash(target) == target_hash);
    // Truncated bytes: same guarantee.
    const std::vector<std::uint8_t> truncated(good.begin(), good.begin() + good.size() / 2);
    const JCResult<std::size_t> refused_truncated = jc_apply_state_restore(target, truncated, gate);
    REQUIRE_FALSE(refused_truncated.has_value());
    REQUIRE(refused_truncated.error().reason == "truncated_data");
    REQUIRE(jc_state_set_hash(target) == target_hash);
}
TEST_CASE("Save system: checkpoint schemas are appended and independently versioned") {
    // Serialization writes the latest checkpoint schema (v2: id + tick).
    const JCStateRecordSet records = make_sample_set();
    const std::vector<std::uint8_t> bytes = serialize_or_fail(records);
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::checkpoint_immediate) == 2);
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::checkpoint_delayed) == 2);
    // Independent versioning: appending the checkpoint v2 schema does NOT
    // bump any other kind.
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::mission_cursor) == 1);
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::player_state) == 1);
    REQUIRE(jc_record_payload_size(JCRecordKind::checkpoint_immediate, 1) == 4);
    REQUIRE(jc_record_payload_size(JCRecordKind::checkpoint_immediate, 2) == 8);
    // The mission_flow record follows the inner JCMF version: schema 2 is the
    // W14.8 relay-state blob, schema 1 stays readable at the same capacity.
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::mission_flow) == 2);
    REQUIRE(jc_record_payload_size(JCRecordKind::mission_flow, 1) ==
            static_cast<std::uint16_t>(kJCMissionCheckpointBlobBytes));
    REQUIRE(jc_record_payload_size(JCRecordKind::mission_flow, 2) ==
            static_cast<std::uint16_t>(kJCMissionCheckpointBlobBytes));
    // The stored checkpoint record carries schema 2.
    const std::size_t checkpoint_offset = kSaveHeaderSize + 6 * 10 + 8 + 14 + 8 + 20 + 20 + 8;
    REQUIRE(read_u16(bytes, checkpoint_offset) ==
            static_cast<std::uint16_t>(JCRecordKind::checkpoint_immediate));
    REQUIRE(read_u16(bytes, checkpoint_offset + 2) == 2);
    REQUIRE(read_u16(bytes, checkpoint_offset + 8) == 8);
    // An OLDER checkpoint schema (v1: id only) still reads: hand-build a
    // conforming file with a v1 checkpoint record and re-stamp the hash.
    std::vector<std::uint8_t> payload;
    put_u16(payload, static_cast<std::uint16_t>(JCRecordKind::checkpoint_immediate));
    put_u16(payload, 1); // v1 schema
    put_u32(payload, 10);
    put_u16(payload, 4); // payload_size: checkpoint_id only
    put_u32(payload, 42);
    std::vector<std::uint8_t> old_file;
    put_u32(old_file, kSaveMagic);
    put_u16(old_file, kSaveFormatVersion);
    put_u16(old_file, kSaveHeaderSize);
    put_u32(old_file, kSaveBackendNative);
    put_u32(old_file, 1);
    put_u32(old_file, static_cast<std::uint32_t>(payload.size()));
    put_u64(old_file, 0); // hash placeholder
    put_u32(old_file, 0);
    old_file.insert(old_file.end(), payload.begin(), payload.end());
    repair_payload_hash(old_file);
    const JCResult<JCStateRecordSet> old_decoded = jc_deserialize_state_records(old_file);
    REQUIRE(old_decoded.has_value());
    REQUIRE(old_decoded.value().size() == 1);
    REQUIRE(old_decoded.value()[0].kind == JCRecordKind::checkpoint_immediate);
    const auto &old_checkpoint = std::get<JCCheckpointRecord>(old_decoded.value()[0].payload);
    REQUIRE(old_checkpoint.checkpoint_id == 42);
    REQUIRE(old_checkpoint.mission_tick == 0); // v1 carries no tick
    // The migration path: a decoded v1 set re-serializes at the latest schema
    // (v2), deterministically, and still restores the same checkpoint id.
    const std::vector<std::uint8_t> migrated = serialize_or_fail(old_decoded.value());
    REQUIRE(read_u16(migrated, kSaveHeaderSize + 2) == 2);
    const JCResult<JCStateRecordSet> migrated_decoded = jc_deserialize_state_records(migrated);
    REQUIRE(migrated_decoded.has_value());
    const auto &migrated_checkpoint =
        std::get<JCCheckpointRecord>(migrated_decoded.value()[0].payload);
    REQUIRE(migrated_checkpoint.checkpoint_id == 42);
    REQUIRE(migrated_checkpoint.mission_tick == 0);
}

TEST_CASE("Save system: the mission_flow record schema is appended independently") {
    JCStateRecordSet records;
    JCStateRecord record;
    record.kind = JCRecordKind::mission_flow;
    record.stable_id = 1;
    record.payload = JCMissionFlowRecord{};
    records.push_back(record);
    std::vector<std::uint8_t> bytes = serialize_or_fail(records);
    // The serializer writes the latest schema (2: JCMF v3 relay state).
    REQUIRE(read_u16(bytes, kSaveHeaderSize) ==
            static_cast<std::uint16_t>(JCRecordKind::mission_flow));
    REQUIRE(read_u16(bytes, kSaveHeaderSize + 2) == 2);
    // The previous schema (1: JCMF v2 blob) still reads.
    bytes[kSaveHeaderSize + 2] = 1;
    repair_payload_hash(bytes);
    const JCResult<JCStateRecordSet> v1 = jc_deserialize_state_records(bytes);
    REQUIRE(v1.has_value());
    REQUIRE(v1.value().size() == 1);
    REQUIRE(v1.value()[0].kind == JCRecordKind::mission_flow);
    // A future schema (3) rejects with the named reason.
    bytes[kSaveHeaderSize + 2] = 3;
    repair_payload_hash(bytes);
    const JCResult<JCStateRecordSet> future = jc_deserialize_state_records(bytes);
    REQUIRE_FALSE(future.has_value());
    REQUIRE(future.error().reason == "unknown_schema_version");
}

namespace {

// One record per kind with a default (finite, deterministic) payload, used by
// the version-policy gate below. Identity fields are set so the set validates.
JCStateRecord default_record(JCRecordKind kind, std::uint32_t stable_id) {
    JCStateRecord record;
    record.kind = kind;
    record.stable_id = stable_id;
    switch (kind) {
    case JCRecordKind::mission_cursor:
        record.payload = JCMissionCursorRecord{1, 2};
        break;
    case JCRecordKind::player_state:
        record.payload = JCPlayerStateRecord{100.0F, 25.0F, 30, 1};
        break;
    case JCRecordKind::spawn_mask:
        record.payload = JCSpawnMaskRecord{0x1u};
        break;
    case JCRecordKind::agent_entry:
        record.payload = JCAgentStateRecord{stable_id, 1.0F, 2.0F, 3.0F, 1.0F};
        break;
    case JCRecordKind::vehicle_entry:
        record.payload = JCVehicleStateRecord{stable_id, 1.0F, 2.0F, 3.0F, 4.0F};
        break;
    case JCRecordKind::rng_state:
        record.payload = JCRngStateRecord{0x1234u};
        break;
    case JCRecordKind::checkpoint_immediate:
    case JCRecordKind::checkpoint_delayed:
        record.payload = JCCheckpointRecord{7, 8};
        break;
    case JCRecordKind::ragdoll_warm_state:
        record.payload = JCRagdollWarmStateRecord{};
        break;
    case JCRecordKind::mission_flow:
        record.payload = JCMissionFlowRecord{};
        break;
    case JCRecordKind::session_state:
        record.payload = JCSessionStateRecord{};
        break;
    case JCRecordKind::vehicle_physics_state:
        record.payload = JCVehiclePhysicsStateRecord{};
        break;
    case JCRecordKind::floating_body_state:
        record.payload = JCFloatingBodyStateRecord{};
        break;
    }
    return record;
}

} // namespace

TEST_CASE("Save system: the version policy is uniform across every record kind") {
    // Every known kind has a latest schema, a payload size for it, a stable
    // name, and no payload at schema 0 or at latest+1 (the rejection table).
    const std::uint16_t last = static_cast<std::uint16_t>(JCRecordKind::floating_body_state);
    REQUIRE(last >= 1);
    JCStateRecordSet latest;
    std::uint32_t stable_id = 1;
    for (std::uint16_t value = 1; value <= last; ++value) {
        const auto kind = static_cast<JCRecordKind>(value);
        INFO(jc_record_kind_name(kind));
        const std::uint16_t version = jc_record_kind_latest_schema_version(kind);
        REQUIRE(version >= 1);
        REQUIRE(jc_record_payload_size(kind, version) > 0);
        REQUIRE(jc_record_payload_size(kind, 0) == 0);
        REQUIRE(jc_record_payload_size(kind, static_cast<std::uint16_t>(version + 1)) == 0);
        const char *name = jc_record_kind_name(kind);
        REQUIRE(std::string(name) != "unknown");
        REQUIRE(jc_record_kind_from_name(name) == kind);
        latest.push_back(default_record(kind, stable_id++));
    }
    REQUIRE(latest.size() == last);

    // The current (latest) schema round-trips for every kind in one set.
    const std::vector<std::uint8_t> bytes = serialize_or_fail(latest);
    const JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == latest.size());
    REQUIRE(jc_state_set_hash(decoded.value()) == jc_state_set_hash(latest));

    // Walk the records: the stored schema is the latest, the payload size is
    // the table value, and a bumped (future) or zero schema rejects the whole
    // file cleanly - for EVERY kind, so no kind silently accepts an unknown
    // version.
    std::size_t offset = kSaveHeaderSize;
    for (std::uint16_t value = 1; value <= last; ++value) {
        const auto kind = static_cast<JCRecordKind>(value);
        INFO(jc_record_kind_name(kind));
        REQUIRE(read_u16(bytes, offset) == value);
        const std::uint16_t version = read_u16(bytes, offset + 2);
        REQUIRE(version == jc_record_kind_latest_schema_version(kind));
        const std::uint16_t payload_size = read_u16(bytes, offset + 8);
        REQUIRE(payload_size == jc_record_payload_size(kind, version));

        std::vector<std::uint8_t> future = bytes;
        future[offset + 2] = static_cast<std::uint8_t>(version + 1);
        repair_payload_hash(future);
        const JCResult<JCStateRecordSet> future_result = jc_deserialize_state_records(future);
        REQUIRE_FALSE(future_result.has_value());
        REQUIRE(future_result.error().reason == "unknown_schema_version");

        std::vector<std::uint8_t> zero = bytes;
        zero[offset + 2] = 0;
        repair_payload_hash(zero);
        const JCResult<JCStateRecordSet> zero_result = jc_deserialize_state_records(zero);
        REQUIRE_FALSE(zero_result.has_value());
        REQUIRE(zero_result.error().reason == "unknown_schema_version");

        offset += 10 + payload_size;
    }
    REQUIRE(offset == bytes.size());
}
TEST_CASE("Save system: native v1 byte-identity is a fidelity target, not a claim") {
    // The native remaster save format is named JC26SAVE in
    // docs/decoding-reference.md 8.3, but its byte layout is NOT decoded
    // anywhere in this repository, and the original JCSaves.sav is a
    // DIFFERENT format (decoding-reference 13.18) that this seam never
    // reinterprets. So byte-identity with the native v1 layout is a
    // documented fidelity target: this test pins what IS claimed — the
    // versioned format round-trips exactly and the header carries the
    // declared magic/version/backend.
    const JCStateRecordSet records = make_sample_set();
    const std::vector<std::uint8_t> bytes = serialize_or_fail(records);
    REQUIRE(bytes.size() >= kSaveHeaderSize);
    REQUIRE(read_u32(bytes, 0) == kSaveMagic);
    REQUIRE(read_u16(bytes, 4) == kSaveFormatVersion);
    REQUIRE(read_u16(bytes, 6) == kSaveHeaderSize);
    REQUIRE(read_u32(bytes, 8) == kSaveBackendNative);
    const JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(record_sets_equal(records, decoded.value()));
}
TEST_CASE("Save system: capture -> mutate -> restore == uninterrupted continuation") {
    // Capture the save point, mutate in-process, serialize the mutated
    // state, then restore it into a target holding the save point. The
    // restored set must equal the post-mutation set — the same state an
    // uninterrupted session would hold (no save/restore side effects).
    const JCStateRecordSet save_point = make_sample_set();
    const std::vector<std::uint8_t> saved = serialize_or_fail(save_point);
    JCStateRecordSet working = save_point;
    // Mutations: player takes damage, an agent spawns, the cursor advances.
    std::get<JCPlayerStateRecord>(working[1].payload).health = 12.5F;
    std::get<JCPlayerStateRecord>(working[1].payload).ammo = 40;
    std::get<JCMissionCursorRecord>(working[0].payload).cursor = 4;
    working.push_back(JCStateRecord{JCRecordKind::agent_entry, 12,
                                    JCAgentStateRecord{12, 3.0F, 0.0F, 0.0F, 1.0F}});
    // The uninterrupted reference: the same mutations applied directly.
    const std::uint64_t uninterrupted_hash = jc_state_set_hash(working);
    const std::vector<std::uint8_t> mutated_bytes = serialize_or_fail(working);
    // Restore into the save-point target.
    JCStateRecordSet target = save_point;
    JCStateRestoreGate gate;
    gate.restore_enabled = true;
    gate.required_mission_id = 7;
    const JCResult<std::size_t> applied = jc_apply_state_restore(target, mutated_bytes, gate);
    REQUIRE(applied.has_value());
    REQUIRE(applied.value() == working.size());
    REQUIRE(jc_state_set_hash(target) == uninterrupted_hash);
    REQUIRE(record_sets_equal(target, working));
    // The save point itself is untouched by the restore (byte-stable).
    const JCResult<JCStateRecordSet> saved_again = jc_deserialize_state_records(saved);
    REQUIRE(saved_again.has_value());
    REQUIRE(record_sets_equal(save_point, saved_again.value()));
}
TEST_CASE("Save system: restore is explicit and default-off") {
    const JCStateRecordSet records = make_sample_set();
    const std::vector<std::uint8_t> bytes = serialize_or_fail(records);
    JCStateRecordSet target = make_sample_set();
    std::get<JCPlayerStateRecord>(target[1].payload).health = 1.0F;
    const std::uint64_t target_hash = jc_state_set_hash(target);
    // Default gate: restore_enabled == false -> an unrequested restore is
    // refused with the named reason; the target is a no-op.
    const JCStateRestoreGate default_gate;
    REQUIRE_FALSE(default_gate.restore_enabled);
    const JCResult<std::size_t> refused = jc_apply_state_restore(target, bytes, default_gate);
    REQUIRE_FALSE(refused.has_value());
    REQUIRE(refused.error().reason == "restore_not_requested");
    REQUIRE(jc_state_set_hash(target) == target_hash);
    // Cross-backend restore fails closed with a named reason.
    JCStateRestoreGate other_backend;
    other_backend.restore_enabled = true;
    other_backend.expected_backend = 2; // not the native backend
    const JCResult<std::size_t> refused_backend =
        jc_apply_state_restore(target, bytes, other_backend);
    REQUIRE_FALSE(refused_backend.has_value());
    REQUIRE(refused_backend.error().reason == "backend_mismatch");
    REQUIRE(jc_state_set_hash(target) == target_hash);
    // Mission binding: a required mission id the set does not carry fails
    // closed; the carried id restores.
    JCStateRestoreGate wrong_mission;
    wrong_mission.restore_enabled = true;
    wrong_mission.required_mission_id = 999;
    const JCResult<std::size_t> refused_mission =
        jc_apply_state_restore(target, bytes, wrong_mission);
    REQUIRE_FALSE(refused_mission.has_value());
    REQUIRE(refused_mission.error().reason == "mission_mismatch");
    REQUIRE(jc_state_set_hash(target) == target_hash);
    JCStateRestoreGate right_mission;
    right_mission.restore_enabled = true;
    right_mission.required_mission_id = 7;
    const JCResult<std::size_t> applied = jc_apply_state_restore(target, bytes, right_mission);
    REQUIRE(applied.has_value());
    REQUIRE(record_sets_equal(target, records));
}
TEST_CASE("Save system: record kind names and schema helpers are deterministic") {
    REQUIRE(std::string(jc_record_kind_name(JCRecordKind::mission_cursor)) == "mission_cursor");
    REQUIRE(std::string(jc_record_kind_name(JCRecordKind::checkpoint_delayed)) ==
            "checkpoint_delayed");
    REQUIRE(jc_record_kind_from_name("agent_entry") == JCRecordKind::agent_entry);
    REQUIRE_FALSE(jc_record_kind_from_name("nonsense").has_value());
    REQUIRE(jc_record_kind_from_name("mission_cursor") == JCRecordKind::mission_cursor);
    REQUIRE(std::string(jc_validation_error_name(JCStateValidationError::trailing_bytes)) ==
            "trailing_bytes");
    REQUIRE(std::string(jc_restore_refusal_name(JCStateRestoreRefusal::restore_not_requested)) ==
            "restore_not_requested");
    // Unknown schema versions have no payload size (a validation rejection).
    REQUIRE(jc_record_payload_size(JCRecordKind::rng_state, 2) == 0);
    REQUIRE(jc_record_payload_size(JCRecordKind::mission_cursor, 1) == 8);
}

// --- W11.6: session-state record + save slots --------------------------------

namespace {

// One deterministic JCSessionStateRecord with every field non-default.
JCSessionStateRecord make_session_record() {
    JCSessionStateRecord record;
    record.tick = 4321;
    record.flow = 3; // Playing (JCGameFlowState)
    record.substates = 6;
    record.player_flags = 0x5; // grounded | snapped_down
    record.position = {12.5F, -3.25F, 900.0F};
    record.velocity = {1.5F, -0.5F, 0.25F};
    record.anim_state = 4; // Fall (JcAnimState)
    record.anim_time = 0.375F;
    record.anim_tick = 77;
    record.water_present = 1;
    record.water_state = 2; // Swimming
    record.water_depth = 1.75F;
    record.water_submerged = 1;
    record.water_ticks = 19;
    return record;
}

JCStateRecordSet make_session_set() {
    JCStateRecord session;
    session.kind = JCRecordKind::session_state;
    session.stable_id = 0;
    session.payload = make_session_record();
    JCStateRecord mission;
    mission.kind = JCRecordKind::mission_cursor;
    mission.stable_id = 100;
    mission.payload = JCMissionCursorRecord{7, 3};
    return {session, mission};
}

// One temp directory per test instance, removed on destruction. No wall clock
// (a process-local counter names it); tests run sequentially.
class TempSlotDir {
public:
    TempSlotDir() {
        static int counter = 0;
        path_ = std::filesystem::temp_directory_path() /
                ("just_godot_slot_tests_" + std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_, ec);
    }
    ~TempSlotDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempSlotDir(const TempSlotDir &) = delete;
    TempSlotDir &operator=(const TempSlotDir &) = delete;
    std::string path() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

std::vector<std::uint8_t> read_slot_file(const std::string &path) {
    std::ifstream stream(path, std::ios::binary);
    REQUIRE(stream.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(stream),
                                     std::istreambuf_iterator<char>());
}

void write_slot_file(const std::string &path, const std::vector<std::uint8_t> &bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    REQUIRE(stream.good());
    stream.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
}

JCSaveSlotMetadata make_slot_metadata(std::uint32_t slot, const char *label) {
    JCSaveSlotMetadata metadata;
    metadata.slot = slot;
    metadata.tick = 100 + slot;
    metadata.mission = "A1M1";
    metadata.label = label;
    metadata.objective = "OBJ_1";
    return metadata;
}

} // namespace

TEST_CASE("Save system: the session-state record round-trips field-exact") {
    const JCStateRecordSet original = make_session_set();
    const std::vector<std::uint8_t> bytes = serialize_or_fail(original);
    const JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == 2);
    REQUIRE(decoded.value()[0].kind == JCRecordKind::session_state);
    const auto &session = std::get<JCSessionStateRecord>(decoded.value()[0].payload);
    const JCSessionStateRecord expected = make_session_record();
    REQUIRE(session.tick == expected.tick);
    REQUIRE(session.flow == expected.flow);
    REQUIRE(session.substates == expected.substates);
    REQUIRE(session.player_flags == expected.player_flags);
    REQUIRE(session.position == expected.position);
    REQUIRE(session.velocity == expected.velocity);
    REQUIRE(session.anim_state == expected.anim_state);
    REQUIRE(session.anim_time == expected.anim_time);
    REQUIRE(session.anim_tick == expected.anim_tick);
    REQUIRE(session.water_present == expected.water_present);
    REQUIRE(session.water_state == expected.water_state);
    REQUIRE(session.water_depth == expected.water_depth);
    REQUIRE(session.water_submerged == expected.water_submerged);
    REQUIRE(session.water_ticks == expected.water_ticks);
    // Stable name + schema table entry.
    REQUIRE(std::string(jc_record_kind_name(JCRecordKind::session_state)) == "session_state");
    REQUIRE(jc_record_kind_from_name("session_state") == JCRecordKind::session_state);
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::session_state) == 1);
    REQUIRE(jc_record_payload_size(JCRecordKind::session_state, 1) == 63);
    // Non-finite floats are rejected before any bytes are produced.
    JCStateRecordSet broken = original;
    std::get<JCSessionStateRecord>(broken[0].payload).velocity[1] =
        std::numeric_limits<float>::quiet_NaN();
    REQUIRE_FALSE(jc_serialize_state_records(broken).has_value());
}

TEST_CASE("Save system: the vehicle-physics record round-trips field-exact (W7.3)") {
    JCStateRecord record;
    record.kind = JCRecordKind::vehicle_physics_state;
    record.stable_id = 0x80000005u;
    JCVehiclePhysicsStateRecord payload;
    payload.stable_index = 5;
    payload.position = {10.5F, 1.25F, -3.0F};
    payload.rotation = {0.0F, 0.3826834F, 0.0F, 0.9238795F}; // 45 deg yaw
    payload.linear_velocity = {1.5F, -0.25F, 8.0F};
    payload.engine_rpm = 3210.5F;
    payload.clutch_slip_rpm = 810.25F;
    payload.clutch_transmitted_torque = 175.5F;
    payload.current_gear = 2;
    record.payload = payload;
    const JCStateRecordSet original{record};

    const std::vector<std::uint8_t> bytes = serialize_or_fail(original);
    const JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(bytes);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded.value().size() == 1);
    REQUIRE(decoded.value()[0].kind == JCRecordKind::vehicle_physics_state);
    const auto &restored = std::get<JCVehiclePhysicsStateRecord>(decoded.value()[0].payload);
    REQUIRE(restored.stable_index == payload.stable_index);
    REQUIRE(restored.position == payload.position);
    REQUIRE(restored.rotation == payload.rotation);
    REQUIRE(restored.linear_velocity == payload.linear_velocity);
    REQUIRE(restored.engine_rpm == payload.engine_rpm);
    REQUIRE(restored.clutch_slip_rpm == payload.clutch_slip_rpm);
    REQUIRE(restored.clutch_transmitted_torque == payload.clutch_transmitted_torque);
    REQUIRE(restored.current_gear == payload.current_gear);
    // Stable name + schema table entry (appended after session_state).
    REQUIRE(std::string(jc_record_kind_name(JCRecordKind::vehicle_physics_state)) ==
            "vehicle_physics_state");
    REQUIRE(jc_record_kind_from_name("vehicle_physics_state") ==
            JCRecordKind::vehicle_physics_state);
    REQUIRE(jc_record_kind_latest_schema_version(JCRecordKind::vehicle_physics_state) == 1);
    REQUIRE(jc_record_payload_size(JCRecordKind::vehicle_physics_state, 1) == 60);
    // The record kind is appended: every earlier kind value is unchanged.
    REQUIRE(static_cast<std::uint16_t>(JCRecordKind::vehicle_physics_state) ==
            static_cast<std::uint16_t>(JCRecordKind::session_state) + 1);
    // Non-finite floats are rejected before any bytes are produced.
    JCStateRecordSet broken = original;
    std::get<JCVehiclePhysicsStateRecord>(broken[0].payload).linear_velocity[2] =
        std::numeric_limits<float>::quiet_NaN();
    REQUIRE_FALSE(jc_serialize_state_records(broken).has_value());
}

TEST_CASE("Save slots: save/list/load/overwrite/delete round-trip") {
    const TempSlotDir dir;
    const JCSaveSlotStore store(dir.path());
    REQUIRE(store.directory() == dir.path());
    REQUIRE(store.slot_path(3) == (std::filesystem::path(dir.path()) / "slot_3.jcsave").string());
    REQUIRE(store.slot_path(kSaveSlotMaxIndex + 1).empty());

    const JCResult<JCSaveSlotListing> empty = store.list();
    REQUIRE(empty.has_value());
    REQUIRE(empty.value().slots.empty());
    REQUIRE(empty.value().invalid_slots.empty());

    const JCStateRecordSet first = make_sample_set();
    const JCResult<JCSaveSlotEntry> saved_three =
        store.save(3, make_slot_metadata(3, "Checkpoint"), first);
    const std::string save_info =
        saved_three.has_value() ? std::string() : saved_three.error().reason;
    INFO(save_info);
    REQUIRE(saved_three.has_value());
    REQUIRE(saved_three.value().metadata.slot == 3);
    REQUIRE(saved_three.value().payload_size > 0);
    REQUIRE(saved_three.value().payload_hash != 0);
    REQUIRE(store.exists(3));
    REQUIRE_FALSE(store.exists(1));

    const JCStateRecordSet second = make_session_set();
    REQUIRE(store.save(1, make_slot_metadata(1, "Manual"), second).has_value());

    const JCResult<JCSaveSlotListing> listed = store.list();
    REQUIRE(listed.has_value());
    REQUIRE(listed.value().slots.size() == 2);
    REQUIRE(listed.value().invalid_slots.empty());
    REQUIRE(listed.value().slots[0].metadata.slot == 1); // ascending, not fs order
    REQUIRE(listed.value().slots[1].metadata.slot == 3);
    REQUIRE(listed.value().slots[1].metadata == make_slot_metadata(3, "Checkpoint"));

    const JCResult<JCSaveSlotData> loaded = store.load(3);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded.value().metadata == make_slot_metadata(3, "Checkpoint"));
    REQUIRE(record_sets_equal(loaded.value().records, first));
    REQUIRE(loaded.value().payload == serialize_or_fail(first));

    // Overwrite is atomic and replaces the payload.
    REQUIRE(store.save(3, make_slot_metadata(3, "Replaced"), second).has_value());
    const JCResult<JCSaveSlotData> replaced = store.load(3);
    REQUIRE(replaced.has_value());
    REQUIRE(replaced.value().metadata.label == "Replaced");
    REQUIRE(record_sets_equal(replaced.value().records, second));

    const JCResult<JCSaveSlotEntry> metadata_only = store.metadata(1);
    REQUIRE(metadata_only.has_value());
    REQUIRE(metadata_only.value().metadata.label == "Manual");

    const JCResult<bool> removed = store.remove(3);
    REQUIRE(removed.has_value());
    REQUIRE(removed.value());
    const JCResult<bool> removed_again = store.remove(3);
    REQUIRE(removed_again.has_value());
    REQUIRE_FALSE(removed_again.value());
    REQUIRE_FALSE(store.exists(3));

    // A missing slot is a named failure.
    const JCResult<JCSaveSlotData> missing = store.load(3);
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().reason == "slot_not_found");
}

TEST_CASE("Save slots: invalid directory, slot and metadata are named failures") {
    const TempSlotDir dir;
    const JCSaveSlotStore unconfigured("");
    const JCResult<JCSaveSlotListing> no_dir = unconfigured.list();
    REQUIRE_FALSE(no_dir.has_value());
    REQUIRE(no_dir.error().reason == "invalid_directory");

    const JCSaveSlotStore store(dir.path());
    const JCResult<JCSaveSlotEntry> bad_slot =
        store.save(kSaveSlotMaxIndex + 1, make_slot_metadata(0, "x"), make_sample_set());
    REQUIRE_FALSE(bad_slot.has_value());
    REQUIRE(bad_slot.error().reason == "invalid_slot");

    JCSaveSlotMetadata long_label = make_slot_metadata(0, "x");
    long_label.label.assign(kSaveSlotMaxLabelBytes + 1, 'L');
    const JCResult<JCSaveSlotEntry> bad_meta = store.save(0, long_label, make_sample_set());
    REQUIRE_FALSE(bad_meta.has_value());
    REQUIRE(bad_meta.error().reason == "slot_metadata_invalid");

    // The metadata slot field must match the requested index.
    const JCResult<JCSaveSlotEntry> mismatched =
        store.save(0, make_slot_metadata(1, "x"), make_sample_set());
    REQUIRE_FALSE(mismatched.has_value());
    REQUIRE(mismatched.error().reason == "slot_metadata_invalid");

    // A read-only slot directory (the installation is read-only by contract;
    // slots belong outside it) is a named write failure, never a crash or a
    // half-written slot. A privileged process can bypass the permission, so
    // the assertion applies only when the write is actually refused.
    {
        const TempSlotDir readonly_dir;
        std::error_code ec;
        std::filesystem::permissions(readonly_dir.path(), std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::remove, ec);
        const JCSaveSlotStore readonly_store(readonly_dir.path());
        const JCResult<JCSaveSlotEntry> refused =
            readonly_store.save(0, make_slot_metadata(0, "x"), make_sample_set());
        std::filesystem::permissions(readonly_dir.path(), std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, ec);
        if (!refused.has_value()) {
            REQUIRE(refused.error().reason == "slot_write_failed");
            REQUIRE_FALSE(readonly_store.exists(0));
        } else {
            REQUIRE(readonly_store.remove(0).has_value());
        }
    }

    // An invalid record set is rejected before any file exists.
    JCStateRecordSet duplicate = make_sample_set();
    duplicate.push_back(duplicate[0]);
    const JCResult<JCSaveSlotEntry> bad_records =
        store.save(0, make_slot_metadata(0, "x"), duplicate);
    REQUIRE_FALSE(bad_records.has_value());
    REQUIRE(bad_records.error().reason == "duplicate_identity");
    REQUIRE_FALSE(store.exists(0));
}

TEST_CASE("Save slots: corrupt and wrong-version files are rejected cleanly") {
    const TempSlotDir dir;
    const JCSaveSlotStore store(dir.path());
    REQUIRE(store.save(0, make_slot_metadata(0, "Slot"), make_sample_set()).has_value());
    const std::string path = store.slot_path(0);
    const std::vector<std::uint8_t> good = read_slot_file(path);
    REQUIRE(read_u32(good, 0) == kSaveSlotMagic);
    REQUIRE(read_u16(good, 4) == kSaveSlotFormatVersion);

    // Wrong magic.
    std::vector<std::uint8_t> corrupt = good;
    corrupt[0] = 0x00;
    write_slot_file(path, corrupt);
    REQUIRE(store.load(0).error().reason == "bad_slot_magic");

    // Wrong version.
    corrupt = good;
    corrupt[4] = static_cast<std::uint8_t>(kSaveSlotFormatVersion + 1);
    write_slot_file(path, corrupt);
    REQUIRE(store.load(0).error().reason == "unknown_slot_version");

    // Header slot index disagreeing with the file name.
    corrupt = good;
    corrupt[8] = 9;
    write_slot_file(path, corrupt);
    REQUIRE(store.load(0).error().reason == "slot_index_mismatch");

    // Truncation.
    corrupt.assign(good.begin(), good.end() - 1);
    write_slot_file(path, corrupt);
    REQUIRE(store.load(0).error().reason == "slot_truncated");

    // A flipped payload byte fails the payload hash.
    corrupt = good;
    corrupt.back() ^= 0xFF;
    write_slot_file(path, corrupt);
    REQUIRE(store.load(0).error().reason == "slot_hash_mismatch");

    // Re-stamped hash over an invalid record set: the inner validation names
    // the payload failure and nothing decodes.
    corrupt = good;
    const std::uint16_t mission_size = read_u16(corrupt, 32);
    const std::uint16_t label_size = read_u16(corrupt, 34);
    const std::uint16_t objective_size = read_u16(corrupt, 36);
    const std::size_t payload_start =
        kSaveSlotPrefixSize + mission_size + label_size + objective_size;
    corrupt[payload_start] = 0x00; // break the record-set magic
    const std::uint64_t repaired =
        fnv_payload_hash(std::vector<std::uint8_t>(corrupt.begin() + payload_start, corrupt.end()));
    for (int index = 0; index < 8; ++index) {
        corrupt[24 + index] = static_cast<std::uint8_t>((repaired >> (8 * index)) & 0xFFu);
    }
    write_slot_file(path, corrupt);
    const JCResult<JCSaveSlotData> rejected = store.load(0);
    REQUIRE_FALSE(rejected.has_value());
    REQUIRE(rejected.error().reason.rfind("slot_payload_invalid", 0) == 0);

    // A FUTURE inner record schema is rejected cleanly too: the slot layer
    // wraps the record set's named failure, never a partial decode. The first
    // record is mission_cursor (latest schema 1); bump it to 2 and repair both
    // hashes (record-set header and slot payload).
    corrupt = good;
    const std::uint16_t inner_mission = read_u16(corrupt, 32);
    const std::uint16_t inner_label = read_u16(corrupt, 34);
    const std::uint16_t inner_objective = read_u16(corrupt, 36);
    const std::size_t inner_start =
        kSaveSlotPrefixSize + inner_mission + inner_label + inner_objective;
    corrupt[inner_start + kSaveHeaderSize + 2] = 2; // schema_version = latest + 1
    const std::uint64_t inner_hash = fnv_payload_hash(
        std::vector<std::uint8_t>(corrupt.begin() + inner_start + kSaveHeaderSize, corrupt.end()));
    for (int index = 0; index < 8; ++index) {
        corrupt[inner_start + kSaveHeaderSize - 12 + index] =
            static_cast<std::uint8_t>((inner_hash >> (8 * index)) & 0xFFu);
    }
    const std::uint64_t outer_hash =
        fnv_payload_hash(std::vector<std::uint8_t>(corrupt.begin() + inner_start, corrupt.end()));
    for (int index = 0; index < 8; ++index) {
        corrupt[24 + index] = static_cast<std::uint8_t>((outer_hash >> (8 * index)) & 0xFFu);
    }
    write_slot_file(path, corrupt);
    const JCResult<JCSaveSlotData> future = store.load(0);
    REQUIRE_FALSE(future.has_value());
    REQUIRE(future.error().reason == "slot_payload_invalid: unknown_schema_version");

    // The listing reports the file as invalid (never silently dropped).
    const JCResult<JCSaveSlotListing> listed = store.list();
    REQUIRE(listed.has_value());
    REQUIRE(listed.value().slots.empty());
    REQUIRE(listed.value().invalid_slots.size() == 1);
    REQUIRE(listed.value().invalid_slots[0] == 0);

    // A non-slot file in the directory is ignored by the listing.
    write_slot_file((std::filesystem::path(dir.path()) / "notes.txt").string(), {1, 2, 3});
    const JCResult<JCSaveSlotListing> listed_again = store.list();
    REQUIRE(listed_again.has_value());
    REQUIRE(listed_again.value().invalid_slots.size() == 1);
}
