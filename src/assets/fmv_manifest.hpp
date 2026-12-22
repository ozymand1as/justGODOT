#pragma once

#include "core/jc_error.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace just_godot {

// ---------------------------------------------------------------------------
// FMV manifest + mission-clock timing — docs/next-steps.md step 10 (M11);
// docs/decoding-reference.md section 5.12 (FMV and Bink).
//
// Contract:
//  - Inputs: converted-movie facts for one source .bik — source path and
//    source content hash, frame width/height/count, authored fps as a
//    rational num/den (2997/100 for the M01 movies), the FULL audio-track
//    mapping (every source track index -> one output wav name, never
//    "first stream only"), the video + per-track output names/sizes/hashes
//    and the FFmpeg toolchain version. The mission-clock helpers take a
//    duration or a frame index plus fps rational and a wall_start PARAMETER;
//    they never read a wall clock themselves.
//  - Outputs: a validated, canonically hashed, JSON-serializable manifest;
//    mission-step counts and per-frame due wall times; a presentation cursor
//    that is structurally incapable of advancing mission state.
//  - Errors: jc_validate_fmv_manifest / jc_build_fmv_manifest /
//    jc_parse_fmv_manifest_json / jc_parse_fmv_manifest_hash are fallible and
//    return JCResult/JCError (invalid_argument or malformed) with a
//    structured reason. jc_fmv_manifest_canonical_hash, jc_mission_steps_for_
//    duration, jc_fmv_frame_due_wall_time and the cursor/clock advance
//    helpers are total.
//  - Provenance (docs/implementation-plan.md section 1.3): frame size/count,
//    authored fps and the audio-track list are DECODED facts about the source
//    .bik (Bink header / FFmpeg probe of the shipped bytes). The FFmpeg
//    version string, the container/codec choices and the hash scheme are
//    NATIVE tooling policy. Nothing here is oracle-measured.
//
// Determinism: fixed field order everywhere, length-prefixed complete
// strings in the hash, list order of audio_tracks is significant, no map
// iteration order, no wall clock, no randomness, no hidden globals. Identical
// inputs -> identical manifest, canonical hash and timing.
//
// Layering: this lives in src/assets (converted import-pipeline metadata, the
// same reason package_cache.cpp lives in the archive layer) and is engine-
// independent pure C++ — no Godot types — so CTest runs it headless. The
// Godot VideoStreamPlayer playback seam and the mission-runtime integration
// of the "decode never advances mission state" invariant are later
// increments; the pure functions and structs here are their contract.
// ---------------------------------------------------------------------------

// Schema version of the manifest + metadata.json layout. Bump only with a
// matching parser change; jc_validate_fmv_manifest and
// jc_parse_fmv_manifest_json reject any other version.
inline constexpr std::uint32_t kJcFmvManifestSchemaVersion = 1;

// One source audio track as the converted movie exposes it. `source_index` is
// the track's index in the source .bik stream list (decoded); `output_name`
// is the converted wav file name ("audio-<track>.wav"); `sample_rate` and
// `channels` are the decoded track facts (the M01 movies mix 48000 and
// 44100 Hz stereo tracks); `size`/`content_hash` describe the converted wav
// bytes. Every source track MUST have an entry — the manifest is the
// multi-track mapping, not a first-stream-only shortcut.
struct JCFmvAudioTrack {
    std::uint32_t source_index = 0;
    std::string output_name;
    std::uint32_t sample_rate = 0;
    std::uint32_t channels = 0;
    std::uint64_t size = 0;
    std::uint64_t content_hash = 0;
};

// A complete converted-movie manifest. Field order below is the canonical
// order used by the hash and the JSON serializer. `duration_seconds` is
// derived (frame_count * fps_den / fps_num) by jc_build_fmv_manifest; the
// other fields are filled by the conversion driver (tools/convert_fmv.py)
// from ffprobe/FFmpeg results over the source bytes.
struct JCFmvManifest {
    std::uint32_t schema_version = kJcFmvManifestSchemaVersion;
    std::string source_path;              // Source .bik path label (decoded).
    std::uint64_t source_hash = 0;        // Canonical hash of the source bytes.
    std::uint32_t frame_width = 0;        // Decoded frame width in pixels.
    std::uint32_t frame_height = 0;       // Decoded frame height in pixels.
    std::uint32_t frame_count = 0;        // Decoded frame count (2470/1563 for M01).
    std::uint32_t fps_num = 0;            // Authored fps numerator (2997 for M01).
    std::uint32_t fps_den = 0;            // Authored fps denominator (100 for M01).
    double duration_seconds = 0.0;        // Derived: frame_count * fps_den / fps_num.
    std::string video_output_name;        // Converted video file ("video.webm").
    std::uint64_t video_size = 0;         // Converted video (or frame set) byte size.
    std::uint64_t video_content_hash = 0; // Canonical hash of the video (or frame bytes in order).
    std::string ffmpeg_version;           // Toolchain provenance (native).
    // Playback backend the converted outputs target (W14.24): empty for the
    // original video-container backend (video.webm / video.ogv, decoded by
    // VideoStreamPlayer), "frames" for the codec-free JPEG frame sequence.
    // In frames mode video_output_name is the frame path pattern
    // ("frames/%05d.jpg", zero-based) and frame_hashes carries one canonical
    // hash per frame, in frame order.
    std::string backend;                       // "" (video container) or "frames".
    std::vector<std::uint64_t> frame_hashes;   // Frames backend: per-frame hashes, in order.
    std::vector<JCFmvAudioTrack> audio_tracks; // List order is significant.
};

// Builds a manifest from a draft: overwrites schema_version with
// kJcFmvManifestSchemaVersion, derives duration_seconds as
// frame_count * fps_den / fps_num, then validates (rules below). The draft's
// own schema_version and duration_seconds are ignored. Errors
// (invalid_argument, source "fmv_manifest"): fps_den == 0 makes the derived
// duration undefined, reported before validation. On success returns a copy.
JCResult<JCFmvManifest> jc_build_fmv_manifest(JCFmvManifest draft);

// Validates a complete manifest. Errors (invalid_argument, source
// "fmv_manifest"), reason names the offending field or track index:
//  - schema_version != kJcFmvManifestSchemaVersion;
//  - empty source_path, empty video_output_name, empty ffmpeg_version;
//  - zero source_hash, video_content_hash or any track content_hash
//    (a completed manifest always knows its output hashes);
//  - zero frame_width, frame_height, frame_count, fps_num or fps_den;
//  - non-finite or negative duration_seconds;
//  - audio_tracks: source_index not strictly ascending (duplicates and
//    reordered entries are ambiguous), empty or duplicate output_name, an
//    output_name equal to video_output_name, zero sample_rate or channels.
// Pure logic: no filesystem access, no wall clock. On success returns a copy.
JCResult<JCFmvManifest> jc_validate_fmv_manifest(const JCFmvManifest &manifest);

// Canonical FNV-1a hash over the fixed field order: schema version, source
// path, source hash, frame width/height/count, fps num/den, duration_seconds
// bit pattern, video output name/size/hash, ffmpeg version, backend string,
// frame-hash count and each frame hash in order, track count, then
// each track (source index, output name, sample rate, channels, size, content
// hash) in list order. Identical manifests -> identical hash; a changed fps,
// frame count, track mapping (name, order, indices), output hash or toolchain
// version -> a different hash with overwhelming probability (FNV-1a is the
// repository's canonical determinism hash, same encoding as the other seams;
// it is not a cryptographic guarantee).
std::uint64_t jc_fmv_manifest_canonical_hash(const JCFmvManifest &manifest) noexcept;

// Formats a hash as "0x" + 16 lowercase hex digits (canonical display form
// for metadata.json and logs). Deterministic for a given hash.
std::string jc_format_fmv_manifest_hash(std::uint64_t hash);

// Parses the exact canonical form produced by jc_format_fmv_manifest_hash
// ("0x" prefix + 16 lowercase hex digits). Errors: invalid_argument for any
// other input (bare hex, uppercase, wrong width, missing prefix).
JCResult<std::uint64_t> jc_parse_fmv_manifest_hash(std::string_view text);

// Serializes the manifest as canonical metadata.json text: fixed key order,
// 2-space indentation, "\n" after the closing brace, minimal string escaping,
// shortest round-trip double form for duration_seconds. Deterministic:
// identical manifests -> byte-identical text.
std::string jc_serialize_fmv_manifest_json(const JCFmvManifest &manifest);

// Parses metadata.json text into a manifest. Strict schema: every required
// key must be present with the expected type (unsigned integers in range,
// finite non-negative duration, canonical "0x..." hash strings), unknown keys
// are rejected, and object keys must be unique. Accepts any whitespace and
// key order (the parser does not depend on the serializer's layout). Errors:
// malformed (source "fmv_manifest_json", byte offset of the failure) for
// syntax problems; invalid_argument for schema/type/range violations. On
// success the result is the parsed manifest UNVALIDATED; callers that need
// the full contract run jc_validate_fmv_manifest on it. Pure logic: no
// filesystem access, no wall clock.
JCResult<JCFmvManifest> jc_parse_fmv_manifest_json(std::string_view text);

// ---------------------------------------------------------------------------
// Mission-clock timing (docs/next-steps.md step 10): "decode never advances
// mission state". A movie spans a fixed number of mission steps at the
// simulation tick (dt = 1/120 s); frame N is due at wall_start + N/fps.
// Wall time is always a PARAMETER — nothing here reads a clock.
// ---------------------------------------------------------------------------

// The fixed mission tick length in seconds (120 Hz simulation).
inline constexpr double kJcMissionTickSeconds = 1.0 / 120.0;

// Number of mission steps a movie of `duration_seconds` spans:
// round(duration_seconds / kJcMissionTickSeconds), ties away from zero
// (std::llround), i.e. round(duration * 120). M01Intro (82.416 s) -> 9890;
// M01Outro (52.152 s) -> 6258. Total: non-finite or negative durations clamp
// to 0 (the mission runtime never steps a movie backwards or on garbage).
std::uint64_t jc_mission_steps_for_duration(double duration_seconds) noexcept;

// Wall time at which frame `frame` of a movie is due:
// wall_start + frame * fps_den / fps_num (frame N due at wall_start + N/fps,
// docs/decoding-reference.md section 5.12). Strictly increasing in `frame`
// for finite inputs with fps_num/fps_den > 0. Total fallbacks: fps_den == 0
// or non-finite arguments return wall_start unchanged, so presentation never
// fabricates a time; the mission clock is untouched either way.
double jc_fmv_frame_due_wall_time(std::uint32_t frame, std::uint32_t fps_num, std::uint32_t fps_den,
                                  double wall_start) noexcept;

// Mission-side clock: only the mission runtime advances this, and only by
// explicitly stepping it (jc_mission_clock_advance). Movie decoding and
// playback go through JCFmvPlaybackCursor, which has no path to this struct —
// that separation IS the "decode never advances mission state" invariant.
struct JCFmvMissionClock {
    std::uint64_t steps_elapsed = 0;
};

// Adds `steps` to the mission clock. Total: steps == 0 is a no-op; overflow
// wraps (the mission runtime sizes steps from durations far below 2^64).
void jc_mission_clock_advance(JCFmvMissionClock &clock, std::uint64_t steps) noexcept;

// Presentation-side playback cursor: counts decoded frames only. Decoding
// frames through jc_fmv_playback_decode_next updates THIS struct and nothing
// else — there is no overload or member that reaches a JCFmvMissionClock, so
// decoding can never advance mission state (docs/next-steps.md step 10).
struct JCFmvPlaybackCursor {
    std::uint32_t frames_decoded = 0; // Frames decoded so far (0-based count).
    bool finished = false;            // True once frames_decoded reached the count.
};

// Decodes the next presentation frame: increments frames_decoded when below
// `manifest_frame_count`, then latches finished once frames_decoded reaches
// the count (a zero count finishes immediately). Total: calling it again on
// a finished cursor is a no-op; it never wraps and never touches the mission.
void jc_fmv_playback_decode_next(JCFmvPlaybackCursor &cursor,
                                 std::uint32_t manifest_frame_count) noexcept;

} // namespace just_godot
