// Skinning / rig seam tests (M5, docs/implementation-plan.md section 6.6;
// docs/decoding-reference.md sections 3.3/2.2/3.1/3.2): synthetic SKL/ANIM
// structs and one synthetic skinned RBMDL byte fixture only — no corpus, no
// Godot, no wall clock, no randomness. Covers the column-major matrix
// utility, the shortest-sign normalized quaternion lerp, the §3.3 bone
// transform formulas (pinned 1-bone and 2-bone rigs), the §2.2 skin stream
// (weight normalisation, 18-entry palette + filler, zero-weight slots), the
// by-name remap with nearest-shipped-ancestor redistribution, TravelFrame
// (root translation preserved, visual root rotation suppressed, root-motion
// fitting), bind-pose identity, uniform post-skinning scale, provenance
// labels and the deterministic hash gates.

#include "runtime/skinning.hpp"

#include "assets/anim_reader.hpp"
#include "assets/rbm_model_reader.hpp"
#include "assets/skeleton_reader.hpp"
#include "core/jc_error.hpp"
#include "core/provenance.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

using namespace just_godot;
using Catch::Approx;

namespace {

// --- helpers -----------------------------------------------------------------

// Relative + absolute tolerance: near-zero pins (identity entries, zero
// rotations) need the absolute margin because Catch2's epsilon scales with
// the expected magnitude.
Approx near(float value) {
    return Approx(value).epsilon(1e-5f).margin(1e-5f);
}

// A 21-bone synthetic skeleton whose bone names match the documented slot
// table (docs/decoding-reference.md section 3.3), with decoded bind
// translations and anatomical parent links. Optionally appends an extra
// orphan bone (parent -1) for the no-ancestor remap case.
Skeleton make_skeleton(bool with_orphan = false) {
    static const std::array<std::string, 21> kNames = {
        "root",       "pelvis",     "left_hip",       "left_knee",      "left_ankle",
        "right_hip",  "right_knee", "right_ankle",    "spine_1",        "spine_2",
        "neck",       "head",       "left_clavicle",  "left_upperarm",  "left_elbow",
        "left_wrist", "helper_16",  "right_clavicle", "right_upperarm", "right_elbow",
        "right_wrist"};
    Skeleton skeleton;
    skeleton.bones.resize(kNames.size() + (with_orphan ? 1 : 0));
    for (std::size_t i = 0; i < kNames.size(); ++i) {
        SkeletonBone &bone = skeleton.bones[i];
        bone.name = kNames[i];
        bone.parent = i == 0 ? -1 : static_cast<std::int32_t>(i - 1);
        bone.bind_translation = {{0.1f * static_cast<float>(i), 0.2f * static_cast<float>(i),
                                  0.05f * static_cast<float>(i)}};
    }
    if (with_orphan) {
        SkeletonBone &orphan = skeleton.bones.back();
        orphan.name = "orphan_bone";
        orphan.parent = -1; // structurally accepted (docs section 3.1)
        orphan.bind_translation = {{9.0f, 9.0f, 9.0f}};
    }
    return skeleton;
}

std::vector<std::string> humanoid_slot_order() {
    std::vector<std::string> order;
    for (const JcRigSlotDef &def : jc_humanoid_slot_table())
        order.emplace_back(def.name);
    return order;
}

// Rotation of `angle` radians about the given axis, as x,y,z,w.
JcQuat quat_axis(float angle, int axis) {
    const float half = angle * 0.5f;
    const float s = std::sin(half);
    const float c = std::cos(half);
    JcQuat q = kJcQuatIdentity;
    q[axis] = s;
    q[3] = c;
    return q;
}

AnimationClip make_clip(float duration, std::vector<AnimationTrack> tracks) {
    AnimationClip clip;
    clip.duration = duration;
    clip.tracks = std::move(tracks);
    return clip;
}

AnimationTrack make_track(std::string name, std::vector<AnimationRotationKey> rotations,
                          std::vector<AnimationTranslationKey> translations) {
    AnimationTrack track;
    track.name = std::move(name);
    track.rotations = std::move(rotations);
    track.translations = std::move(translations);
    return track;
}

AnimationRotationKey rot_key(float time, JcQuat q) {
    AnimationRotationKey key;
    key.time = time;
    key.quaternion = q;
    return key;
}

AnimationTranslationKey trans_key(float time, std::array<float, 3> t) {
    AnimationTranslationKey key;
    key.time = time;
    key.translation = t;
    return key;
}

// --- synthetic skinned RBMDL fixture (docs/decoding-reference.md section 2.2)

using Bytes = std::vector<std::uint8_t>;

void put_u8(Bytes &out, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
}

void put_u16(Bytes &out, std::uint64_t value) {
    put_u8(out, value);
    put_u8(out, value >> 8);
}

void put_u32(Bytes &out, std::uint64_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        put_u8(out, value >> shift);
}

void put_f32(Bytes &out, float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    put_u32(out, bits);
}

void put_str(Bytes &out, std::string_view text) {
    put_u32(out, text.size());
    out.insert(out.end(), text.begin(), text.end());
}

struct SkinnedMeshSpec {
    std::vector<std::uint32_t> palette = {5, 9};
    std::array<std::array<std::uint8_t, 4>, 4> weights = {
        {{63, 63, 63, 63}, {255, 0, 0, 0}, {126, 126, 0, 0}, {0, 0, 0, 255}}};
    std::array<std::array<std::uint8_t, 4>, 4> palette_indices = {
        {{0, 1, 0, 1}, {0, 0, 0, 0}, {0, 1, 0, 0}, {1, 1, 1, 1}}};
    bool full_palette = false; // fill all 18 palette entries + filler
};

// 49-byte header + one *Skinned* material: SoA positions, 28-byte attribute
// records, the bone stream (repeated count, N x 8 bytes, 21-word palette) and
// an index block. Layout mirrors docs/decoding-reference.md sections 2.1/2.2.
Bytes make_rbm_skinned(const SkinnedMeshSpec &spec) {
    static constexpr std::array<std::array<float, 3>, 4> kQuad = {{
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
    }};
    static constexpr std::array<std::uint16_t, 6> kIndices = {0, 1, 2, 0, 2, 3};
    Bytes bytes;
    // Header.
    put_u32(bytes, 5); // format_version
    bytes.insert(bytes.end(), {'R', 'B', 'M', 'D', 'L'});
    put_u32(bytes, 1); // lod
    put_u32(bytes, 3); // flags
    put_u32(bytes, 1); // unknown_11
    for (float value : {-1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f})
        put_f32(bytes, value);
    put_u32(bytes, 1); // material_count
    // Material: name, textures, constants, opacity, primitive, vertex count.
    put_str(bytes, "BodySkinnedBump");
    for (int i = 0; i < 4; ++i)
        put_str(bytes, i == 0 ? "body.dds" : "");
    for (int i = 0; i < 12; ++i)
        put_f32(bytes, 1.0f);
    for (int i = 0; i < 4; ++i)
        put_f32(bytes, 0.0f);
    put_f32(bytes, 1.0f); // opacity
    put_u32(bytes, 3);    // primitive: triangle list
    put_u32(bytes, 4);    // vertex_count
    // SoA positions.
    for (const auto &position : kQuad) {
        put_f32(bytes, position[0]);
        put_f32(bytes, position[1]);
        put_f32(bytes, position[2]);
    }
    // Repeated count + 28-byte attribute records (encoded normal, tangent,
    // bitangent, uv0, uv1).
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < 4; ++i) {
        bytes.insert(bytes.end(), {255, 127, 127, 128});
        bytes.insert(bytes.end(), {127, 127, 255, 128});
        bytes.insert(bytes.end(), {127, 255, 127, 128});
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
        put_f32(bytes, static_cast<float>(i) * 0.25f);
        put_f32(bytes, 0.5f);
    }
    // Bone stream: repeated count, per-vertex weights + palette indices, then
    // the 21-word palette block (word0 = 1, word1 = vertex_count, word2 = 0,
    // words 3..20 = palette entries then 0xffffffff filler).
    put_u32(bytes, 4);
    for (std::size_t i = 0; i < 4; ++i) {
        for (std::size_t slot = 0; slot < 4; ++slot)
            put_u8(bytes, spec.weights[i][slot]);
        for (std::size_t slot = 0; slot < 4; ++slot)
            put_u8(bytes, spec.palette_indices[i][slot]);
    }
    put_u32(bytes, 1); // palette flags
    put_u32(bytes, 4); // palette vertex count
    put_u32(bytes, 0); // palette header word 2
    std::size_t entries = spec.palette.size();
    if (spec.full_palette)
        entries = 18;
    for (std::size_t entry = 0; entry < 18; ++entry) {
        if (entry < entries) {
            put_u32(bytes, entry < spec.palette.size() ? spec.palette[entry]
                                                       : static_cast<std::uint32_t>(entry));
        } else {
            put_u32(bytes, 0xffffffffu);
        }
    }
    // Index block + sentinel.
    put_u32(bytes, 6);
    for (std::uint16_t index : kIndices)
        put_u16(bytes, index);
    put_u32(bytes, 0x89abcdefu);
    return bytes;
}

RbmModel parse_skinned(const SkinnedMeshSpec &spec) {
    RbmParseOptions options;
    options.allow_skinned_bind_pose = true;
    JCResult<RbmModel> result = jc_parse_rbm(make_rbm_skinned(spec), "fixture", options);
    REQUIRE(result.has_value());
    REQUIRE(result.value().skinned);
    REQUIRE(result.value().materials.size() == 1);
    return result.value();
}

} // namespace

// ---------------------------------------------------------------------------
// Matrix utility: column-major layout, multiply, inverse (pinned cases)
// ---------------------------------------------------------------------------

TEST_CASE("mat4: identity and translation are exact") {
    CHECK(jc_mat4_multiply(kJcMat4Identity, kJcMat4Identity).m == kJcMat4Identity.m);
    const JcMat4 t = jc_mat4_translation(1.5f, -2.25f, 3.0f);
    CHECK(t.m[12] == near(1.5f));
    CHECK(t.m[13] == near(-2.25f));
    CHECK(t.m[14] == near(3.0f));
    CHECK(t.m[15] == near(1.0f));
    const JcVec3 p = jc_mat4_transform_point(t, JcVec3{1.0f, 2.0f, 3.0f});
    CHECK(p.x == near(2.5f));
    CHECK(p.y == near(-0.25f));
    CHECK(p.z == near(6.0f));
    // Direction ignores translation.
    const JcVec3 d = jc_mat4_transform_direction(t, JcVec3{1.0f, 0.0f, 0.0f});
    CHECK(d.x == near(1.0f));
    CHECK(d.y == near(0.0f));
    CHECK(d.z == near(0.0f));
}

TEST_CASE("mat4: column-major storage pins element placement") {
    // m[c * 4 + r] is element (r, c): a translation-only matrix must put the
    // translation at m[12..14], never m[3], m[7], m[11] (row-major trap).
    const JcMat4 t = jc_mat4_translation(4.0f, 5.0f, 6.0f);
    CHECK(t.m[3] == near(0.0f));
    CHECK(t.m[7] == near(0.0f));
    CHECK(t.m[11] == near(0.0f));
    CHECK(t.m[12] == near(4.0f));
    // Multiply: T(a) * T(b) = T(a + b), apply order pinned.
    const JcMat4 sum = jc_mat4_multiply(jc_mat4_translation(1.0f, 2.0f, 3.0f),
                                        jc_mat4_translation(10.0f, 20.0f, 30.0f));
    CHECK(sum.m[12] == near(11.0f));
    CHECK(sum.m[13] == near(22.0f));
    CHECK(sum.m[14] == near(33.0f));
}

TEST_CASE("mat4: quaternion rotation matrices are rigid and pinned") {
    // 90 degrees about Z maps +X to +Y.
    const JcMat4 rz = jc_mat4_from_quaternion(quat_axis(3.14159265358979f / 2.0f, 2));
    const JcVec3 x = jc_mat4_transform_point(rz, JcVec3{1.0f, 0.0f, 0.0f});
    CHECK(x.x == near(0.0f));
    CHECK(x.y == near(1.0f));
    CHECK(x.z == near(0.0f));
    // Identity quaternion is the identity matrix.
    CHECK(jc_mat4_from_quaternion(kJcQuatIdentity).m == kJcMat4Identity.m);
    // Rigid: columns orthonormal, determinant 1.
    const float det = rz.m[0] * (rz.m[5] * rz.m[10] - rz.m[9] * rz.m[6]) -
                      rz.m[4] * (rz.m[1] * rz.m[10] - rz.m[9] * rz.m[2]) +
                      rz.m[8] * (rz.m[1] * rz.m[6] - rz.m[5] * rz.m[2]);
    CHECK(det == near(1.0f));
}

TEST_CASE("mat4: inverse of translation-only and rigid matrices") {
    // Translation-only: exact negation (the bind-global case).
    const JcMat4 t = jc_mat4_translation(1.0f, 2.0f, 3.0f);
    JCResult<JcMat4> inv_t = jc_mat4_inverse(t);
    REQUIRE(inv_t.has_value());
    CHECK(inv_t.value().m[12] == near(-1.0f));
    CHECK(inv_t.value().m[13] == near(-2.0f));
    CHECK(inv_t.value().m[14] == near(-3.0f));
    CHECK(jc_mat4_multiply(t, inv_t.value()).m == kJcMat4Identity.m);

    // Rotation + translation: M * M^-1 = I within tolerance.
    const JcMat4 rz = jc_mat4_from_quaternion(quat_axis(0.7f, 2));
    const JcMat4 m = jc_mat4_multiply(jc_mat4_translation(-0.5f, 0.25f, 1.5f), rz);
    JCResult<JcMat4> inv = jc_mat4_inverse(m);
    REQUIRE(inv.has_value());
    const JcMat4 product = jc_mat4_multiply(m, inv.value());
    for (std::size_t i = 0; i < 16; ++i)
        CHECK(product.m[i] == near(kJcMat4Identity.m[i]));

    // Singular and non-finite inputs are rejected.
    JcMat4 singular = kJcMat4Identity;
    singular.m[0] = 0.0f;
    singular.m[5] = 0.0f;
    CHECK_FALSE(jc_mat4_inverse(singular).has_value());
    JcMat4 nan_matrix = kJcMat4Identity;
    nan_matrix.m[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(jc_mat4_inverse(nan_matrix).has_value());
}

// ---------------------------------------------------------------------------
// Quaternion sampling: shortest-sign normalized lerp (docs section 3.2)
// ---------------------------------------------------------------------------

TEST_CASE("quat: nlerp is shortest-sign and normalized") {
    const JcQuat a = kJcQuatIdentity;
    const JcQuat b = quat_axis(1.0f, 1); // 1 rad about Y
    const JcQuat mid = jc_quat_nlerp(a, b, 0.5f);
    // The normalized midpoint of two same-axis quaternions 1 rad apart is
    // the 0.5-rad bisector: (0, sin(0.25), 0, cos(0.25)).
    CHECK(mid[0] == near(0.0f));
    CHECK(mid[1] == near(std::sin(0.25f)));
    CHECK(mid[2] == near(0.0f));
    CHECK(mid[3] == near(std::cos(0.25f)));
    const float length =
        std::sqrt(mid[0] * mid[0] + mid[1] * mid[1] + mid[2] * mid[2] + mid[3] * mid[3]);
    CHECK(length == near(1.0f));
    // Endpoints.
    CHECK(jc_quat_nlerp(a, b, 0.0f)[3] == near(1.0f));
    const JcQuat at_one = jc_quat_nlerp(a, b, 1.0f);
    const JcQuat b_norm = jc_quat_normalize(b);
    for (std::size_t i = 0; i < 4; ++i)
        CHECK(at_one[i] == near(b_norm[i]));
    // Shortest sign: the antipodal b describes the SAME rotation as a, so the
    // lerp must not take the long way around.
    const JcQuat antipodal{{-0.0f, -0.0f, -0.0f, -1.0f}};
    const JcQuat same = jc_quat_nlerp(a, antipodal, 0.5f);
    CHECK(same[3] == near(1.0f));
    CHECK(same[0] == near(0.0f));
    // t is clamped deterministically.
    CHECK(jc_quat_nlerp(a, b, -3.0f) == jc_quat_nlerp(a, b, 0.0f));
    CHECK(jc_quat_nlerp(a, b, 4.0f) == jc_quat_nlerp(a, b, 1.0f));
}

TEST_CASE("anim: rotation sampling lerps between keys at a mid-key time") {
    // Keys: identity at t=0, 90 degrees about Y at t=1.
    AnimationTrack track = make_track(
        "bone", {rot_key(0.0f, kJcQuatIdentity), rot_key(1.0f, quat_axis(1.5707963267948966f, 1))},
        {});
    const JcQuat mid = jc_anim_sample_rotation(track, 0.5f);
    CHECK(mid[1] == near(std::sin(0.39269908f))); // sin(45 deg / 2)
    CHECK(mid[3] == near(std::cos(0.39269908f)));
    // Exact key times return the keys; out-of-range times clamp.
    CHECK(jc_anim_sample_rotation(track, 0.0f) == kJcQuatIdentity);
    CHECK(jc_anim_sample_rotation(track, -1.0f) == kJcQuatIdentity);
    CHECK(jc_anim_sample_rotation(track, 2.0f) ==
          jc_quat_normalize(quat_axis(1.5707963267948966f, 1)));
    // Empty track: identity.
    CHECK(jc_anim_sample_rotation(make_track("empty", {}, {}), 0.5f) == kJcQuatIdentity);
}

TEST_CASE("anim: translation sampling lerps and clamps") {
    AnimationTrack track = make_track(
        "bone", {}, {trans_key(0.0f, {0.0f, 0.0f, 0.0f}), trans_key(2.0f, {2.0f, -4.0f, 6.0f})});
    const JcVec3 mid = jc_anim_sample_translation(track, 1.0f);
    CHECK(mid.x == near(1.0f));
    CHECK(mid.y == near(-2.0f));
    CHECK(mid.z == near(3.0f));
    CHECK(jc_anim_sample_translation(track, -1.0f).z == near(0.0f));
    CHECK(jc_anim_sample_translation(track, 9.0f).z == near(6.0f));
    CHECK(jc_anim_sample_translation(make_track("empty", {}, {}), 0.0f).x == near(0.0f));
}

// ---------------------------------------------------------------------------
// Reconstructed rig: slot order, inferred parents, bind translations
// ---------------------------------------------------------------------------

TEST_CASE("rig: slot table pins the documented 21-slot order") {
    const std::span<const JcRigSlotDef> slots = jc_humanoid_slot_table();
    REQUIRE(slots.size() == 21);
    CHECK(slots[0].name == "root");
    CHECK(slots[0].parent_slot == -1);
    CHECK(slots[1].name == "pelvis");
    CHECK(slots[1].parent_slot == 0);
    CHECK(slots[16].name == "helper_16"); // attach_left in the full Rico rig
    CHECK(slots[16].parent_slot == 9);
    CHECK(slots[20].name == "right_wrist");
    CHECK(slots[20].parent_slot == 19);
    const std::span<const JcRigSlotDef> extras = jc_rico_extra_slots();
    REQUIRE(extras.size() == 4);
    CHECK(extras[0].name == "attach_right");
    CHECK(extras[0].parent_slot == 20);
    CHECK(extras[3].name == "crusifix");
    CHECK(extras[3].parent_slot == 23);
}

TEST_CASE("rig: build infers the anatomical hierarchy and keeps bind translations") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(result.has_value());
    const JcRig &rig = result.value();
    // Provenance: the hierarchy is a native approximation (docs 1.3/3.3).
    CHECK(rig.provenance == JCProvenance::native);
    REQUIRE(rig.bones.size() == 21);
    // Root at -1; every other bone's parent is the anatomical slot parent.
    CHECK(rig.bones[0].parent == -1);
    CHECK(rig.bones[1].parent == 0);   // pelvis -> root
    CHECK(rig.bones[3].parent == 2);   // left_knee -> left_hip
    CHECK(rig.bones[7].parent == 6);   // right_ankle -> right_knee
    CHECK(rig.bones[11].parent == 10); // head -> neck
    CHECK(rig.bones[15].parent == 14); // left_wrist -> left_elbow
    CHECK(rig.bones[20].parent == 19); // right_wrist -> right_elbow
    // Every non-root link is the inferred (native) anatomical link.
    for (std::size_t i = 1; i < rig.bones.size(); ++i)
        CHECK(rig.bones[i].parent_inferred);
    // Bind translations are the decoded SKL values, verbatim.
    CHECK(rig.bones[5].bind_translation == skeleton.bones[5].bind_translation);
    CHECK(rig.bones[5].skeleton_index == 5);
}

TEST_CASE("rig: Rico extras and decoded-parent fallback") {
    Skeleton skeleton = make_skeleton();
    // Extra bones: attach_right (anatomical, parent slot 20) and a custom
    // bone whose parent link is only the skeleton's decoded one.
    skeleton.bones.push_back(SkeletonBone{"attach_right", 20, {0.5f, 0.0f, 0.0f}, {}});
    skeleton.bones.push_back(SkeletonBone{"chain_1", 9, {0.25f, 0.0f, 0.0f}, {}});
    std::vector<std::string> order = humanoid_slot_order();
    order.push_back("attach_right");
    order.push_back("chain_1");
    JCResult<JcRig> result = jc_build_humanoid_rig(skeleton, order);
    REQUIRE(result.has_value());
    const JcRig &rig = result.value();
    REQUIRE(rig.bones.size() == 23);
    // attach_right: anatomical parent slot 20 (right_wrist), inferred.
    CHECK(rig.bones[21].parent == 20);
    CHECK(rig.bones[21].parent_inferred);
    // chain_1 is in the extras table (parent slot 9) but slot 9 exists, so
    // the anatomical link wins too.
    CHECK(rig.bones[22].parent == 9);
    CHECK(rig.bones[22].parent_inferred);

    // A bone absent from both tables falls back to the decoded skeleton
    // parent when that parent is injected.
    Skeleton skeleton2 = make_skeleton();
    skeleton2.bones.push_back(SkeletonBone{"custom_bone", 3, {0.0f, 1.0f, 0.0f}, {}});
    std::vector<std::string> order2 = humanoid_slot_order();
    order2.push_back("custom_bone");
    JCResult<JcRig> result2 = jc_build_humanoid_rig(skeleton2, order2);
    REQUIRE(result2.has_value());
    CHECK(result2.value().bones[21].parent == 3); // left_knee
    CHECK_FALSE(result2.value().bones[21].parent_inferred);
}

TEST_CASE("rig: malformed slot orders are rejected") {
    const Skeleton skeleton = make_skeleton();
    CHECK_FALSE(jc_build_humanoid_rig(skeleton, {}).has_value());
    std::vector<std::string> duplicate = humanoid_slot_order();
    duplicate[3] = "pelvis";
    CHECK_FALSE(jc_build_humanoid_rig(skeleton, duplicate).has_value());
    std::vector<std::string> unknown = humanoid_slot_order();
    unknown[0] = "not_a_bone";
    JCResult<JcRig> result = jc_build_humanoid_rig(skeleton, unknown);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == JCErrorCode::malformed);
}

TEST_CASE("rig: bind clip time-zero keys replace bind translations") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(result.has_value());
    // Bind clip: pelvis time-zero key (docs 3.2/3.3: time-zero translation
    // keys are the local bind translations); a wrapped later key must NOT
    // win, and bones without a track keep their decoded values.
    AnimationClip bind = make_clip(1.0f, {make_track("pelvis", {},
                                                     {trans_key(0.0f, {1.0f, 2.0f, 3.0f}),
                                                      trans_key(1.0f, {7.0f, 7.0f, 7.0f})})});
    JCResult<JcRig> bound = jc_rig_apply_bind_clip(result.value(), bind);
    REQUIRE(bound.has_value());
    CHECK(bound.value().bones[1].bind_translation == (std::array<float, 3>{1.0f, 2.0f, 3.0f}));
    CHECK(bound.value().bones[2].bind_translation == skeleton.bones[2].bind_translation);
    // Provenance stays decoded: the keys are shipped bytes.
    CHECK(bound.value().provenance == JCProvenance::native); // hierarchy label unchanged
}

// ---------------------------------------------------------------------------
// Bone transform math: pinned 1-bone and 2-bone rigs (docs section 3.3)
// ---------------------------------------------------------------------------

JcRig single_bone_rig(std::array<float, 3> bind_translation) {
    Skeleton skeleton;
    skeleton.bones.push_back(SkeletonBone{"root", -1, bind_translation, {}});
    std::vector<std::string> order{"root"};
    JCResult<JcRig> result = jc_build_humanoid_rig(skeleton, order);
    REQUIRE(result.has_value());
    return result.value();
}

TEST_CASE("pose: 1-bone rig pins local/global/skin at a rotated time") {
    // Zero bind translation: skin = global * inverse(bind_global) is then
    // the pure sampled rotation, which pins the formula exactly.
    const JcRig rig = single_bone_rig({0.0f, 0.0f, 0.0f});
    // Root rotates 90 degrees about Z at t=0.5 of a 1-second clip.
    AnimationClip clip =
        make_clip(1.0f, {make_track("root",
                                    {rot_key(0.0f, kJcQuatIdentity),
                                     rot_key(1.0f, quat_axis(1.5707963267948966f, 2))},
                                    {})});
    JcSkinPoseOptions options;
    options.time = 0.5f;
    JCResult<JcSkinPose> result = jc_sample_skin_pose(rig, clip, options);
    REQUIRE(result.has_value());
    const JcBonePose &pose = result.value().bones[0];
    // local = T(0,0,0) * Rz(45 deg): the rotation is the 45-degree nlerp.
    const float c45 = std::cos(0.78539816f);
    const float s45 = std::sin(0.78539816f);
    CHECK(pose.local.m[12] == near(0.0f));
    CHECK(pose.local.m[0] == near(c45));
    CHECK(pose.local.m[1] == near(s45));
    CHECK(pose.local.m[4] == near(-s45));
    // global = local for a root.
    CHECK(pose.global.m == pose.local.m);
    // bind_global is translation-only (identity here).
    CHECK(pose.bind_global.m == kJcMat4Identity.m);
    // skin = global * inverse(bind_global) = the pure Rz(45 deg).
    const JcVec3 x = jc_mat4_transform_point(pose.skin, JcVec3{1.0f, 0.0f, 0.0f});
    CHECK(x.x == near(c45));
    CHECK(x.y == near(s45));
    CHECK(x.z == near(0.0f));
    CHECK(pose.skin.m[12] == near(0.0f));
    CHECK(pose.skin.m[13] == near(0.0f));
    CHECK(pose.skin.m[14] == near(0.0f));
}

TEST_CASE("pose: non-zero bind translation rotates about the bind position") {
    // skin = T(t) * R * T(-t) maps the bind bone origin t to itself: the
    // rotation happens about the bind position, not the parent origin.
    const std::array<float, 3> t{{1.0f, 2.0f, 3.0f}};
    const JcRig rig = single_bone_rig(t);
    AnimationClip clip =
        make_clip(1.0f, {make_track("root",
                                    {rot_key(0.0f, kJcQuatIdentity),
                                     rot_key(1.0f, quat_axis(1.5707963267948966f, 2))},
                                    {})});
    JcSkinPoseOptions options;
    options.time = 0.5f;
    JCResult<JcSkinPose> result = jc_sample_skin_pose(rig, clip, options);
    REQUIRE(result.has_value());
    const JcBonePose &pose = result.value().bones[0];
    // local keeps the bind translation.
    CHECK(pose.local.m[12] == near(1.0f));
    CHECK(pose.local.m[13] == near(2.0f));
    CHECK(pose.local.m[14] == near(3.0f));
    // The bind origin maps to itself under skin.
    const JcVec3 origin = jc_mat4_transform_point(pose.skin, JcVec3{1.0f, 2.0f, 3.0f});
    CHECK(origin.x == near(1.0f));
    CHECK(origin.y == near(2.0f));
    CHECK(origin.z == near(3.0f));
    // A point one metre along +X from the origin rotates by 45 degrees.
    const JcVec3 rotated = jc_mat4_transform_point(pose.skin, JcVec3{2.0f, 2.0f, 3.0f});
    const float c45 = std::cos(0.78539816f);
    const float s45 = std::sin(0.78539816f);
    CHECK(rotated.x == near(1.0f + c45));
    CHECK(rotated.y == near(2.0f + s45));
    CHECK(rotated.z == near(3.0f));
}

TEST_CASE("pose: 2-bone rig composes global = parent * local") {
    Skeleton skeleton;
    skeleton.bones.push_back(SkeletonBone{"parent_bone", -1, {0.0f, 0.0f, 0.0f}, {}});
    skeleton.bones.push_back(SkeletonBone{"child_bone", 0, {0.0f, 1.0f, 0.0f}, {}});
    std::vector<std::string> order{"parent_bone", "child_bone"};
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, order);
    REQUIRE(rig_result.has_value());
    const JcRig &rig = rig_result.value();
    // Both bones identity at bind; child rotates 90 degrees about Z.
    AnimationClip clip =
        make_clip(1.0f, {make_track("parent_bone", {}, {}),
                         make_track("child_bone",
                                    {rot_key(0.0f, kJcQuatIdentity),
                                     rot_key(1.0f, quat_axis(1.5707963267948966f, 2))},
                                    {})});
    JcSkinPoseOptions options;
    options.time = 0.5f;
    JCResult<JcSkinPose> result = jc_sample_skin_pose(rig, clip, options);
    REQUIRE(result.has_value());
    const JcBonePose &parent = result.value().bones[0];
    const JcBonePose &child = result.value().bones[1];
    // Parent is all identity (no track, bind translation zero).
    CHECK(parent.global.m == kJcMat4Identity.m);
    // child global = parent global * child local = T(0,1,0) * Rz(45 deg).
    CHECK(child.global.m[12] == near(0.0f));
    CHECK(child.global.m[13] == near(1.0f));
    CHECK(child.global.m[14] == near(0.0f));
    // child bind_global = T(0,1,0) (translation-only).
    CHECK(child.bind_global.m[13] == near(1.0f));
    // child skin = T(0,1,0) * Rz(45) * T(0,-1,0): a rotation about the
    // bone's bind origin (0,1,0), so the skin translation is
    // (0,1,0) - Rz*(0,1,0) = (sin45, 1 - cos45, 0).
    const float s45 = std::sin(0.78539816f);
    const float c45 = std::cos(0.78539816f);
    CHECK(child.skin.m[12] == near(s45));
    CHECK(child.skin.m[13] == near(1.0f - c45));
    CHECK(child.skin.m[14] == near(0.0f));
    // The bind origin is a fixed point of the skin.
    const JcVec3 origin = jc_mat4_transform_point(child.skin, JcVec3{0.0f, 1.0f, 0.0f});
    CHECK(origin.x == near(0.0f));
    CHECK(origin.y == near(1.0f));
    CHECK(origin.z == near(0.0f));
    // A point 1 m along +X from the bind origin rotates by 45 degrees.
    const JcVec3 arm = jc_mat4_transform_point(child.skin, JcVec3{1.0f, 1.0f, 0.0f});
    CHECK(arm.x == near(c45));
    CHECK(arm.y == near(1.0f + s45));
    CHECK(arm.z == near(0.0f));
}

TEST_CASE("pose: bind pose at t=0 with identity rotations gives identity skin") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    // Empty clip: no tracks, so every rotation is identity and Bind mode
    // keeps the decoded bind translations.
    const AnimationClip empty = make_clip(0.0f, {});
    JCResult<JcSkinPose> result = jc_sample_skin_pose(rig_result.value(), empty);
    REQUIRE(result.has_value());
    const JcSkinPose &pose = result.value();
    CHECK(pose.provenance == JCProvenance::decoded);
    for (const JcBonePose &bone : pose.bones) {
        for (std::size_t i = 0; i < 16; ++i)
            CHECK(bone.skin.m[i] == near(kJcMat4Identity.m[i]));
    }
    // Non-finite time is rejected.
    JcSkinPoseOptions bad;
    bad.time = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(jc_sample_skin_pose(rig_result.value(), empty, bad).has_value());
}

// ---------------------------------------------------------------------------
// Translation modes and TravelFrame (docs section 3.3)
// ---------------------------------------------------------------------------

TEST_CASE("pose: Bind mode suppresses pelvis motion, Authored mode samples it") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    // Pelvis translation track: authored (5, 5, 5) at every key.
    AnimationClip clip = make_clip(1.0f, {make_track("pelvis", {},
                                                     {trans_key(0.0f, {5.0f, 5.0f, 5.0f}),
                                                      trans_key(1.0f, {5.0f, 5.0f, 5.0f})})});
    // Bind (locomotion default): pelvis keeps its bind translation.
    JCResult<JcSkinPose> bound = jc_sample_skin_pose(rig_result.value(), clip);
    REQUIRE(bound.has_value());
    CHECK(bound.value().bones[1].global.m[12] == near(skeleton.bones[1].bind_translation[0]));
    // Authored (seated): pelvis follows the clip.
    JcSkinPoseOptions authored;
    authored.translation_mode = JcBoneTranslationMode::Authored;
    JCResult<JcSkinPose> seated = jc_sample_skin_pose(rig_result.value(), clip, authored);
    REQUIRE(seated.has_value());
    CHECK(seated.value().bones[1].global.m[12] == near(5.0f));
    CHECK(seated.value().bones[1].global.m[13] == near(5.0f));
    CHECK(seated.value().bones[1].global.m[14] == near(5.0f));
}

TEST_CASE("TravelFrame: root translation preserved, visual root rotation suppressed") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    // Root: rotation track (suppressed visually) + translation ramp along -Z.
    AnimationClip clip = make_clip(
        1.0f,
        {make_track("root", {rot_key(0.0f, kJcQuatIdentity), rot_key(1.0f, quat_axis(1.0f, 1))},
                    {trans_key(0.0f, {0.0f, 0.0f, 0.0f}), trans_key(0.5f, {0.0f, 0.0f, -1.0f}),
                     trans_key(1.0f, {0.0f, 0.0f, -2.0f})})});
    JcSkinPoseOptions options;
    options.time = 0.5f;
    options.travel_frame = true;
    JCResult<JcSkinPose> result = jc_sample_skin_pose(rig_result.value(), clip, options);
    REQUIRE(result.has_value());
    const JcSkinPose &pose = result.value();
    // Travel: translation preserved for stride.
    CHECK(pose.travel.active);
    CHECK(pose.travel.translation.z == near(-1.0f));
    // Visual root rotation suppressed: identity, and the root's global
    // linear part is identity too.
    CHECK(pose.travel.visual_rotation == kJcQuatIdentity);
    for (std::size_t i : {0u, 1u, 4u, 5u, 8u, 9u})
        CHECK(pose.bones[0].global.m[i] == near(kJcMat4Identity.m[i]));
    // Root translation still lands in the root transform.
    CHECK(pose.bones[0].global.m[14] == near(-1.0f));
    // Without travel_frame the root rotation is sampled normally: a 0.5 rad
    // Y rotation at t=0.5 has nonzero m[2]/m[8] (the Y-rotation entries).
    JcSkinPoseOptions plain;
    plain.time = 0.5f;
    JCResult<JcSkinPose> plain_pose = jc_sample_skin_pose(rig_result.value(), clip, plain);
    REQUIRE(plain_pose.has_value());
    CHECK_FALSE(plain_pose.value().travel.active);
    CHECK((plain_pose.value().bones[0].global.m[2] != near(0.0f) ||
           plain_pose.value().bones[0].global.m[8] != near(0.0f)));
}

TEST_CASE("TravelFrame: root-motion fitting drops wrapped time-zero keys") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    // Wrapped bind key at t=0 plus animated keys (docs section 3.2: fitting
    // drops the time-zero keys when animated keys exist).
    AnimationClip clip = make_clip(1.0f, {make_track("root", {},
                                                     {trans_key(0.0f, {0.0f, 0.0f, 0.0f}),
                                                      trans_key(0.5f, {0.0f, 0.0f, -1.0f}),
                                                      trans_key(1.0f, {0.0f, 0.0f, -2.0f})})});
    JcSkinPoseOptions options;
    options.time = 0.0f; // would sample (0,0,0) without fitting
    options.travel_frame = true;
    JCResult<JcSkinPose> result = jc_sample_skin_pose(rig_result.value(), clip, options);
    REQUIRE(result.has_value());
    // Fitted: the first key is the animated (0,0,-1) at t=0.5, clamped.
    CHECK(result.value().travel.translation.z == near(-1.0f));
    // Without travel_frame there is no fitting; in Authored mode the raw
    // time-zero key wins at t=0.
    JcSkinPoseOptions plain;
    plain.time = 0.0f;
    plain.translation_mode = JcBoneTranslationMode::Authored;
    JCResult<JcSkinPose> plain_pose = jc_sample_skin_pose(rig_result.value(), clip, plain);
    REQUIRE(plain_pose.has_value());
    CHECK(plain_pose.value().bones[0].global.m[14] == near(0.0f));
}

// ---------------------------------------------------------------------------
// Skin stream + skinned vertices (docs sections 2.2/3.3)
// ---------------------------------------------------------------------------

TEST_CASE("skin: RBMDL skin stream normalizes 252-sum weights and resolves palettes") {
    const RbmModel model = parse_skinned({});
    const RbmMaterial &material = model.materials[0];
    REQUIRE(material.skin.size() == 4);
    CHECK(material.skin_palette == (std::vector<std::int32_t>{5, 9}));
    // Vertex 0: weights 63*4 = 252 -> each normalizes to 0.25; palette
    // indices 0/1 resolve to global bones 5/9; zero-weight slots ignored.
    const RbmSkinInfluence &v0 = material.skin[0];
    CHECK(v0.total_weight() == 252);
    for (std::size_t slot = 0; slot < 4; ++slot)
        CHECK(v0.normalized_weight[slot] == near(0.25f));
    CHECK(v0.bone[0] == 5u);
    CHECK(v0.bone[1] == 9u);
    CHECK(v0.bone[2] == 5u);
    CHECK(v0.bone[3] == 9u);
    // Vertex 1: single 255 weight normalizes to 1.0.
    CHECK(material.skin[1].normalized_weight[0] == near(1.0f));
    // Vertex 3: weights {0,0,0,255}; the weighted slot 3 resolves through
    // palette entry 1 to global bone 9; the zero-weight slots stay 0.
    CHECK(material.skin[3].bone[3] == 9u);
    CHECK(material.skin[3].normalized_weight[3] == near(1.0f));
    CHECK(material.skin[3].bone[0] == 0u);
    CHECK(material.skin[3].normalized_weight[0] == near(0.0f));
}

TEST_CASE("skin: weighted palette indices resolve; zero-weight slots ignored") {
    SkinnedMeshSpec spec;
    spec.palette = {2, 7, 20};
    spec.weights[0] = {63, 63, 63, 0}; // zero-weight slot 3
    spec.palette_indices = {{{0, 1, 2, 3}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}};
    const RbmModel model = parse_skinned(spec);
    const RbmMaterial &material = model.materials[0];
    // 3 real palette entries; the remaining 15 words are 0xffffffff filler.
    REQUIRE(material.skin_palette == (std::vector<std::int32_t>{2, 7, 20}));
    CHECK(material.skin[0].bone[0] == 2u);
    CHECK(material.skin[0].bone[1] == 7u);
    CHECK(material.skin[0].bone[2] == 20u);
    // Zero-weight slot 3 is ignored: bone 0, normalized weight 0, whatever
    // the palette index says.
    CHECK(material.skin[0].bone[3] == 0u);
    CHECK(material.skin[0].normalized_weight[3] == near(0.0f));
    CHECK(material.skin[0].total_weight() == 189);
    CHECK(material.skin[0].normalized_weight[0] == near(63.0f / 189.0f));
}

TEST_CASE("skin: bind pose reproduces bind vertices (identity skin matrices)") {
    const RbmModel model = parse_skinned({});
    const RbmMaterial &material = model.materials[0];
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    const AnimationClip empty = make_clip(0.0f, {});
    JCResult<JcSkinPose> pose_result = jc_sample_skin_pose(rig_result.value(), empty);
    REQUIRE(pose_result.has_value());
    std::vector<float> positions(material.positions.begin(), material.positions.end());
    JCResult<JcSkinnedMesh> skinned = jc_skin_mesh(pose_result.value(), rig_result.value(),
                                                   skeleton, material.skin, positions, {});
    REQUIRE(skinned.has_value());
    REQUIRE(skinned.value().positions.size() == 4);
    CHECK_FALSE(skinned.value().remapped);
    for (std::size_t vertex = 0; vertex < 4; ++vertex) {
        const JcVec3 &out = skinned.value().positions[vertex];
        CHECK(out.x == near(positions[vertex * 3 + 0]));
        CHECK(out.y == near(positions[vertex * 3 + 1]));
        CHECK(out.z == near(positions[vertex * 3 + 2]));
    }
    CHECK(skinned.value().provenance == JCProvenance::decoded);
}

TEST_CASE("skin: uniform player scale applies after skinning") {
    const RbmModel model = parse_skinned({});
    const RbmMaterial &material = model.materials[0];
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    const AnimationClip empty = make_clip(0.0f, {});
    JCResult<JcSkinPose> pose_result = jc_sample_skin_pose(rig_result.value(), empty);
    REQUIRE(pose_result.has_value());
    std::vector<float> positions(material.positions.begin(), material.positions.end());
    JcSkinMeshOptions options;
    options.uniform_scale = 2.0f;
    JCResult<JcSkinnedMesh> skinned = jc_skin_mesh(pose_result.value(), rig_result.value(),
                                                   skeleton, material.skin, positions, {}, options);
    REQUIRE(skinned.has_value());
    for (std::size_t vertex = 0; vertex < 4; ++vertex) {
        CHECK(skinned.value().positions[vertex].x == near(2.0f * positions[vertex * 3 + 0]));
        CHECK(skinned.value().positions[vertex].y == near(2.0f * positions[vertex * 3 + 1]));
    }
    // Non-positive and non-finite scales are rejected.
    JcSkinMeshOptions bad;
    bad.uniform_scale = 0.0f;
    CHECK_FALSE(jc_skin_mesh(pose_result.value(), rig_result.value(), skeleton, material.skin,
                             positions, {}, bad)
                    .has_value());
}

TEST_CASE("skin: normals rotate with the skin matrices and stay unit length") {
    const Skeleton skeleton = make_skeleton();
    // 1-bone rig, zero bind translation, rotated 90 degrees about Z. The
    // zero duration disables time wrapping so t=1.0 samples the exact key.
    const JcRig rig = single_bone_rig({0.0f, 0.0f, 0.0f});
    AnimationClip clip =
        make_clip(0.0f, {make_track("root",
                                    {rot_key(0.0f, kJcQuatIdentity),
                                     rot_key(1.0f, quat_axis(1.5707963267948966f, 2))},
                                    {})});
    JcSkinPoseOptions options;
    options.time = 1.0f; // exact key: full 90 degrees
    JCResult<JcSkinPose> pose_result = jc_sample_skin_pose(rig, clip, options);
    REQUIRE(pose_result.has_value());
    std::vector<float> positions = {0.0f, 0.0f, 0.0f};
    std::vector<float> normals = {0.0f, 0.0f, 1.0f};
    RbmSkinInfluence influence;
    influence.weight = {255, 0, 0, 0};
    influence.bone = {0, 0, 0, 0};
    influence.normalized_weight = {1.0f, 0.0f, 0.0f, 0.0f};
    JCResult<JcSkinnedMesh> skinned =
        jc_skin_mesh(pose_result.value(), rig, skeleton, {&influence, 1}, positions, normals);
    REQUIRE(skinned.has_value());
    // +Z is unchanged by a Z rotation; +X would map to +Y. Check the X
    // direction through a second vertex.
    std::vector<float> normals2 = {1.0f, 0.0f, 0.0f};
    JCResult<JcSkinnedMesh> skinned2 =
        jc_skin_mesh(pose_result.value(), rig, skeleton, {&influence, 1}, positions, normals2);
    REQUIRE(skinned2.has_value());
    CHECK(skinned2.value().normals[0].x == near(0.0f));
    CHECK(skinned2.value().normals[0].y == near(1.0f));
    CHECK(skinned.value().normals[0].z == near(1.0f));
    const float length = std::sqrt(skinned.value().normals[0].x * skinned.value().normals[0].x +
                                   skinned.value().normals[0].y * skinned.value().normals[0].y +
                                   skinned.value().normals[0].z * skinned.value().normals[0].z);
    CHECK(length == near(1.0f));
}

TEST_CASE("skin: missing bone redistributes weight to the nearest shipped ancestor") {
    // Zero-bind-translation skeleton so the pinned rotation is about the
    // origin (no cumulative translation in the skin matrix).
    Skeleton skeleton;
    skeleton.bones.resize(21);
    static const std::array<const char *, 21> kNames = {
        "root",       "pelvis",     "left_hip",       "left_knee",      "left_ankle",
        "right_hip",  "right_knee", "right_ankle",    "spine_1",        "spine_2",
        "neck",       "head",       "left_clavicle",  "left_upperarm",  "left_elbow",
        "left_wrist", "helper_16",  "right_clavicle", "right_upperarm", "right_elbow",
        "right_wrist"};
    for (std::size_t i = 0; i < skeleton.bones.size(); ++i) {
        skeleton.bones[i].name = kNames[i];
        skeleton.bones[i].parent = i == 0 ? -1 : static_cast<std::int32_t>(i - 1);
    }
    // Rig without left_elbow (skeleton index 14): an influence on the elbow
    // must land on the nearest shipped ancestor, left_upperarm (13).
    std::vector<std::string> order;
    for (const JcRigSlotDef &def : jc_humanoid_slot_table())
        order.emplace_back(def.name);
    order.erase(order.begin() + 14); // drop left_elbow
    REQUIRE(order.size() == 20);
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, order);
    REQUIRE(rig_result.has_value());
    const JcRig &rig = rig_result.value();

    RbmSkinInfluence elbow;
    elbow.weight = {255, 0, 0, 0};
    elbow.bone = {14, 0, 0, 0}; // left_elbow global index
    elbow.normalized_weight = {1.0f, 0.0f, 0.0f, 0.0f};
    std::vector<float> positions = {0.0f, 1.0f, 0.0f};

    // Identity pose: the remap resolves and the vertex is unchanged.
    const AnimationClip empty = make_clip(0.0f, {});
    JCResult<JcSkinPose> pose_result = jc_sample_skin_pose(rig, empty);
    REQUIRE(pose_result.has_value());
    JCResult<JcSkinnedMesh> skinned =
        jc_skin_mesh(pose_result.value(), rig, skeleton, {&elbow, 1}, positions, {});
    REQUIRE(skinned.has_value());
    CHECK(skinned.value().remapped);
    CHECK(skinned.value().remap_provenance == JCProvenance::native);
    CHECK(skinned.value().positions[0].y == near(1.0f));

    // Zero duration disables time wrapping so t=1.0 samples the exact key.
    // The upperarm rotates 90 degrees about Z; the elbow weight must ride
    // that rotation (proving the weight resolved to the upperarm, not to a
    // dropped fallback).
    AnimationClip clip =
        make_clip(0.0f, {make_track("left_upperarm",
                                    {rot_key(0.0f, kJcQuatIdentity),
                                     rot_key(1.0f, quat_axis(1.5707963267948966f, 2))},
                                    {})});
    JcSkinPoseOptions options;
    options.time = 1.0f;
    JCResult<JcSkinPose> rotated = jc_sample_skin_pose(rig, clip, options);
    REQUIRE(rotated.has_value());
    JCResult<JcSkinnedMesh> skinned_rotated =
        jc_skin_mesh(rotated.value(), rig, skeleton, {&elbow, 1}, positions, {});
    REQUIRE(skinned_rotated.has_value());
    // (0,1,0) -> (-1,0,0) under the 90-degree Z rotation.
    CHECK(skinned_rotated.value().positions[0].x == near(-1.0f));
    CHECK(skinned_rotated.value().positions[0].y == near(0.0f));
    CHECK(skinned_rotated.value().positions[0].z == near(0.0f));
}

TEST_CASE("skin: bone with no shipped ancestor drops its weight (documented fallback)") {
    const Skeleton skeleton = make_skeleton(true); // orphan_bone at index 21
    const std::vector<std::string> order = humanoid_slot_order();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, order);
    REQUIRE(rig_result.has_value());
    const AnimationClip empty = make_clip(0.0f, {});
    JCResult<JcSkinPose> pose_result = jc_sample_skin_pose(rig_result.value(), empty);
    REQUIRE(pose_result.has_value());
    RbmSkinInfluence orphan;
    orphan.weight = {255, 0, 0, 0};
    orphan.bone = {21, 0, 0, 0}; // orphan_bone: absent from the rig, no ancestor
    orphan.normalized_weight = {1.0f, 0.0f, 0.0f, 0.0f};
    std::vector<float> positions = {3.0f, 4.0f, 0.0f};
    JCResult<JcSkinnedMesh> skinned = jc_skin_mesh(pose_result.value(), rig_result.value(),
                                                   skeleton, {&orphan, 1}, positions, {});
    REQUIRE(skinned.has_value());
    CHECK(skinned.value().remapped);
    // Fully dropped weight: deterministic bind-position fallback.
    CHECK(skinned.value().positions[0].x == near(3.0f));
    CHECK(skinned.value().positions[0].y == near(4.0f));
}

TEST_CASE("skin: malformed inputs are rejected") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    const AnimationClip empty = make_clip(0.0f, {});
    JCResult<JcSkinPose> pose_result = jc_sample_skin_pose(rig_result.value(), empty);
    REQUIRE(pose_result.has_value());
    RbmSkinInfluence influence;
    influence.weight = {255, 0, 0, 0};
    influence.bone = {0, 0, 0, 0};
    influence.normalized_weight = {1.0f, 0.0f, 0.0f, 0.0f};
    std::vector<float> positions = {0.0f, 0.0f, 0.0f};
    // Count mismatch.
    CHECK_FALSE(jc_skin_mesh(pose_result.value(), rig_result.value(), skeleton, {&influence, 2},
                             positions, {})
                    .has_value());
    // Bone index outside the skeleton.
    RbmSkinInfluence huge = influence;
    huge.bone = {9999, 0, 0, 0};
    CHECK_FALSE(
        jc_skin_mesh(pose_result.value(), rig_result.value(), skeleton, {&huge, 1}, positions, {})
            .has_value());
    // Non-finite bind position.
    std::vector<float> nan_positions = {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
    CHECK_FALSE(jc_skin_mesh(pose_result.value(), rig_result.value(), skeleton, {&influence, 1},
                             nan_positions, {})
                    .has_value());
}

// ---------------------------------------------------------------------------
// Determinism: identical inputs -> bit-identical hashes; perturbed time differs
// ---------------------------------------------------------------------------

TEST_CASE("determinism: pose and mesh hashes are bit-identical for identical inputs") {
    const Skeleton skeleton = make_skeleton();
    JCResult<JcRig> rig_result = jc_build_humanoid_rig(skeleton, humanoid_slot_order());
    REQUIRE(rig_result.has_value());
    AnimationClip clip = make_clip(
        1.0f,
        {make_track("pelvis", {rot_key(0.0f, kJcQuatIdentity), rot_key(1.0f, quat_axis(0.5f, 1))},
                    {}),
         make_track("root", {},
                    {trans_key(0.0f, {0.0f, 0.0f, 0.0f}), trans_key(1.0f, {0.0f, 0.0f, -1.5f})})});
    JcSkinPoseOptions options;
    options.time = 0.37f;
    options.travel_frame = true;
    JCResult<JcSkinPose> first = jc_sample_skin_pose(rig_result.value(), clip, options);
    JCResult<JcSkinPose> second = jc_sample_skin_pose(rig_result.value(), clip, options);
    REQUIRE(first.has_value());
    REQUIRE(second.has_value());
    CHECK(jc_skin_pose_hash(first.value()) == jc_skin_pose_hash(second.value()));
    CHECK(first.value().bones[0].skin.m == second.value().bones[0].skin.m);

    // Perturbed time -> different hash.
    JcSkinPoseOptions perturbed = options;
    perturbed.time = 0.370001f;
    JCResult<JcSkinPose> third = jc_sample_skin_pose(rig_result.value(), clip, perturbed);
    REQUIRE(third.has_value());
    CHECK(jc_skin_pose_hash(third.value()) != jc_skin_pose_hash(first.value()));

    // Time wrapping: t and t + duration sample identically (looping).
    JcSkinPoseOptions wrapped = options;
    wrapped.time = 0.37f + 1.0f;
    JCResult<JcSkinPose> fourth = jc_sample_skin_pose(rig_result.value(), clip, wrapped);
    REQUIRE(fourth.has_value());
    CHECK(jc_skin_pose_hash(fourth.value()) == jc_skin_pose_hash(first.value()));

    // Mesh hash determinism.
    RbmSkinInfluence influence;
    influence.weight = {255, 0, 0, 0};
    influence.bone = {1, 0, 0, 0};
    influence.normalized_weight = {1.0f, 0.0f, 0.0f, 0.0f};
    std::vector<float> positions = {0.0f, 1.0f, 0.5f};
    JCResult<JcSkinnedMesh> mesh_a =
        jc_skin_mesh(first.value(), rig_result.value(), skeleton, {&influence, 1}, positions, {});
    JCResult<JcSkinnedMesh> mesh_b =
        jc_skin_mesh(second.value(), rig_result.value(), skeleton, {&influence, 1}, positions, {});
    REQUIRE(mesh_a.has_value());
    REQUIRE(mesh_b.has_value());
    CHECK(jc_skin_mesh_hash(mesh_a.value()) == jc_skin_mesh_hash(mesh_b.value()));
}
