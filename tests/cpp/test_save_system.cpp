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
#include "runtime/save_system.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstring>
#include <limits>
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
