#include "runtime/skinning.hpp"

#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>

namespace just_godot {
namespace {

JCError skinning_error(JCErrorCode code, std::string_view source, JCOffset offset,
                       std::string reason) {
    JCError error;
    error.code = code;
    error.source = std::string(source);
    error.offset = offset;
    error.reason = std::move(reason);
    return error;
}

bool all_finite(const JcMat4 &m) noexcept {
    for (float value : m.m) {
        if (!std::isfinite(value))
            return false;
    }
    return true;
}

// FNV-1a 64 over one float's raw bytes (fixed little-endian byte order inside
// the hash, so the digest is stable across runs on one platform).
void fnv1a_float(std::uint64_t &hash, float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    for (int byte = 0; byte < 4; ++byte) {
        hash ^= static_cast<std::uint64_t>((bits >> (byte * 8)) & 0xffu);
        hash *= 0x100000001b3ull;
    }
}

void fnv1a_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int byte = 0; byte < 4; ++byte) {
        hash ^= static_cast<std::uint64_t>((value >> (byte * 8)) & 0xffu);
        hash *= 0x100000001b3ull;
    }
}

constexpr std::uint64_t kFnv1aOffsetBasis = 0xcbf29ce484222325ull;

// Upper-bound search over time-sorted keys: index of the last key with
// time <= t, or 0 when t precedes every key. The reader stable-sorts keys by
// time, so equal-time keys keep file order and the later one wins here.
template <typename Key>
std::size_t key_index_at_time(const std::vector<Key> &keys, float time) noexcept {
    std::size_t low = 0;
    std::size_t high = keys.size();
    while (low < high) {
        const std::size_t mid = low + (high - low) / 2;
        if (keys[mid].time <= time)
            low = mid + 1;
        else
            high = mid;
    }
    return low == 0 ? 0 : low - 1;
}

// Wraps time into [0, duration) for a positive duration; negative inputs wrap
// forward deterministically (t - floor(t / duration) * duration), with a
// guard for the float edge where the result lands on duration itself.
float wrap_time(float time, float duration) noexcept {
    if (!(duration > 0.0f))
        return time;
    const float cycles = std::floor(time / duration);
    float wrapped = time - cycles * duration;
    if (wrapped >= duration)
        wrapped -= duration;
    if (wrapped < 0.0f)
        wrapped += duration;
    return wrapped;
}

const AnimationTrack *find_track(const AnimationClip &clip, std::string_view name) noexcept {
    for (const AnimationTrack &track : clip.tracks) {
        if (track.name == name)
            return &track;
    }
    return nullptr;
}

// Skeleton bone index -> rig bone index for one name (first rig bone wins;
// rig names come from unique skeleton names, docs/decoding-reference.md
// section 3.1). Returns -1 when the name is absent from the rig.
class RigNameIndex {
public:
    explicit RigNameIndex(const JcRig &rig) {
        for (std::size_t i = 0; i < rig.bones.size(); ++i) {
            // First match wins, mirroring jc_skeleton_find_bone. std::map
            // keeps the lookup deterministic and independent of hash order.
            index_.emplace(rig.bones[i].name, static_cast<std::int32_t>(i));
        }
    }

    std::int32_t find(std::string_view name) const noexcept {
        // std::less<> is transparent, so the string_view lookup needs no
        // temporary std::string.
        const auto it = index_.find(name);
        return it == index_.end() ? -1 : it->second;
    }

private:
    std::map<std::string, std::int32_t, std::less<>> index_;
};

// Resolves one skin influence bone (a global skeleton index) to a rig bone:
// exact name first, then the nearest shipped ancestor walking up the
// skeleton's decoded parent chain (docs/decoding-reference.md section 3.1).
// Sets remapped when the exact bone was absent from the rig (whether the
// weight landed on an ancestor or was dropped). Returns -1 when no shipped
// ancestor exists.
std::int32_t resolve_influence_bone(const Skeleton &skeleton, std::uint32_t bone_index,
                                    const RigNameIndex &rig_index, bool &remapped) noexcept {
    std::int32_t walk = static_cast<std::int32_t>(bone_index);
    bool first = true;
    while (walk >= 0 && static_cast<std::size_t>(walk) < skeleton.bones.size()) {
        const std::int32_t found =
            rig_index.find(skeleton.bones[static_cast<std::size_t>(walk)].name);
        if (found >= 0) {
            if (!first)
                remapped = true;
            return found;
        }
        if (first)
            remapped = true; // the exact bone is absent; the weight is
                             // redistributed or dropped (both are remaps)
        first = false;
        walk = skeleton.bones[static_cast<std::size_t>(walk)].parent;
    }
    return -1;
}

} // namespace

// ---------------------------------------------------------------------------
// Matrix utility (column-major; docs/decoding-reference.md section 3.3)
// ---------------------------------------------------------------------------

JcMat4 jc_mat4_multiply(const JcMat4 &a, const JcMat4 &b) noexcept {
    JcMat4 out{};
    for (std::size_t column = 0; column < 4; ++column) {
        for (std::size_t row = 0; row < 4; ++row) {
            out.m[column * 4 + row] =
                a.m[row] * b.m[column * 4 + 0] + a.m[4 + row] * b.m[column * 4 + 1] +
                a.m[8 + row] * b.m[column * 4 + 2] + a.m[12 + row] * b.m[column * 4 + 3];
        }
    }
    return out;
}

JcMat4 jc_mat4_translation(float x, float y, float z) noexcept {
    JcMat4 out = kJcMat4Identity;
    out.m[12] = x;
    out.m[13] = y;
    out.m[14] = z;
    return out;
}

JcMat4 jc_mat4_from_quaternion(JcQuat quaternion) noexcept {
    const JcQuat q = jc_quat_normalize(quaternion);
    const float x2 = q[0] + q[0];
    const float y2 = q[1] + q[1];
    const float z2 = q[2] + q[2];
    const float xx = q[0] * x2;
    const float xy = q[0] * y2;
    const float xz = q[0] * z2;
    const float yy = q[1] * y2;
    const float yz = q[1] * z2;
    const float zz = q[2] * z2;
    const float wx = q[3] * x2;
    const float wy = q[3] * y2;
    const float wz = q[3] * z2;
    JcMat4 out{};
    out.m[0] = 1.0f - (yy + zz);
    out.m[1] = xy + wz;
    out.m[2] = xz - wy;
    out.m[4] = xy - wz;
    out.m[5] = 1.0f - (xx + zz);
    out.m[6] = yz + wx;
    out.m[8] = xz + wy;
    out.m[9] = yz - wx;
    out.m[10] = 1.0f - (xx + yy);
    out.m[15] = 1.0f;
    return out;
}

JcVec3 jc_mat4_transform_point(const JcMat4 &matrix, JcVec3 point) noexcept {
    const float w =
        matrix.m[3] * point.x + matrix.m[7] * point.y + matrix.m[11] * point.z + matrix.m[15];
    const float inv_w = (w != 0.0f) ? 1.0f / w : 0.0f;
    JcVec3 out{};
    out.x = (matrix.m[0] * point.x + matrix.m[4] * point.y + matrix.m[8] * point.z + matrix.m[12]) *
            inv_w;
    out.y = (matrix.m[1] * point.x + matrix.m[5] * point.y + matrix.m[9] * point.z + matrix.m[13]) *
            inv_w;
    out.z =
        (matrix.m[2] * point.x + matrix.m[6] * point.y + matrix.m[10] * point.z + matrix.m[14]) *
        inv_w;
    return out;
}

JcVec3 jc_mat4_transform_direction(const JcMat4 &matrix, JcVec3 direction) noexcept {
    JcVec3 out{};
    out.x = matrix.m[0] * direction.x + matrix.m[4] * direction.y + matrix.m[8] * direction.z;
    out.y = matrix.m[1] * direction.x + matrix.m[5] * direction.y + matrix.m[9] * direction.z;
    out.z = matrix.m[2] * direction.x + matrix.m[6] * direction.y + matrix.m[10] * direction.z;
    return out;
}

JCResult<JcMat4> jc_mat4_inverse(const JcMat4 &matrix) {
    // Cofactor inverse of the 3x3 linear part plus the affine translation
    // rule. Singular or non-finite inputs are rejected. Translation-only
    // matrices invert exactly (negated translation), the bind-global case.
    const float *m = matrix.m.data();
    const float a00 = m[0], a01 = m[4], a02 = m[8];
    const float a10 = m[1], a11 = m[5], a12 = m[9];
    const float a20 = m[2], a21 = m[6], a22 = m[10];
    for (float value : {a00, a01, a02, a10, a11, a12, a20, a21, a22}) {
        if (!std::isfinite(value))
            return JCResult<JcMat4>::err(skinning_error(JCErrorCode::invalid_argument, "JcMat4", 0,
                                                        "non-finite linear part"));
    }
    const float c00 = a11 * a22 - a12 * a21;
    const float c01 = a12 * a20 - a10 * a22;
    const float c02 = a10 * a21 - a11 * a20;
    const float determinant = a00 * c00 + a01 * c01 + a02 * c02;
    if (!std::isfinite(determinant) || determinant == 0.0f)
        return JCResult<JcMat4>::err(
            skinning_error(JCErrorCode::invalid_argument, "JcMat4", 0, "singular linear part"));
    // Remaining cofactors of the 3x3 linear part.
    const float c10 = a02 * a21 - a01 * a22;
    const float c11 = a00 * a22 - a02 * a20;
    const float c12 = a01 * a20 - a00 * a21;
    const float c20 = a01 * a12 - a02 * a11;
    const float c21 = a02 * a10 - a00 * a12;
    const float c22 = a00 * a11 - a01 * a10;
    const float inv_d = 1.0f / determinant;
    // inv[r][c] = cofactor(c, r) / det, stored column-major (m[c * 4 + r]).
    JcMat4 out{};
    out.m[0] = c00 * inv_d;
    out.m[1] = (a12 * a20 - a10 * a22) * inv_d; // inv[1][0] = C01
    out.m[2] = (a10 * a21 - a11 * a20) * inv_d; // inv[2][0] = C02
    out.m[4] = c10 * inv_d;                     // inv[0][1] = C10
    out.m[5] = c11 * inv_d;                     // inv[1][1] = C11
    out.m[6] = c12 * inv_d;                     // inv[2][1] = C12
    out.m[8] = c20 * inv_d;                     // inv[0][2] = C20
    out.m[9] = c21 * inv_d;                     // inv[1][2] = C21
    out.m[10] = c22 * inv_d;
    out.m[12] = -(out.m[0] * m[12] + out.m[4] * m[13] + out.m[8] * m[14]);
    out.m[13] = -(out.m[1] * m[12] + out.m[5] * m[13] + out.m[9] * m[14]);
    out.m[14] = -(out.m[2] * m[12] + out.m[6] * m[13] + out.m[10] * m[14]);
    out.m[15] = 1.0f;
    if (!all_finite(out))
        return JCResult<JcMat4>::err(
            skinning_error(JCErrorCode::invalid_argument, "JcMat4", 0, "non-finite inverse"));
    return JCResult<JcMat4>::ok(out);
}

// ---------------------------------------------------------------------------
// Quaternion helpers (docs/decoding-reference.md section 3.2)
// ---------------------------------------------------------------------------

JcQuat jc_quat_normalize(JcQuat quaternion) noexcept {
    const float length = std::sqrt(quaternion[0] * quaternion[0] + quaternion[1] * quaternion[1] +
                                   quaternion[2] * quaternion[2] + quaternion[3] * quaternion[3]);
    if (!(length > 0.0f) || !std::isfinite(length))
        return kJcQuatIdentity;
    const float inv = 1.0f / length;
    JcQuat out{};
    for (std::size_t i = 0; i < 4; ++i)
        out[i] = quaternion[i] * inv;
    return out;
}

JcQuat jc_quat_nlerp(JcQuat a, JcQuat b, float t) noexcept {
    a = jc_quat_normalize(a);
    b = jc_quat_normalize(b);
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    if (dot < 0.0f) {
        for (float &component : b)
            component = -component;
        dot = -dot;
    }
    float clamped = t;
    if (!(clamped >= 0.0f))
        clamped = 0.0f;
    if (clamped > 1.0f)
        clamped = 1.0f;
    JcQuat out{};
    for (std::size_t i = 0; i < 4; ++i)
        out[i] = a[i] + (b[i] - a[i]) * clamped;
    const float length =
        std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);
    if (!(length > 0.0f) || !std::isfinite(length))
        return a; // degenerate midpoint (antipodal keys): keep the first key
    for (float &component : out)
        component /= length;
    return out;
}

// ---------------------------------------------------------------------------
// Reconstructed humanoid rig (docs/decoding-reference.md section 3.3)
// ---------------------------------------------------------------------------

std::span<const JcRigSlotDef> jc_humanoid_slot_table() noexcept {
    // The documented 21-slot order and inferred anatomical parent links
    // (native). Slot 16 is helper_16 in the base table; the full Rico rig
    // names it attach_left (docs section 3.3), so the caller injects the
    // real shipped name.
    static constexpr JcRigSlotDef kSlots[21] = {
        {"root", -1},           {"pelvis", 0},         {"left_hip", 1},
        {"left_knee", 2},       {"left_ankle", 3},     {"right_hip", 1},
        {"right_knee", 5},      {"right_ankle", 6},    {"spine_1", 1},
        {"spine_2", 8},         {"neck", 9},           {"head", 10},
        {"left_clavicle", 9},   {"left_upperarm", 12}, {"left_elbow", 13},
        {"left_wrist", 14},     {"helper_16", 9},      {"right_clavicle", 9},
        {"right_upperarm", 17}, {"right_elbow", 18},   {"right_wrist", 19},
    };
    return std::span<const JcRigSlotDef>(kSlots);
}

std::span<const JcRigSlotDef> jc_rico_extra_slots() noexcept {
    // The documented Rico extras (native). The four kavaj_* pairs are also
    // parented to spine_2 but their exact names are not established by the
    // docs, so they are NOT listed here; the caller injects them (docs
    // section 3.3).
    static constexpr JcRigSlotDef kExtras[4] = {
        {"attach_right", 20},
        {"chain_1", 9},
        {"chain_2", 22},
        {"crusifix", 23},
    };
    return std::span<const JcRigSlotDef>(kExtras);
}

JCResult<JcRig> jc_build_humanoid_rig(const Skeleton &skeleton,
                                      std::span<const std::string> slot_order) {
    if (slot_order.empty())
        return JCResult<JcRig>::err(
            skinning_error(JCErrorCode::invalid_argument, "rig", 0, "empty slot order"));

    // Resolve every slot name to a skeleton bone by name (first match;
    // duplicate slot names are rejected).
    std::vector<std::int32_t> skeleton_indices;
    skeleton_indices.reserve(slot_order.size());
    std::unordered_map<std::string, std::size_t> slot_by_name;
    slot_by_name.reserve(slot_order.size() * 2);
    for (std::size_t slot = 0; slot < slot_order.size(); ++slot) {
        const std::string &name = slot_order[slot];
        if (slot_by_name.contains(name))
            return JCResult<JcRig>::err(skinning_error(JCErrorCode::malformed, "rig", slot,
                                                       "duplicate slot name '" + name + "'"));
        const SkeletonBone *bone = jc_skeleton_find_bone(skeleton, name);
        if (bone == nullptr)
            return JCResult<JcRig>::err(skinning_error(
                JCErrorCode::malformed, "rig", slot, "slot name not in skeleton: '" + name + "'"));
        slot_by_name.emplace(name, slot);
        skeleton_indices.push_back(static_cast<std::int32_t>(bone - skeleton.bones.data()));
    }

    // Anatomical parent lookup: slot name -> parent slot NAME, from the
    // documented tables only. Resolving by NAME (not slot index) keeps the
    // hierarchy correct when the caller injects a subset or reordered slot
    // order: an absent parent name simply falls through to the decoded
    // skeleton parent instead of pointing at the wrong bone (or itself).
    // The tables share one slot-index space: base 0..20, extras 21..24 in
    // docs/decoding-reference.md section 3.3 order.
    std::unordered_map<std::string_view, std::string_view> anatomical_parent_name;
    anatomical_parent_name.reserve(32);
    {
        std::vector<std::string_view> names;
        names.reserve(25);
        for (const JcRigSlotDef &def : jc_humanoid_slot_table())
            names.push_back(def.name);
        for (const JcRigSlotDef &def : jc_rico_extra_slots())
            names.push_back(def.name);
        const auto add = [&anatomical_parent_name, &names](std::string_view name,
                                                           std::int32_t parent_slot) {
            if (parent_slot >= 0 && static_cast<std::size_t>(parent_slot) < names.size())
                anatomical_parent_name.emplace(name, names[static_cast<std::size_t>(parent_slot)]);
        };
        for (const JcRigSlotDef &def : jc_humanoid_slot_table())
            add(def.name, def.parent_slot);
        for (const JcRigSlotDef &def : jc_rico_extra_slots())
            add(def.name, def.parent_slot);
    }

    JcRig rig;
    rig.bones.resize(slot_order.size());
    for (std::size_t slot = 0; slot < slot_order.size(); ++slot) {
        JcRigBone &bone = rig.bones[slot];
        const std::int32_t skeleton_index = skeleton_indices[slot];
        const SkeletonBone &source = skeleton.bones[static_cast<std::size_t>(skeleton_index)];
        bone.name = source.name;
        bone.skeleton_index = skeleton_index;
        bone.parent = -1;
        bone.parent_inferred = false;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            bone.bind_translation[axis] = source.bind_translation[axis];
            if (!std::isfinite(bone.bind_translation[axis]))
                return JCResult<JcRig>::err(
                    skinning_error(JCErrorCode::malformed, "rig", slot,
                                   "non-finite bind translation for '" + bone.name + "'"));
        }

        // 1. Anatomical (native): when this slot name is in the documented
        //    table and its parent NAME was injected too (never itself).
        const auto anatomical = anatomical_parent_name.find(bone.name);
        if (anatomical != anatomical_parent_name.end()) {
            // slot_by_name is a plain unordered_map<string, ...>: the parent
            // name needs a std::string key here (one small lookup per bone).
            const auto parent_slot = slot_by_name.find(std::string(anatomical->second));
            if (parent_slot != slot_by_name.end() && parent_slot->second != slot) {
                bone.parent = static_cast<std::int32_t>(parent_slot->second);
                bone.parent_inferred = true;
                continue;
            }
        }
        // 2. Decoded: the skeleton's own parent link, when that parent is
        //    also part of the injected slot order.
        if (source.parent >= 0 && static_cast<std::size_t>(source.parent) < skeleton.bones.size()) {
            const auto decoded_parent =
                slot_by_name.find(skeleton.bones[static_cast<std::size_t>(source.parent)].name);
            if (decoded_parent != slot_by_name.end()) {
                bone.parent = static_cast<std::int32_t>(decoded_parent->second);
                continue;
            }
        }
        // 3. Otherwise the bone roots at -1 (documented fallback).
    }
    return JCResult<JcRig>::ok(std::move(rig));
}

JCResult<JcRig> jc_rig_apply_bind_clip(const JcRig &rig, const AnimationClip &bind_clip) {
    JcRig out = rig;
    for (JcRigBone &bone : out.bones) {
        const AnimationTrack *track = find_track(bind_clip, bone.name);
        if (track == nullptr)
            continue;
        // The FIRST time-zero key wins: wrapped bind keys can occur last and
        // the reader stable-sorts by time (docs/decoding-reference.md
        // section 3.2). Keys are time-sorted, so the first non-zero time
        // ends the search.
        for (const AnimationTranslationKey &key : track->translations) {
            if (key.time != 0.0f)
                break;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const float value = key.translation[axis];
                if (!std::isfinite(value))
                    return JCResult<JcRig>::err(
                        skinning_error(JCErrorCode::malformed, "bind", 0,
                                       "non-finite bind translation for '" + bone.name + "'"));
                bone.bind_translation[axis] = value;
            }
            break;
        }
    }
    return JCResult<JcRig>::ok(std::move(out));
}

// ---------------------------------------------------------------------------
// Sampled bone transforms (docs/decoding-reference.md sections 3.2/3.3)
// ---------------------------------------------------------------------------

JcVec3 jc_anim_sample_translation(const AnimationTrack &track, float time) noexcept {
    if (track.translations.empty())
        return JcVec3{};
    const std::size_t index = key_index_at_time(track.translations, time);
    const AnimationTranslationKey &key = track.translations[index];
    JcVec3 out{key.translation[0], key.translation[1], key.translation[2]};
    // Lerp toward the next key when one exists and the times differ; the
    // clamped t keeps out-of-range times on the endpoint keys.
    if (index + 1 < track.translations.size()) {
        const AnimationTranslationKey &next = track.translations[index + 1];
        const float span = next.time - key.time;
        if (span > 0.0f) {
            float t = (time - key.time) / span;
            t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
            out.x = key.translation[0] + (next.translation[0] - key.translation[0]) * t;
            out.y = key.translation[1] + (next.translation[1] - key.translation[1]) * t;
            out.z = key.translation[2] + (next.translation[2] - key.translation[2]) * t;
        }
    }
    return out;
}

JcQuat jc_anim_sample_rotation(const AnimationTrack &track, float time) noexcept {
    if (track.rotations.empty())
        return kJcQuatIdentity;
    const std::size_t index = key_index_at_time(track.rotations, time);
    const AnimationRotationKey &key = track.rotations[index];
    const JcQuat a{key.quaternion[0], key.quaternion[1], key.quaternion[2], key.quaternion[3]};
    if (index + 1 >= track.rotations.size())
        return jc_quat_normalize(a);
    const AnimationRotationKey &next = track.rotations[index + 1];
    const float span = next.time - key.time;
    if (span <= 0.0f)
        return jc_quat_normalize(a);
    const JcQuat b{next.quaternion[0], next.quaternion[1], next.quaternion[2], next.quaternion[3]};
    return jc_quat_nlerp(a, b, (time - key.time) / span);
}

JCResult<JcSkinPose> jc_sample_skin_pose(const JcRig &rig, const AnimationClip &clip,
                                         const JcSkinPoseOptions &options) {
    if (!std::isfinite(options.time))
        return JCResult<JcSkinPose>::err(
            skinning_error(JCErrorCode::invalid_argument, "pose", 0, "non-finite sample time"));

    const float time = wrap_time(options.time, clip.duration);

    JcSkinPose pose;
    pose.bones.resize(rig.bones.size());
    for (std::size_t i = 0; i < rig.bones.size(); ++i) {
        const JcRigBone &rig_bone = rig.bones[i];
        JcBonePose &bone_pose = pose.bones[i];
        const bool is_root = rig_bone.parent < 0;
        const AnimationTrack *track = find_track(clip, rig_bone.name);

        // Rotation: sampled unless the TravelFrame suppresses the visual
        // root rotation (docs/decoding-reference.md section 3.3).
        JcQuat rotation = kJcQuatIdentity;
        if (track != nullptr && !(options.travel_frame && is_root))
            rotation = jc_anim_sample_rotation(*track, time);

        // Translation: Bind mode uses the decoded bind translation for every
        // bone (this suppresses pelvis motion, section 3.3); Authored mode
        // samples the clip. The TravelFrame root samples its translation
        // track with root-motion fitting (section 3.2).
        std::array<float, 3> translation = rig_bone.bind_translation;
        if (options.travel_frame && is_root && track != nullptr) {
            const AnimationTrack *sampled_track = track;
            AnimationTrack root_fitted = *track;
            bool has_animated = false;
            std::size_t first_animated = track->translations.size();
            for (std::size_t k = 0; k < track->translations.size(); ++k) {
                if (track->translations[k].time > 0.0f) {
                    has_animated = true;
                    first_animated = k;
                    break;
                }
            }
            if (has_animated) {
                // Root-motion fitting: drop wrapped time-zero keys when
                // animated keys exist (docs/decoding-reference.md section
                // 3.2; native choice, documented).
                root_fitted.translations.erase(root_fitted.translations.begin(),
                                               root_fitted.translations.begin() +
                                                   static_cast<std::ptrdiff_t>(first_animated));
                sampled_track = &root_fitted;
            }
            const JcVec3 sampled = jc_anim_sample_translation(*sampled_track, time);
            translation = {{sampled.x, sampled.y, sampled.z}};
            pose.travel.active = true;
            pose.travel.translation = sampled;
            pose.travel.visual_rotation = kJcQuatIdentity; // suppressed
        } else if (options.translation_mode == JcBoneTranslationMode::Authored &&
                   track != nullptr) {
            const JcVec3 sampled = jc_anim_sample_translation(*track, time);
            translation = {{sampled.x, sampled.y, sampled.z}};
        }

        // §3.3 formulas (column-major):
        //   local      = T(bind_translation) * R(sampled_rotation)
        //   global     = global(parent) * local
        //   bind_global = parent_bind_global * T(bind_translation)
        //   skin       = global * inverse(bind_global)
        // Bind rotations are identity, so bind globals stay translation-only.
        const JcMat4 bind_local =
            jc_mat4_translation(translation[0], translation[1], translation[2]);
        bone_pose.local = jc_mat4_multiply(bind_local, jc_mat4_from_quaternion(rotation));
        if (rig_bone.parent >= 0 && static_cast<std::size_t>(rig_bone.parent) < pose.bones.size()) {
            const JcBonePose &parent = pose.bones[static_cast<std::size_t>(rig_bone.parent)];
            bone_pose.global = jc_mat4_multiply(parent.global, bone_pose.local);
            bone_pose.bind_global = jc_mat4_multiply(parent.bind_global, bind_local);
        } else {
            bone_pose.global = bone_pose.local;
            bone_pose.bind_global = bind_local;
        }
        JCResult<JcMat4> bind_inverse = jc_mat4_inverse(bone_pose.bind_global);
        if (!bind_inverse.has_value())
            return JCResult<JcSkinPose>::err(std::move(bind_inverse.error()));
        bone_pose.skin = jc_mat4_multiply(bone_pose.global, bind_inverse.value());
        if (!all_finite(bone_pose.local) || !all_finite(bone_pose.global) ||
            !all_finite(bone_pose.skin))
            return JCResult<JcSkinPose>::err(
                skinning_error(JCErrorCode::malformed, "pose", i,
                               "non-finite transform for '" + rig_bone.name + "'"));
    }
    if (options.travel_frame && !pose.travel.active) {
        // TravelFrame requested but the rig has no root track: still report
        // the (zero) frame so callers see the suppression state.
        pose.travel.active = true;
    }
    return JCResult<JcSkinPose>::ok(std::move(pose));
}

// ---------------------------------------------------------------------------
// Skinned vertices (docs/decoding-reference.md sections 2.2/3.3)
// ---------------------------------------------------------------------------

JCResult<JcSkinnedMesh>
jc_skin_mesh(const JcSkinPose &pose, const JcRig &rig, const Skeleton &skeleton,
             std::span<const RbmSkinInfluence> influences, std::span<const float> bind_positions,
             std::span<const float> bind_normals, const JcSkinMeshOptions &options) {
    if (!std::isfinite(options.uniform_scale) || options.uniform_scale <= 0.0f)
        return JCResult<JcSkinnedMesh>::err(skinning_error(JCErrorCode::invalid_argument, "skin", 0,
                                                           "uniform scale must be finite and > 0"));
    if (bind_positions.size() % 3 != 0)
        return JCResult<JcSkinnedMesh>::err(skinning_error(
            JCErrorCode::malformed, "skin", 0, "bind position stream is not a multiple of 3"));
    const std::size_t vertex_count = bind_positions.size() / 3;
    if (influences.size() != vertex_count)
        return JCResult<JcSkinnedMesh>::err(skinning_error(
            JCErrorCode::malformed, "skin", 0, "skin stream and position stream disagree"));
    if (!bind_normals.empty() && bind_normals.size() != bind_positions.size())
        return JCResult<JcSkinnedMesh>::err(skinning_error(
            JCErrorCode::malformed, "skin", 0, "bind normal stream disagrees with positions"));

    const RigNameIndex rig_index(rig);
    JcSkinnedMesh mesh;
    mesh.positions.resize(vertex_count);
    const bool has_normals = !bind_normals.empty();
    if (has_normals)
        mesh.normals.resize(vertex_count);

    for (std::size_t vertex = 0; vertex < vertex_count; ++vertex) {
        const RbmSkinInfluence &influence = influences[vertex];
        JcVec3 position{};
        JcVec3 normal{};
        float weight_sum = 0.0f;
        for (std::size_t slot = 0; slot < 4; ++slot) {
            const float weight = influence.normalized_weight[slot];
            if (weight == 0.0f)
                continue; // zero-weight slots are ignored (docs section 2.2)
            const std::uint32_t bone_index = influence.bone[slot];
            if (bone_index >= skeleton.bones.size())
                return JCResult<JcSkinnedMesh>::err(
                    skinning_error(JCErrorCode::malformed, "skin", vertex,
                                   "influence bone index outside the skeleton"));
            // Name-based remap (docs/decoding-reference.md section 3.1,
            // never slot position): exact name first, then the nearest
            // shipped ancestor (documented simplification).
            const std::int32_t rig_bone =
                resolve_influence_bone(skeleton, bone_index, rig_index, mesh.remapped);
            if (rig_bone < 0)
                continue; // no shipped ancestor: drop the weight, renormalize
            if (static_cast<std::size_t>(rig_bone) >= pose.bones.size())
                return JCResult<JcSkinnedMesh>::err(skinning_error(
                    JCErrorCode::malformed, "skin", vertex, "rig index outside the pose"));
            const JcMat4 &skin = pose.bones[static_cast<std::size_t>(rig_bone)].skin;
            const std::size_t base = vertex * 3;
            const JcVec3 bind_point{bind_positions[base], bind_positions[base + 1],
                                    bind_positions[base + 2]};
            if (!std::isfinite(bind_point.x) || !std::isfinite(bind_point.y) ||
                !std::isfinite(bind_point.z))
                return JCResult<JcSkinnedMesh>::err(skinning_error(
                    JCErrorCode::malformed, "skin", vertex, "non-finite bind position"));
            const JcVec3 skinned = jc_mat4_transform_point(skin, bind_point);
            position.x += weight * skinned.x;
            position.y += weight * skinned.y;
            position.z += weight * skinned.z;
            if (has_normals) {
                const JcVec3 bind_normal{bind_normals[base], bind_normals[base + 1],
                                         bind_normals[base + 2]};
                if (!std::isfinite(bind_normal.x) || !std::isfinite(bind_normal.y) ||
                    !std::isfinite(bind_normal.z))
                    return JCResult<JcSkinnedMesh>::err(skinning_error(
                        JCErrorCode::malformed, "skin", vertex, "non-finite bind normal"));
                const JcVec3 rotated = jc_mat4_transform_direction(skin, bind_normal);
                normal.x += weight * rotated.x;
                normal.y += weight * rotated.y;
                normal.z += weight * rotated.z;
            }
            weight_sum += weight;
        }
        // Renormalize after redistribution/drops so the surviving weights
        // sum to 1.0; a fully dropped vertex falls back to its bind position
        // scaled (deterministic, documented).
        if (weight_sum > 0.0f) {
            const float inv_sum = 1.0f / weight_sum;
            position.x *= inv_sum;
            position.y *= inv_sum;
            position.z *= inv_sum;
        } else {
            // Fully dropped weight: deterministic bind-position fallback.
            const std::size_t base = vertex * 3;
            position =
                JcVec3{bind_positions[base], bind_positions[base + 1], bind_positions[base + 2]};
            if (!std::isfinite(position.x) || !std::isfinite(position.y) ||
                !std::isfinite(position.z))
                return JCResult<JcSkinnedMesh>::err(skinning_error(
                    JCErrorCode::malformed, "skin", vertex, "non-finite bind position"));
        }
        mesh.positions[vertex] =
            JcVec3{position.x * options.uniform_scale, position.y * options.uniform_scale,
                   position.z * options.uniform_scale};
        if (has_normals) {
            const float length =
                std::sqrt(normal.x * normal.x + normal.y * normal.y + normal.z * normal.z);
            if (weight_sum > 0.0f && length > 0.0f && std::isfinite(length)) {
                mesh.normals[vertex] = JcVec3{normal.x / length * options.uniform_scale,
                                              normal.y / length * options.uniform_scale,
                                              normal.z / length * options.uniform_scale};
            } else {
                mesh.normals[vertex] = JcVec3{0.0f, 0.0f, 0.0f};
            }
        }
    }
    if (mesh.remapped)
        mesh.remap_provenance = JCProvenance::native;
    return JCResult<JcSkinnedMesh>::ok(std::move(mesh));
}

// ---------------------------------------------------------------------------
// Determinism hashes (canonical FNV-1a over float bit patterns)
// ---------------------------------------------------------------------------

std::uint64_t jc_skin_pose_hash(const JcSkinPose &pose) noexcept {
    std::uint64_t hash = kFnv1aOffsetBasis;
    fnv1a_u32(hash, static_cast<std::uint32_t>(pose.bones.size()));
    for (const JcBonePose &bone : pose.bones) {
        const JcMat4 matrices[4] = {bone.local, bone.global, bone.bind_global, bone.skin};
        for (const JcMat4 &matrix : matrices) {
            for (float value : matrix.m)
                fnv1a_float(hash, value);
        }
    }
    fnv1a_u32(hash, pose.travel.active ? 1u : 0u);
    fnv1a_float(hash, pose.travel.translation.x);
    fnv1a_float(hash, pose.travel.translation.y);
    fnv1a_float(hash, pose.travel.translation.z);
    for (float component : pose.travel.visual_rotation)
        fnv1a_float(hash, component);
    return hash;
}

std::uint64_t jc_skin_mesh_hash(const JcSkinnedMesh &mesh) noexcept {
    std::uint64_t hash = kFnv1aOffsetBasis;
    fnv1a_u32(hash, static_cast<std::uint32_t>(mesh.positions.size()));
    for (const JcVec3 &position : mesh.positions) {
        fnv1a_float(hash, position.x);
        fnv1a_float(hash, position.y);
        fnv1a_float(hash, position.z);
    }
    fnv1a_u32(hash, static_cast<std::uint32_t>(mesh.normals.size()));
    for (const JcVec3 &normal : mesh.normals) {
        fnv1a_float(hash, normal.x);
        fnv1a_float(hash, normal.y);
        fnv1a_float(hash, normal.z);
    }
    fnv1a_u32(hash, mesh.remapped ? 1u : 0u);
    return hash;
}

} // namespace just_godot
