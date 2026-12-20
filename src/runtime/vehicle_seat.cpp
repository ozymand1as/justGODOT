#include "runtime/vehicle_seat.hpp"

#include "assets/prototype_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3; same encoding as the other
// runtime seams: fixed field order, length-prefixed strings, floats by bits) --
constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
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

void mix_bool(std::uint64_t &hash, bool value) noexcept {
    mix_byte(hash, value ? 1 : 0);
}

void mix_f32(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    mix_u32(hash, bits);
}

template <std::size_t N>
void mix_f32_array(std::uint64_t &hash, const std::array<float, N> &values) {
    for (const float value : values) {
        mix_f32(hash, value);
    }
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

constexpr float kPi = 3.14159265358979323846f;

} // namespace

const char *jc_vehicle_seat_kind_name(JcVehicleSeatKind kind) noexcept {
    switch (kind) {
    case JcVehicleSeatKind::Driver:
        return "driver";
    case JcVehicleSeatKind::Gunner:
        return "gunner";
    case JcVehicleSeatKind::Back:
        return "back";
    }
    return "unknown";
}

const JcVehicleSeat *JcVehicleSeatTable::seat(std::size_t index) const noexcept {
    return index < seats.size() ? &seats[index] : nullptr;
}

std::uint64_t JcVehicleSeatTable::state_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, seats.size());
    for (const JcVehicleSeat &seat : seats) {
        mix_u32(hash, static_cast<std::uint32_t>(seat.kind));
        mix_bool(hash, seat.decoded);
        mix_f32_array(hash, seat.matrix);
        mix_f32_array(hash, seat.translation);
        mix_f32(hash, seat.yaw);
        mix_bool(hash, seat.gun_available);
        mix_bool(hash, seat.has_gun_limits);
        mix_f32(hash, seat.gun_min_pitch);
        mix_f32(hash, seat.gun_max_pitch);
        mix_f32(hash, seat.gun_min_yaw);
        mix_f32(hash, seat.gun_max_yaw);
        mix_bool(hash, seat.authored_gun_rates);
        mix_f32(hash, seat.gun_pitch_rate);
        mix_f32(hash, seat.gun_yaw_rate);
        mix_text(hash, seat.gunner_clip);
        mix_f32_array(hash, seat.pelvis_local);
    }
    mix_text(hash, mount_lod);
    mix_text(hash, mounted_weapon);
    mix_bool(hash, has_mount);
    mix_bool(hash, has_sp_offset);
    mix_f32_array(hash, sp_offset);
    mix_bool(hash, has_back_seat);
    mix_f32_array(hash, back_seat);
    mix_bool(hash, symmetric);
    mix_u32(hash, static_cast<std::uint32_t>(symmetric_value));
    return hash;
}

JcVehicleSeatTable jc_vehicle_seat_table(const VehiclePrototype &prototype) {
    JcVehicleSeatTable table;
    table.mount_lod = prototype.mount_lod;
    table.mounted_weapon = prototype.mounted_weapon;
    table.has_mount = prototype.has_mount_matrix;
    table.has_sp_offset = prototype.has_sp_offset;
    table.sp_offset = prototype.sp_offset;
    table.has_back_seat = prototype.has_back_seat;
    table.back_seat = prototype.back_seat;
    table.symmetric = prototype.has_drivers_seat_symetric;
    table.symmetric_value = prototype.drivers_seat_symetric;

    // Fixed order: driver, gunner, back. Every entry comes from an authored
    // prototype field; a missing field adds no seat.
    if (prototype.has_driver_seat) {
        JcVehicleSeat seat;
        seat.kind = JcVehicleSeatKind::Driver;
        seat.decoded = true;
        seat.matrix = prototype.driver_seat_matrix;
        seat.translation = prototype.driver_seat_translation;
        seat.yaw = prototype.driver_seat_yaw;
        table.seats.push_back(seat);
    }
    if (prototype.has_mount_matrix || prototype.has_mg) {
        JcVehicleSeat seat;
        seat.kind = JcVehicleSeatKind::Gunner;
        seat.decoded = prototype.has_mount_matrix;
        if (prototype.has_mount_matrix) {
            seat.matrix = prototype.mount_matrix;
            seat.translation = prototype.mount_translation;
            seat.yaw = prototype.mount_yaw;
        }
        seat.gun_available = prototype.has_mg;
        seat.has_gun_limits = prototype.has_gun_limits;
        seat.gun_min_pitch = prototype.gun_min_pitch;
        seat.gun_max_pitch = prototype.gun_max_pitch;
        seat.gun_min_yaw = prototype.gun_min_yaw;
        seat.gun_max_yaw = prototype.gun_max_yaw;
        seat.authored_gun_rates = prototype.has_named_gun_rates;
        if (prototype.has_named_gun_rates) {
            seat.gun_pitch_rate = prototype.gun_pitch_speed;
            seat.gun_yaw_rate = prototype.gun_yaw_speed;
        }
        // The documented shipped binding (section 7.14): the agent animation
        // set's ANIM_MOUNTED_GUN clip. Carried for the presentation, not
        // decoded from the vehicle prototype.
        seat.gunner_clip = kJCVehicleGunnerClip;
        seat.pelvis_local = {0.0f, kJCVehicleGunnerPelvisHeight, 0.0f};
        table.seats.push_back(seat);
    }
    if (prototype.has_back_seat) {
        JcVehicleSeat seat;
        seat.kind = JcVehicleSeatKind::Back;
        seat.decoded = true;
        seat.matrix = prototype.back_seat;
        seat.translation = {prototype.back_seat[9], prototype.back_seat[10],
                            prototype.back_seat[11]};
        seat.yaw = std::atan2(prototype.back_seat[2], prototype.back_seat[8]);
        table.seats.push_back(seat);
    }
    return table;
}

// --- 4x4 column-major transforms --------------------------------------------

bool operator==(const JcTransform4x4 &lhs, const JcTransform4x4 &rhs) noexcept {
    return lhs.values == rhs.values;
}

JcTransform4x4 jc_transform_identity() noexcept {
    JcTransform4x4 out;
    out.values[0] = 1.0f;
    out.values[5] = 1.0f;
    out.values[10] = 1.0f;
    out.values[15] = 1.0f;
    return out;
}

JcTransform4x4 jc_transform_from_matrix4x3(const std::array<float, 12> &values) noexcept {
    JcTransform4x4 out;
    for (int column = 0; column < 3; ++column) {
        for (int row = 0; row < 3; ++row) {
            out.values[static_cast<std::size_t>(column * 4 + row)] =
                values[static_cast<std::size_t>(column * 3 + row)];
        }
        out.values[static_cast<std::size_t>(column * 4 + 3)] = 0.0f;
    }
    out.values[12] = values[9];
    out.values[13] = values[10];
    out.values[14] = values[11];
    out.values[15] = 1.0f;
    return out;
}

JcTransform4x4 jc_transform_multiply(const JcTransform4x4 &lhs,
                                     const JcTransform4x4 &rhs) noexcept {
    JcTransform4x4 out;
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += lhs.values[static_cast<std::size_t>(k * 4 + row)] *
                       rhs.values[static_cast<std::size_t>(column * 4 + k)];
            }
            out.values[static_cast<std::size_t>(column * 4 + row)] = sum;
        }
    }
    return out;
}

JcTransform4x4 jc_transform_translation(const std::array<float, 3> &translation) noexcept {
    JcTransform4x4 out = jc_transform_identity();
    out.values[12] = translation[0];
    out.values[13] = translation[1];
    out.values[14] = translation[2];
    return out;
}

std::array<float, 3> jc_transform_translation_of(const JcTransform4x4 &transform) noexcept {
    return {transform.values[12], transform.values[13], transform.values[14]};
}

JcTransform4x4 jc_vehicle_pose(const std::array<float, 3> &position, float yaw) noexcept {
    // T(position) * Ry(yaw); yaw = 0 faces +z (forward = (sin, 0, cos)).
    const float cosine = std::cos(yaw);
    const float sine = std::sin(yaw);
    JcTransform4x4 out = jc_transform_identity();
    out.values[0] = cosine;
    out.values[2] = -sine;
    out.values[8] = sine;
    out.values[10] = cosine;
    out.values[12] = position[0];
    out.values[13] = position[1];
    out.values[14] = position[2];
    return out;
}

JcTransform4x4 jc_vehicle_seat_world(const JcVehicleSeat &seat,
                                     const JcTransform4x4 &vehicle_pose) noexcept {
    return jc_transform_multiply(vehicle_pose, jc_transform_from_matrix4x3(seat.matrix));
}

JcTransform4x4
jc_vehicle_occupant_transform(const JcTransform4x4 &seat_world,
                              const std::array<float, 3> &posed_pelvis_local) noexcept {
    const std::array<float, 3> negative{-posed_pelvis_local[0], -posed_pelvis_local[1],
                                        -posed_pelvis_local[2]};
    return jc_transform_multiply(seat_world, jc_transform_translation(negative));
}

float jc_transform_facing_yaw(const JcTransform4x4 &transform) noexcept {
    return std::atan2(transform.values[8], transform.values[10]);
}

// --- mounted gun aim ---------------------------------------------------------

std::uint64_t jc_mounted_gun_state_hash(const JcMountedGunState &state) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_bool(hash, state.entered);
    mix_f32(hash, state.yaw_offset);
    mix_f32(hash, state.pitch);
    mix_f32(hash, state.recoil);
    mix_u64(hash, state.enters);
    mix_u64(hash, state.exits);
    mix_u64(hash, state.yaw_clamps);
    mix_u64(hash, state.pitch_clamps);
    // W7.4 fire census and the last impact read-out (tail: nothing above moves).
    mix_u64(hash, state.shots);
    mix_u32(hash, state.last_impact_material);
    mix_text(hash, state.last_impact_effect);
    mix_u32(hash, static_cast<std::uint32_t>(state.last_impact_sound_id));
    return hash;
}

float jc_wrap_angle_pi(float radians) noexcept {
    if (!std::isfinite(radians)) {
        return 0.0f;
    }
    const double two_pi = 2.0 * static_cast<double>(kPi);
    double wrapped = std::fmod(static_cast<double>(radians), two_pi);
    if (wrapped > static_cast<double>(kPi)) {
        wrapped -= two_pi;
    } else if (wrapped <= -static_cast<double>(kPi) + 1e-6) {
        wrapped += two_pi;
    }
    return static_cast<float>(wrapped);
}

float jc_mounted_gun_neutral_yaw(const JcVehicleSeat &seat, float vehicle_yaw) noexcept {
    return jc_wrap_angle_pi(vehicle_yaw + seat.yaw);
}

float jc_mounted_gun_world_yaw(const JcMountedGunState &state, const JcVehicleSeat &seat,
                               float vehicle_yaw) noexcept {
    return jc_wrap_angle_pi(jc_mounted_gun_neutral_yaw(seat, vehicle_yaw) + state.yaw_offset);
}

namespace {

// The clamped aim interval of one seat: authored limits when present, else the
// labelled native fallback (section 7.14).
struct GunLimits {
    float min_yaw = kJCVehicleNativeTraverseMin;
    float max_yaw = kJCVehicleNativeTraverseMax;
    float min_pitch = kJCVehicleNativeElevationMin;
    float max_pitch = kJCVehicleNativeElevationMax;
};

GunLimits limits_of(const JcVehicleSeat &seat) noexcept {
    GunLimits limits;
    if (seat.has_gun_limits) {
        limits.min_yaw = seat.gun_min_yaw;
        limits.max_yaw = seat.gun_max_yaw;
        limits.min_pitch = seat.gun_min_pitch;
        limits.max_pitch = seat.gun_max_pitch;
    }
    return limits;
}

float move_towards(float value, float target, float max_delta) noexcept {
    if (target > value) {
        return std::min(target, value + max_delta);
    }
    return std::max(target, value - max_delta);
}

} // namespace

bool jc_mounted_gun_enter(JcMountedGunState &state, const JcVehicleSeat &seat, float vehicle_yaw,
                          float requested_world_yaw, float requested_pitch) noexcept {
    if (seat.kind != JcVehicleSeatKind::Gunner) {
        return false;
    }
    state.entered = true;
    ++state.enters;
    const GunLimits limits = limits_of(seat);
    const float neutral = jc_mounted_gun_neutral_yaw(seat, vehicle_yaw);
    state.yaw_offset =
        std::clamp(jc_wrap_angle_pi(requested_world_yaw - neutral), limits.min_yaw, limits.max_yaw);
    state.pitch = std::clamp(requested_pitch, limits.min_pitch, limits.max_pitch);
    state.recoil = 0.0f;
    return true;
}

void jc_mounted_gun_exit(JcMountedGunState &state) noexcept {
    if (state.entered) {
        ++state.exits;
    }
    state.entered = false;
    state.recoil = 0.0f;
}

bool jc_mounted_gun_aim(JcMountedGunState &state, const JcVehicleSeat &seat, float vehicle_yaw,
                        float requested_world_yaw, float requested_pitch, float dt) noexcept {
    if (!state.entered) {
        return false;
    }
    if (!std::isfinite(dt) || dt < 0.0f) {
        dt = 0.0f;
    }
    dt = std::min(dt, 0.25f);
    const GunLimits limits = limits_of(seat);
    const float neutral = jc_mounted_gun_neutral_yaw(seat, vehicle_yaw);
    float relative = jc_wrap_angle_pi(requested_world_yaw - neutral);
    bool clamped = false;
    if (relative < limits.min_yaw) {
        relative = limits.min_yaw;
        clamped = true;
    } else if (relative > limits.max_yaw) {
        relative = limits.max_yaw;
        clamped = true;
    }
    if (clamped) {
        ++state.yaw_clamps;
    }
    float pitch = requested_pitch;
    if (pitch < limits.min_pitch) {
        pitch = limits.min_pitch;
        clamped = true;
    } else if (pitch > limits.max_pitch) {
        pitch = limits.max_pitch;
        clamped = true;
    }
    if (pitch != requested_pitch) {
        ++state.pitch_clamps;
    }

    const float yaw_delta = jc_wrap_angle_pi(relative - state.yaw_offset);
    const float yaw_step = seat.gun_yaw_rate * dt;
    if (std::abs(yaw_delta) <= yaw_step) {
        state.yaw_offset = relative;
    } else {
        state.yaw_offset = jc_wrap_angle_pi(state.yaw_offset + std::copysign(yaw_step, yaw_delta));
    }
    state.pitch = move_towards(state.pitch, pitch, seat.gun_pitch_rate * dt);
    return clamped;
}

void jc_mounted_gun_update_recoil(JcMountedGunState &state, float dt) noexcept {
    if (!std::isfinite(dt) || dt < 0.0f) {
        return;
    }
    dt = std::min(dt, 0.25f);
    constexpr float kNativeRecovery = 8.0f; // rad/s, reference constant (N9.20)
    const float decay = kNativeRecovery * dt;
    if (state.recoil > 0.0f) {
        state.recoil = std::max(0.0f, state.recoil - decay);
    } else if (state.recoil < 0.0f) {
        state.recoil = std::min(0.0f, state.recoil + decay);
    }
}

void jc_mounted_gun_fired(JcMountedGunState &state) noexcept {
    ++state.shots;
    state.recoil += kJCVehicleGunRecoilPerShot;
}

float jc_mounted_gun_aim_pitch(const JcMountedGunState &state, const JcVehicleSeat &seat) noexcept {
    const GunLimits limits = limits_of(seat);
    return std::clamp(state.pitch + state.recoil, limits.min_pitch, limits.max_pitch);
}

std::array<float, 3> jc_mounted_gun_forward(const JcMountedGunState &state,
                                            const JcVehicleSeat &seat, float vehicle_yaw) noexcept {
    const float yaw = jc_mounted_gun_world_yaw(state, seat, vehicle_yaw);
    const float pitch = jc_mounted_gun_aim_pitch(state, seat);
    const float cosine = std::cos(pitch);
    return {std::sin(yaw) * cosine, std::sin(pitch), std::cos(yaw) * cosine};
}

// --- seat camera -------------------------------------------------------------

JcSeatCamera jc_vehicle_seat_camera(const JcTransform4x4 &seat_world, float view_yaw,
                                    float view_pitch, bool third_person, float up, float back,
                                    float side) noexcept {
    JcSeatCamera camera;
    camera.valid = true;
    camera.third_person = third_person;
    camera.yaw = jc_wrap_angle_pi(view_yaw);
    camera.pitch = view_pitch;
    const std::array<float, 3> origin = jc_transform_translation_of(seat_world);
    const float sine = std::sin(camera.yaw);
    const float cosine = std::cos(camera.yaw);
    const std::array<float, 3> forward{sine, 0.0f, cosine};
    const std::array<float, 3> right{cosine, 0.0f, -sine};
    camera.position[0] = origin[0] - forward[0] * back + right[0] * side;
    camera.position[1] = origin[1] + up;
    camera.position[2] = origin[2] - forward[2] * back + right[2] * side;
    return camera;
}

std::uint64_t jc_seat_camera_hash(const JcSeatCamera &camera) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_bool(hash, camera.valid);
    mix_bool(hash, camera.third_person);
    mix_f32_array(hash, camera.position);
    mix_f32(hash, camera.yaw);
    mix_f32(hash, camera.pitch);
    return hash;
}

} // namespace just_godot
