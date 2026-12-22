#include "assets/fmv_manifest.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace just_godot;

namespace {

// FNV-1a-64 over whole bytes — the same canonical encoding as
// fmv_manifest.cpp and tools/convert_fmv.py (offset basis + prime, one byte
// at a time). Used by the opt-in corpus case to reproduce the driver's
// source-hash directory name without duplicating the seam's logic.
std::uint64_t fnv1a64_bytes(const std::vector<std::uint8_t> &bytes) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const std::uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 0x100000003b3ull;
    }
    return hash;
}

// Synthetic M01Intro-shaped manifest: 2,470 frames @ 2997/100 (82.416 s),
// 1280x720, FIVE audio tracks (track 1 at 48 kHz, tracks 2-5 at 44.1 kHz,
// stereo) — the multi-track mapping is the point of the fixture, never a
// first-stream-only shortcut.
JCFmvManifest make_synthetic_manifest() {
    JCFmvManifest manifest;
    manifest.source_path = "PC/FMV/M01Intro.bik";
    manifest.source_hash = 0x0123456789abcdefULL;
    manifest.frame_width = 1280;
    manifest.frame_height = 720;
    manifest.frame_count = 2470;
    manifest.fps_num = 2997;
    manifest.fps_den = 100;
    manifest.video_output_name = "video.webm";
    manifest.video_size = 4096;
    manifest.video_content_hash = 0xfeedfacecafebeefULL;
    manifest.ffmpeg_version = "ffmpeg version 9.0.2 (synthetic fixture)";
    const std::uint32_t rates[5] = {48000U, 44100U, 44100U, 44100U, 44100U};
    for (std::uint32_t index = 0; index < 5U; ++index) {
        JCFmvAudioTrack track;
        track.source_index = index + 1U;
        track.output_name = "audio-" + std::to_string(index + 1U) + ".wav";
        track.sample_rate = rates[index];
        track.channels = 2U;
        track.size = 1024U + index;
        track.content_hash = 0xaa00000000000000ULL + index;
        manifest.audio_tracks.push_back(std::move(track));
    }
    return manifest;
}

JCFmvManifest make_built_synthetic_manifest() {
    auto built = jc_build_fmv_manifest(make_synthetic_manifest());
    REQUIRE(built);
    return std::move(built).value();
}

// W14.24 frames backend: the same decoded facts, but the outputs are the
// codec-free JPEG sequence ("frames/%05d.jpg") with one hash per frame.
JCFmvManifest make_frames_manifest() {
    JCFmvManifest manifest = make_built_synthetic_manifest();
    manifest.backend = "frames";
    manifest.video_output_name = "frames/%05d.jpg";
    manifest.frame_hashes.clear();
    for (std::uint32_t index = 0; index < manifest.frame_count; ++index) {
        manifest.frame_hashes.push_back(0x1000000000000000ULL + index);
    }
    return manifest;
}

} // namespace

// --- build + validate ----------------------------------------------------------

TEST_CASE("fmv manifest: build derives schema + duration and validates", "[fmv]") {
    JCFmvManifest draft = make_synthetic_manifest();
    draft.duration_seconds = 0.0; // Builder overwrites it.
    auto built = jc_build_fmv_manifest(std::move(draft));
    REQUIRE(built);
    const JCFmvManifest &manifest = built.value();
    REQUIRE(manifest.schema_version == kJcFmvManifestSchemaVersion);
    // 2470 * 100 / 2997 = 82.41574908241575 s (M01Intro, ~82.416 s).
    REQUIRE(manifest.duration_seconds == static_cast<double>(2470U) * 100.0 / 2997.0);
    REQUIRE(jc_validate_fmv_manifest(manifest));
}

TEST_CASE("fmv manifest: build rejects fps_den == 0", "[fmv]") {
    JCFmvManifest draft = make_synthetic_manifest();
    draft.fps_den = 0;
    auto built = jc_build_fmv_manifest(std::move(draft));
    REQUIRE_FALSE(built);
    REQUIRE(built.error().code == JCErrorCode::invalid_argument);
    REQUIRE(built.error().source == "fmv_manifest");
}

TEST_CASE("fmv manifest: validate rejects every malformed field", "[fmv]") {
    struct Mutation {
        const char *name;
        void (*apply)(JCFmvManifest &);
    };
    const std::vector<Mutation> mutations = {
        {"schema",
         [](JCFmvManifest &m) {
        m.schema_version = kJcFmvManifestSchemaVersion + 1U;
    }},
        {"source_path",
         [](JCFmvManifest &m) {
        m.source_path.clear();
    }},
        {"source_hash",
         [](JCFmvManifest &m) {
        m.source_hash = 0;
    }},
        {"frame_width",
         [](JCFmvManifest &m) {
        m.frame_width = 0;
    }},
        {"frame_height",
         [](JCFmvManifest &m) {
        m.frame_height = 0;
    }},
        {"frame_count",
         [](JCFmvManifest &m) {
        m.frame_count = 0;
    }},
        {"fps_num",
         [](JCFmvManifest &m) {
        m.fps_num = 0;
    }},
        {"fps_den",
         [](JCFmvManifest &m) {
        m.fps_den = 0;
    }},
        {"duration_negative",
         [](JCFmvManifest &m) {
        m.duration_seconds = -1.0;
    }},
        {"duration_nan",
         [](JCFmvManifest &m) {
        m.duration_seconds = std::numeric_limits<double>::quiet_NaN();
    }},
        {"duration_inf",
         [](JCFmvManifest &m) {
        m.duration_seconds = std::numeric_limits<double>::infinity();
    }},
        {"video_output_name",
         [](JCFmvManifest &m) {
        m.video_output_name.clear();
    }},
        {"video_content_hash",
         [](JCFmvManifest &m) {
        m.video_content_hash = 0;
    }},
        {"ffmpeg_version",
         [](JCFmvManifest &m) {
        m.ffmpeg_version.clear();
    }},
        {"track_unordered",
         [](JCFmvManifest &m) {
        std::swap(m.audio_tracks[0].source_index, m.audio_tracks[1].source_index);
    }},
        {"track_duplicate_index",
         [](JCFmvManifest &m) {
        m.audio_tracks[1].source_index = m.audio_tracks[0].source_index;
    }},
        {"track_empty_name",
         [](JCFmvManifest &m) {
        m.audio_tracks[2].output_name.clear();
    }},
        {"track_duplicate_name",
         [](JCFmvManifest &m) {
        m.audio_tracks[1].output_name = m.audio_tracks[0].output_name;
    }},
        {"track_name_equals_video",
         [](JCFmvManifest &m) {
        m.audio_tracks[3].output_name = m.video_output_name;
    }},
        {"track_sample_rate",
         [](JCFmvManifest &m) {
        m.audio_tracks[4].sample_rate = 0;
    }},
        {"track_channels",
         [](JCFmvManifest &m) {
        m.audio_tracks[4].channels = 0;
    }},
        {"track_content_hash",
         [](JCFmvManifest &m) {
        m.audio_tracks[4].content_hash = 0;
    }},
    };
    for (const Mutation &mutation : mutations) {
        CAPTURE(mutation.name);
        JCFmvManifest manifest = make_built_synthetic_manifest();
        mutation.apply(manifest);
        auto validated = jc_validate_fmv_manifest(manifest);
        REQUIRE_FALSE(validated);
        REQUIRE(validated.error().code == JCErrorCode::invalid_argument);
        REQUIRE(validated.error().source == "fmv_manifest");
        REQUIRE_FALSE(validated.error().reason.empty());
    }
}

// --- canonical hash -------------------------------------------------------------

TEST_CASE("fmv manifest: canonical hash is deterministic and field-sensitive", "[fmv]") {
    const JCFmvManifest manifest = make_built_synthetic_manifest();
    const std::uint64_t base = jc_fmv_manifest_canonical_hash(manifest);
    REQUIRE(base == jc_fmv_manifest_canonical_hash(manifest));
    REQUIRE(base != 0);

    auto differs = [&](const char *name, auto mutate) {
        CAPTURE(name);
        JCFmvManifest copy = manifest;
        mutate(copy);
        REQUIRE(jc_fmv_manifest_canonical_hash(copy) != base);
    };
    differs("fps_num", [](JCFmvManifest &m) { m.fps_num = 30000U; });
    differs("frame_count", [](JCFmvManifest &m) { m.frame_count = 2471U; });
    differs("source_hash", [](JCFmvManifest &m) { m.source_hash += 1U; });
    differs("video_content_hash", [](JCFmvManifest &m) { m.video_content_hash += 1U; });
    differs("ffmpeg_version", [](JCFmvManifest &m) { m.ffmpeg_version += " rebuild"; });
    // Track mapping sensitivity: renaming one output changes the hash even
    // though the track count and indices stay identical.
    differs("track_mapping_rename",
            [](JCFmvManifest &m) { m.audio_tracks[2].output_name = "audio-2-mix.wav"; });
    // Reordering tracks changes the hash (list order is significant).
    differs("track_mapping_reorder",
            [](JCFmvManifest &m) { std::swap(m.audio_tracks[0], m.audio_tracks[4]); });
    // Dropping a track (first-stream-only regression) changes the hash.
    differs("track_mapping_drop", [](JCFmvManifest &m) { m.audio_tracks.pop_back(); });
}

TEST_CASE("fmv manifest: hash format round-trips", "[fmv]") {
    const std::uint64_t hash = 0x0123456789abcdefULL;
    const std::string text = jc_format_fmv_manifest_hash(hash);
    REQUIRE(text == "0x0123456789abcdef");
    auto parsed = jc_parse_fmv_manifest_hash(text);
    REQUIRE(parsed);
    REQUIRE(parsed.value() == hash);
    // Strict form: bare hex, uppercase and wrong width are rejected.
    REQUIRE_FALSE(jc_parse_fmv_manifest_hash("0123456789abcdef"));
    REQUIRE_FALSE(jc_parse_fmv_manifest_hash("0X0123456789ABCDEF"));
    REQUIRE_FALSE(jc_parse_fmv_manifest_hash("0x0123456789abcde"));
}

// --- ALL audio tracks mapped ------------------------------------------------------

TEST_CASE("fmv manifest: a 5-track source yields 5 audio entries, not 1", "[fmv]") {
    const JCFmvManifest manifest = make_built_synthetic_manifest();
    REQUIRE(manifest.audio_tracks.size() == 5U);
    for (std::size_t index = 0; index < manifest.audio_tracks.size(); ++index) {
        const JCFmvAudioTrack &track = manifest.audio_tracks[index];
        REQUIRE(track.source_index == index + 1U);
        REQUIRE(track.output_name == "audio-" + std::to_string(index + 1U) + ".wav");
        REQUIRE(track.channels == 2U);
        REQUIRE(track.sample_rate > 0U);
        REQUIRE(track.content_hash != 0U);
    }
    // The M01 mix: track 1 at 48 kHz, tracks 2-5 at 44.1 kHz.
    REQUIRE(manifest.audio_tracks[0].sample_rate == 48000U);
    for (std::size_t index = 1; index < 5U; ++index) {
        REQUIRE(manifest.audio_tracks[index].sample_rate == 44100U);
    }
}

// --- JSON serialize / deserialize ---------------------------------------------------

TEST_CASE("fmv manifest: JSON round-trips exactly", "[fmv]") {
    const JCFmvManifest manifest = make_built_synthetic_manifest();
    const std::string text = jc_serialize_fmv_manifest_json(manifest);
    auto parsed = jc_parse_fmv_manifest_json(text);
    INFO((parsed.has_value() ? std::string() : parsed.error().format()));
    REQUIRE(parsed);
    const JCFmvManifest &round_tripped = parsed.value();
    REQUIRE(round_tripped.schema_version == manifest.schema_version);
    REQUIRE(round_tripped.source_path == manifest.source_path);
    REQUIRE(round_tripped.source_hash == manifest.source_hash);
    REQUIRE(round_tripped.frame_width == manifest.frame_width);
    REQUIRE(round_tripped.frame_height == manifest.frame_height);
    REQUIRE(round_tripped.frame_count == manifest.frame_count);
    REQUIRE(round_tripped.fps_num == manifest.fps_num);
    REQUIRE(round_tripped.fps_den == manifest.fps_den);
    REQUIRE(round_tripped.duration_seconds == manifest.duration_seconds);
    REQUIRE(round_tripped.video_output_name == manifest.video_output_name);
    REQUIRE(round_tripped.video_size == manifest.video_size);
    REQUIRE(round_tripped.video_content_hash == manifest.video_content_hash);
    REQUIRE(round_tripped.ffmpeg_version == manifest.ffmpeg_version);
    REQUIRE(round_tripped.audio_tracks.size() == manifest.audio_tracks.size());
    for (std::size_t index = 0; index < manifest.audio_tracks.size(); ++index) {
        REQUIRE(round_tripped.audio_tracks[index].source_index ==
                manifest.audio_tracks[index].source_index);
        REQUIRE(round_tripped.audio_tracks[index].output_name ==
                manifest.audio_tracks[index].output_name);
        REQUIRE(round_tripped.audio_tracks[index].sample_rate ==
                manifest.audio_tracks[index].sample_rate);
        REQUIRE(round_tripped.audio_tracks[index].channels ==
                manifest.audio_tracks[index].channels);
        REQUIRE(round_tripped.audio_tracks[index].size == manifest.audio_tracks[index].size);
        REQUIRE(round_tripped.audio_tracks[index].content_hash ==
                manifest.audio_tracks[index].content_hash);
    }
    // Canonical re-serialization is byte-identical.
    REQUIRE(jc_serialize_fmv_manifest_json(round_tripped) == text);
    // The canonical hash survives the round-trip.
    REQUIRE(jc_fmv_manifest_canonical_hash(round_tripped) ==
            jc_fmv_manifest_canonical_hash(manifest));
}

// --- W14.24 frames backend --------------------------------------------------------

TEST_CASE("fmv manifest: frames backend round-trips its per-frame hashes", "[fmv]") {
    const JCFmvManifest manifest = make_frames_manifest();
    REQUIRE(jc_validate_fmv_manifest(manifest));
    const std::string text = jc_serialize_fmv_manifest_json(manifest);
    REQUIRE(text.find("\"backend\": \"frames\"") != std::string::npos);
    REQUIRE(text.find("\"frame_hashes\": [") != std::string::npos);
    auto parsed = jc_parse_fmv_manifest_json(text);
    INFO((parsed.has_value() ? std::string() : parsed.error().format()));
    REQUIRE(parsed);
    auto validated = jc_validate_fmv_manifest(parsed.value());
    REQUIRE(validated);
    const JCFmvManifest &round_tripped = validated.value();
    REQUIRE(round_tripped.backend == "frames");
    REQUIRE(round_tripped.video_output_name == "frames/%05d.jpg");
    REQUIRE(round_tripped.frame_hashes.size() == manifest.frame_count);
    REQUIRE(round_tripped.frame_hashes.front() == manifest.frame_hashes.front());
    REQUIRE(round_tripped.frame_hashes.back() == manifest.frame_hashes.back());
    // Canonical re-serialization and the hash survive the round-trip.
    REQUIRE(jc_serialize_fmv_manifest_json(round_tripped) == text);
    REQUIRE(jc_fmv_manifest_canonical_hash(round_tripped) ==
            jc_fmv_manifest_canonical_hash(manifest));
    // The frame hashes enter the canonical hash: flipping one changes it.
    JCFmvManifest flipped = manifest;
    flipped.frame_hashes[123] += 1U;
    REQUIRE(jc_fmv_manifest_canonical_hash(flipped) != jc_fmv_manifest_canonical_hash(manifest));
}

TEST_CASE("fmv manifest: frames backend rejects inconsistent hashes", "[fmv]") {
    SECTION("one hash per frame is required") {
        JCFmvManifest manifest = make_frames_manifest();
        manifest.frame_hashes.pop_back();
        auto validated = jc_validate_fmv_manifest(manifest);
        REQUIRE_FALSE(validated);
        REQUIRE(validated.error().reason.find("one entry per frame") != std::string::npos);
    }
    SECTION("zero frame hash is rejected") {
        JCFmvManifest manifest = make_frames_manifest();
        manifest.frame_hashes[7] = 0;
        REQUIRE_FALSE(jc_validate_fmv_manifest(manifest));
    }
    SECTION("hashes without the frames backend are rejected") {
        JCFmvManifest manifest = make_built_synthetic_manifest();
        manifest.frame_hashes = make_frames_manifest().frame_hashes;
        auto validated = jc_validate_fmv_manifest(manifest);
        REQUIRE_FALSE(validated);
        REQUIRE(validated.error().reason.find("requires backend") != std::string::npos);
    }
    SECTION("unknown backend is rejected") {
        JCFmvManifest manifest = make_frames_manifest();
        manifest.backend = "webm";
        REQUIRE_FALSE(jc_validate_fmv_manifest(manifest));
    }
    SECTION("frames backend needs the JPEG pattern") {
        JCFmvManifest manifest = make_frames_manifest();
        manifest.video_output_name = "video.webm";
        REQUIRE_FALSE(jc_validate_fmv_manifest(manifest));
    }
    SECTION("parser rejects a non-string backend") {
        std::string text = jc_serialize_fmv_manifest_json(make_frames_manifest());
        const std::string good = "\"backend\": \"frames\"";
        const std::size_t at = text.find(good);
        REQUIRE(at != std::string::npos);
        text.replace(at, good.size(), "\"backend\": 7");
        auto parsed = jc_parse_fmv_manifest_json(text);
        REQUIRE_FALSE(parsed);
        REQUIRE(parsed.error().source == "fmv_manifest_json");
    }
}

TEST_CASE("fmv manifest: empty audio_tracks round-trips as []", "[fmv]") {
    // A source without audio tracks is valid (no tracks to map); the empty
    // array must serialize without a trailing comma and parse back.
    JCFmvManifest manifest = make_synthetic_manifest();
    manifest.audio_tracks.clear();
    auto built = jc_build_fmv_manifest(std::move(manifest));
    REQUIRE(built);
    const std::string text = jc_serialize_fmv_manifest_json(built.value());
    REQUIRE(text.find("\"audio_tracks\": []") != std::string::npos);
    auto parsed = jc_parse_fmv_manifest_json(text);
    INFO((parsed.has_value() ? std::string() : parsed.error().format()));
    REQUIRE(parsed);
    REQUIRE(parsed.value().audio_tracks.empty());
    REQUIRE(jc_validate_fmv_manifest(parsed.value()));
}

TEST_CASE("fmv manifest: JSON parser is whitespace- and order-agnostic", "[fmv]") {
    // Hand-written layout: keys reordered, extra whitespace, compact numbers.
    const std::string text = R"({
  "audio_tracks": [ { "content_hash": "0xaaaaaaaaaaaaaaaa", "channels": 2, "size": 7,
                       "source_index": 1, "sample_rate": 48000, "output_name": "audio-1.wav" } ],
  "ffmpeg_version" : "ffmpeg version 9.0.2",
  "video_content_hash": "0xbbbbbbbbbbbbbbbb",
  "video_size": 99,
  "video_output_name": "video.webm",
  "duration_seconds": 82.41574908241575,
  "fps_den": 100,
  "fps_num": 2997,
  "frame_count": 2470,
  "frame_height": 720,
  "frame_width": 1280,
  "source_hash": "0x0123456789abcdef",
  "source_path": "PC/FMV/M01Intro.bik",
  "schema_version": 1
})";
    auto parsed = jc_parse_fmv_manifest_json(text);
    INFO((parsed.has_value() ? std::string() : parsed.error().format()));
    REQUIRE(parsed);
    REQUIRE(jc_validate_fmv_manifest(parsed.value()));
    REQUIRE(parsed.value().audio_tracks.size() == 1U);
    REQUIRE(parsed.value().audio_tracks[0].output_name == "audio-1.wav");
    REQUIRE(parsed.value().duration_seconds == 82.41574908241575);
}

TEST_CASE("fmv manifest: JSON parser rejects malformed and off-schema text", "[fmv]") {
    const std::string good = jc_serialize_fmv_manifest_json(make_built_synthetic_manifest());

    // Truncated document -> malformed with an offset.
    auto truncated = jc_parse_fmv_manifest_json(good.substr(0, good.size() - 8));
    REQUIRE_FALSE(truncated);
    REQUIRE(truncated.error().code == JCErrorCode::malformed);
    REQUIRE(truncated.error().source == "fmv_manifest_json");

    // Unknown top-level key -> invalid_argument.
    auto unknown = jc_parse_fmv_manifest_json(std::string(good).replace(
        good.find("\"schema_version\""), 16, "\"schema_version\": 1, \"bogus\": 1, \"x\""));
    REQUIRE_FALSE(unknown);
    REQUIRE(unknown.error().code == JCErrorCode::invalid_argument);
    REQUIRE(unknown.error().reason.find("unknown top-level key") != std::string::npos);

    // Wrong type: frame_count as a string.
    auto wrong_type = jc_parse_fmv_manifest_json(std::string(good).replace(
        good.find("\"frame_count\": 2470"), 19, "\"frame_count\": \"2470\""));
    REQUIRE_FALSE(wrong_type);
    REQUIRE(wrong_type.error().code == JCErrorCode::invalid_argument);
    REQUIRE(wrong_type.error().reason.find("must be a number") != std::string::npos);

    // Non-canonical hash string (bare hex, no 0x prefix).
    const std::string old_hash = "\"source_hash\": \"0x0123456789abcdef\"";
    auto bad_hash = jc_parse_fmv_manifest_json(std::string(good).replace(
        good.find(old_hash), old_hash.size(), "\"source_hash\": \"0123456789abcdef\""));
    REQUIRE_FALSE(bad_hash);
    REQUIRE(bad_hash.error().code == JCErrorCode::invalid_argument);

    // Top-level value is not an object.
    auto not_object = jc_parse_fmv_manifest_json("[]");
    REQUIRE_FALSE(not_object);
    REQUIRE(not_object.error().code == JCErrorCode::invalid_argument);

    // Duplicate top-level key.
    std::string duplicate_key = good;
    const std::size_t insert_at = duplicate_key.find("\"source_path\"");
    duplicate_key.insert(insert_at, "\"source_path\": \"dup\", ");
    auto duplicate = jc_parse_fmv_manifest_json(duplicate_key);
    REQUIRE_FALSE(duplicate);
    REQUIRE(duplicate.error().code == JCErrorCode::invalid_argument);
    REQUIRE(duplicate.error().reason.find("duplicate key") != std::string::npos);

    // Unknown track key.
    std::string bad_track = good;
    const std::size_t track_at = bad_track.find("\"source_index\": 1");
    bad_track.insert(track_at, "\"extra\": 1, ");
    auto track_key = jc_parse_fmv_manifest_json(bad_track);
    REQUIRE_FALSE(track_key);
    REQUIRE(track_key.error().code == JCErrorCode::invalid_argument);
    REQUIRE(track_key.error().reason.find("unknown track key") != std::string::npos);
}

// --- mission-clock timing -----------------------------------------------------------

TEST_CASE("mission timing: steps span the M01 movie durations exactly", "[fmv]") {
    REQUIRE(kJcMissionTickSeconds == 1.0 / 120.0);
    // round(duration * 120), ties away from zero.
    REQUIRE(jc_mission_steps_for_duration(82.416) == 9890U); // M01Intro ~82.416 s.
    REQUIRE(jc_mission_steps_for_duration(52.152) == 6258U); // M01Outro ~52.152 s.
    // Exact derived durations: 2470 * 100 / 2997 and 1563 * 100 / 2997.
    const double intro = static_cast<double>(2470U) * 100.0 / 2997.0;
    const double outro = static_cast<double>(1563U) * 100.0 / 2997.0;
    REQUIRE(jc_mission_steps_for_duration(intro) == 9890U);
    REQUIRE(jc_mission_steps_for_duration(outro) == 6258U);
    // Total clamps: zero, negative, NaN and infinity never step backwards.
    REQUIRE(jc_mission_steps_for_duration(0.0) == 0U);
    REQUIRE(jc_mission_steps_for_duration(-5.0) == 0U);
    REQUIRE(jc_mission_steps_for_duration(std::numeric_limits<double>::quiet_NaN()) == 0U);
    REQUIRE(jc_mission_steps_for_duration(std::numeric_limits<double>::infinity()) == 0U);
}

TEST_CASE("mission timing: frame due times are monotonic in frame", "[fmv]") {
    constexpr double kWallStart = 1000.0;
    // Frame 0 is due exactly at wall_start.
    REQUIRE(jc_fmv_frame_due_wall_time(0U, 2997U, 100U, kWallStart) == kWallStart);
    // One second of frames at 2997/100 fps: strictly increasing, exact math.
    double previous = kWallStart;
    for (std::uint32_t frame = 1U; frame <= 2997U; ++frame) {
        const double due = jc_fmv_frame_due_wall_time(frame, 2997U, 100U, kWallStart);
        REQUIRE(due > previous);
        previous = due;
    }
    // 2997 frames at 2997/100 fps span exactly 100 s.
    REQUIRE(jc_fmv_frame_due_wall_time(2997U, 2997U, 100U, kWallStart) == kWallStart + 100.0);
    // The M01 frame schedule: frame N due at wall_start + N * 100 / 2997.
    const double due_1562 = jc_fmv_frame_due_wall_time(1562U, 2997U, 100U, 0.0);
    REQUIRE(std::abs(due_1562 - 1562.0 * 100.0 / 2997.0) < 1e-12);
    // Total fallbacks: zero fps denominator or non-finite wall_start pass
    // wall_start through (presentation never fabricates a time).
    REQUIRE(jc_fmv_frame_due_wall_time(10U, 2997U, 0U, kWallStart) == kWallStart);
    REQUIRE(std::isnan(
        jc_fmv_frame_due_wall_time(10U, 2997U, 100U, std::numeric_limits<double>::quiet_NaN())));
}

TEST_CASE("mission timing: decode never advances mission state", "[fmv]") {
    // The invariant is structural: the playback cursor has no path to the
    // mission clock. Decoding every frame of M01Intro leaves the clock at
    // zero; only an explicit mission-runtime step moves it.
    JCFmvMissionClock clock;
    JCFmvPlaybackCursor cursor;
    const JCFmvManifest manifest = make_built_synthetic_manifest();
    for (std::uint32_t frame = 0; frame < manifest.frame_count; ++frame) {
        jc_fmv_playback_decode_next(cursor, manifest.frame_count);
    }
    REQUIRE(cursor.frames_decoded == manifest.frame_count);
    REQUIRE(cursor.finished);
    REQUIRE(clock.steps_elapsed == 0U);

    // A finished cursor is a no-op: no wrap, no further decoding.
    jc_fmv_playback_decode_next(cursor, manifest.frame_count);
    REQUIRE(cursor.frames_decoded == manifest.frame_count);
    REQUIRE(cursor.finished);
    REQUIRE(clock.steps_elapsed == 0U);

    // A zero-frame manifest finishes immediately.
    JCFmvPlaybackCursor empty_cursor;
    jc_fmv_playback_decode_next(empty_cursor, 0U);
    REQUIRE(empty_cursor.finished);
    REQUIRE(empty_cursor.frames_decoded == 0U);

    // The mission runtime steps the clock explicitly — by the movie's span.
    const std::uint64_t span = jc_mission_steps_for_duration(manifest.duration_seconds);
    REQUIRE(span == 9890U);
    jc_mission_clock_advance(clock, span);
    REQUIRE(clock.steps_elapsed == 9890U);
    jc_mission_clock_advance(clock, 0U);
    REQUIRE(clock.steps_elapsed == 9890U);
}

// --- Opt-in corpus check (JC_GAME_ROOT + FFmpeg tooling) ----------------------------

TEST_CASE("corpus: convert M01Outro.bik with the FFmpeg driver when JC_GAME_ROOT is set",
          "[fmv][corpus]") {
    // Opt-in corpus gate (docs/implementation-plan.md section 10). The
    // installation is READ-ONLY throughout: the driver reads the source .bik
    // and writes only under build/import/video/ (untracked). Skips itself
    // when JC_GAME_ROOT, python3, ffmpeg or ffprobe are unavailable so CI
    // stays green without the original assets.
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    const std::filesystem::path bik = std::filesystem::path(root) / "PC" / "FMV" / "M01Outro.bik";
    if (!std::filesystem::exists(bik)) {
        INFO("skipped: no M01Outro.bik under " << std::filesystem::path(root));
        return;
    }
    for (const char *tool : {"python3", "ffmpeg", "ffprobe"}) {
        const std::string probe = std::string("command -v ") + tool + " >/dev/null 2>&1";
        if (std::system(probe.c_str()) != 0) {
            INFO("skipped: " << tool << " not on PATH");
            return;
        }
    }

    // Source content hash (same FNV-1a encoding as driver + seam) -> the
    // driver's default output directory build/import/video/<hash>/.
    std::ifstream bik_file(bik, std::ios::binary);
    REQUIRE(bik_file.good());
    const std::vector<std::uint8_t> bytes{(std::istreambuf_iterator<char>(bik_file)),
                                          std::istreambuf_iterator<char>()};
    REQUIRE(bytes.size() > 0);
    const std::uint64_t source_hash = fnv1a64_bytes(bytes);
    char hash_name[32];
    std::snprintf(hash_name, sizeof(hash_name), "%016llx",
                  static_cast<unsigned long long>(source_hash));
    const std::filesystem::path out_dir =
        std::filesystem::path(JC_SOURCE_ROOT) / "build" / "import" / "video" / hash_name;

    const std::string driver = std::string(JC_SOURCE_ROOT) + "/tools/convert_fmv.py";
    const std::string command = "python3 \"" + driver + "\" --source \"" + bik.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);

    // metadata.json round-trips through the pure C++ parser + validator.
    const std::filesystem::path metadata_path = out_dir / "metadata.json";
    REQUIRE(std::filesystem::exists(metadata_path));
    std::ifstream metadata_file(metadata_path, std::ios::binary);
    REQUIRE(metadata_file.good());
    const std::string metadata_text{(std::istreambuf_iterator<char>(metadata_file)),
                                    std::istreambuf_iterator<char>()};
    auto parsed = jc_parse_fmv_manifest_json(metadata_text);
    REQUIRE(parsed);
    auto manifest = jc_validate_fmv_manifest(parsed.value());
    REQUIRE(manifest);
    const JCFmvManifest &converted = manifest.value();

    // Decoded facts for M01Outro.bik (docs/decoding-reference.md 5.12).
    REQUIRE(converted.schema_version == kJcFmvManifestSchemaVersion);
    REQUIRE(converted.source_hash == source_hash);
    REQUIRE(converted.frame_width == 1280U);
    REQUIRE(converted.frame_height == 720U);
    REQUIRE(converted.frame_count == 1563U);
    REQUIRE(converted.fps_num == 2997U);
    REQUIRE(converted.fps_den == 100U);
    REQUIRE(converted.duration_seconds == static_cast<double>(1563U) * 100.0 / 2997.0);
    REQUIRE(jc_mission_steps_for_duration(converted.duration_seconds) == 6258U);
    REQUIRE_FALSE(converted.ffmpeg_version.empty());

    // ALL five source audio tracks are mapped (never first-stream-only).
    REQUIRE(converted.audio_tracks.size() == 5U);
    for (std::size_t index = 0; index < converted.audio_tracks.size(); ++index) {
        const JCFmvAudioTrack &track = converted.audio_tracks[index];
        REQUIRE(track.source_index == index + 1U);
        REQUIRE(track.output_name == "audio-" + std::to_string(index + 1U) + ".wav");
        REQUIRE(track.channels == 2U);
        REQUIRE(track.sample_rate > 0U);
        REQUIRE(track.content_hash != 0U);
        REQUIRE(track.size > 0U);
        const std::filesystem::path wav = out_dir / track.output_name;
        REQUIRE(std::filesystem::exists(wav));
        REQUIRE(std::filesystem::file_size(wav) == track.size);
    }

    // The video output exists with the recorded size.
    REQUIRE(converted.video_content_hash != 0U);
    REQUIRE(converted.video_size > 0U);
    const std::filesystem::path video = out_dir / converted.video_output_name;
    REQUIRE(std::filesystem::exists(video));
    REQUIRE(std::filesystem::file_size(video) == converted.video_size);

    // Determinism: a second driver run is idempotent — identical
    // metadata.json bytes (outputs up-to-date, nothing re-encoded).
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream metadata_again(metadata_path, std::ios::binary);
    REQUIRE(metadata_again.good());
    const std::string metadata_text_again{(std::istreambuf_iterator<char>(metadata_again)),
                                          std::istreambuf_iterator<char>()};
    REQUIRE(metadata_text_again == metadata_text);
}

TEST_CASE("corpus: convert M01Intro.bik with the FFmpeg driver when JC_GAME_ROOT is set",
          "[fmv][corpus]") {
    // W11.1 corpus gate: A1M1's intro movie converts and round-trips through
    // the pure C++ manifest seam. Same opt-in rule as the M01Outro case: the
    // installation is read-only and the output stays under build/ (untracked).
    const char *root = std::getenv("JC_GAME_ROOT");
    if (root == nullptr) {
        INFO("skipped: set JC_GAME_ROOT to an original installation to run "
             "this test");
        return;
    }
    const std::filesystem::path bik = std::filesystem::path(root) / "PC" / "FMV" / "M01Intro.bik";
    if (!std::filesystem::exists(bik)) {
        INFO("skipped: no M01Intro.bik under " << std::filesystem::path(root));
        return;
    }
    for (const char *tool : {"python3", "ffmpeg", "ffprobe"}) {
        const std::string probe = std::string("command -v ") + tool + " >/dev/null 2>&1";
        if (std::system(probe.c_str()) != 0) {
            INFO("skipped: " << tool << " not on PATH");
            return;
        }
    }

    std::ifstream bik_file(bik, std::ios::binary);
    REQUIRE(bik_file.good());
    const std::vector<std::uint8_t> bytes{(std::istreambuf_iterator<char>(bik_file)),
                                          std::istreambuf_iterator<char>()};
    REQUIRE(bytes.size() > 0);
    const std::uint64_t source_hash = fnv1a64_bytes(bytes);
    char hash_name[32];
    std::snprintf(hash_name, sizeof(hash_name), "%016llx",
                  static_cast<unsigned long long>(source_hash));
    const std::filesystem::path out_dir =
        std::filesystem::path(JC_SOURCE_ROOT) / "build" / "import" / "video" / hash_name;

    const std::string driver = std::string(JC_SOURCE_ROOT) + "/tools/convert_fmv.py";
    const std::string command = "python3 \"" + driver + "\" --source \"" + bik.string() + "\"";
    REQUIRE(std::system(command.c_str()) == 0);

    const std::filesystem::path metadata_path = out_dir / "metadata.json";
    REQUIRE(std::filesystem::exists(metadata_path));
    std::ifstream metadata_file(metadata_path, std::ios::binary);
    REQUIRE(metadata_file.good());
    const std::string metadata_text{(std::istreambuf_iterator<char>(metadata_file)),
                                    std::istreambuf_iterator<char>()};
    auto parsed = jc_parse_fmv_manifest_json(metadata_text);
    REQUIRE(parsed);
    auto manifest = jc_validate_fmv_manifest(parsed.value());
    REQUIRE(manifest);
    const JCFmvManifest &converted = manifest.value();

    // Decoded facts for M01Intro.bik (docs/decoding-reference.md 5.12); the
    // frame size is reported, not pinned beyond the probe.
    INFO("M01Intro: " << converted.frame_width << "x" << converted.frame_height << " "
                      << converted.frame_count << " frames @" << converted.fps_num << "/"
                      << converted.fps_den << " (" << converted.duration_seconds << " s), "
                      << converted.audio_tracks.size() << " audio tracks");
    REQUIRE(converted.source_hash == source_hash);
    REQUIRE(converted.frame_count == 2470U);
    REQUIRE(converted.fps_num == 2997U);
    REQUIRE(converted.fps_den == 100U);
    REQUIRE(converted.duration_seconds == static_cast<double>(2470U) * 100.0 / 2997.0);
    REQUIRE(jc_mission_steps_for_duration(converted.duration_seconds) == 9890U);
    REQUIRE(converted.audio_tracks.size() == 5U);
    for (std::size_t index = 0; index < converted.audio_tracks.size(); ++index) {
        const JCFmvAudioTrack &track = converted.audio_tracks[index];
        REQUIRE(track.source_index == index + 1U);
        REQUIRE(track.output_name == "audio-" + std::to_string(index + 1U) + ".wav");
        REQUIRE(track.channels == 2U);
        REQUIRE(track.sample_rate > 0U);
        INFO("  track " << track.source_index << ": " << track.sample_rate << " Hz");
    }
}
