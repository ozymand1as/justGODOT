// Step 4 remainder (docs/next-steps.md "Physics simulation integration"):
// the ragdoll piece — the native model tables and the versioned warm state.
// See src/physics/ragdoll.hpp for the contract, the provenance labels
// (decoded vs native) and the deferred list. Pure logic: no Jolt, no Godot,
// no clock, no container iteration order — every function is deterministic
// in its arguments alone.

#include "physics/ragdoll.hpp"

#include <cmath>
#include <cstring>
#include <utility>

namespace just_godot {
namespace {

// --- The native model tables (NATIVE labelled defaults; section 7.11:
// "Masses/damping/friction/restitution are labelled defaults, not decoded rig
// values". The shape KINDS and the 11/10 topology are decoded; the concrete
// numbers, offsets, pivots, axes and limits below are runtime-policy values
// in the upright-Y-up convention of the world.) -----------------------------

const JCRagdollPartModel kPartModels[kJCRagdollPartCount] = {
    // pelvis (root): box, local (0, 0, 0)
    {JCRagdollPartKind::pelvis,
     JCRagdollShapeKind::box,
     {0.15f, 0.09f, 0.10f},
     0.0f,
     0.0f,
     {0.0f, 0.0f, 0.0f},
     6.0f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // torso: box, local (0, 0.28, 0)
    {JCRagdollPartKind::torso,
     JCRagdollShapeKind::box,
     {0.16f, 0.14f, 0.10f},
     0.0f,
     0.0f,
     {0.0f, 0.28f, 0.0f},
     14.0f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // head: sphere r 0.10, local (0, 0.62, 0)
    {JCRagdollPartKind::head,
     JCRagdollShapeKind::sphere,
     {0.0f, 0.0f, 0.0f},
     0.10f,
     0.0f,
     {0.0f, 0.62f, 0.0f},
     4.5f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // upper_arm_l: capsule, local (-0.26, 0.34, 0)
    {JCRagdollPartKind::upper_arm_l,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.045f,
     0.10f,
     {-0.26f, 0.34f, 0.0f},
     1.8f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // upper_arm_r: capsule, local (0.26, 0.34, 0)
    {JCRagdollPartKind::upper_arm_r,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.045f,
     0.10f,
     {0.26f, 0.34f, 0.0f},
     1.8f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // lower_arm_l: capsule, local (-0.26, 0.08, 0)
    {JCRagdollPartKind::lower_arm_l,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.04f,
     0.10f,
     {-0.26f, 0.08f, 0.0f},
     1.1f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // lower_arm_r: capsule, local (0.26, 0.08, 0)
    {JCRagdollPartKind::lower_arm_r,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.04f,
     0.10f,
     {0.26f, 0.08f, 0.0f},
     1.1f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // upper_leg_l: capsule, local (-0.09, -0.26, 0)
    {JCRagdollPartKind::upper_leg_l,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.06f,
     0.16f,
     {-0.09f, -0.26f, 0.0f},
     4.0f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // upper_leg_r: capsule, local (0.09, -0.26, 0)
    {JCRagdollPartKind::upper_leg_r,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.06f,
     0.16f,
     {0.09f, -0.26f, 0.0f},
     4.0f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // lower_leg_l: capsule, local (-0.09, -0.62, 0)
    {JCRagdollPartKind::lower_leg_l,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.05f,
     0.16f,
     {-0.09f, -0.62f, 0.0f},
     2.5f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
    // lower_leg_r: capsule, local (0.09, -0.62, 0)
    {JCRagdollPartKind::lower_leg_r,
     JCRagdollShapeKind::capsule,
     {0.0f, 0.0f, 0.0f},
     0.05f,
     0.16f,
     {0.09f, -0.62f, 0.0f},
     2.5f,
     0.05f,
     0.05f,
     0.2f,
     0.0f},
};

const JCRagdollJointModel kJointModels[kJCRagdollJointCount] = {
    // spine: torso -> pelvis, waist pivot (0, 0.115, 0)
    {JCRagdollJointKind::spine,
     1,
     0,
     {0.0f, 0.115f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // neck: head -> torso, neck-base pivot (0, 0.44, 0)
    {JCRagdollJointKind::neck,
     2,
     1,
     {0.0f, 0.44f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // shoulder_l: upper_arm_l -> torso, pivot (-0.185, 0.40, 0)
    {JCRagdollJointKind::shoulder_l,
     3,
     1,
     {-0.185f, 0.40f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // shoulder_r: upper_arm_r -> torso, pivot (0.185, 0.40, 0)
    {JCRagdollJointKind::shoulder_r,
     4,
     1,
     {0.185f, 0.40f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // elbow_l: lower_arm_l -> upper_arm_l, pivot (-0.26, 0.21, 0)
    {JCRagdollJointKind::elbow_l,
     5,
     3,
     {-0.26f, 0.21f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // elbow_r: lower_arm_r -> upper_arm_r, pivot (0.26, 0.21, 0)
    {JCRagdollJointKind::elbow_r,
     6,
     4,
     {0.26f, 0.21f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // hip_l: upper_leg_l -> pelvis, pivot (-0.09, -0.09, 0)
    {JCRagdollJointKind::hip_l,
     7,
     0,
     {-0.09f, -0.09f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // hip_r: upper_leg_r -> pelvis, pivot (0.09, -0.09, 0)
    {JCRagdollJointKind::hip_r,
     8,
     0,
     {0.09f, -0.09f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // knee_l: lower_leg_l -> upper_leg_l, pivot (-0.09, -0.44, 0)
    {JCRagdollJointKind::knee_l,
     9,
     7,
     {-0.09f, -0.44f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
    // knee_r: lower_leg_r -> upper_leg_r, pivot (0.09, -0.44, 0)
    {JCRagdollJointKind::knee_r,
     10,
     8,
     {0.09f, -0.44f, 0.0f},
     {0.0f, 1.0f, 0.0f},
     {0.0f, 0.0f, 1.0f},
     -1.5707963f,
     1.5707963f,
     1.3962634f,
     0.0872665f},
};

JCError make_error(JCErrorCode code, std::string reason) {
    JCError error;
    error.code = code;
    error.source = "ragdoll";
    error.offset = 0; // no byte stream on the struct-side validation
    error.reason = std::move(reason);
    return error;
}

// --- Little-endian writers/readers (the save system's encoding rule: fixed
// little-endian field order, floats by IEEE-754 bit pattern) ----------------

void put_u16(std::vector<std::uint8_t> &out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

void put_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
    put_u16(out, static_cast<std::uint16_t>(value & 0xFFFFu));
    put_u16(out, static_cast<std::uint16_t>((value >> 16) & 0xFFFFu));
}

void put_f32(std::vector<std::uint8_t> &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

class ByteReader {
public:
    explicit ByteReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

    bool read_u8(std::uint8_t &value) {
        if (offset_ >= bytes_.size())
            return false;
        value = bytes_[offset_++];
        return true;
    }
    bool read_u16(std::uint16_t &value) {
        std::uint8_t low = 0, high = 0;
        if (!read_u8(low) || !read_u8(high))
            return false;
        value = static_cast<std::uint16_t>(low | (high << 8));
        return true;
    }
    bool read_u32(std::uint32_t &value) {
        std::uint16_t low = 0, high = 0;
        if (!read_u16(low) || !read_u16(high))
            return false;
        value = static_cast<std::uint32_t>(low) | (static_cast<std::uint32_t>(high) << 16);
        return true;
    }
    bool read_f32(float &value) {
        std::uint32_t bits = 0;
        if (!read_u32(bits))
            return false;
        std::memcpy(&value, &bits, sizeof(value));
        return true;
    }
    std::size_t offset() const { return offset_; }

private:
    std::span<const std::uint8_t> bytes_;
    std::size_t offset_ = 0;
};

// FNV-1a 64 (the repository's canonical hash; the same constant pair as the
// save system and the world tests). The warm-state payload hash and the
// canonical state hash are BOTH this byte-wise FNV-1a over the serialized
// payload bytes, so they agree by construction.
constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ull;

std::uint64_t fnv1a_over(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= kFnvPrime;
    }
    return hash;
}

// Write the payload (fixed field order, little-endian) into the blob. ALL
// kJCRagdollWarmStateMaxContacts contact slots are written (zero-filled
// beyond contact_count): the layout is a size constant, which the save
// record's fixed-size payload model requires; contact_count says how many
// slots are meaningful. contact_count is validated <= the cap before the
// writer runs, so the payload size stays the layout constant.
void write_payload(std::vector<std::uint8_t> &out, const JCRagdollWarmState &state) {
    put_u32(out, state.logical_index);
    put_f32(out, state.previous_dt);
    for (const JCRagdollWarmStatePart &part : state.parts) {
        for (const float value : part.position)
            put_f32(out, value);
        for (const float value : part.rotation)
            put_f32(out, value);
        for (const float value : part.linear_velocity)
            put_f32(out, value);
        for (const float value : part.angular_velocity)
            put_f32(out, value);
        put_u32(out, part.active);
        for (const std::array<float, 3> &sphere : part.sleep_spheres) {
            for (const float value : sphere)
                put_f32(out, value);
        }
        put_f32(out, part.sleep_timer);
    }
    for (const JCRagdollWarmStateJoint &joint : state.joints) {
        for (const float value : joint.point_lambda)
            put_f32(out, value);
        put_f32(out, joint.twist_lambda);
        put_f32(out, joint.swing_y_lambda);
        put_f32(out, joint.swing_z_lambda);
        for (const float value : joint.motor_lambda)
            put_f32(out, value);
    }
    put_u32(out, state.contact_count);
    for (std::uint32_t index = 0; index < kJCRagdollWarmStateMaxContacts; ++index) {
        const JCRagdollWarmStateContact &contact = state.contacts[index];
        put_u16(out, contact.part_a);
        put_u16(out, contact.part_b);
        put_u32(out, contact.sub_shape_a);
        put_u32(out, contact.sub_shape_b);
        for (const float value : contact.normal)
            put_f32(out, value);
        for (const float value : contact.point)
            put_f32(out, value);
        put_f32(out, contact.separation);
        for (const float value : contact.lambda)
            put_f32(out, value);
    }
    for (const JCRagdollWarmStateCapsuleHistorySlot &slot : state.capsule_history) {
        for (const float value : slot.position)
            put_f32(out, value);
        for (const float value : slot.rotation)
            put_f32(out, value);
    }
    const JCRagdollWarmStateVehicleHistory &vehicle = state.vehicle_history;
    put_f32(out, vehicle.engine_rpm);
    put_f32(out, vehicle.clutch_slip_rpm);
    put_f32(out, vehicle.clutch_transmitted_torque);
    {
        std::uint32_t gear_bits = 0;
        std::memcpy(&gear_bits, &vehicle.current_gear, sizeof(gear_bits));
        put_u32(out, gear_bits);
    }
    for (const std::array<float, 4> &wheel : vehicle.wheel_state) {
        for (const float value : wheel)
            put_f32(out, value);
    }
    put_f32(out, vehicle.axle_force);
    put_f32(out, vehicle.engine_omega);
}

// Read the payload back (the same fixed field order as write_payload).
// Returns false on truncation. contact_count is re-validated against the cap
// here (a tampered blob is rejected by the hash before this runs, but the
// reader never trusts the count it reads).
bool read_payload(ByteReader &reader, JCRagdollWarmState &state) {
    if (!reader.read_u32(state.logical_index) || !reader.read_f32(state.previous_dt))
        return false;
    for (JCRagdollWarmStatePart &part : state.parts) {
        for (float &value : part.position) {
            if (!reader.read_f32(value))
                return false;
        }
        for (float &value : part.rotation) {
            if (!reader.read_f32(value))
                return false;
        }
        for (float &value : part.linear_velocity) {
            if (!reader.read_f32(value))
                return false;
        }
        for (float &value : part.angular_velocity) {
            if (!reader.read_f32(value))
                return false;
        }
        if (!reader.read_u32(part.active))
            return false;
        for (std::array<float, 3> &sphere : part.sleep_spheres) {
            for (float &value : sphere) {
                if (!reader.read_f32(value))
                    return false;
            }
        }
        if (!reader.read_f32(part.sleep_timer))
            return false;
    }
    for (JCRagdollWarmStateJoint &joint : state.joints) {
        for (float &value : joint.point_lambda) {
            if (!reader.read_f32(value))
                return false;
        }
        if (!reader.read_f32(joint.twist_lambda) || !reader.read_f32(joint.swing_y_lambda) ||
            !reader.read_f32(joint.swing_z_lambda))
            return false;
        for (float &value : joint.motor_lambda) {
            if (!reader.read_f32(value))
                return false;
        }
    }
    if (!reader.read_u32(state.contact_count))
        return false;
    if (state.contact_count > kJCRagdollWarmStateMaxContacts)
        return false;
    // ALL slots are read (the layout is a size constant; slots beyond
    // contact_count are zero-filled by the writer and revalidated below).
    for (std::uint32_t index = 0; index < kJCRagdollWarmStateMaxContacts; ++index) {
        JCRagdollWarmStateContact &contact = state.contacts[index];
        std::uint16_t part_a = 0, part_b = 0;
        if (!reader.read_u16(part_a) || !reader.read_u16(part_b) ||
            !reader.read_u32(contact.sub_shape_a) || !reader.read_u32(contact.sub_shape_b))
            return false;
        contact.part_a = part_a;
        contact.part_b = part_b;
        for (float &value : contact.normal) {
            if (!reader.read_f32(value))
                return false;
        }
        for (float &value : contact.point) {
            if (!reader.read_f32(value))
                return false;
        }
        if (!reader.read_f32(contact.separation))
            return false;
        for (float &value : contact.lambda) {
            if (!reader.read_f32(value))
                return false;
        }
    }
    for (JCRagdollWarmStateCapsuleHistorySlot &slot : state.capsule_history) {
        for (float &value : slot.position) {
            if (!reader.read_f32(value))
                return false;
        }
        for (float &value : slot.rotation) {
            if (!reader.read_f32(value))
                return false;
        }
    }
    JCRagdollWarmStateVehicleHistory &vehicle = state.vehicle_history;
    std::uint32_t gear_bits = 0;
    if (!reader.read_f32(vehicle.engine_rpm) || !reader.read_f32(vehicle.clutch_slip_rpm) ||
        !reader.read_f32(vehicle.clutch_transmitted_torque) || !reader.read_u32(gear_bits))
        return false;
    std::memcpy(&vehicle.current_gear, &gear_bits, sizeof(gear_bits));
    for (std::array<float, 4> &wheel : vehicle.wheel_state) {
        for (float &value : wheel) {
            if (!reader.read_f32(value))
                return false;
        }
    }
    if (!reader.read_f32(vehicle.axle_force) || !reader.read_f32(vehicle.engine_omega))
        return false;
    return true;
}

// True when every float of the state is finite and every count/flag is in
// range (the serializer's gate; never coerced, rejected).
bool warm_state_all_finite(const JCRagdollWarmState &state) noexcept {
    auto finite_f32 = [](float value) noexcept {
        return std::isfinite(value);
    };
    if (!finite_f32(state.previous_dt))
        return false;
    for (const JCRagdollWarmStatePart &part : state.parts) {
        for (const float value : part.position) {
            if (!finite_f32(value))
                return false;
        }
        for (const float value : part.rotation) {
            if (!finite_f32(value))
                return false;
        }
        for (const float value : part.linear_velocity) {
            if (!finite_f32(value))
                return false;
        }
        for (const float value : part.angular_velocity) {
            if (!finite_f32(value))
                return false;
        }
        if (part.active > 1u)
            return false;
        for (const std::array<float, 3> &sphere : part.sleep_spheres) {
            for (const float value : sphere) {
                if (!finite_f32(value))
                    return false;
            }
        }
        if (!finite_f32(part.sleep_timer))
            return false;
    }
    for (const JCRagdollWarmStateJoint &joint : state.joints) {
        for (const float value : joint.point_lambda) {
            if (!finite_f32(value))
                return false;
        }
        if (!finite_f32(joint.twist_lambda) || !finite_f32(joint.swing_y_lambda) ||
            !finite_f32(joint.swing_z_lambda))
            return false;
        for (const float value : joint.motor_lambda) {
            if (!finite_f32(value))
                return false;
        }
    }
    if (state.contact_count > kJCRagdollWarmStateMaxContacts)
        return false;
    // ALL slots are gated (the writer serializes every slot, so an unused
    // slot carrying a non-finite float or an out-of-lane part index would
    // otherwise reach the bytes).
    for (std::uint32_t index = 0; index < kJCRagdollWarmStateMaxContacts; ++index) {
        const JCRagdollWarmStateContact &contact = state.contacts[index];
        if (contact.part_a >= kJCRagdollPartCount || contact.part_b >= kJCRagdollPartCount)
            return false;
        for (const float value : contact.normal) {
            if (!finite_f32(value))
                return false;
        }
        for (const float value : contact.point) {
            if (!finite_f32(value))
                return false;
        }
        if (!finite_f32(contact.separation))
            return false;
        for (const float value : contact.lambda) {
            if (!finite_f32(value))
                return false;
        }
    }
    for (const JCRagdollWarmStateCapsuleHistorySlot &slot : state.capsule_history) {
        for (const float value : slot.position) {
            if (!finite_f32(value))
                return false;
        }
        for (const float value : slot.rotation) {
            if (!finite_f32(value))
                return false;
        }
    }
    const JCRagdollWarmStateVehicleHistory &vehicle = state.vehicle_history;
    if (!finite_f32(vehicle.engine_rpm) || !finite_f32(vehicle.clutch_slip_rpm) ||
        !finite_f32(vehicle.clutch_transmitted_torque) || !finite_f32(vehicle.axle_force) ||
        !finite_f32(vehicle.engine_omega))
        return false;
    for (const std::array<float, 4> &wheel : vehicle.wheel_state) {
        for (const float value : wheel) {
            if (!finite_f32(value))
                return false;
        }
    }
    return true;
}

} // namespace

const JCRagdollPartModel &jc_ragdoll_part_model(std::size_t part) noexcept {
    return kPartModels[part < kJCRagdollPartCount ? part : 0];
}

const JCRagdollJointModel &jc_ragdoll_joint_model(std::size_t joint) noexcept {
    return kJointModels[joint < kJCRagdollJointCount ? joint : 0];
}

JCResult<std::vector<std::uint8_t>>
jc_ragdoll_warm_state_serialize(const JCRagdollWarmState &state) {
    // Validate first (the repository's rule: never coerce, reject): a
    // non-finite float (or an out-of-range count/flag) anywhere rejects the
    // whole call, no bytes produced.
    if (!warm_state_all_finite(state)) {
        return JCResult<std::vector<std::uint8_t>>::err(make_error(
            JCErrorCode::invalid_argument, "ragdoll warm state contains a non-finite float"));
    }
    std::vector<std::uint8_t> payload;
    payload.reserve(kJCRagdollWarmStatePayloadBytes);
    write_payload(payload, state);
    // The payload size is a layout constant: the writer above emits exactly
    // kJCRagdollWarmStatePayloadBytes bytes (a drift would be a bug, caught
    // by the tests; the invariant is checked here too).
    if (payload.size() != kJCRagdollWarmStatePayloadBytes) {
        return JCResult<std::vector<std::uint8_t>>::err(make_error(
            JCErrorCode::unknown, "ragdoll warm state payload size drifted from the layout"));
    }
    const std::uint64_t hash = fnv1a_over(payload);
    std::vector<std::uint8_t> out;
    out.reserve(kJCRagdollWarmStateBlobBytes);
    put_u32(out, kJCRagdollWarmStateMagic);
    put_u16(out, kJCRagdollWarmStateFormatVersion);
    put_u16(out, 0); // reserved
    put_u32(out, static_cast<std::uint32_t>(kJCRagdollWarmStatePayloadBytes));
    put_u32(out, static_cast<std::uint32_t>(hash & 0xFFFFFFFFu));
    put_u32(out, static_cast<std::uint32_t>((hash >> 32) & 0xFFFFFFFFu));
    put_u32(out, 0); // reserved
    out.insert(out.end(), payload.begin(), payload.end());
    return JCResult<std::vector<std::uint8_t>>::ok(std::move(out));
}

JCResult<JCRagdollWarmState>
jc_ragdoll_warm_state_deserialize(std::span<const std::uint8_t> bytes) {
    // Structural checks first (the save system's rule: validation before any
    // state is produced), each with a greppable lowercase reason.
    if (bytes.size() < kJCRagdollWarmStateHeaderBytes) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: truncated data"));
    }
    ByteReader reader(bytes);
    std::uint32_t magic = 0;
    std::uint16_t version = 0;
    std::uint16_t reserved_a = 0;
    std::uint32_t payload_size = 0;
    std::uint32_t hash_lo = 0;
    std::uint32_t hash_hi = 0;
    std::uint32_t reserved_b = 0;
    if (!reader.read_u32(magic) || !reader.read_u16(version) || !reader.read_u16(reserved_a) ||
        !reader.read_u32(payload_size) || !reader.read_u32(hash_lo) || !reader.read_u32(hash_hi) ||
        !reader.read_u32(reserved_b)) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: truncated data"));
    }
    if (magic != kJCRagdollWarmStateMagic) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: bad magic"));
    }
    if (version != kJCRagdollWarmStateFormatVersion) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: unknown format version"));
    }
    if (reserved_a != 0 || reserved_b != 0) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: reserved field nonzero"));
    }
    if (payload_size != kJCRagdollWarmStatePayloadBytes) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: payload size mismatch"));
    }
    if (bytes.size() < kJCRagdollWarmStateBlobBytes) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: truncated data"));
    }
    if (bytes.size() > kJCRagdollWarmStateBlobBytes) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: trailing bytes"));
    }
    // Hash check over the RAW payload region (before decoding: a tampered
    // payload never reaches the struct).
    const std::uint64_t stored_hash =
        static_cast<std::uint64_t>(hash_lo) | (static_cast<std::uint64_t>(hash_hi) << 32);
    const std::span<const std::uint8_t> payload_region(
        bytes.data() + kJCRagdollWarmStateHeaderBytes, kJCRagdollWarmStatePayloadBytes);
    if (fnv1a_over(payload_region) != stored_hash) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: hash mismatch"));
    }
    JCRagdollWarmState state;
    if (!read_payload(reader, state)) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: truncated data"));
    }
    // Finiteness/range gate (the decoded state must never carry NaN/Inf or an
    // out-of-range count; the reserved slots are zero, so this only fires on
    // a hash-colliding tamper or a future writer bug).
    if (!warm_state_all_finite(state)) {
        return JCResult<JCRagdollWarmState>::err(
            make_error(JCErrorCode::malformed, "ragdoll warm state: non-finite value"));
    }
    return JCResult<JCRagdollWarmState>::ok(std::move(state));
}

std::uint64_t jc_ragdoll_warm_state_hash(const JCRagdollWarmState &state) noexcept {
    // The canonical hash IS the payload hash: FNV-1a over the serialized
    // payload bytes (fixed field order; no validation gate — a hash over
    // arbitrary bits is deterministic even for a non-finite state, whose bit
    // pattern still hashes reproducibly). Identical states -> identical hash.
    std::vector<std::uint8_t> payload;
    payload.reserve(kJCRagdollWarmStatePayloadBytes);
    write_payload(payload, state);
    return fnv1a_over(payload);
}

} // namespace just_godot
