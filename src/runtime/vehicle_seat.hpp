#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// Vehicle seats and mounted gun (docs/playability-plan.md W7.1/W7.2).
//
// Pure C++20: no Godot, no Jolt, no archive, no wall clock. This module turns
// the already-decoded VehiclePrototype fields (src/assets/prototype_reader.hpp,
// docs/decoding-reference.md section 2.6) into one fixed-order seat/mount
// table, and implements the pure placement/aim math:
//
//  - seat table: driver seat `0x5796b6e7`, gun mount `0x316ec15e` (+ the
//    `0x2f61d80e` has_mg gate, the four gun-limit floats and the named-only
//    `pitch_speed`/`yaw_speed`), named `back_seat`/`sp_offset`/`has_sp`/
//    `drivers_seat_symetric` and the `mount_lod`/mounted-weapon references.
//    Seat order is fixed: driver, gunner, back.
//  - seat placement: `seat_world = vehicle_pose * authored_seat` (basis
//    columns + translation, docs section 2.6 line "Mount/seat translation
//    uses values 9..11") and the occupant rule
//    `occupant = seat_world * translate(-posed_pelvis_local)` (docs section
//    7.14 and line 511: "actor = seat_world * translate(-posed_pelvis_local)").
//  - mounted-gun aim: yaw offset around the mount's neutral yaw clamped to the
//    authored traverse interval, pitch clamped to the authored elevation
//    interval, both rate-limited per fixed tick.
//  - mounted-gun fire bookkeeping: the per-shot recoil kick, the aim pitch
//    including recoil clamped to the elevation interval and the unit fire
//    direction (the trigger/cooldown/magazine rules are combat.hpp's).
//
// Provenance labels:
//  - The seat/mount matrices, limits, `has_mg` gate and named rates are
//    DECODED fields of the shipped `.epe` payloads (section 2.6).
//  - The gunner clip name `using_mtd_gun.anim` is the documented shipped
//    binding (section 7.14: the agent animation set binds ANIM_MOUNTED_GUN to
//    `Special\using_mtd_gun.anim`); it comes from the AGENT animation set,
//    not the vehicle prototype, so it is carried as the documented constant
//    (the `.as` decode itself is deferred, section 3.4).
//  - The native fallback limits/rates (when a prototype carries no authored
//    limits/rates) are the labelled native defaults of section 7.14
//    (±1.75 rad traverse, -0.42/+0.70 rad elevation, 2.2/1.6 rad/s).
//  - Matrix composition, the aim-rate integration and the enter radius are
//    NATIVE reimplementation policy (the original solver is not reproduced).
//
// Determinism (plan 9.3): fixed array/vector order, FNV-1a canonical hashes by
// IEEE-754 bit pattern, no hash-container iteration, no wall clock.
// ---------------------------------------------------------------------------

struct VehiclePrototype; // assets/prototype_reader.hpp (conversion in the .cpp)

// Seat kinds in fixed table order (driver, gunner, back).
enum class JcVehicleSeatKind : std::uint8_t {
    Driver = 0,
    Gunner,
    Back,
};

// Stable lowercase name ("driver", "gunner", "back"); out-of-range -> "unknown".
const char *jc_vehicle_seat_kind_name(JcVehicleSeatKind kind) noexcept;

// Native enter radius in metres: the player mounts the nearest free seat whose
// world position is within this distance of the player capsule centre.
inline constexpr float kJCVehicleEnterRadius = 3.0f;

// The documented gunner clip binding (section 7.14). Constant because the
// vehicle prototype does not carry it; see the provenance note above.
inline constexpr const char *kJCVehicleGunnerClip = "using_mtd_gun.anim";

// Documented gunner pelvis height (section 7.14: the authored
// `using_mtd_gun.anim` end pose has the pelvis at 0.490 m). Fed to the occupant
// rule when the gunner seat is entered; the driver clip's pelvis is not
// decoded, so the driver seat uses a zero pelvis (the seat matrix alone).
inline constexpr float kJCVehicleGunnerPelvisHeight = 0.490f;

// Labelled native fallback limits/rates (section 7.14) used when the prototype
// carries no authored values. Radians and radians/second.
inline constexpr float kJCVehicleNativeTraverseMin = -1.75f;
inline constexpr float kJCVehicleNativeTraverseMax = 1.75f;
inline constexpr float kJCVehicleNativeElevationMin = -0.42f;
inline constexpr float kJCVehicleNativeElevationMax = 0.70f;
inline constexpr float kJCVehicleNativeGunYawRate = 2.2f;
inline constexpr float kJCVehicleNativeGunPitchRate = 1.6f;

// One seat of the table. `matrix` is the authored Matrix4x3 exactly as the
// prototype stores it (basis columns 0..8, translation 9..11); `translation`
// and `yaw` are the documented derivations (values 9..11,
// atan2(values[2], values[8])). `decoded` is false only for a seat that exists
// without an authored matrix (never fabricated: currently every seat entry is
// built from an authored field).
struct JcVehicleSeat {
    JcVehicleSeatKind kind = JcVehicleSeatKind::Driver;
    bool decoded = false;
    std::array<float, 12> matrix{};
    std::array<float, 3> translation{};
    float yaw = 0.0f;

    // Mounted gun (gunner seat only). `gun_available` is the actual has_mg
    // gate; an unarmed prototype can still author a weapon name.
    bool gun_available = false;
    bool has_gun_limits = false; // authored four floats
    float gun_min_pitch = 0.0f;
    float gun_max_pitch = 0.0f;
    float gun_min_yaw = 0.0f;
    float gun_max_yaw = 0.0f;
    // Rates: authored named `pitch_speed`/`yaw_speed` (labelled rad/s
    // assumption) or the native fallback. `authored_gun_rates` records which.
    bool authored_gun_rates = false;
    float gun_pitch_rate = kJCVehicleNativeGunPitchRate;
    float gun_yaw_rate = kJCVehicleNativeGunYawRate;
    // Documented gunner clip binding (see the provenance note); empty for
    // every non-gunner seat.
    std::string gunner_clip;
    // The pelvis offset fed to the occupant rule (see the constants above).
    std::array<float, 3> pelvis_local{};
};

// One vehicle's fixed-order seat/mount table. Authored references are kept
// verbatim; uninterpreted named fields stay as authored data (never promoted
// to a meaning).
struct JcVehicleSeatTable {
    std::vector<JcVehicleSeat> seats; // fixed order: driver, gunner, back
    std::string mount_lod;
    std::string mounted_weapon;
    bool has_mount = false;
    bool has_sp_offset = false;
    std::array<float, 12> sp_offset{};
    bool has_back_seat = false;
    std::array<float, 12> back_seat{};
    bool symmetric = false;
    std::int32_t symmetric_value = 0;

    bool empty() const noexcept { return seats.empty(); }
    std::size_t size() const noexcept { return seats.size(); }
    // Null when the index is out of range.
    const JcVehicleSeat *seat(std::size_t index) const noexcept;

    // Canonical 64-bit FNV-1a hash over the table in fixed field order (see
    // the .cpp); identical tables hash identically.
    std::uint64_t state_hash() const noexcept;
};

// Builds the seat table from a decoded vehicle prototype (section 2.6). Total:
// a prototype with no authored seat fields yields an empty table, never a
// fabricated seat.
JcVehicleSeatTable jc_vehicle_seat_table(const VehiclePrototype &prototype);

// --- 4x4 column-major transforms (translation 12..14) ------------------------

// A 4x4 matrix in the reference layout (column-major, translation in
// m[12..14]) so the documented driver-seat composition reproduces the
// reference's `driver_seat_world_matrix` exactly.
struct JcTransform4x4 {
    std::array<float, 16> values{};
};

bool operator==(const JcTransform4x4 &lhs, const JcTransform4x4 &rhs) noexcept;

JcTransform4x4 jc_transform_identity() noexcept;
// Converts one authored Matrix4x3 (basis columns + translation).
JcTransform4x4 jc_transform_from_matrix4x3(const std::array<float, 12> &values) noexcept;
JcTransform4x4 jc_transform_multiply(const JcTransform4x4 &lhs, const JcTransform4x4 &rhs) noexcept;
JcTransform4x4 jc_transform_translation(const std::array<float, 3> &translation) noexcept;
std::array<float, 3> jc_transform_translation_of(const JcTransform4x4 &transform) noexcept;

// Vehicle pose from the decoded spawn transform: position + yaw (yaw = 0 faces
// +z; forward = (sin yaw, 0, cos yaw)). This is exactly T(position) * Ry(yaw).
JcTransform4x4 jc_vehicle_pose(const std::array<float, 3> &position, float yaw) noexcept;

// World seat matrix: vehicle_pose * authored seat matrix.
JcTransform4x4 jc_vehicle_seat_world(const JcVehicleSeat &seat,
                                     const JcTransform4x4 &vehicle_pose) noexcept;

// Documented occupant rule: seat_world * translate(-posed_pelvis_local).
JcTransform4x4
jc_vehicle_occupant_transform(const JcTransform4x4 &seat_world,
                              const std::array<float, 3> &posed_pelvis_local) noexcept;

// Seat/world facing yaw: atan2(m[8], m[10]) (the reference's driver-seat yaw).
float jc_transform_facing_yaw(const JcTransform4x4 &transform) noexcept;

// --- mounted gun aim ---------------------------------------------------------

// The mounted-gun aim state (marked/pure; the presentation reads the read-out).
// `yaw_offset` is relative to the mount's neutral yaw, `pitch` is absolute
// elevation, `recoil` is a decaying kick (a fired shot adds it, W7.4).
// `shots` counts the fired shots in this seat session; the last resolved
// shot's impact presentation is recorded for the snapshot. `last_impact_*`
// carry the W6.5 material mapping: `last_impact_material` is the
// JcSurfaceMaterial ordinal (combat.hpp owns the enum; this module stores the
// ordinal so it stays independent of the player-controller library),
// `last_impact_effect` the shipped effect token and `last_impact_sound_id`
// the mapped sound id (-1: no shipped material->sound table exists).
struct JcMountedGunState {
    bool entered = false;
    float yaw_offset = 0.0f;
    float pitch = 0.0f;
    float recoil = 0.0f;
    std::uint64_t enters = 0;
    std::uint64_t exits = 0;
    std::uint64_t yaw_clamps = 0;
    std::uint64_t pitch_clamps = 0;
    std::uint64_t shots = 0;
    std::uint8_t last_impact_material = 0; // JcSurfaceMaterial ordinal
    std::string last_impact_effect;
    int last_impact_sound_id = -1;
};

std::uint64_t jc_mounted_gun_state_hash(const JcMountedGunState &state) noexcept;

// Neutral world yaw of the gun: vehicle yaw + the mount basis yaw.
float jc_mounted_gun_neutral_yaw(const JcVehicleSeat &seat, float vehicle_yaw) noexcept;

// Clamped world aim yaw (neutral + yaw_offset).
float jc_mounted_gun_world_yaw(const JcMountedGunState &state, const JcVehicleSeat &seat,
                               float vehicle_yaw) noexcept;

// Enters the gun seat: clamps the requested world yaw/pitch to the seat's
// interval in one step (the reference enter rule). Returns false when the seat
// is not a gunner seat (kind != Gunner).
bool jc_mounted_gun_enter(JcMountedGunState &state, const JcVehicleSeat &seat, float vehicle_yaw,
                          float requested_world_yaw = 0.0f, float requested_pitch = 0.0f) noexcept;

void jc_mounted_gun_exit(JcMountedGunState &state) noexcept;

// Requests a world aim; clamps to the interval, then moves each axis toward
// the clamped target at the seat rate. `dt` is clamped to [0, 0.25]. Returns
// true when either axis was clamped by a limit this call.
bool jc_mounted_gun_aim(JcMountedGunState &state, const JcVehicleSeat &seat, float vehicle_yaw,
                        float requested_world_yaw, float requested_pitch, float dt) noexcept;

// Decays recoil by the native recovery rate (8 rad/s, reference constant) one
// tick. The camera/fire read-out uses the decayed value.
void jc_mounted_gun_update_recoil(JcMountedGunState &state, float dt) noexcept;

// Per-shot recoil kick (radians): the reference mounted-gun `recoil_pitch`
// constant. Labelled native (the original tuning value is not a shipped table
// column).
inline constexpr float kJCVehicleGunRecoilPerShot = 0.014f;

// Accounts one fired shot: increments the census and adds the recoil kick.
void jc_mounted_gun_fired(JcMountedGunState &state) noexcept;

// Aim pitch including the decaying recoil kick, clamped to the seat's
// elevation interval (authored limits or the labelled native fallback) --
// the reference's `mounted_gun_forward` clamp.
float jc_mounted_gun_aim_pitch(const JcMountedGunState &state, const JcVehicleSeat &seat) noexcept;

// Unit fire direction from the clamped aim:
// {sin yaw cos pitch, sin pitch, cos yaw cos pitch}.
std::array<float, 3> jc_mounted_gun_forward(const JcMountedGunState &state,
                                            const JcVehicleSeat &seat, float vehicle_yaw) noexcept;

// Wraps an angle into (-pi, pi]; non-finite input returns 0.
float jc_wrap_angle_pi(float radians) noexcept;

// --- seat camera -------------------------------------------------------------

// The seat camera read-out the presentation maps onto the Godot camera.
// `position` is composed at the seat world origin from the caller's camera
// offsets (the session passes the decoded kJCCameraThirdPerson* / first-person
// constants of player_controller.hpp: 1.8 up / 3.8 back / 0.9 side, or
// 0.62 up / 0.48 back). `yaw` follows the aim (gun) or the seat facing;
// `pitch` is the gun elevation (0 for a driver seat). Labelled native
// composition over decoded constants (section 7.14).
struct JcSeatCamera {
    bool valid = false;
    bool third_person = true;
    std::array<float, 3> position{};
    float yaw = 0.0f;
    float pitch = 0.0f;
};

JcSeatCamera jc_vehicle_seat_camera(const JcTransform4x4 &seat_world, float view_yaw,
                                    float view_pitch, bool third_person, float up, float back,
                                    float side) noexcept;

// Canonical hash of one camera read-out (fixed field order).
std::uint64_t jc_seat_camera_hash(const JcSeatCamera &camera) noexcept;

} // namespace just_godot
