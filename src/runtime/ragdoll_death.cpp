// W6.6 ragdoll death runtime wiring. See src/runtime/ragdoll_death.hpp for the
// contract and the provenance labels (decoded topology/warm state vs native
// solver and constants). Pure logic: no Godot, no Jolt, no clock, no
// randomness, no container iteration order.

#include "runtime/ragdoll_death.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace just_godot {
namespace {

constexpr float kFixedDt = static_cast<float>(kJCCapsuleFixedDt);

bool finite_vec(const std::array<float, 3> &value) noexcept {
    return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
}

bool finite_quat(const std::array<float, 4> &value) noexcept {
    return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]) &&
           std::isfinite(value[3]);
}

std::uint64_t splitmix64(std::uint64_t &state) noexcept {
    state += 0x9e3779b97f4a7c15ull;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

float unit_signed(std::uint64_t value) noexcept {
    return static_cast<float>(value & 0xffffu) / 32767.5f - 1.0f;
}

std::array<float, 3> rotate_y(const std::array<float, 3> &value, float yaw) noexcept {
    const float c = std::cos(yaw);
    const float s = std::sin(yaw);
    return {value[0] * c + value[2] * s, value[1], -value[0] * s + value[2] * c};
}

std::array<float, 4> quat_from_yaw(float yaw) noexcept {
    return {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
}

std::array<float, 4> quat_mul(const std::array<float, 4> &a,
                              const std::array<float, 4> &b) noexcept {
    return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
            a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
            a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
            a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}

std::array<float, 4> quat_normalized(const std::array<float, 4> &value) noexcept {
    const float length = std::sqrt(value[0] * value[0] + value[1] * value[1] + value[2] * value[2] +
                                   value[3] * value[3]);
    if (!(length > 1e-8f) || !std::isfinite(length)) {
        return {0.0f, 0.0f, 0.0f, 1.0f};
    }
    return {value[0] / length, value[1] / length, value[2] / length, value[3] / length};
}

std::array<float, 4> quat_from_axis_angle(const std::array<float, 3> &axis, float angle) noexcept {
    const float half = angle * 0.5f;
    const float s = std::sin(half);
    return {axis[0] * s, axis[1] * s, axis[2] * s, std::cos(half)};
}

// The part's collision half height along Y (the ground clamp offset): the
// shape's own vertical extent from the native model table.
float part_half_height(std::size_t part) noexcept {
    const JCRagdollPartModel &model = jc_ragdoll_part_model(part);
    switch (model.shape) {
    case JCRagdollShapeKind::box:
        return model.half_extents[1];
    case JCRagdollShapeKind::sphere:
        return model.radius;
    case JCRagdollShapeKind::capsule:
        return model.capsule_half_height + model.radius;
    }
    return 0.0f;
}

float terrain_height(const TerrainHeightfield *terrain, TerrainSourceSlot slot, float x,
                     float z) noexcept {
    if (terrain == nullptr) {
        return 0.0f;
    }
    const auto sample = jc_terrain_sample_bilinear(*terrain, x, z, slot);
    return sample.has_value() ? sample.value() : 0.0f;
}

bool part_token_match(JCRagdollPartKind kind, const std::string &name) noexcept {
    const auto has = [&name](const char *token) {
        return name.find(token) != std::string::npos;
    };
    switch (kind) {
    case JCRagdollPartKind::pelvis:
        return has("pelvis") || has("hip") || has("root");
    case JCRagdollPartKind::torso:
        return has("spine") || has("torso") || has("chest");
    case JCRagdollPartKind::head:
        return has("head") || has("neck");
    case JCRagdollPartKind::upper_arm_l:
        return (has("upper_arm") || has("upperarm") || has("shoulder") ||
                (has("arm") && !has("lower") && !has("fore"))) &&
               (has("_l") || has("left") || has(".l") || has("l_"));
    case JCRagdollPartKind::upper_arm_r:
        return (has("upper_arm") || has("upperarm") || has("shoulder") ||
                (has("arm") && !has("lower") && !has("fore"))) &&
               (has("_r") || has("right") || has(".r") || has("r_"));
    case JCRagdollPartKind::lower_arm_l:
        return (has("forearm") || has("hand") || has("elbow") || has("lowerarm") ||
                has("lower_arm")) &&
               (has("_l") || has("left") || has(".l") || has("l_"));
    case JCRagdollPartKind::lower_arm_r:
        return (has("forearm") || has("hand") || has("elbow") || has("lowerarm") ||
                has("lower_arm")) &&
               (has("_r") || has("right") || has(".r") || has("r_"));
    case JCRagdollPartKind::upper_leg_l:
        return (has("upper_leg") || has("upperleg") || has("thigh") ||
                (has("leg") && !has("lower") && !has("shin") && !has("calf"))) &&
               (has("_l") || has("left") || has(".l") || has("l_"));
    case JCRagdollPartKind::upper_leg_r:
        return (has("upper_leg") || has("upperleg") || has("thigh") ||
                (has("leg") && !has("lower") && !has("shin") && !has("calf"))) &&
               (has("_r") || has("right") || has(".r") || has("r_"));
    case JCRagdollPartKind::lower_leg_l:
        return (has("shin") || has("calf") || has("lowerleg") || has("lower_leg") || has("foot") ||
                has("knee")) &&
               (has("_l") || has("left") || has(".l") || has("l_"));
    case JCRagdollPartKind::lower_leg_r:
        return (has("shin") || has("calf") || has("lowerleg") || has("lower_leg") || has("foot") ||
                has("knee")) &&
               (has("_r") || has("right") || has(".r") || has("r_"));
    }
    return false;
}

} // namespace

bool jc_ragdoll_layout_from_skeleton(const Skeleton &skeleton,
                                     std::array<std::array<float, 3>, kJCRagdollPartCount> &offsets,
                                     float &scale) noexcept {
    if (skeleton.bones.size() < 3) {
        return false;
    }
    std::vector<std::array<float, 3>> globals(skeleton.bones.size(), {0.0f, 0.0f, 0.0f});
    for (std::size_t i = 0; i < skeleton.bones.size(); ++i) {
        const SkeletonBone &bone = skeleton.bones[i];
        globals[i] = bone.bind_translation;
        if (bone.parent >= 0 && static_cast<std::size_t>(bone.parent) < i) {
            const std::array<float, 3> &parent = globals[static_cast<std::size_t>(bone.parent)];
            globals[i] = {parent[0] + bone.bind_translation[0],
                          parent[1] + bone.bind_translation[1],
                          parent[2] + bone.bind_translation[2]};
        }
    }
    std::array<std::array<float, 3>, kJCRagdollPartCount> matched{};
    std::array<bool, kJCRagdollPartCount> found{};
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        const JCRagdollPartKind kind = jc_ragdoll_part_model(part).kind;
        for (std::size_t bone = 0; bone < skeleton.bones.size(); ++bone) {
            std::string name = skeleton.bones[bone].name;
            for (char &character : name) {
                if (character >= 'A' && character <= 'Z') {
                    character = static_cast<char>(character - 'A' + 'a');
                }
            }
            if (part_token_match(kind, name)) {
                matched[part] = globals[bone];
                found[part] = true;
                break;
            }
        }
    }
    std::size_t matches = 0;
    float min_y = 0.0f;
    float max_y = 0.0f;
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        if (!found[part]) {
            continue;
        }
        const float y = matched[part][1];
        if (matches == 0 || y < min_y) {
            min_y = y;
        }
        if (matches == 0 || y > max_y) {
            max_y = y;
        }
        ++matches;
    }
    if (matches < 3) {
        return false;
    }
    // Reference origin: the pelvis when the skeleton has one, else zero.
    std::array<float, 3> origin{};
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        if (found[part] && jc_ragdoll_part_model(part).kind == JCRagdollPartKind::pelvis) {
            origin = matched[part];
            break;
        }
    }
    // The model spans ~1.55 m (feet -0.83 to head top ~0.72 around the pelvis).
    const float skeleton_height = max_y - min_y;
    float derived_scale = 1.0f;
    if (skeleton_height > 1e-3f) {
        derived_scale = std::clamp(skeleton_height / 1.55f, 0.5f, 2.0f);
    }
    std::array<std::array<float, 3>, kJCRagdollPartCount> result{};
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        if (found[part]) {
            result[part] = {matched[part][0] - origin[0], matched[part][1] - origin[1],
                            matched[part][2] - origin[2]};
        } else {
            result[part] = jc_ragdoll_part_model(part).local_offset;
        }
    }
    offsets = result;
    scale = derived_scale;
    return true;
}

JcRagdollInstance jc_ragdoll_death_init(std::uint32_t logical_index, SpawnIndex spawn_index,
                                        const JcRagdollDeathSpawn &spawn,
                                        const JcRagdollDeathConfig &config) {
    JcRagdollInstance instance;
    instance.logical_index = logical_index;
    instance.spawn_index = spawn_index;
    instance.active = true;

    std::array<std::array<float, 3>, kJCRagdollPartCount> offsets{};
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        offsets[part] = jc_ragdoll_part_model(part).local_offset;
    }
    float scale = spawn.scale > 0.0f && std::isfinite(spawn.scale) ? spawn.scale : 1.0f;
    if (spawn.skeleton != nullptr) {
        std::array<std::array<float, 3>, kJCRagdollPartCount> skeleton_offsets{};
        float skeleton_scale = 1.0f;
        if (jc_ragdoll_layout_from_skeleton(*spawn.skeleton, skeleton_offsets, skeleton_scale)) {
            offsets = skeleton_offsets;
            scale = skeleton_scale;
        }
    }

    std::array<float, 3> feet = spawn.feet;
    if (!finite_vec(feet)) {
        feet = {};
    }
    const float yaw = std::isfinite(spawn.yaw) ? spawn.yaw : 0.0f;
    std::array<float, 3> velocity = spawn.velocity;
    if (!finite_vec(velocity)) {
        velocity = {};
    }
    std::array<float, 3> impulse = spawn.impulse;
    if (!finite_vec(impulse)) {
        impulse = {};
    }
    for (float &component : impulse) {
        component *= config.impulse_scale;
    }
    const std::array<float, 4> rotation = quat_from_yaw(yaw);
    const std::array<float, 3> pelvis{feet[0], feet[1] + kJcRagdollPelvisHeight * scale, feet[2]};
    std::uint64_t stream = spawn.seed;
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        JcRagdollPartState &state = instance.parts[part];
        const std::array<float, 3> local{offsets[part][0] * scale, offsets[part][1] * scale,
                                         offsets[part][2] * scale};
        const std::array<float, 3> rotated = rotate_y(local, yaw);
        state.position = {pelvis[0] + rotated[0], pelvis[1] + rotated[1], pelvis[2] + rotated[2]};
        state.rotation = rotation;
        const float spread = unit_signed(splitmix64(stream));
        const float spread_y = unit_signed(splitmix64(stream));
        const float spread_z = unit_signed(splitmix64(stream));
        state.linear_velocity = {velocity[0] + impulse[0] + spread * 0.5f,
                                 velocity[1] + impulse[1] + spread_y * 0.5f,
                                 velocity[2] + impulse[2] + spread_z * 0.5f};
        state.angular_velocity = {unit_signed(splitmix64(stream)) * 2.0f,
                                  unit_signed(splitmix64(stream)) * 2.0f,
                                  unit_signed(splitmix64(stream)) * 2.0f};
        state.active = true;
    }
    return instance;
}

void jc_ragdoll_death_step(JcRagdollInstance &instance, const TerrainHeightfield *terrain,
                           TerrainSourceSlot slot, const JcRagdollDeathConfig &config) noexcept {
    if (!instance.active) {
        return;
    }
    const float gravity = std::isfinite(config.gravity) ? config.gravity : 0.0f;
    const float damping = std::max(0.0f, config.linear_damping);
    const float angular_damping = std::max(0.0f, config.angular_damping);
    const float friction = std::clamp(config.ground_friction, 0.0f, 1.0f);
    const int iterations = std::max(1, config.constraint_iterations);
    const float stiffness = std::clamp(config.constraint_stiffness, 0.0f, 1.0f);

    // 1. Ballistic integration in fixed part order.
    for (JcRagdollPartState &part : instance.parts) {
        if (!part.active) {
            continue;
        }
        part.linear_velocity[1] -= gravity * kFixedDt;
        const float linear_scale = 1.0f / (1.0f + damping * kFixedDt);
        for (float &component : part.linear_velocity) {
            component *= linear_scale;
        }
        for (std::size_t axis = 0; axis < 3; ++axis) {
            part.position[axis] += part.linear_velocity[axis] * kFixedDt;
        }
        const float angular_scale = 1.0f / (1.0f + angular_damping * kFixedDt);
        for (float &component : part.angular_velocity) {
            component *= angular_scale;
        }
        const float spin = std::sqrt(part.angular_velocity[0] * part.angular_velocity[0] +
                                     part.angular_velocity[1] * part.angular_velocity[1] +
                                     part.angular_velocity[2] * part.angular_velocity[2]);
        if (spin > 1e-6f) {
            const std::array<float, 3> axis{part.angular_velocity[0] / spin,
                                            part.angular_velocity[1] / spin,
                                            part.angular_velocity[2] / spin};
            const std::array<float, 4> delta = quat_from_axis_angle(axis, spin * kFixedDt);
            part.rotation = quat_normalized(quat_mul(delta, part.rotation));
        }
    }

    // 2. Joint position passes in fixed joint order (inverse-mass weighted).
    for (int iteration = 0; iteration < iterations; ++iteration) {
        for (std::size_t joint = 0; joint < kJCRagdollJointCount; ++joint) {
            const JCRagdollJointModel &model = jc_ragdoll_joint_model(joint);
            const std::size_t child = model.child_part;
            const std::size_t parent = model.parent_part;
            if (child >= kJCRagdollPartCount || parent >= kJCRagdollPartCount) {
                continue;
            }
            JcRagdollPartState &child_state = instance.parts[child];
            JcRagdollPartState &parent_state = instance.parts[parent];
            const std::array<float, 3> child_offset = jc_ragdoll_part_model(child).local_offset;
            const std::array<float, 3> parent_offset = jc_ragdoll_part_model(parent).local_offset;
            const std::array<float, 3> rest{child_offset[0] - parent_offset[0],
                                            child_offset[1] - parent_offset[1],
                                            child_offset[2] - parent_offset[2]};
            const std::array<float, 3> rotated =
                jc_ragdoll_rotate_by_rotation(parent_state.rotation, rest);
            const std::array<float, 3> desired{parent_state.position[0] + rotated[0],
                                               parent_state.position[1] + rotated[1],
                                               parent_state.position[2] + rotated[2]};
            const float child_mass = std::max(1e-3f, jc_ragdoll_part_model(child).mass);
            const float parent_mass = std::max(1e-3f, jc_ragdoll_part_model(parent).mass);
            const float child_weight = 1.0f / child_mass;
            const float parent_weight = 1.0f / parent_mass;
            const float total = child_weight + parent_weight;
            const float child_share = child_weight / total;
            const float parent_share = parent_weight / total;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const float error = (desired[axis] - child_state.position[axis]) * stiffness;
                child_state.position[axis] += error * child_share;
                parent_state.position[axis] -= error * parent_share;
            }
        }
    }

    // 3. Ground clamp with friction, in fixed part order.
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        JcRagdollPartState &state = instance.parts[part];
        if (!state.active) {
            continue;
        }
        const float ground = terrain_height(terrain, slot, state.position[0], state.position[2]) +
                             part_half_height(part);
        if (state.position[1] < ground) {
            state.position[1] = ground;
            if (state.linear_velocity[1] < 0.0f) {
                state.linear_velocity[1] = 0.0f;
            }
            state.linear_velocity[0] *= 1.0f - friction;
            state.linear_velocity[2] *= 1.0f - friction;
            state.angular_velocity[0] *= 1.0f - friction;
            state.angular_velocity[2] *= 1.0f - friction;
        }
    }
    ++instance.ticks;
}

JCRagdollWarmState jc_ragdoll_death_capture(const JcRagdollInstance &instance) noexcept {
    JCRagdollWarmState state;
    state.logical_index = instance.logical_index;
    state.previous_dt = kFixedDt;
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        const JcRagdollPartState &source = instance.parts[part];
        JCRagdollWarmStatePart &target = state.parts[part];
        target.position = source.position;
        target.rotation = source.rotation;
        target.linear_velocity = source.linear_velocity;
        target.angular_velocity = source.angular_velocity;
        target.active = source.active ? 1u : 0u;
        target.sleep_spheres = {};
        target.sleep_timer = 0.0f;
    }
    // The pure solver has no constraint impulses to report: the joint lambdas
    // stay zero (the pinned Jolt warm-state capture fills them when a real
    // ragdoll is mirrored; this pure state is the checkpoint authority).
    for (JCRagdollWarmStateJoint &joint : state.joints) {
        joint = JCRagdollWarmStateJoint{};
    }
    state.contact_count = 0;
    state.contacts = {};
    state.capsule_history = {};
    state.vehicle_history = JCRagdollWarmStateVehicleHistory{};
    return state;
}

bool jc_ragdoll_death_restore(JcRagdollInstance &instance,
                              const JCRagdollWarmState &state) noexcept {
    if (state.logical_index != instance.logical_index) {
        return false;
    }
    for (const JCRagdollWarmStatePart &part : state.parts) {
        if (!finite_vec(part.position) || !finite_quat(part.rotation) ||
            !finite_vec(part.linear_velocity) || !finite_vec(part.angular_velocity) ||
            part.active > 1u) {
            return false;
        }
    }
    for (std::size_t part = 0; part < kJCRagdollPartCount; ++part) {
        const JCRagdollWarmStatePart &source = state.parts[part];
        JcRagdollPartState &target = instance.parts[part];
        target.position = source.position;
        target.rotation = source.rotation;
        target.linear_velocity = source.linear_velocity;
        target.angular_velocity = source.angular_velocity;
        target.active = source.active != 0;
    }
    instance.active = true;
    return true;
}

std::uint64_t jc_ragdoll_pose_hash(const JcRagdollInstance &instance) noexcept {
    return jc_ragdoll_warm_state_hash(jc_ragdoll_death_capture(instance));
}

} // namespace just_godot
