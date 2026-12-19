#include "extension/character_bridge.hpp"

#include <godot_cpp/classes/animation.hpp>
#include <godot_cpp/classes/animation_library.hpp>
#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/mesh_instance3d.hpp>
#include <godot_cpp/classes/skeleton3d.hpp>
#include <godot_cpp/classes/skin.hpp>
#include <godot_cpp/classes/standard_material3d.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/basis.hpp>
#include <godot_cpp/variant/node_path.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/packed_vector3_array.hpp>
#include <godot_cpp/variant/quaternion.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Pure seam (no Godot types): see character_bridge.hpp for the contract. The
// seam reuses jc_parse_skeleton / jc_parse_anim_clip and never re-parses
// bytes; the only added validation is the Skeleton3D bone-name rule that
// build_skeleton cannot express otherwise.
// ---------------------------------------------------------------------------

namespace just_godot {

namespace {

// Skeleton3D bone-name rule (scene/3d/skeleton_3d.cpp add_bone): a bone name
// must be non-empty, must not contain ':' or '/', and names must be unique.
// The check is engine-side, so the seam enforces it up front and reports a
// structured invalid_argument instead of letting add_bone fail mid-build.
JCError character_name_error(std::string_view source, std::string_view reason) {
    JCError error;
    error.code = JCErrorCode::invalid_argument;
    error.source = std::string(source);
    error.offset = 0; // the record itself decoded fine; no byte offset applies
    error.reason = std::string(reason);
    return error;
}

} // namespace

JCResult<JCCharacterSkeleton> jc_character_skeleton(std::span<const std::uint8_t> bytes,
                                                    std::string_view source) {
    JCResult<Skeleton> parsed = jc_parse_skeleton(bytes, source);
    if (!parsed.has_value()) {
        return JCResult<JCCharacterSkeleton>::err(std::move(parsed.error()));
    }

    JCCharacterSkeleton out;
    out.bones.reserve(parsed.value().bones.size());
    std::vector<std::string_view> seen_names;
    seen_names.reserve(parsed.value().bones.size());
    for (const SkeletonBone &bone : parsed.value().bones) {
        if (bone.name.empty()) {
            return JCResult<JCCharacterSkeleton>::err(
                character_name_error(source, "empty bone name cannot exist in a Skeleton3D"));
        }
        if (bone.name.find(':') != std::string::npos || bone.name.find('/') != std::string::npos) {
            return JCResult<JCCharacterSkeleton>::err(
                character_name_error(source, "bone name \"" + bone.name +
                                                 "\" cannot contain ':' or '/' for a Skeleton3D"));
        }
        for (const std::string_view seen : seen_names) {
            if (seen == bone.name) {
                return JCResult<JCCharacterSkeleton>::err(
                    character_name_error(source, "duplicate bone name \"" + bone.name +
                                                     "\" cannot exist in a Skeleton3D"));
            }
        }
        seen_names.emplace_back(bone.name);

        JCCharacterBone mapped;
        mapped.name = bone.name;
        mapped.parent = bone.parent;
        mapped.bind_translation = bone.bind_translation;
        mapped.inverse_bind_matrix = bone.inverse_bind_matrix;
        out.bones.push_back(std::move(mapped));
    }
    out.provenance = parsed.value().provenance;
    return JCResult<JCCharacterSkeleton>::ok(std::move(out));
}

JCResult<JCCharacterAnimation> jc_character_animation(std::span<const std::uint8_t> bytes,
                                                      std::string_view source) {
    JCResult<AnimationClip> parsed = jc_parse_anim_clip(bytes, source);
    if (!parsed.has_value()) {
        return JCResult<JCCharacterAnimation>::err(std::move(parsed.error()));
    }

    JCCharacterAnimation out;
    out.duration = parsed.value().duration;
    out.tracks.reserve(parsed.value().tracks.size());
    for (const AnimationTrack &track : parsed.value().tracks) {
        JCCharacterAnimationTrack mapped;
        mapped.name = track.name;
        // Godot 4 Skeleton3D bone convention: a self-relative NodePath whose
        // single subname is the bone name (see character_bridge.hpp).
        mapped.path = ":" + track.name;
        mapped.rotations = track.rotations;
        mapped.translations = track.translations;
        out.tracks.push_back(std::move(mapped));
    }
    out.provenance = parsed.value().provenance;
    return JCResult<JCCharacterAnimation>::ok(std::move(out));
}

// ---------------------------------------------------------------------------
// Pure seam: skinning (W3.1) and the deterministic seek helper (W3.2). No
// Godot types below. The skinned vertex computation is the sim/pure side:
// every skinned position comes from jc_skinning, never from the engine.
// ---------------------------------------------------------------------------

namespace {

// One parsed SKL record plus its reconstructed rig (jc_character_rig's
// contract). The seam re-parses the record per call: parsing is pure and
// cheap (a few KB), and keeping the seam stateless keeps it thread-safe.
struct ParsedCharacterRig {
    Skeleton skeleton;
    JcRig rig;
};

JCResult<ParsedCharacterRig> parse_character_rig(std::span<const std::uint8_t> bytes,
                                                 std::string_view source) {
    JCResult<Skeleton> parsed = jc_parse_skeleton(bytes, source);
    if (!parsed.has_value()) {
        return JCResult<ParsedCharacterRig>::err(std::move(parsed.error()));
    }
    const Skeleton &skeleton = parsed.value();

    // Slot order = the skeleton record order. Every bone is a slot, so every
    // decoded parent link resolves by name inside the order.
    std::vector<std::string> slot_order;
    slot_order.reserve(skeleton.bones.size());
    for (const SkeletonBone &bone : skeleton.bones) {
        slot_order.push_back(bone.name);
    }
    JCResult<JcRig> rig = jc_build_humanoid_rig(skeleton, slot_order);
    if (!rig.has_value()) {
        return JCResult<ParsedCharacterRig>::err(std::move(rig.error()));
    }

    // jc_build_humanoid_rig may infer anatomical parents for names on the
    // humanoid slot table (native). The skinned mesh must deform exactly the
    // Skeleton3D that build_skeleton builds from the decoded parents, so the
    // seam overrides every rig parent back to the decoded SKL link (the bind
    // pose must equal the Skeleton3D rest hierarchy). Decoded parents always
    // reference earlier bones, so the parent name is in the slot order.
    for (std::size_t i = 0; i < rig.value().bones.size(); ++i) {
        JcRigBone &rig_bone = rig.value().bones[i];
        const std::int32_t decoded_parent = skeleton.bones[i].parent;
        if (decoded_parent < 0) {
            rig_bone.parent = -1;
        } else {
            const std::string &parent_name =
                skeleton.bones[static_cast<std::size_t>(decoded_parent)].name;
            for (std::size_t j = 0; j < rig.value().bones.size(); ++j) {
                if (rig.value().bones[j].name == parent_name) {
                    rig_bone.parent = static_cast<std::int32_t>(j);
                    break;
                }
            }
        }
        rig_bone.parent_inferred = false;
    }
    ParsedCharacterRig out;
    out.skeleton = std::move(parsed.value());
    out.rig = std::move(rig.value());
    return JCResult<ParsedCharacterRig>::ok(std::move(out));
}

// Canonical FNV-1a 64 constants; the combine folds each surface's
// jc_skin_mesh_hash into one deterministic top-level hash (native combine).
constexpr std::uint64_t kFnvOffset64 = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvPrime64 = 0x00000100000001b3ULL;

std::uint64_t fnv_combine(std::uint64_t seed, std::uint64_t value) noexcept {
    std::uint64_t hash = seed ^ kFnvOffset64;
    for (std::size_t byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xffULL;
        hash *= kFnvPrime64;
    }
    return hash;
}

} // namespace

JCResult<JcRig> jc_character_rig(std::span<const std::uint8_t> bytes, std::string_view source) {
    JCResult<ParsedCharacterRig> parsed = parse_character_rig(bytes, source);
    if (!parsed.has_value()) {
        return JCResult<JcRig>::err(std::move(parsed.error()));
    }
    return JCResult<JcRig>::ok(std::move(parsed.value().rig));
}

JCResult<JCCharacterSkinning> jc_character_skinning(std::span<const std::uint8_t> bytes_skl,
                                                    std::span<const std::uint8_t> bytes_rbm,
                                                    std::string_view source) {
    JCResult<ParsedCharacterRig> parsed = parse_character_rig(bytes_skl, source);
    if (!parsed.has_value()) {
        return JCResult<JCCharacterSkinning>::err(std::move(parsed.error()));
    }
    const Skeleton &skeleton = parsed.value().skeleton;
    const JcRig &rig = parsed.value().rig;

    JCCharacterSkinning out;
    out.rig = rig;
    out.bone_names.reserve(rig.bones.size());
    for (const JcRigBone &bone : rig.bones) {
        out.bone_names.push_back(bone.name);
    }

    // RBMDL: an empty payload is a structured skip (no mesh requested), and
    // a parsed RBMDL without a skinned material is the same skip — the
    // missing skin stream keeps the existing JCMeshBridge skip behavior.
    RbmModel model;
    if (bytes_rbm.empty()) {
        out.skipped = true;
        out.skip_reason = "no RBMDL payload provided";
    } else {
        RbmParseOptions options;
        options.allow_skinned_bind_pose = true;
        JCResult<RbmModel> parsed_rbm = jc_parse_rbm(bytes_rbm, source, options);
        if (!parsed_rbm.has_value()) {
            return JCResult<JCCharacterSkinning>::err(std::move(parsed_rbm.error()));
        }
        model = std::move(parsed_rbm.value());
    }

    // The bind pose: an empty clip with the default Bind translation mode
    // samples identity rotations and the decoded bind translations (the
    // §3.3 bind globals are translation-only by construction). Duration 0
    // keeps time 0 unwrapped.
    AnimationClip bind_clip;
    JcSkinPoseOptions pose_options;
    pose_options.time = 0.0f;
    JCResult<JcSkinPose> pose = jc_sample_skin_pose(rig, bind_clip, pose_options);
    if (!pose.has_value()) {
        return JCResult<JCCharacterSkinning>::err(std::move(pose.error()));
    }
    out.pose_hash = jc_skin_pose_hash(pose.value());

    // The inverse binds: jc_mat4_inverse of the bind globals, in rig (= the
    // skeleton record) order. These are the Godot Skin bind poses; the SKL's
    // stored inverse-bind payload is deliberately not used (its
    // row/column-major convention is not established by the docs).
    out.inverse_binds.resize(pose.value().bones.size());
    for (std::size_t i = 0; i < pose.value().bones.size(); ++i) {
        JCResult<JcMat4> inverse = jc_mat4_inverse(pose.value().bones[i].bind_global);
        if (!inverse.has_value()) {
            return JCResult<JCCharacterSkinning>::err(std::move(inverse.error()));
        }
        out.inverse_binds[i] = inverse.value().m;
    }

    // Skinned vertices per skinned material (the sim/pure side): the §3.3
    // formula through jc_skin_mesh at the bind pose, uniform scale 1.
    bool any_skinned = false;
    out.mesh_hash = kFnvOffset64;
    for (const RbmMaterial &material : model.materials) {
        if (!material.layout.skinned || material.skin.empty()) {
            continue; // missing skin stream on a non-skinned material: skip
        }
        JcSkinMeshOptions mesh_options;
        mesh_options.uniform_scale = 1.0f;
        JCResult<JcSkinnedMesh> skinned =
            jc_skin_mesh(pose.value(), rig, skeleton, material.skin, material.positions,
                         material.normals, mesh_options);
        if (!skinned.has_value()) {
            return JCResult<JCCharacterSkinning>::err(std::move(skinned.error()));
        }
        JCCharacterSkinSurface surface;
        surface.material_name = material.name;
        // jc_skin_mesh outputs JcVec3 positions/normals; the seam keeps the
        // SoA float layout the Godot arrays consume.
        surface.positions.reserve(skinned.value().positions.size() * 3);
        for (const JcVec3 &point : skinned.value().positions) {
            surface.positions.push_back(point.x);
            surface.positions.push_back(point.y);
            surface.positions.push_back(point.z);
        }
        if (!skinned.value().normals.empty()) {
            surface.normals.reserve(skinned.value().normals.size() * 3);
            for (const JcVec3 &direction : skinned.value().normals) {
                surface.normals.push_back(direction.x);
                surface.normals.push_back(direction.y);
                surface.normals.push_back(direction.z);
            }
        }
        surface.uvs = material.uvs;
        surface.indices = material.indices;
        surface.influences = material.skin;
        surface.vertex_count = material.vertex_count;
        surface.index_count = static_cast<std::uint32_t>(material.indices.size());
        surface.mesh_hash = jc_skin_mesh_hash(skinned.value());
        out.mesh_hash = fnv_combine(out.mesh_hash, surface.mesh_hash);
        out.remapped = out.remapped || skinned.value().remapped;
        any_skinned = true;
        out.surfaces.push_back(std::move(surface));
    }
    if (bytes_rbm.empty()) {
        out.skipped = true;
        out.skip_reason = "no RBMDL payload provided";
    } else if (!any_skinned) {
        out.skipped = true;
        out.skip_reason = "RBM decoded no skinned material";
    }
    out.provenance = JCProvenance::decoded;
    out.remap_provenance = out.remapped ? JCProvenance::native : JCProvenance::decoded;
    return JCResult<JCCharacterSkinning>::ok(std::move(out));
}

JCResult<JCCharacterSeekSample> jc_character_seek(const JcRig &rig, const AnimationClip &clip,
                                                  float time, JcBoneTranslationMode mode) {
    JcSkinPoseOptions options;
    options.time = time;
    options.translation_mode = mode;
    JCResult<JcSkinPose> pose = jc_sample_skin_pose(rig, clip, options);
    if (!pose.has_value()) {
        return JCResult<JCCharacterSeekSample>::err(std::move(pose.error()));
    }
    JCCharacterSeekSample sample;
    sample.pose = std::move(pose.value());
    sample.pose_hash = jc_skin_pose_hash(sample.pose);
    sample.time = time;
    return JCResult<JCCharacterSeekSample>::ok(std::move(sample));
}

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing bridge: maps the pure intermediate onto Skeleton3D / Animation
// resources. No pure-domain type appears above this line beyond the seam
// functions themselves.
// ---------------------------------------------------------------------------

namespace godot {

namespace {

// Keep the pure-seam names unqualified in this translation unit only.
using just_godot::AnimationClip;
using just_godot::AnimationRotationKey;
using just_godot::AnimationTrack;
using just_godot::AnimationTranslationKey;
using just_godot::jc_character_animation;
using just_godot::jc_character_seek;
using just_godot::jc_character_skeleton;
using just_godot::jc_character_skinning;
using just_godot::JCCharacterAnimation;
using just_godot::JCCharacterAnimationTrack;
using just_godot::JCCharacterBone;
using just_godot::JCCharacterSkeleton;
using just_godot::JCCharacterSkinning;
using just_godot::JCCharacterSkinSurface;
using just_godot::JCError;
using just_godot::JCResult;
using just_godot::JcSkinPoseOptions;
using just_godot::RbmSkinInfluence;

String string_from_view(std::string_view view) {
    return String(std::string(view).c_str());
}

// The structured error as a Dictionary with exactly the shared bridge error
// shape ({code, source, offset, reason, formatted}).
Dictionary error_to_dictionary(const JCError &error) {
    Dictionary error_info;
    error_info["code"] = string_from_view(just_godot::jc_error_code_name(error.code));
    error_info["source"] = string_from_view(error.source);
    error_info["offset"] = static_cast<int64_t>(error.offset);
    error_info["reason"] = string_from_view(error.reason);
    error_info["formatted"] = string_from_view(error.format());
    return error_info;
}

Dictionary structured_error(const std::string &reason, const std::string &source = "character") {
    JCError error;
    error.code = just_godot::JCErrorCode::invalid_argument;
    error.source = source;
    error.offset = 0;
    error.reason = reason;
    return error_to_dictionary(error);
}

// jc_mat4 (column-major, translation in m[12..14]) -> Godot Transform3D.
// The Basis constructor takes the three axis VECTORS, which are the columns
// of the rotation part — exactly the JcMat4 column-major triples.
Transform3D transform_from_mat4(const std::array<float, 16> &m) {
    Basis basis(Vector3(m[0], m[1], m[2]), Vector3(m[4], m[5], m[6]), Vector3(m[8], m[9], m[10]));
    return Transform3D(basis, Vector3(m[12], m[13], m[14]));
}

// The shared Skeleton3D build step of build_skeleton and build_character.
// Returns null (with `error_out` filled) only when Skeleton3D rejected a
// name the seam already validated — unreachable today, guarded for future
// engine changes. The node is caller-owned (memnew; no parent attached).
Skeleton3D *build_skeleton_node(const JCCharacterSkeleton &character, Dictionary &error_out) {
    Skeleton3D *skeleton = memnew(Skeleton3D);
    for (const JCCharacterBone &bone : character.bones) {
        const int32_t index = skeleton->add_bone(String(bone.name.c_str()));
        if (index < 0) {
            // Unreachable: the seam rejected every name Skeleton3D cannot
            // represent. The guard only keeps a future engine change from
            // writing past the bone list.
            JCError error;
            error.code = just_godot::JCErrorCode::unknown;
            error.source = "SKL";
            error.offset = 0;
            error.reason = "Skeleton3D rejected the validated bone name \"" + bone.name + "\"";
            error_out = error_to_dictionary(error);
            return nullptr;
        }
        if (bone.parent >= 0) {
            // The SKL reader guarantees the parent references an earlier
            // bone, so the parent already exists in the skeleton.
            skeleton->set_bone_parent(index, bone.parent);
        }
        // Rest pose: translation-only, identity basis (docs/decoding-
        // reference.md section 3.3 bind globals are translation-only; the
        // inverse-bind matrix stays on the seam for the skinning step).
        const Transform3D rest(Basis(), Vector3(bone.bind_translation[0], bone.bind_translation[1],
                                                bone.bind_translation[2]));
        skeleton->set_bone_rest(index, rest);
    }
    return skeleton;
}

// The shared Animation build step of build_animation and build_character:
// one TYPE_ROTATION_3D / TYPE_POSITION_3D track pair per ANIM track with
// path ":" + track name, length = duration, linear looping. Never null.
Ref<Animation> build_animation_resource(const JCCharacterAnimation &character,
                                        int64_t *track_count) {
    Ref<Animation> animation;
    animation.instantiate();
    int64_t tracks = 0;
    for (const JCCharacterAnimationTrack &track : character.tracks) {
        const NodePath path(String(track.path.c_str()));
        if (!track.rotations.empty()) {
            const int32_t index = animation->add_track(Animation::TYPE_ROTATION_3D);
            animation->track_set_path(index, path);
            for (const AnimationRotationKey &key : track.rotations) {
                // Quaternion component order x, y, z, w matches the ANIM
                // stored order (anim_reader.hpp); times are exact f16 values.
                animation->rotation_track_insert_key(
                    index, static_cast<double>(key.time),
                    Quaternion(key.quaternion[0], key.quaternion[1], key.quaternion[2],
                               key.quaternion[3]));
            }
            ++tracks;
        }
        if (!track.translations.empty()) {
            const int32_t index = animation->add_track(Animation::TYPE_POSITION_3D);
            animation->track_set_path(index, path);
            for (const AnimationTranslationKey &key : track.translations) {
                animation->position_track_insert_key(
                    index, static_cast<double>(key.time),
                    Vector3(key.translation[0], key.translation[1], key.translation[2]));
            }
            ++tracks;
        }
    }
    // Docs section 3.2: the duration is the loop duration; linear looping
    // matches the ANIM v2 timeline. Interpolation stays at the Godot
    // defaults (the nlerp sampling rule belongs to the runtime pose sampler).
    animation->set_length(character.duration);
    animation->set_loop_mode(Animation::LOOP_LINEAR);
    if (track_count != nullptr) {
        *track_count = tracks;
    }
    return animation;
}

// One surface of the skinned ArrayMesh: the jc_skinning vertex positions as
// Godot arrays, plus the skin arrays (four global bone indices + four
// normalized weights per vertex, the same policy as mesh_bridge's
// fill_skin_arrays) and a StandardMaterial3D fallback (jc_skinned.gdshader
// wiring is W3.4/W2.8; no shader is edited here).
void fill_skinned_surface(ArrayMesh &mesh, const JCCharacterSkinSurface &surface) {
    Array arrays;
    arrays.resize(Mesh::ARRAY_MAX);
    const int64_t count = static_cast<int64_t>(surface.vertex_count);
    PackedVector3Array vertices;
    vertices.resize(count);
    for (int64_t i = 0; i < count; ++i) {
        vertices[i] = Vector3(surface.positions[static_cast<std::size_t>(i) * 3 + 0],
                              surface.positions[static_cast<std::size_t>(i) * 3 + 1],
                              surface.positions[static_cast<std::size_t>(i) * 3 + 2]);
    }
    arrays[Mesh::ARRAY_VERTEX] = vertices;
    if (surface.normals.size() == surface.positions.size()) {
        PackedVector3Array normals;
        normals.resize(count);
        for (int64_t i = 0; i < count; ++i) {
            normals[i] = Vector3(surface.normals[static_cast<std::size_t>(i) * 3 + 0],
                                 surface.normals[static_cast<std::size_t>(i) * 3 + 1],
                                 surface.normals[static_cast<std::size_t>(i) * 3 + 2]);
        }
        arrays[Mesh::ARRAY_NORMAL] = normals;
    }
    if (!surface.uvs.empty()) {
        PackedVector2Array uvs;
        uvs.resize(count);
        for (int64_t i = 0; i < count; ++i) {
            uvs[i] = Vector2(surface.uvs[static_cast<std::size_t>(i) * 2 + 0],
                             surface.uvs[static_cast<std::size_t>(i) * 2 + 1]);
        }
        arrays[Mesh::ARRAY_TEX_UV] = uvs;
    }
    if (!surface.influences.empty()) {
        PackedInt32Array bones;
        PackedFloat32Array weights;
        bones.resize(count * 4);
        weights.resize(count * 4);
        for (int64_t i = 0; i < count; ++i) {
            const RbmSkinInfluence &influence = surface.influences[static_cast<std::size_t>(i)];
            for (std::size_t slot = 0; slot < 4; ++slot) {
                const int64_t base = i * 4 + static_cast<int64_t>(slot);
                bones[base] = static_cast<int32_t>(influence.bone[slot]);
                weights[base] = influence.normalized_weight[slot];
            }
        }
        arrays[Mesh::ARRAY_BONES] = bones;
        arrays[Mesh::ARRAY_WEIGHTS] = weights;
    }
    PackedInt32Array indices;
    indices.resize(static_cast<int64_t>(surface.indices.size()));
    for (int64_t i = 0; i < indices.size(); ++i) {
        indices[i] = static_cast<int32_t>(surface.indices[static_cast<std::size_t>(i)]);
    }
    arrays[Mesh::ARRAY_INDEX] = indices;

    const int32_t surface_index = mesh.get_surface_count();
    mesh.add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
    Ref<StandardMaterial3D> material;
    material.instantiate();
    mesh.surface_set_material(surface_index, material);
}

// The report Dictionary of build_character: provenance labels, counts,
// hashes and per-clip facts.
Dictionary
build_character_report(const JCCharacterSkinning &skinning,
                       const std::vector<std::pair<std::string, JCCharacterAnimation>> &clips) {
    Dictionary provenance;
    provenance["skeleton"] = String("decoded");
    provenance["animation"] = String("decoded");
    // The §2.2 skin stream and the §3.3 skinning formulas are shipped
    // evidence; the inverse binds come from the decoded SKL bind
    // translations through those formulas.
    provenance["skin_stream"] = String("decoded");
    provenance["skinning_formulas"] = String("decoded");
    provenance["skin_bind_poses"] = String("decoded");
    // Native mapping / policy layers (documented in the header):
    provenance["skin_bone_remap"] =
        string_from_view(just_godot::jc_provenance_name(skinning.remap_provenance));
    provenance["godot_mapping"] = String("native");
    provenance["playback_wiring"] = String("native");
    provenance["root_motion_integration"] = String("native");
    // ANIM v2 carries no loop flag (anim_reader.hpp); the looping timeline
    // is format evidence (docs 3.2), the linear loop choice is native.
    provenance["clip_loop_mode"] = String("native");

    Dictionary report;
    report["provenance"] = provenance;
    report["bone_count"] = static_cast<int64_t>(skinning.bone_names.size());
    report["clip_count"] = static_cast<int64_t>(clips.size());
    PackedStringArray clip_names;
    PackedFloat64Array clip_durations;
    for (const auto &clip : clips) {
        clip_names.push_back(String(clip.first.c_str()));
        clip_durations.push_back(static_cast<double>(clip.second.duration));
    }
    report["clip_names"] = clip_names;
    report["clip_durations"] = clip_durations;
    report["clip_loop_mode"] = String("linear");
    report["clip_loop_provenance"] =
        String("native: ANIM v2 carries no loop flag; the looping timeline is format "
               "evidence (docs/decoding-reference.md section 3.2)");
    report["skinned_disposition"] = skinning.skipped ? String("skipped") : String("built");
    report["skipped_reason"] = string_from_view(skinning.skip_reason);
    int64_t vertex_count = 0;
    int64_t index_count = 0;
    PackedInt64Array surface_hashes;
    for (const JCCharacterSkinSurface &surface : skinning.surfaces) {
        vertex_count += static_cast<int64_t>(surface.vertex_count);
        index_count += static_cast<int64_t>(surface.index_count);
        surface_hashes.push_back(static_cast<int64_t>(surface.mesh_hash));
    }
    report["surface_count"] = static_cast<int64_t>(skinning.surfaces.size());
    report["skinned_vertex_count"] = vertex_count;
    report["skinned_index_count"] = index_count;
    report["skin_bind_count"] = static_cast<int64_t>(skinning.inverse_binds.size());
    report["remapped"] = skinning.remapped;
    report["remap_provenance"] =
        string_from_view(just_godot::jc_provenance_name(skinning.remap_provenance));
    report["pose_hash"] = static_cast<int64_t>(skinning.pose_hash);
    report["surface_hashes"] = surface_hashes;
    report["mesh_hash"] = static_cast<int64_t>(skinning.mesh_hash);
    return report;
}

} // namespace

void JCCharacterBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("build_skeleton", "bytes"), &JCCharacterBridge::build_skeleton);
    ClassDB::bind_method(D_METHOD("build_animation", "bytes"), &JCCharacterBridge::build_animation);
    ClassDB::bind_method(D_METHOD("build_character", "bytes_skl", "clips", "bytes_rbm_skinned"),
                         &JCCharacterBridge::build_character);
    ClassDB::bind_method(D_METHOD("play", "clip_name"), &JCCharacterBridge::play);
    ClassDB::bind_method(D_METHOD("stop"), &JCCharacterBridge::stop);
    ClassDB::bind_method(D_METHOD("pause"), &JCCharacterBridge::pause);
    ClassDB::bind_method(D_METHOD("advance", "delta"), &JCCharacterBridge::advance);
    ClassDB::bind_method(D_METHOD("seek", "seconds"), &JCCharacterBridge::seek);
    ClassDB::bind_method(D_METHOD("playback_position"), &JCCharacterBridge::playback_position);
    ClassDB::bind_method(D_METHOD("root_motion", "clip_name", "seconds"),
                         &JCCharacterBridge::root_motion);
}

Dictionary JCCharacterBridge::build_skeleton(const PackedByteArray &bytes) {
    const std::span<const std::uint8_t> input =
        bytes.size() > 0
            ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
            : std::span<const std::uint8_t>{};

    Dictionary result;
    result["skeleton"] = Variant();
    result["bone_count"] = static_cast<int64_t>(0);
    result["disposition"] = String("error");
    result["error"] = Dictionary();

    const JCResult<JCCharacterSkeleton> parsed = jc_character_skeleton(input);
    if (!parsed.has_value()) {
        // Structured jc_parse_skeleton (or bone-name) failure; never a crash.
        result["error"] = error_to_dictionary(parsed.error());
        return result;
    }

    const JCCharacterSkeleton &character = parsed.value();
    // Skeleton3D is a Node, not a RefCounted resource: godot-cpp creates it
    // with memnew and the caller takes ownership (add it to the scene tree or
    // free() it), the same contract as the world assembler's node builders.
    Dictionary error;
    Skeleton3D *skeleton = build_skeleton_node(character, error);
    if (skeleton == nullptr) {
        // Unreachable today (see build_skeleton_node); structured, no crash.
        result["error"] = error;
        return result;
    }

    // The Variant wraps the raw Node pointer; Godot Object semantics mean
    // nobody frees it automatically — the caller owns it (see above).
    result["skeleton"] = skeleton;
    result["bone_count"] = static_cast<int64_t>(character.bones.size());
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::build_animation(const PackedByteArray &bytes) {
    const std::span<const std::uint8_t> input =
        bytes.size() > 0
            ? std::span<const std::uint8_t>(bytes.ptr(), static_cast<std::size_t>(bytes.size()))
            : std::span<const std::uint8_t>{};

    Dictionary result;
    result["animation"] = Variant();
    result["track_count"] = static_cast<int64_t>(0);
    result["duration"] = 0.0;
    result["disposition"] = String("error");
    result["error"] = Dictionary();

    const JCResult<JCCharacterAnimation> parsed = jc_character_animation(input);
    if (!parsed.has_value()) {
        // Structured jc_parse_anim_clip failure; never a crash.
        result["error"] = error_to_dictionary(parsed.error());
        return result;
    }

    const JCCharacterAnimation &character = parsed.value();
    int64_t track_count = 0;
    const Ref<Animation> animation = build_animation_resource(character, &track_count);

    result["animation"] = animation;
    result["track_count"] = track_count;
    result["duration"] = static_cast<double>(character.duration);
    result["disposition"] = String("ok");
    return result;
}

// ---------------------------------------------------------------------------
// W3.1 + W3.2: the whole-character build and the playback passthroughs.
// ---------------------------------------------------------------------------

Dictionary JCCharacterBridge::build_character(const PackedByteArray &bytes_skl, const Array &clips,
                                              const PackedByteArray &bytes_rbm_skinned) {
    const std::span<const std::uint8_t> skl_span =
        bytes_skl.size() > 0 ? std::span<const std::uint8_t>(
                                   bytes_skl.ptr(), static_cast<std::size_t>(bytes_skl.size()))
                             : std::span<const std::uint8_t>{};
    const std::span<const std::uint8_t> rbm_span =
        bytes_rbm_skinned.size() > 0
            ? std::span<const std::uint8_t>(bytes_rbm_skinned.ptr(),
                                            static_cast<std::size_t>(bytes_rbm_skinned.size()))
            : std::span<const std::uint8_t>{};

    Dictionary result;
    result["skeleton"] = Variant();
    result["player"] = Variant();
    result["skinned"] = Variant();
    result["skin"] = Variant();
    result["animations"] = PackedStringArray();
    result["report"] = Dictionary();
    result["disposition"] = String("error");
    result["error"] = Dictionary();

    // Every parse step runs before any node is created: a malformed input
    // never leaves partial nodes behind.
    const JCResult<JCCharacterSkeleton> character = jc_character_skeleton(skl_span);
    if (!character.has_value()) {
        result["error"] = error_to_dictionary(character.error());
        return result;
    }

    // Clips: Array of {"name": String, "bytes": PackedByteArray}. ANIM v2
    // carries no clip name, so the caller names each clip; names must be
    // non-empty and unique.
    std::vector<std::pair<std::string, JCCharacterAnimation>> parsed_clips;
    for (int64_t i = 0; i < clips.size(); ++i) {
        const Variant entry = clips[static_cast<int>(i)];
        if (entry.get_type() != Variant::DICTIONARY) {
            result["error"] = structured_error(
                "clip entry " + std::to_string(i) +
                " must be a Dictionary with \"name\" (String) and \"bytes\" (PackedByteArray)");
            return result;
        }
        const Dictionary spec = entry;
        if (!spec.has("name") || !spec.has("bytes")) {
            result["error"] = structured_error(
                "clip entry " + std::to_string(i) +
                " must be a Dictionary with \"name\" (String) and \"bytes\" (PackedByteArray)");
            return result;
        }
        const String clip_name = spec["name"];
        if (clip_name.is_empty()) {
            result["error"] =
                structured_error("clip entry " + std::to_string(i) + " has an empty name");
            return result;
        }
        for (const auto &seen : parsed_clips) {
            if (seen.first == clip_name.utf8().get_data()) {
                result["error"] = structured_error("duplicate clip name \"" +
                                                   std::string(clip_name.utf8().get_data()) + "\"");
                return result;
            }
        }
        const PackedByteArray clip_bytes = spec["bytes"];
        const std::span<const std::uint8_t> clip_span =
            clip_bytes.size() > 0
                ? std::span<const std::uint8_t>(clip_bytes.ptr(),
                                                static_cast<std::size_t>(clip_bytes.size()))
                : std::span<const std::uint8_t>{};
        JCResult<JCCharacterAnimation> parsed_clip =
            jc_character_animation(clip_span, clip_name.utf8().get_data());
        if (!parsed_clip.has_value()) {
            result["error"] = error_to_dictionary(parsed_clip.error());
            return result;
        }
        parsed_clips.emplace_back(std::string(clip_name.utf8().get_data()),
                                  std::move(parsed_clip.value()));
    }

    // The skinned intermediate: inverse binds + skinned vertices, all pure
    // jc_skinning output. An empty RBMDL payload or a non-skinned RBMDL is a
    // structured skip (report.skinned_disposition == "skipped"), not an
    // error; a malformed RBMDL is a structured error.
    const JCResult<JCCharacterSkinning> skinning = jc_character_skinning(skl_span, rbm_span, "SKL");
    if (!skinning.has_value()) {
        result["error"] = error_to_dictionary(skinning.error());
        return result;
    }

    // --- Node construction (main thread; all parses succeeded) --------------
    Dictionary node_error;
    Skeleton3D *skeleton = build_skeleton_node(character.value(), node_error);
    if (skeleton == nullptr) {
        result["error"] = node_error;
        return result; // unreachable today; structured, no crash
    }

    // The AnimationPlayer is a child of the Skeleton3D, so the AnimationMixer
    // root node (default "..") resolves the ":bone" track paths against it,
    // and freeing the skeleton frees the player. Playback is MANUAL: the
    // only thing that advances the cursor is advance(delta) driven from
    // game_root's fixed simulation tick (120 Hz contract — no wall clock,
    // no internal timing; speed_scale stays 1.0).
    AnimationPlayer *player = memnew(AnimationPlayer);
    skeleton->add_child(player);
    player->set_callback_mode_process(AnimationMixer::ANIMATION_CALLBACK_MODE_PROCESS_MANUAL);
    player->set_speed_scale(1.0); // the fixed-delta contract; never scaled
    Ref<AnimationLibrary> library;
    library.instantiate();
    PackedStringArray animation_names;
    for (const auto &clip : parsed_clips) {
        int64_t clip_track_count = 0;
        const Ref<Animation> animation = build_animation_resource(clip.second, &clip_track_count);
        library->add_animation(StringName(clip.first.c_str()), animation);
        animation_names.push_back(String(clip.first.c_str()));
    }
    player->add_animation_library(StringName(""), library);

    // The skinned node: one ArrayMesh surface per decoded skinned material,
    // a Skin with one named bind per skeleton bone (inverse-bind poses from
    // jc_skinning), bound through MeshInstance3D.skeleton = ".." (the
    // MeshInstance3D is a child of the Skeleton3D, which owns it).
    MeshInstance3D *mesh_instance = nullptr;
    Ref<Skin> skin;
    if (!skinning.value().skipped) {
        skin.instantiate();
        skin->set_bind_count(static_cast<int32_t>(skinning.value().inverse_binds.size()));
        for (std::size_t i = 0; i < skinning.value().inverse_binds.size(); ++i) {
            skin->set_bind_pose(static_cast<int32_t>(i),
                                transform_from_mat4(skinning.value().inverse_binds[i]));
            // Binds resolve by NAME (docs section 3.1: remapping is by bone
            // name, never slot position); one bind per skeleton bone in
            // record order makes the bind index equal the skeleton index the
            // surface skin arrays reference.
            skin->set_bind_name(static_cast<int32_t>(i),
                                StringName(skinning.value().bone_names[i].c_str()));
        }
        Ref<ArrayMesh> mesh;
        mesh.instantiate();
        for (const JCCharacterSkinSurface &surface : skinning.value().surfaces) {
            fill_skinned_surface(*mesh.ptr(), surface);
        }
        mesh_instance = memnew(MeshInstance3D);
        skeleton->add_child(mesh_instance);
        mesh_instance->set_mesh(mesh);
        mesh_instance->set_skin(skin);
        // The Godot 4 skinning seam: the NodePath points at the Skeleton3D
        // (the MeshInstance3D's parent) and the Skin resource carries the
        // inverse-bind poses (docs header: the Godot 4.4 API).
        mesh_instance->set_skeleton_path(NodePath(".."));
    }

    // Cache the playback target for the passthroughs (the bridge keeps only
    // the last build_character, the JCActorBridge statefulness pattern).
    player_id_ = player->get_instance_id();
    rig_ = skinning.value().rig;
    clips_.clear();
    for (const auto &clip : parsed_clips) {
        // Convert the seam intermediate back to the reader clip type the
        // pure seek path samples (name + keys are preserved verbatim).
        just_godot::AnimationClip clip_data;
        clip_data.duration = clip.second.duration;
        clip_data.provenance = clip.second.provenance;
        for (const JCCharacterAnimationTrack &track : clip.second.tracks) {
            just_godot::AnimationTrack reader_track;
            reader_track.name = track.name;
            reader_track.rotations = track.rotations;
            reader_track.translations = track.translations;
            clip_data.tracks.push_back(std::move(reader_track));
        }
        clips_.emplace_back(clip.first, std::move(clip_data));
    }
    root_bone_name_ =
        character.value().bones.empty() ? std::string() : character.value().bones.front().name;

    result["skeleton"] = skeleton;
    result["player"] = player;
    if (mesh_instance != nullptr) {
        result["skinned"] = mesh_instance;
        result["skin"] = skin;
    }
    result["animations"] = animation_names;
    result["report"] = build_character_report(skinning.value(), parsed_clips);
    result["disposition"] = String("ok");
    return result;
}

// Resolves the cached playback target through its ObjectID: the caller owns
// the Skeleton3D and may free it (which frees the player child), so the raw
// pointer is never cached — a freed target reads as null, never dangling.
AnimationPlayer *JCCharacterBridge::cached_player() const {
    if (player_id_ == 0) {
        return nullptr;
    }
    Object *instance = UtilityFunctions::instance_from_id(player_id_);
    if (instance == nullptr) {
        return nullptr;
    }
    return Object::cast_to<AnimationPlayer>(instance);
}

Dictionary JCCharacterBridge::play(const String &clip_name) {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    const StringName name(clip_name);
    if (!player->has_animation(name)) {
        result["error"] = structured_error(
            "unknown clip \"" + std::string(clip_name.utf8().get_data()) + "\"", "animation");
        return result;
    }
    player->play(name);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::stop() {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    player->stop(false);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::pause() {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    player->pause();
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::advance(double delta) {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    if (!std::isfinite(delta) || delta < 0.0) {
        result["error"] =
            structured_error("advance delta must be finite and >= 0 (the fixed simulation "
                             "delta drives playback; got " +
                             std::to_string(delta) + ")");
        return result;
    }
    player->advance(delta);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::seek(double seconds) {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    if (!std::isfinite(seconds) || seconds < 0.0) {
        result["error"] = structured_error("seek seconds must be finite and >= 0 (got " +
                                           std::to_string(seconds) + ")");
        return result;
    }
    // update = true: the pose applies immediately, so seek(t) is the
    // deterministic cursor seam (seek(t) -> fixed pose, no wall clock).
    player->seek(seconds, true);
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::playback_position() const {
    Dictionary result;
    result["disposition"] = String("error");
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    result["position"] = player->get_current_animation_position();
    result["disposition"] = String("ok");
    return result;
}

Dictionary JCCharacterBridge::root_motion(const String &clip_name, double seconds) {
    Dictionary result;
    result["disposition"] = String("error");
    result["translation"] = Vector3(0.0, 0.0, 0.0);
    result["present"] = false;
    result["time"] = seconds;
    result["error"] = Dictionary();
    AnimationPlayer *player = cached_player();
    if (player == nullptr) {
        result["error"] = structured_error(
            "no live playback target: call build_character first (a freed character "
            "skeleton invalidates the cached player)");
        return result;
    }
    const std::string name = clip_name.utf8().get_data();
    const AnimationClip *clip = nullptr;
    for (const auto &cached : clips_) {
        if (cached.first == name) {
            clip = &cached.second;
            break;
        }
    }
    if (clip == nullptr) {
        result["error"] = structured_error("unknown clip \"" + name + "\"", "animation");
        return result;
    }
    if (!std::isfinite(seconds) || seconds < 0.0) {
        result["error"] = structured_error("root motion seconds must be finite and >= 0 (got " +
                                           std::to_string(seconds) + ")");
        return result;
    }
    // TravelFrame sampling (docs section 3.3): the root bone samples its
    // translation track with root-motion fitting; the visual root rotation
    // stays suppressed. Time wraps into [0, duration) for a positive
    // duration, matching the Godot linear loop at the cursor boundary.
    JcSkinPoseOptions options;
    options.time = static_cast<float>(seconds);
    options.travel_frame = true;
    const JCResult<just_godot::JcSkinPose> pose =
        just_godot::jc_sample_skin_pose(rig_, *clip, options);
    if (!pose.has_value()) {
        result["error"] = error_to_dictionary(pose.error());
        return result;
    }
    // present: the clip carries a track for the skeleton's root bone name.
    bool present = false;
    for (const just_godot::AnimationTrack &track : clip->tracks) {
        if (track.name == root_bone_name_) {
            present = true;
            break;
        }
    }
    result["present"] = present;
    result["translation"] =
        Vector3(pose.value().travel.translation.x, pose.value().travel.translation.y,
                pose.value().travel.translation.z);
    result["disposition"] = String("ok");
    return result;
}

} // namespace godot
