#include "runtime/save_system.hpp"
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
namespace just_godot {
namespace {
// --- canonical hash helpers (FNV-1a, plan 9.3) ------------------------------
// Same encoding as world_command_consumer.cpp / spawn_realizer.cpp /
// spawn_sink.cpp: length-prefixed complete strings, fixed field order,
// floats hashed by IEEE-754 bit pattern, no hash-container iteration order.
// The helpers are file-local by design — the seams do not share a hash
// utility.
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;
// Canonical section names of the two hash domains (mixed first so a payload
// and a record set never collide across domains).
constexpr const char *kPayloadSection = "jc_save_payload";
constexpr const char *kRecordSetSection = "jc_state_record_set";
void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}
void mix_u16(std::uint64_t &hash, std::uint16_t value) noexcept {
    for (int shift = 0; shift < 16; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}
void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}
void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}
// Length-prefixed and complete: strings are never truncated in the hash.
void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}
// Floats hash by IEEE-754 bit pattern (plan 9.3): no rounding, no epsilon,
// identical inputs identical bits.
void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}
// --- little-endian writers ---------------------------------------------------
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
void put_f32(std::vector<std::uint8_t> &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}
// --- bounded little-endian reader --------------------------------------------
// Cursor over a byte span; every read is bounds-checked. `offset` is the
// byte position of the NEXT unread byte, so a failed read reports the exact
// position where decoding stopped (JCError offset).
class LeReader {
public:
    LeReader(const std::span<const std::uint8_t> bytes) : bytes_(bytes) {}
    std::size_t offset() const noexcept { return offset_; }
    std::size_t size() const noexcept { return bytes_.size(); }
    bool read_u16(std::uint16_t &value) {
        if (offset_ + 2 > bytes_.size()) {
            return false;
        }
        value = static_cast<std::uint16_t>(bytes_[offset_] |
                                           (static_cast<std::uint16_t>(bytes_[offset_ + 1]) << 8));
        offset_ += 2;
        return true;
    }
    bool read_u32(std::uint32_t &value) {
        if (offset_ + 4 > bytes_.size()) {
            return false;
        }
        std::uint32_t result = 0;
        for (int index = 0; index < 4; ++index) {
            result |= static_cast<std::uint32_t>(bytes_[offset_ + index]) << (8 * index);
        }
        offset_ += 4;
        value = result;
        return true;
    }
    bool read_u64(std::uint64_t &value) {
        std::uint32_t low = 0;
        std::uint32_t high = 0;
        if (!read_u32(low) || !read_u32(high)) {
            return false;
        }
        value = static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32);
        return true;
    }
    bool read_f32(float &value) {
        std::uint32_t bits = 0;
        if (!read_u32(bits)) {
            return false;
        }
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }
    bool read_bytes(std::size_t count, const std::uint8_t *&first) {
        if (count > bytes_.size() - offset_) {
            return false;
        }
        first = bytes_.data() + offset_;
        offset_ += count;
        return true;
    }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t offset_ = 0;
};
// --- error helpers -----------------------------------------------------------
JCError save_error(JCErrorCode code, JCOffset offset, std::string_view reason) {
    JCError error;
    error.code = code;
    error.source = "jc_save_system";
    error.offset = offset;
    error.reason = std::string(reason);
    return error;
}
JCError validation_error(JCStateValidationError reason, JCErrorCode code, JCOffset offset) {
    return save_error(code, offset, jc_validation_error_name(reason));
}
// FNV-1a over the payload bytes with the payload section name mixed first.
std::uint64_t payload_hash(const std::uint8_t *first, std::size_t count) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kPayloadSection);
    for (std::size_t index = 0; index < count; ++index) {
        mix_byte(hash, first[index]);
    }
    return hash;
}
// Hash of one record payload's typed fields (serialize-side validation and
// jc_state_set_hash share this per-record mixing).
void mix_record(std::uint64_t &hash, const JCStateRecord &record) noexcept {
    mix_u16(hash, static_cast<std::uint16_t>(record.kind));
    mix_u32(hash, record.stable_id);
    std::visit([&](const auto &payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, JCMissionCursorRecord>) {
            mix_u32(hash, payload.mission_id);
            mix_u32(hash, payload.cursor);
        } else if constexpr (std::is_same_v<T, JCPlayerStateRecord>) {
            mix_f32(hash, payload.health);
            mix_f32(hash, payload.armour);
            mix_u32(hash, static_cast<std::uint32_t>(payload.ammo));
            mix_u16(hash, payload.weapon);
        } else if constexpr (std::is_same_v<T, JCSpawnMaskRecord>) {
            mix_u64(hash, payload.mask);
        } else if constexpr (std::is_same_v<T, JCAgentStateRecord>) {
            mix_u32(hash, payload.stable_index);
            mix_f32(hash, payload.x);
            mix_f32(hash, payload.y);
            mix_f32(hash, payload.z);
            mix_f32(hash, payload.health);
        } else if constexpr (std::is_same_v<T, JCVehicleStateRecord>) {
            mix_u32(hash, payload.stable_index);
            mix_f32(hash, payload.x);
            mix_f32(hash, payload.y);
            mix_f32(hash, payload.z);
            mix_f32(hash, payload.speed);
        } else if constexpr (std::is_same_v<T, JCRngStateRecord>) {
            mix_u64(hash, payload.state);
        } else if constexpr (std::is_same_v<T, JCCheckpointRecord>) {
            mix_u32(hash, payload.checkpoint_id);
            mix_u32(hash, payload.mission_tick);
        } else if constexpr (std::is_same_v<T, JCRagdollWarmStateRecord>) {
            // Opaque blob bytes: mixed byte-wise (the blob carries its own
            // version + hash; the record hash covers exactly those bytes).
            for (const std::uint8_t byte : payload.bytes) {
                mix_byte(hash, byte);
            }
        } else if constexpr (std::is_same_v<T, JCMissionFlowRecord>) {
            // Opaque mission-flow blob: same rule as the ragdoll warm state.
            for (const std::uint8_t byte : payload.bytes) {
                mix_byte(hash, byte);
            }
        }
    }, record.payload);
}
} // namespace
const char *jc_record_kind_name(JCRecordKind kind) noexcept {
    switch (kind) {
    case JCRecordKind::mission_cursor:
        return "mission_cursor";
    case JCRecordKind::player_state:
        return "player_state";
    case JCRecordKind::spawn_mask:
        return "spawn_mask";
    case JCRecordKind::agent_entry:
        return "agent_entry";
    case JCRecordKind::vehicle_entry:
        return "vehicle_entry";
    case JCRecordKind::rng_state:
        return "rng_state";
    case JCRecordKind::checkpoint_immediate:
        return "checkpoint_immediate";
    case JCRecordKind::checkpoint_delayed:
        return "checkpoint_delayed";
    case JCRecordKind::ragdoll_warm_state:
        return "ragdoll_warm_state";
    case JCRecordKind::mission_flow:
        return "mission_flow";
    }
    return "unknown";
}
std::optional<JCRecordKind> jc_record_kind_from_name(std::string_view name) noexcept {
    for (std::uint16_t value = 1; value <= static_cast<std::uint16_t>(JCRecordKind::mission_flow);
         ++value) {
        if (name == jc_record_kind_name(static_cast<JCRecordKind>(value))) {
            return static_cast<JCRecordKind>(value);
        }
    }
    return std::nullopt;
}
std::uint16_t jc_record_kind_latest_schema_version(JCRecordKind kind) noexcept {
    switch (kind) {
    case JCRecordKind::checkpoint_immediate:
    case JCRecordKind::checkpoint_delayed:
        // v1 = checkpoint_id only; v2 appends mission_tick. Appending a
        // schema bumps only this value; the reader keeps accepting v1.
        return 2;
    case JCRecordKind::mission_cursor:
    case JCRecordKind::player_state:
    case JCRecordKind::spawn_mask:
    case JCRecordKind::agent_entry:
    case JCRecordKind::vehicle_entry:
    case JCRecordKind::rng_state:
    case JCRecordKind::ragdoll_warm_state:
    case JCRecordKind::mission_flow:
        // v1 = the versioned ragdoll warm-state blob (the blob carries its
        // own inner format version; appending an inner schema bumps the
        // blob's version AND this record schema together). mission_flow
        // follows the same rule: v1 = the current mission-flow inner format.
        return 1;
    }
    return 0;
}
std::uint16_t jc_record_payload_size(JCRecordKind kind, std::uint16_t schema_version) noexcept {
    switch (kind) {
    case JCRecordKind::mission_cursor:
        return schema_version == 1 ? 8 : 0;
    case JCRecordKind::player_state:
        // health f32 + armour f32 + ammo i32 + weapon u16 (packed, no padding)
        return schema_version == 1 ? 14 : 0;
    case JCRecordKind::spawn_mask:
        return schema_version == 1 ? 8 : 0;
    case JCRecordKind::agent_entry:
        // stable_index u32 + x/y/z/health f32
        return schema_version == 1 ? 20 : 0;
    case JCRecordKind::vehicle_entry:
        // stable_index u32 + x/y/z/speed f32
        return schema_version == 1 ? 20 : 0;
    case JCRecordKind::rng_state:
        return schema_version == 1 ? 8 : 0;
    case JCRecordKind::checkpoint_immediate:
    case JCRecordKind::checkpoint_delayed:
        if (schema_version == 1) {
            return 4; // checkpoint_id only
        }
        if (schema_version == 2) {
            return 8; // checkpoint_id + mission_tick
        }
        return 0;
    case JCRecordKind::ragdoll_warm_state:
        // v1 = the complete versioned blob (magic + version + sizes + hash +
        // payload); the size is the ragdoll layout constant (2428 bytes for
        // the current inner format — inside the u16 record payload bound).
        return schema_version == 1 ? static_cast<std::uint16_t>(kJCRagdollWarmStateBlobBytes) : 0;
    case JCRecordKind::mission_flow:
        // v1 = the complete versioned mission-flow blob (fixed capacity; the
        // blob's own payload size field bounds the used prefix).
        return schema_version == 1 ? static_cast<std::uint16_t>(kJCMissionCheckpointBlobBytes) : 0;
    }
    return 0;
}
const char *jc_validation_error_name(JCStateValidationError reason) noexcept {
    switch (reason) {
    case JCStateValidationError::none:
        return "none";
    case JCStateValidationError::bad_magic:
        return "bad_magic";
    case JCStateValidationError::unknown_format_version:
        return "unknown_format_version";
    case JCStateValidationError::bad_header_size:
        return "bad_header_size";
    case JCStateValidationError::unknown_backend:
        return "unknown_backend";
    case JCStateValidationError::reserved_nonzero:
        return "reserved_nonzero";
    case JCStateValidationError::truncated_data:
        return "truncated_data";
    case JCStateValidationError::excessive_count:
        return "excessive_count";
    case JCStateValidationError::excessive_payload:
        return "excessive_payload";
    case JCStateValidationError::hash_mismatch:
        return "hash_mismatch";
    case JCStateValidationError::unknown_record_kind:
        return "unknown_record_kind";
    case JCStateValidationError::unknown_schema_version:
        return "unknown_schema_version";
    case JCStateValidationError::bad_record_size:
        return "bad_record_size";
    case JCStateValidationError::duplicate_identity:
        return "duplicate_identity";
    case JCStateValidationError::non_finite_value:
        return "non_finite_value";
    case JCStateValidationError::trailing_bytes:
        return "trailing_bytes";
    case JCStateValidationError::kind_payload_mismatch:
        return "kind_payload_mismatch";
    }
    return "unknown";
}
const char *jc_restore_refusal_name(JCStateRestoreRefusal refusal) noexcept {
    switch (refusal) {
    case JCStateRestoreRefusal::restore_not_requested:
        return "restore_not_requested";
    case JCStateRestoreRefusal::backend_mismatch:
        return "backend_mismatch";
    case JCStateRestoreRefusal::mission_mismatch:
        return "mission_mismatch";
    }
    return "unknown";
}
JCResult<std::vector<std::uint8_t>> jc_serialize_state_records(const JCStateRecordSet &records) {
    // Validate FIRST: bounded count, known kinds matching their payload
    // variant, unique stable identities, finite floats. On failure no bytes
    // are produced (invalid_argument, reason = named validation).
    if (records.size() > kSaveMaxRecordCount) {
        return JCResult<std::vector<std::uint8_t>>::err(validation_error(
            JCStateValidationError::excessive_count, JCErrorCode::invalid_argument, 0));
    }
    for (std::size_t index = 0; index < records.size(); ++index) {
        const JCStateRecord &record = records[index];
        const JCOffset offset = static_cast<JCOffset>(index);
        if (jc_record_kind_latest_schema_version(record.kind) == 0) {
            return JCResult<std::vector<std::uint8_t>>::err(
                validation_error(JCStateValidationError::unknown_record_kind,
                                 JCErrorCode::invalid_argument, offset));
        }
        bool payload_matches = false;
        std::visit([&](const auto &payload) {
            using T = std::decay_t<decltype(payload)>;
            if constexpr (std::is_same_v<T, JCMissionCursorRecord>) {
                payload_matches = record.kind == JCRecordKind::mission_cursor;
            } else if constexpr (std::is_same_v<T, JCPlayerStateRecord>) {
                payload_matches = record.kind == JCRecordKind::player_state;
            } else if constexpr (std::is_same_v<T, JCSpawnMaskRecord>) {
                payload_matches = record.kind == JCRecordKind::spawn_mask;
            } else if constexpr (std::is_same_v<T, JCAgentStateRecord>) {
                payload_matches = record.kind == JCRecordKind::agent_entry;
            } else if constexpr (std::is_same_v<T, JCVehicleStateRecord>) {
                payload_matches = record.kind == JCRecordKind::vehicle_entry;
            } else if constexpr (std::is_same_v<T, JCRngStateRecord>) {
                payload_matches = record.kind == JCRecordKind::rng_state;
            } else if constexpr (std::is_same_v<T, JCCheckpointRecord>) {
                payload_matches = record.kind == JCRecordKind::checkpoint_immediate ||
                                  record.kind == JCRecordKind::checkpoint_delayed;
            } else if constexpr (std::is_same_v<T, JCRagdollWarmStateRecord>) {
                payload_matches = record.kind == JCRecordKind::ragdoll_warm_state;
            } else if constexpr (std::is_same_v<T, JCMissionFlowRecord>) {
                payload_matches = record.kind == JCRecordKind::mission_flow;
            }
        }, record.payload);
        if (!payload_matches) {
            return JCResult<std::vector<std::uint8_t>>::err(
                validation_error(JCStateValidationError::kind_payload_mismatch,
                                 JCErrorCode::invalid_argument, offset));
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (records[other].stable_id == record.stable_id) {
                return JCResult<std::vector<std::uint8_t>>::err(
                    validation_error(JCStateValidationError::duplicate_identity,
                                     JCErrorCode::invalid_argument, offset));
            }
        }
    }
    // Non-finite check per kind (explicit: the only float-carrying records).
    for (std::size_t index = 0; index < records.size(); ++index) {
        const JCStateRecord &record = records[index];
        const JCOffset offset = static_cast<JCOffset>(index);
        bool finite_failed = false;
        std::visit([&](const auto &payload) {
            using T = std::decay_t<decltype(payload)>;
            if constexpr (std::is_same_v<T, JCPlayerStateRecord>) {
                if (!std::isfinite(payload.health) || !std::isfinite(payload.armour)) {
                    finite_failed = true;
                }
            } else if constexpr (std::is_same_v<T, JCAgentStateRecord>) {
                if (!std::isfinite(payload.x) || !std::isfinite(payload.y) ||
                    !std::isfinite(payload.z) || !std::isfinite(payload.health)) {
                    finite_failed = true;
                }
            } else if constexpr (std::is_same_v<T, JCVehicleStateRecord>) {
                if (!std::isfinite(payload.x) || !std::isfinite(payload.y) ||
                    !std::isfinite(payload.z) || !std::isfinite(payload.speed)) {
                    finite_failed = true;
                }
            }
        }, record.payload);
        if (finite_failed) {
            return JCResult<std::vector<std::uint8_t>>::err(validation_error(
                JCStateValidationError::non_finite_value, JCErrorCode::invalid_argument, offset));
        }
    }
    // Encode: header (payload hash mixed over the records region) + records.
    std::vector<std::uint8_t> payload;
    payload.reserve(records.size() * 32);
    for (const JCStateRecord &record : records) {
        const std::uint16_t schema = jc_record_kind_latest_schema_version(record.kind);
        put_u16(payload, static_cast<std::uint16_t>(record.kind));
        put_u16(payload, schema);
        put_u32(payload, record.stable_id);
        put_u16(payload, 0); // payload_size placeholder; patched below
        const std::size_t record_start = payload.size();
        std::visit([&](const auto &typed) {
            using T = std::decay_t<decltype(typed)>;
            if constexpr (std::is_same_v<T, JCMissionCursorRecord>) {
                put_u32(payload, typed.mission_id);
                put_u32(payload, typed.cursor);
            } else if constexpr (std::is_same_v<T, JCPlayerStateRecord>) {
                put_f32(payload, typed.health);
                put_f32(payload, typed.armour);
                put_u32(payload, static_cast<std::uint32_t>(typed.ammo));
                put_u16(payload, typed.weapon);
            } else if constexpr (std::is_same_v<T, JCSpawnMaskRecord>) {
                put_u64(payload, typed.mask);
            } else if constexpr (std::is_same_v<T, JCAgentStateRecord>) {
                put_u32(payload, typed.stable_index);
                put_f32(payload, typed.x);
                put_f32(payload, typed.y);
                put_f32(payload, typed.z);
                put_f32(payload, typed.health);
            } else if constexpr (std::is_same_v<T, JCVehicleStateRecord>) {
                put_u32(payload, typed.stable_index);
                put_f32(payload, typed.x);
                put_f32(payload, typed.y);
                put_f32(payload, typed.z);
                put_f32(payload, typed.speed);
            } else if constexpr (std::is_same_v<T, JCRngStateRecord>) {
                put_u64(payload, typed.state);
            } else if constexpr (std::is_same_v<T, JCCheckpointRecord>) {
                put_u32(payload, typed.checkpoint_id);
                put_u32(payload, typed.mission_tick);
            } else if constexpr (std::is_same_v<T, JCRagdollWarmStateRecord>) {
                // Opaque blob bytes, verbatim (the blob is self-describing:
                // magic + version + size + hash + payload).
                payload.insert(payload.end(), typed.bytes.begin(), typed.bytes.end());
            } else if constexpr (std::is_same_v<T, JCMissionFlowRecord>) {
                // Opaque mission-flow blob bytes, verbatim (same rule).
                payload.insert(payload.end(), typed.bytes.begin(), typed.bytes.end());
            }
        }, record.payload);
        const std::uint16_t payload_size =
            static_cast<std::uint16_t>(payload.size() - record_start);
        // Patch the record's payload_size field (written after the payload so
        // the size is exact; the header fields before it are already placed).
        const std::size_t size_field = record_start - 2;
        payload[size_field] = static_cast<std::uint8_t>(payload_size & 0xFFu);
        payload[size_field + 1] = static_cast<std::uint8_t>((payload_size >> 8) & 0xFFu);
    }
    std::vector<std::uint8_t> out;
    out.reserve(kSaveHeaderSize + payload.size());
    put_u32(out, kSaveMagic);
    put_u16(out, kSaveFormatVersion);
    put_u16(out, kSaveHeaderSize);
    put_u32(out, kSaveBackendNative);
    put_u32(out, static_cast<std::uint32_t>(records.size()));
    put_u32(out, static_cast<std::uint32_t>(payload.size()));
    put_u64(out, payload_hash(payload.data(), payload.size()));
    put_u32(out, 0); // reserved
    out.insert(out.end(), payload.begin(), payload.end());
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(out));
}
JCResult<JCStateRecordSet> jc_deserialize_state_records(const std::span<const std::uint8_t> bytes) {
    // VALIDATION FIRST: every structural check runs on the raw bytes before
    // any record object is produced, so a rejected buffer cannot touch caller
    // state. Failures are malformed JCErrors with the named reason and the
    // failing byte offset.
    LeReader reader(bytes);
    if (bytes.size() < kSaveHeaderSize) {
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::truncated_data, JCErrorCode::malformed, bytes.size()));
    }
    std::uint32_t magic = 0;
    std::uint16_t format_version = 0;
    std::uint16_t header_size = 0;
    std::uint32_t backend_id = 0;
    std::uint32_t record_count = 0;
    std::uint32_t payload_size = 0;
    std::uint64_t stored_hash = 0;
    std::uint32_t reserved = 1;
    if (!reader.read_u32(magic) || !reader.read_u16(format_version) ||
        !reader.read_u16(header_size) || !reader.read_u32(backend_id) ||
        !reader.read_u32(record_count) || !reader.read_u32(payload_size) ||
        !reader.read_u64(stored_hash) || !reader.read_u32(reserved)) {
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::truncated_data, JCErrorCode::malformed, reader.offset()));
    }
    if (magic != kSaveMagic) {
        return JCResult<JCStateRecordSet>::err(
            validation_error(JCStateValidationError::bad_magic, JCErrorCode::malformed, 0));
    }
    if (format_version != kSaveFormatVersion) {
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::unknown_format_version, JCErrorCode::malformed, 4));
    }
    if (header_size != kSaveHeaderSize) {
        return JCResult<JCStateRecordSet>::err(
            validation_error(JCStateValidationError::bad_header_size, JCErrorCode::malformed, 6));
    }
    if (backend_id != kSaveBackendNative) {
        return JCResult<JCStateRecordSet>::err(
            validation_error(JCStateValidationError::unknown_backend, JCErrorCode::malformed, 8));
    }
    if (reserved != 0) {
        return JCResult<JCStateRecordSet>::err(
            validation_error(JCStateValidationError::reserved_nonzero, JCErrorCode::malformed, 28));
    }
    if (record_count > kSaveMaxRecordCount) {
        return JCResult<JCStateRecordSet>::err(
            validation_error(JCStateValidationError::excessive_count, JCErrorCode::malformed, 12));
    }
    if (payload_size > kSaveMaxPayloadSize) {
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::excessive_payload, JCErrorCode::malformed, 16));
    }
    if (bytes.size() < static_cast<std::size_t>(kSaveHeaderSize) + payload_size) {
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::truncated_data, JCErrorCode::malformed, bytes.size()));
    }
    const std::size_t payload_start = kSaveHeaderSize;
    const std::size_t payload_end = payload_start + payload_size;
    if (bytes.size() > payload_end) {
        // Bytes past the declared payload: trailing bytes reject before any
        // record is produced.
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::trailing_bytes, JCErrorCode::malformed, payload_end));
    }
    if (stored_hash != payload_hash(bytes.data() + payload_start, payload_size)) {
        return JCResult<JCStateRecordSet>::err(
            validation_error(JCStateValidationError::hash_mismatch, JCErrorCode::malformed, 20));
    }
    // Walk the records with strict bounds; collect identities for the
    // duplicate check. Nothing is constructed until the walk succeeds.
    JCStateRecordSet decoded;
    decoded.reserve(record_count);
    std::vector<std::uint32_t> seen_identities;
    seen_identities.reserve(record_count);
    for (std::uint32_t index = 0; index < record_count; ++index) {
        const JCOffset record_offset = static_cast<JCOffset>(reader.offset());
        if (reader.offset() + 10 > payload_end) {
            return JCResult<JCStateRecordSet>::err(validation_error(
                JCStateValidationError::truncated_data, JCErrorCode::malformed, reader.offset()));
        }
        std::uint16_t raw_kind = 0;
        std::uint16_t schema_version = 0;
        std::uint32_t stable_id = 0;
        std::uint16_t record_payload_size = 0;
        if (!reader.read_u16(raw_kind) || !reader.read_u16(schema_version) ||
            !reader.read_u32(stable_id) || !reader.read_u16(record_payload_size)) {
            return JCResult<JCStateRecordSet>::err(validation_error(
                JCStateValidationError::truncated_data, JCErrorCode::malformed, reader.offset()));
        }
        if (raw_kind == 0 || raw_kind > static_cast<std::uint16_t>(JCRecordKind::mission_flow)) {
            return JCResult<JCStateRecordSet>::err(
                validation_error(JCStateValidationError::unknown_record_kind,
                                 JCErrorCode::malformed, record_offset));
        }
        const JCRecordKind kind = static_cast<JCRecordKind>(raw_kind);
        const std::uint16_t latest = jc_record_kind_latest_schema_version(kind);
        if (schema_version == 0 || schema_version > latest) {
            return JCResult<JCStateRecordSet>::err(
                validation_error(JCStateValidationError::unknown_schema_version,
                                 JCErrorCode::malformed, record_offset + 2));
        }
        const std::uint16_t expected_size = jc_record_payload_size(kind, schema_version);
        if (record_payload_size != expected_size) {
            return JCResult<JCStateRecordSet>::err(
                validation_error(JCStateValidationError::bad_record_size, JCErrorCode::malformed,
                                 record_offset + 8));
        }
        if (reader.offset() + record_payload_size > payload_end) {
            return JCResult<JCStateRecordSet>::err(validation_error(
                JCStateValidationError::truncated_data, JCErrorCode::malformed, reader.offset()));
        }
        for (const std::uint32_t identity : seen_identities) {
            if (identity == stable_id) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::duplicate_identity,
                                     JCErrorCode::malformed, record_offset + 4));
            }
        }
        seen_identities.push_back(stable_id);
        // Decode the typed payload; every float must be finite.
        JCStateRecord record;
        record.kind = kind;
        record.stable_id = stable_id;
        const std::size_t payload_offset = reader.offset();
        bool finite_failed = false;
        if (kind == JCRecordKind::mission_cursor) {
            JCMissionCursorRecord typed;
            if (!reader.read_u32(typed.mission_id) || !reader.read_u32(typed.cursor)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            record.payload = typed;
        } else if (kind == JCRecordKind::player_state) {
            JCPlayerStateRecord typed;
            std::uint32_t ammo_bits = 0;
            if (!reader.read_f32(typed.health) || !reader.read_f32(typed.armour) ||
                !reader.read_u32(ammo_bits) || !reader.read_u16(typed.weapon)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            typed.ammo = static_cast<std::int32_t>(ammo_bits);
            if (!std::isfinite(typed.health) || !std::isfinite(typed.armour)) {
                finite_failed = true;
            }
            record.payload = typed;
        } else if (kind == JCRecordKind::spawn_mask) {
            JCSpawnMaskRecord typed;
            if (!reader.read_u64(typed.mask)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            record.payload = typed;
        } else if (kind == JCRecordKind::agent_entry) {
            JCAgentStateRecord typed;
            if (!reader.read_u32(typed.stable_index) || !reader.read_f32(typed.x) ||
                !reader.read_f32(typed.y) || !reader.read_f32(typed.z) ||
                !reader.read_f32(typed.health)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            if (!std::isfinite(typed.x) || !std::isfinite(typed.y) || !std::isfinite(typed.z) ||
                !std::isfinite(typed.health)) {
                finite_failed = true;
            }
            record.payload = typed;
        } else if (kind == JCRecordKind::vehicle_entry) {
            JCVehicleStateRecord typed;
            if (!reader.read_u32(typed.stable_index) || !reader.read_f32(typed.x) ||
                !reader.read_f32(typed.y) || !reader.read_f32(typed.z) ||
                !reader.read_f32(typed.speed)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            if (!std::isfinite(typed.x) || !std::isfinite(typed.y) || !std::isfinite(typed.z) ||
                !std::isfinite(typed.speed)) {
                finite_failed = true;
            }
            record.payload = typed;
        } else if (kind == JCRecordKind::rng_state) {
            JCRngStateRecord typed;
            if (!reader.read_u64(typed.state)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            record.payload = typed;
        } else if (kind == JCRecordKind::checkpoint_immediate ||
                   kind == JCRecordKind::checkpoint_delayed) {
            JCCheckpointRecord typed;
            if (!reader.read_u32(typed.checkpoint_id)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            if (schema_version >= 2 && !reader.read_u32(typed.mission_tick)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            // v1 checkpoints carry no mission_tick: it stays 0.
            record.payload = typed;
        } else if (kind == JCRecordKind::ragdoll_warm_state) {
            // Opaque fixed-size blob bytes (the size was validated against
            // the kind/schema table above); the blob validates itself on
            // jc_ragdoll_warm_state_deserialize, not here.
            JCRagdollWarmStateRecord typed;
            const std::uint8_t *first = nullptr;
            if (!reader.read_bytes(typed.bytes.size(), first)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            std::memcpy(typed.bytes.data(), first, typed.bytes.size());
            record.payload = typed;
        } else { // mission_flow
            // Opaque fixed-size mission-flow blob; validates itself on
            // MissionFlow::restore_checkpoint_blob.
            JCMissionFlowRecord typed;
            const std::uint8_t *first = nullptr;
            if (!reader.read_bytes(typed.bytes.size(), first)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            std::memcpy(typed.bytes.data(), first, typed.bytes.size());
            record.payload = typed;
        }
        if (finite_failed) {
            return JCResult<JCStateRecordSet>::err(validation_error(
                JCStateValidationError::non_finite_value, JCErrorCode::malformed, payload_offset));
        }
        decoded.push_back(std::move(record));
    }
    if (reader.offset() != payload_end) {
        return JCResult<JCStateRecordSet>::err(validation_error(
            JCStateValidationError::trailing_bytes, JCErrorCode::malformed, reader.offset()));
    }
    return JCResult<JCStateRecordSet>::ok(std::move(decoded));
}
std::uint64_t jc_state_set_hash(const JCStateRecordSet &records) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_text(hash, kRecordSetSection);
    mix_u64(hash, static_cast<std::uint64_t>(records.size()));
    for (const JCStateRecord &record : records) {
        mix_record(hash, record);
    }
    return hash;
}
JCResult<std::size_t> jc_apply_state_restore(JCStateRecordSet &target,
                                             const std::span<const std::uint8_t> bytes,
                                             const JCStateRestoreGate &gate) {
    // Restore is EXPLICIT and DEFAULT-OFF: an unrequested restore is refused
    // with the named reason before anything else happens; the target is
    // untouched.
    if (!gate.restore_enabled) {
        return JCResult<std::size_t>::err(
            save_error(JCErrorCode::invalid_argument, 0,
                       jc_restore_refusal_name(JCStateRestoreRefusal::restore_not_requested)));
    }
    // Load + validate + deserialize on the raw bytes before any mutation.
    JCResult<JCStateRecordSet> decoded = jc_deserialize_state_records(bytes);
    if (!decoded) {
        return JCResult<std::size_t>::err(std::move(decoded.error()));
    }
    // Cross-backend restores fail closed with a named reason. The file's
    // backend label sits at header offset 8 (validated by deserialize).
    LeReader reader(bytes);
    std::uint32_t magic = 0;
    std::uint16_t format_version = 0;
    std::uint16_t header_size = 0;
    std::uint32_t backend_id = 0;
    // Header: magic(0), format_version(4), header_size(6), backend_id(8).
    if (!reader.read_u32(magic) || !reader.read_u16(format_version) ||
        !reader.read_u16(header_size) || !reader.read_u32(backend_id) ||
        backend_id != gate.expected_backend) {
        return JCResult<std::size_t>::err(
            save_error(JCErrorCode::invalid_argument, 8,
                       jc_restore_refusal_name(JCStateRestoreRefusal::backend_mismatch)));
    }
    // Mission binding: when required, the set must carry a mission cursor
    // record whose mission_id matches exactly (no silent adoption of a new
    // mission).
    if (gate.required_mission_id != 0) {
        bool bound = false;
        for (const JCStateRecord &record : decoded.value()) {
            if (const auto *cursor = std::get_if<JCMissionCursorRecord>(&record.payload);
                cursor != nullptr && cursor->mission_id == gate.required_mission_id) {
                bound = true;
                break;
            }
        }
        if (!bound) {
            return JCResult<std::size_t>::err(
                save_error(JCErrorCode::invalid_argument, 0,
                           jc_restore_refusal_name(JCStateRestoreRefusal::mission_mismatch)));
        }
    }
    // Atomic apply: the target is replaced only now, after every check
    // passed. Any earlier failure left it byte-for-byte untouched.
    target = std::move(decoded.value());
    return JCResult<std::size_t>::ok(target.size());
}
} // namespace just_godot
