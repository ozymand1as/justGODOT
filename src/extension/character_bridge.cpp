#include "extension/character_bridge.hpp"

#include <godot_cpp/classes/animation.hpp>
#include <godot_cpp/classes/skeleton3d.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/basis.hpp>
#include <godot_cpp/variant/node_path.hpp>
#include <godot_cpp/variant/quaternion.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/vector3.hpp>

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

} // namespace just_godot

// ---------------------------------------------------------------------------
// Godot-facing bridge: maps the pure intermediate onto Skeleton3D / Animation
// resources. No pure-domain type appears above this line beyond the seam
// functions themselves.
// ---------------------------------------------------------------------------

namespace godot {

namespace {

// Keep the pure-seam names unqualified in this translation unit only.
using just_godot::jc_character_animation;
using just_godot::jc_character_skeleton;
using just_godot::JCCharacterAnimation;
using just_godot::JCCharacterBone;
using just_godot::JCCharacterSkeleton;
using just_godot::JCError;
using just_godot::JCResult;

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

} // namespace

void JCCharacterBridge::_bind_methods() {
    ClassDB::bind_method(D_METHOD("build_skeleton", "bytes"), &JCCharacterBridge::build_skeleton);
    ClassDB::bind_method(D_METHOD("build_animation", "bytes"), &JCCharacterBridge::build_animation);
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
            result["error"] = error_to_dictionary(error);
            return result;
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
    Ref<Animation> animation;
    animation.instantiate();
    int64_t track_count = 0;
    for (const just_godot::JCCharacterAnimationTrack &track : character.tracks) {
        const NodePath path(String(track.path.c_str()));
        if (!track.rotations.empty()) {
            const int32_t index = animation->add_track(Animation::TYPE_ROTATION_3D);
            animation->track_set_path(index, path);
            for (const just_godot::AnimationRotationKey &key : track.rotations) {
                // Quaternion component order x, y, z, w matches the ANIM
                // stored order (anim_reader.hpp); times are exact f16 values.
                animation->rotation_track_insert_key(
                    index, static_cast<double>(key.time),
                    Quaternion(key.quaternion[0], key.quaternion[1], key.quaternion[2],
                               key.quaternion[3]));
            }
            ++track_count;
        }
        if (!track.translations.empty()) {
            const int32_t index = animation->add_track(Animation::TYPE_POSITION_3D);
            animation->track_set_path(index, path);
            for (const just_godot::AnimationTranslationKey &key : track.translations) {
                animation->position_track_insert_key(
                    index, static_cast<double>(key.time),
                    Vector3(key.translation[0], key.translation[1], key.translation[2]));
            }
            ++track_count;
        }
    }
    // Docs section 3.2: the duration is the loop duration; linear looping
    // matches the ANIM v2 timeline. Interpolation stays at the Godot
    // defaults (the nlerp sampling rule belongs to the runtime pose sampler).
    animation->set_length(character.duration);
    animation->set_loop_mode(Animation::LOOP_LINEAR);

    result["animation"] = animation;
    result["track_count"] = track_count;
    result["duration"] = static_cast<double>(character.duration);
    result["disposition"] = String("ok");
    return result;
}

} // namespace godot
