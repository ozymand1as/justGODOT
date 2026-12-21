#include "runtime/save_system.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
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
    bool read_u8(std::uint8_t &value) {
        if (offset_ + 1 > bytes_.size()) {
            return false;
        }
        value = bytes_[offset_];
        offset_ += 1;
        return true;
    }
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
        } else if constexpr (std::is_same_v<T, JCSessionStateRecord>) {
            mix_u64(hash, payload.tick);
            mix_byte(hash, payload.flow);
            mix_byte(hash, payload.substates);
            mix_byte(hash, payload.player_flags);
            mix_byte(hash, payload.water_present);
            for (const float value : payload.position) {
                mix_f32(hash, value);
            }
            for (const float value : payload.velocity) {
                mix_f32(hash, value);
            }
            mix_byte(hash, payload.anim_state);
            mix_f32(hash, payload.anim_time);
            mix_u64(hash, payload.anim_tick);
            mix_byte(hash, payload.water_state);
            mix_f32(hash, payload.water_depth);
            mix_byte(hash, payload.water_submerged);
            mix_u64(hash, payload.water_ticks);
        } else if constexpr (std::is_same_v<T, JCVehiclePhysicsStateRecord>) {
            mix_u32(hash, payload.stable_index);
            for (const float value : payload.position) {
                mix_f32(hash, value);
            }
            for (const float value : payload.rotation) {
                mix_f32(hash, value);
            }
            for (const float value : payload.linear_velocity) {
                mix_f32(hash, value);
            }
            mix_f32(hash, payload.engine_rpm);
            mix_f32(hash, payload.clutch_slip_rpm);
            mix_f32(hash, payload.clutch_transmitted_torque);
            mix_u32(hash, static_cast<std::uint32_t>(payload.current_gear));
        } else if constexpr (std::is_same_v<T, JCFloatingBodyStateRecord>) {
            mix_u32(hash, payload.stable_index);
            for (const float value : payload.position) {
                mix_f32(hash, value);
            }
            for (const float value : payload.rotation) {
                mix_f32(hash, value);
            }
            for (const float value : payload.linear_velocity) {
                mix_f32(hash, value);
            }
            for (const float value : payload.angular_velocity) {
                mix_f32(hash, value);
            }
            mix_f32(hash, payload.damp_val);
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
    case JCRecordKind::session_state:
        return "session_state";
    case JCRecordKind::vehicle_physics_state:
        return "vehicle_physics_state";
    case JCRecordKind::floating_body_state:
        return "floating_body_state";
    }
    return "unknown";
}
std::optional<JCRecordKind> jc_record_kind_from_name(std::string_view name) noexcept {
    for (std::uint16_t value = 1;
         value <= static_cast<std::uint16_t>(JCRecordKind::floating_body_state); ++value) {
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
    case JCRecordKind::mission_flow:
        // v1 = the mission-flow blob through inner JCMF v2; v2 = JCMF v3
        // (relay enable state, W14.8). The reader keeps accepting v1.
        return 2;
    case JCRecordKind::mission_cursor:
    case JCRecordKind::player_state:
    case JCRecordKind::spawn_mask:
    case JCRecordKind::agent_entry:
    case JCRecordKind::vehicle_entry:
    case JCRecordKind::rng_state:
    case JCRecordKind::ragdoll_warm_state:
    case JCRecordKind::session_state:
    case JCRecordKind::vehicle_physics_state:
    case JCRecordKind::floating_body_state:
        // v1 = the versioned ragdoll warm-state blob (the blob carries its
        // own inner format version; appending an inner schema bumps the
        // blob's version AND this record schema together).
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
        // v1/v2 = the complete versioned mission-flow blob (fixed capacity;
        // the blob's own payload size field bounds the used prefix). The
        // record schema tracks the inner JCMF version, so both sizes match.
        return (schema_version == 1 || schema_version == 2)
                   ? static_cast<std::uint16_t>(kJCMissionCheckpointBlobBytes)
                   : 0;
    case JCRecordKind::session_state:
        // v1 = the JCSessionStateRecord field list (63 bytes, packed).
        return schema_version == 1 ? 63 : 0;
    case JCRecordKind::vehicle_physics_state:
        // v1 = stable_index u32 + position x3 + rotation x4 + velocity x3 +
        // engine_rpm + clutch_slip_rpm + transmitted torque f32 + gear i32
        // (60 bytes, packed).
        return schema_version == 1 ? 60 : 0;
    case JCRecordKind::floating_body_state:
        // v1 = stable_index u32 + position x3 + rotation x4 + linear
        // velocity x3 + angular velocity x3 + damp_val f32 (60 bytes, packed).
        return schema_version == 1 ? 60 : 0;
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
            } else if constexpr (std::is_same_v<T, JCSessionStateRecord>) {
                payload_matches = record.kind == JCRecordKind::session_state;
            } else if constexpr (std::is_same_v<T, JCVehiclePhysicsStateRecord>) {
                payload_matches = record.kind == JCRecordKind::vehicle_physics_state;
            } else if constexpr (std::is_same_v<T, JCFloatingBodyStateRecord>) {
                payload_matches = record.kind == JCRecordKind::floating_body_state;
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
            } else if constexpr (std::is_same_v<T, JCSessionStateRecord>) {
                finite_failed =
                    !std::isfinite(payload.anim_time) || !std::isfinite(payload.water_depth);
                for (const float value : payload.position) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                for (const float value : payload.velocity) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
            } else if constexpr (std::is_same_v<T, JCVehiclePhysicsStateRecord>) {
                for (const float value : payload.position) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                for (const float value : payload.rotation) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                for (const float value : payload.linear_velocity) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                finite_failed = finite_failed || !std::isfinite(payload.engine_rpm) ||
                                !std::isfinite(payload.clutch_slip_rpm) ||
                                !std::isfinite(payload.clutch_transmitted_torque);
            } else if constexpr (std::is_same_v<T, JCFloatingBodyStateRecord>) {
                for (const float value : payload.position) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                for (const float value : payload.rotation) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                for (const float value : payload.linear_velocity) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                for (const float value : payload.angular_velocity) {
                    finite_failed = finite_failed || !std::isfinite(value);
                }
                finite_failed = finite_failed || !std::isfinite(payload.damp_val);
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
            } else if constexpr (std::is_same_v<T, JCSessionStateRecord>) {
                put_u64(payload, typed.tick);
                payload.push_back(typed.flow);
                payload.push_back(typed.substates);
                payload.push_back(typed.player_flags);
                payload.push_back(typed.water_present);
                for (const float value : typed.position) {
                    put_f32(payload, value);
                }
                for (const float value : typed.velocity) {
                    put_f32(payload, value);
                }
                payload.push_back(typed.anim_state);
                put_f32(payload, typed.anim_time);
                put_u64(payload, typed.anim_tick);
                payload.push_back(typed.water_state);
                put_f32(payload, typed.water_depth);
                payload.push_back(typed.water_submerged);
                put_u64(payload, typed.water_ticks);
            } else if constexpr (std::is_same_v<T, JCVehiclePhysicsStateRecord>) {
                put_u32(payload, typed.stable_index);
                for (const float value : typed.position) {
                    put_f32(payload, value);
                }
                for (const float value : typed.rotation) {
                    put_f32(payload, value);
                }
                for (const float value : typed.linear_velocity) {
                    put_f32(payload, value);
                }
                put_f32(payload, typed.engine_rpm);
                put_f32(payload, typed.clutch_slip_rpm);
                put_f32(payload, typed.clutch_transmitted_torque);
                put_u32(payload, static_cast<std::uint32_t>(typed.current_gear));
            } else if constexpr (std::is_same_v<T, JCFloatingBodyStateRecord>) {
                put_u32(payload, typed.stable_index);
                for (const float value : typed.position) {
                    put_f32(payload, value);
                }
                for (const float value : typed.rotation) {
                    put_f32(payload, value);
                }
                for (const float value : typed.linear_velocity) {
                    put_f32(payload, value);
                }
                for (const float value : typed.angular_velocity) {
                    put_f32(payload, value);
                }
                put_f32(payload, typed.damp_val);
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
        if (raw_kind == 0 ||
            raw_kind > static_cast<std::uint16_t>(JCRecordKind::floating_body_state)) {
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
        } else if (kind == JCRecordKind::mission_flow) {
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
        } else if (kind == JCRecordKind::vehicle_physics_state) {
            JCVehiclePhysicsStateRecord typed;
            std::uint32_t gear_bits = 0;
            if (!reader.read_u32(typed.stable_index)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            for (float &value : typed.position) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            for (float &value : typed.rotation) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            for (float &value : typed.linear_velocity) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            if (!reader.read_f32(typed.engine_rpm) || !reader.read_f32(typed.clutch_slip_rpm) ||
                !reader.read_f32(typed.clutch_transmitted_torque) || !reader.read_u32(gear_bits)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            typed.current_gear = static_cast<std::int32_t>(gear_bits);
            for (const float value : typed.position) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            for (const float value : typed.rotation) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            for (const float value : typed.linear_velocity) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            finite_failed = finite_failed || !std::isfinite(typed.engine_rpm) ||
                            !std::isfinite(typed.clutch_slip_rpm) ||
                            !std::isfinite(typed.clutch_transmitted_torque);
            record.payload = typed;
        } else if (kind == JCRecordKind::floating_body_state) {
            JCFloatingBodyStateRecord typed;
            if (!reader.read_u32(typed.stable_index)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            for (float &value : typed.position) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            for (float &value : typed.rotation) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            for (float &value : typed.linear_velocity) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            for (float &value : typed.angular_velocity) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            if (!reader.read_f32(typed.damp_val)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            for (const float value : typed.position) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            for (const float value : typed.rotation) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            for (const float value : typed.linear_velocity) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            for (const float value : typed.angular_velocity) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            finite_failed = finite_failed || !std::isfinite(typed.damp_val);
            record.payload = typed;
        } else { // session_state
            JCSessionStateRecord typed;
            if (!reader.read_u64(typed.tick) || !reader.read_u8(typed.flow) ||
                !reader.read_u8(typed.substates) || !reader.read_u8(typed.player_flags) ||
                !reader.read_u8(typed.water_present)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            for (float &value : typed.position) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            for (float &value : typed.velocity) {
                if (!reader.read_f32(value)) {
                    return JCResult<JCStateRecordSet>::err(
                        validation_error(JCStateValidationError::truncated_data,
                                         JCErrorCode::malformed, reader.offset()));
                }
            }
            if (!reader.read_u8(typed.anim_state) || !reader.read_f32(typed.anim_time) ||
                !reader.read_u64(typed.anim_tick) || !reader.read_u8(typed.water_state) ||
                !reader.read_f32(typed.water_depth) || !reader.read_u8(typed.water_submerged) ||
                !reader.read_u64(typed.water_ticks)) {
                return JCResult<JCStateRecordSet>::err(
                    validation_error(JCStateValidationError::truncated_data, JCErrorCode::malformed,
                                     reader.offset()));
            }
            if (!std::isfinite(typed.anim_time) || !std::isfinite(typed.water_depth)) {
                finite_failed = true;
            }
            for (const float value : typed.position) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
            for (const float value : typed.velocity) {
                finite_failed = finite_failed || !std::isfinite(value);
            }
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
// --- save slots (W11.6) ------------------------------------------------------
const char *jc_save_slot_error_name(JCSaveSlotError reason) noexcept {
    switch (reason) {
    case JCSaveSlotError::none:
        return "none";
    case JCSaveSlotError::invalid_directory:
        return "invalid_directory";
    case JCSaveSlotError::invalid_slot:
        return "invalid_slot";
    case JCSaveSlotError::slot_not_found:
        return "slot_not_found";
    case JCSaveSlotError::slot_read_failed:
        return "slot_read_failed";
    case JCSaveSlotError::slot_write_failed:
        return "slot_write_failed";
    case JCSaveSlotError::bad_slot_magic:
        return "bad_slot_magic";
    case JCSaveSlotError::unknown_slot_version:
        return "unknown_slot_version";
    case JCSaveSlotError::bad_slot_prefix:
        return "bad_slot_prefix";
    case JCSaveSlotError::slot_truncated:
        return "slot_truncated";
    case JCSaveSlotError::slot_trailing_bytes:
        return "slot_trailing_bytes";
    case JCSaveSlotError::slot_hash_mismatch:
        return "slot_hash_mismatch";
    case JCSaveSlotError::slot_index_mismatch:
        return "slot_index_mismatch";
    case JCSaveSlotError::slot_metadata_invalid:
        return "slot_metadata_invalid";
    case JCSaveSlotError::slot_payload_invalid:
        return "slot_payload_invalid";
    }
    return "unknown";
}
namespace {
JCError slot_error(JCSaveSlotError reason, JCErrorCode code = JCErrorCode::invalid_argument,
                   JCOffset offset = 0) {
    JCError error;
    error.code = code;
    error.source = "jc_save_slot";
    error.offset = offset;
    error.reason = jc_save_slot_error_name(reason);
    return error;
}
constexpr const char *kSlotFilePrefix = "slot_";
constexpr const char *kSlotFileSuffix = ".jcsave";
std::string slot_filename(std::uint32_t slot) {
    return std::string(kSlotFilePrefix) + std::to_string(slot) + kSlotFileSuffix;
}
// Canonical names only (no leading zeros): one file per index.
bool parse_slot_filename(std::string_view name, std::uint32_t &slot) {
    const std::string_view prefix(kSlotFilePrefix);
    const std::string_view suffix(kSlotFileSuffix);
    if (name.size() <= prefix.size() + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix)) {
        return false;
    }
    const std::string_view digits =
        name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.empty() || digits.size() > 4) {
        return false;
    }
    std::uint32_t value = 0;
    for (const char digit : digits) {
        if (digit < '0' || digit > '9') {
            return false;
        }
        value = value * 10 + static_cast<std::uint32_t>(digit - '0');
    }
    if (value > kSaveSlotMaxIndex || std::to_string(value) != digits) {
        return false;
    }
    slot = value;
    return true;
}
bool valid_slot_index(std::uint32_t slot) noexcept {
    return slot <= kSaveSlotMaxIndex;
}
bool read_file(const std::filesystem::path &path, std::vector<std::uint8_t> &out) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return false;
    }
    stream.seekg(0, std::ios::end);
    const std::streamoff size = stream.tellg();
    if (size < 0 || static_cast<std::uint64_t>(size) > (1ull << 21)) {
        return false; // bounded: a slot can never exceed prefix + strings + 1 MiB
    }
    stream.seekg(0, std::ios::beg);
    out.resize(static_cast<std::size_t>(size));
    if (!out.empty()) {
        stream.read(reinterpret_cast<char *>(out.data()), size);
    }
    return static_cast<bool>(stream) || out.empty();
}
} // namespace
JCSaveSlotStore::JCSaveSlotStore(std::string directory) : directory_(std::move(directory)) {}
std::string JCSaveSlotStore::slot_path(std::uint32_t slot) const {
    if (directory_.empty() || !valid_slot_index(slot)) {
        return std::string();
    }
    return (std::filesystem::path(directory_) / slot_filename(slot)).string();
}
bool JCSaveSlotStore::exists(std::uint32_t slot) const {
    const std::string path = slot_path(slot);
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}
JCResult<JCSaveSlotListing> JCSaveSlotStore::list() const {
    if (directory_.empty()) {
        return JCResult<JCSaveSlotListing>::err(slot_error(JCSaveSlotError::invalid_directory));
    }
    JCSaveSlotListing listing;
    std::error_code ec;
    const std::filesystem::path dir(directory_);
    if (!std::filesystem::exists(dir, ec)) {
        return JCResult<JCSaveSlotListing>::ok(std::move(listing)); // no home yet: empty
    }
    if (ec || !std::filesystem::is_directory(dir, ec) || ec) {
        return JCResult<JCSaveSlotListing>::err(
            slot_error(JCSaveSlotError::slot_read_failed, JCErrorCode::io));
    }
    std::vector<std::uint32_t> present;
    std::filesystem::directory_iterator iterator(dir, ec);
    if (ec) {
        return JCResult<JCSaveSlotListing>::err(
            slot_error(JCSaveSlotError::slot_read_failed, JCErrorCode::io));
    }
    for (const std::filesystem::directory_entry &entry : iterator) {
        std::uint32_t slot = 0;
        if (entry.is_regular_file(ec) && !ec &&
            parse_slot_filename(entry.path().filename().string(), slot)) {
            present.push_back(slot);
        }
        ec.clear();
    }
    std::sort(present.begin(), present.end());
    for (const std::uint32_t slot : present) {
        JCResult<JCSaveSlotEntry> entry = metadata(slot);
        if (entry) {
            listing.slots.push_back(std::move(entry.value()));
        } else {
            listing.invalid_slots.push_back(slot);
        }
    }
    return JCResult<JCSaveSlotListing>::ok(std::move(listing));
}
JCResult<JCSaveSlotEntry> JCSaveSlotStore::save(std::uint32_t slot,
                                                const JCSaveSlotMetadata &metadata,
                                                const JCStateRecordSet &records) const {
    if (directory_.empty()) {
        return JCResult<JCSaveSlotEntry>::err(slot_error(JCSaveSlotError::invalid_directory));
    }
    if (!valid_slot_index(slot)) {
        return JCResult<JCSaveSlotEntry>::err(slot_error(JCSaveSlotError::invalid_slot));
    }
    if (metadata.slot != slot || metadata.mission.size() > kSaveSlotMaxMissionBytes ||
        metadata.label.size() > kSaveSlotMaxLabelBytes ||
        metadata.objective.size() > kSaveSlotMaxObjectiveBytes) {
        return JCResult<JCSaveSlotEntry>::err(slot_error(JCSaveSlotError::slot_metadata_invalid));
    }
    JCResult<std::vector<std::uint8_t>> serialized = jc_serialize_state_records(records);
    if (!serialized) {
        return JCResult<JCSaveSlotEntry>::err(std::move(serialized.error()));
    }
    const std::vector<std::uint8_t> &payload = serialized.value();
    if (payload.size() > kSaveMaxPayloadSize) {
        return JCResult<JCSaveSlotEntry>::err(
            slot_error(JCSaveSlotError::slot_metadata_invalid, JCErrorCode::invalid_argument, 20));
    }
    std::vector<std::uint8_t> file;
    file.reserve(kSaveSlotPrefixSize + metadata.mission.size() + metadata.label.size() +
                 metadata.objective.size() + payload.size());
    put_u32(file, kSaveSlotMagic);
    put_u16(file, kSaveSlotFormatVersion);
    put_u16(file, kSaveSlotPrefixSize);
    put_u32(file, slot);
    put_u64(file, metadata.tick);
    put_u32(file, static_cast<std::uint32_t>(payload.size()));
    put_u64(file, payload_hash(payload.data(), payload.size()));
    put_u16(file, static_cast<std::uint16_t>(metadata.mission.size()));
    put_u16(file, static_cast<std::uint16_t>(metadata.label.size()));
    put_u16(file, static_cast<std::uint16_t>(metadata.objective.size()));
    put_u16(file, 0); // reserved
    file.insert(file.end(), metadata.mission.begin(), metadata.mission.end());
    file.insert(file.end(), metadata.label.begin(), metadata.label.end());
    file.insert(file.end(), metadata.objective.begin(), metadata.objective.end());
    file.insert(file.end(), payload.begin(), payload.end());

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(directory_), ec);
    if (ec) {
        return JCResult<JCSaveSlotEntry>::err(
            slot_error(JCSaveSlotError::slot_write_failed, JCErrorCode::io));
    }
    const std::filesystem::path target = std::filesystem::path(directory_) / slot_filename(slot);
    const std::filesystem::path temporary = target.string() + ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) {
            return JCResult<JCSaveSlotEntry>::err(
                slot_error(JCSaveSlotError::slot_write_failed, JCErrorCode::io));
        }
        stream.write(reinterpret_cast<const char *>(file.data()),
                     static_cast<std::streamsize>(file.size()));
        if (!stream) {
            stream.close();
            std::filesystem::remove(temporary, ec);
            return JCResult<JCSaveSlotEntry>::err(
                slot_error(JCSaveSlotError::slot_write_failed, JCErrorCode::io));
        }
    }
    std::filesystem::rename(temporary, target, ec);
    if (ec) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return JCResult<JCSaveSlotEntry>::err(
            slot_error(JCSaveSlotError::slot_write_failed, JCErrorCode::io));
    }
    JCSaveSlotEntry entry;
    entry.metadata = metadata;
    entry.payload_size = static_cast<std::uint32_t>(payload.size());
    entry.payload_hash = payload_hash(payload.data(), payload.size());
    return JCResult<JCSaveSlotEntry>::ok(std::move(entry));
}
JCResult<JCSaveSlotData> JCSaveSlotStore::load(std::uint32_t slot) const {
    if (directory_.empty()) {
        return JCResult<JCSaveSlotData>::err(slot_error(JCSaveSlotError::invalid_directory));
    }
    if (!valid_slot_index(slot)) {
        return JCResult<JCSaveSlotData>::err(slot_error(JCSaveSlotError::invalid_slot));
    }
    const std::filesystem::path path = std::filesystem::path(directory_) / slot_filename(slot);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return JCResult<JCSaveSlotData>::err(slot_error(JCSaveSlotError::slot_not_found));
    }
    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_read_failed, JCErrorCode::io));
    }
    LeReader reader(bytes);
    std::uint32_t magic = 0;
    std::uint16_t version = 0;
    std::uint16_t prefix = 0;
    std::uint32_t stored_slot = 0;
    std::uint64_t tick = 0;
    std::uint32_t payload_size = 0;
    std::uint64_t stored_hash = 0;
    std::uint16_t mission_size = 0;
    std::uint16_t label_size = 0;
    std::uint16_t objective_size = 0;
    std::uint16_t reserved = 1;
    if (!reader.read_u32(magic) || !reader.read_u16(version) || !reader.read_u16(prefix) ||
        !reader.read_u32(stored_slot) || !reader.read_u64(tick) || !reader.read_u32(payload_size) ||
        !reader.read_u64(stored_hash) || !reader.read_u16(mission_size) ||
        !reader.read_u16(label_size) || !reader.read_u16(objective_size) ||
        !reader.read_u16(reserved)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_truncated, JCErrorCode::malformed, reader.offset()));
    }
    if (magic != kSaveSlotMagic) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::bad_slot_magic, JCErrorCode::malformed, 0));
    }
    if (version != kSaveSlotFormatVersion) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::unknown_slot_version, JCErrorCode::malformed, 4));
    }
    if (prefix != kSaveSlotPrefixSize) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::bad_slot_prefix, JCErrorCode::malformed, 6));
    }
    if (reserved != 0) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_metadata_invalid, JCErrorCode::malformed, 38));
    }
    if (stored_slot != slot) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_index_mismatch, JCErrorCode::malformed, 8));
    }
    if (mission_size > kSaveSlotMaxMissionBytes || label_size > kSaveSlotMaxLabelBytes ||
        objective_size > kSaveSlotMaxObjectiveBytes || payload_size > kSaveMaxPayloadSize) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_metadata_invalid, JCErrorCode::malformed, 32));
    }
    const std::size_t expected =
        kSaveSlotPrefixSize + mission_size + label_size + objective_size + payload_size;
    if (bytes.size() < expected) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_truncated, JCErrorCode::malformed, bytes.size()));
    }
    if (bytes.size() > expected) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_trailing_bytes, JCErrorCode::malformed, expected));
    }
    JCSaveSlotData data;
    data.metadata.slot = slot;
    data.metadata.tick = tick;
    const std::uint8_t *mission_first = nullptr;
    if (!reader.read_bytes(mission_size, mission_first)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_truncated, JCErrorCode::malformed, reader.offset()));
    }
    data.metadata.mission.assign(reinterpret_cast<const char *>(mission_first), mission_size);
    const std::uint8_t *label_first = nullptr;
    if (!reader.read_bytes(label_size, label_first)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_truncated, JCErrorCode::malformed, reader.offset()));
    }
    data.metadata.label.assign(reinterpret_cast<const char *>(label_first), label_size);
    const std::uint8_t *objective_first = nullptr;
    if (!reader.read_bytes(objective_size, objective_first)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_truncated, JCErrorCode::malformed, reader.offset()));
    }
    data.metadata.objective.assign(reinterpret_cast<const char *>(objective_first), objective_size);
    const std::uint8_t *payload_first = nullptr;
    if (!reader.read_bytes(payload_size, payload_first)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_truncated, JCErrorCode::malformed, reader.offset()));
    }
    if (stored_hash != payload_hash(payload_first, payload_size)) {
        return JCResult<JCSaveSlotData>::err(
            slot_error(JCSaveSlotError::slot_hash_mismatch, JCErrorCode::malformed, 24));
    }
    data.payload.assign(payload_first, payload_first + payload_size);
    JCResult<JCStateRecordSet> decoded =
        jc_deserialize_state_records(std::span<const std::uint8_t>(data.payload));
    if (!decoded) {
        JCError error = std::move(decoded.error());
        JCError wrapped;
        wrapped.code = error.code;
        wrapped.source = "jc_save_slot";
        wrapped.offset =
            kSaveSlotPrefixSize + mission_size + label_size + objective_size + error.offset;
        wrapped.reason =
            std::string(jc_save_slot_error_name(JCSaveSlotError::slot_payload_invalid)) + ": " +
            error.reason;
        return JCResult<JCSaveSlotData>::err(std::move(wrapped));
    }
    data.records = std::move(decoded.value());
    return JCResult<JCSaveSlotData>::ok(std::move(data));
}
JCResult<JCSaveSlotEntry> JCSaveSlotStore::metadata(std::uint32_t slot) const {
    JCResult<JCSaveSlotData> loaded = load(slot);
    if (!loaded) {
        return JCResult<JCSaveSlotEntry>::err(std::move(loaded.error()));
    }
    const JCSaveSlotData &data = loaded.value();
    JCSaveSlotEntry entry;
    entry.metadata = data.metadata;
    entry.payload_size = static_cast<std::uint32_t>(data.payload.size());
    entry.payload_hash = payload_hash(data.payload.data(), data.payload.size());
    return JCResult<JCSaveSlotEntry>::ok(std::move(entry));
}
JCResult<bool> JCSaveSlotStore::remove(std::uint32_t slot) const {
    if (directory_.empty()) {
        return JCResult<bool>::err(slot_error(JCSaveSlotError::invalid_directory));
    }
    if (!valid_slot_index(slot)) {
        return JCResult<bool>::err(slot_error(JCSaveSlotError::invalid_slot));
    }
    const std::filesystem::path path = std::filesystem::path(directory_) / slot_filename(slot);
    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec);
    if (ec) {
        return JCResult<bool>::err(slot_error(JCSaveSlotError::slot_read_failed, JCErrorCode::io));
    }
    return JCResult<bool>::ok(removed);
}
} // namespace just_godot
