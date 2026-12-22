#!/usr/bin/env python3
"""Offline FFmpeg conversion of an original Bink movie (docs/next-steps.md
step 10, M11; docs/decoding-reference.md section 5.12).

Converts ONE source .bik into the canonical converted-movie layout:

    <output-dir>/{video.webm|video.ogv, audio-<track>.wav (EVERY source track),
                  metadata.json}

With --frames the video file is replaced by a codec-free JPEG sequence
(see below): <output-dir>/{frames/%05d.jpg, audio-<track>.wav, metadata.json}.

Backends (W14.24):
  * Theora (video.ogv) is PREFERRED when this FFmpeg has a Theora encoder
    (`ffmpeg -encoders | grep theora`): Godot 4.4's VideoStreamPlayer decodes
    Theora only.
  * VP8/WebM (video.webm) is the fallback when no Theora encoder exists.
  * --frames writes no video container at all: every decoded frame becomes
    frames/%05d.jpg (zero-based), so playback needs no video codec. The
    frames keep the source's decoded size (frame_width x frame_height, no
    scaling) and the authored frame rate (every decoded frame is written
    once: -fps_mode passthrough). Frame i is due at
    wall_start + i * fps_den / fps_num, i.e. the same mission-clock timing
    as the video backends.

The original installation is READ-ONLY: this script only reads the source
file; all output goes under the (untracked) build tree. The default output
directory is <repo>/build/import/video/<source-hash>/, where <source-hash>
is the repository's canonical FNV-1a-64 hash of the source bytes (same
encoding as src/assets/fmv_manifest.cpp), rendered as 16 lowercase hex
digits. One output directory holds ONE backend at a time: metadata.json
records which one, and running the other mode re-converts and rewrites it.

metadata.json is the pure-C++ FMV manifest (schema version 1, see
src/assets/fmv_manifest.hpp): source path + content hash, frame
width/height/count, authored fps as a rational num/den (2997/100 for the
M01 movies), the FULL audio-track mapping (every source audio stream index
-> one output wav name; never "first stream only"), the video + per-track
output sizes and content hashes, and the FFmpeg toolchain version. A frames
conversion additionally records `backend: "frames"`, `video_output_name:
"frames/%05d.jpg"`, the aggregate `video_size`/`video_content_hash` over the
frame bytes in order and `frame_hashes` (one canonical hash per frame, in
frame order). The C++ seam parses this file back
(jc_parse_fmv_manifest_json); keep the key set and formats in sync with
that contract.

Determinism: the metadata.json layout is deterministic (fixed key order,
derived duration, no timestamps), and an existing output directory whose
recording still describes the source and whose files are intact (sizes +
content hashes) is NEVER modified or re-encoded — re-running the driver on
a converted movie is a no-op. The cache invalidation key is the source
content hash (the output directory name) plus the manifest schema version
and the recorded FFmpeg toolchain version: a changed source, schema or
encoder re-converts instead of reusing stale bytes. Caveat: this FFmpeg
build's libvpx encoder is not bit-exact across independent re-encodes
(verified over repeated runs; x264 is, but departs from the video.ogv|webm
target and libtheora is not built), so deleting an output directory and
re-converting the same source may yield byte-different video.webm. The
manifest always records the hashes of the actual outputs, and the pure C++
seam (src/assets/fmv_manifest.cpp) hashes whatever bytes it is given —
conversion freshness is a toolchain property, not a seam property.

Provenance (docs/implementation-plan.md section 1.3): frame size/count,
authored fps and the audio-track list are DECODED facts probed from the
shipped .bik; the container/codec choices, bitrate, JPEG quality and hash
scheme are NATIVE tooling policy recorded in the manifest.

Usage:
    python3 tools/convert_fmv.py --source PATH/TO/M01Outro.bik
                                 [--output-dir DIR] [--frames]
                                 [--ffmpeg PATH] [--ffprobe PATH]
                                 [--video-bitrate KBS]

Exit status: 0 on success, 1 on any failure. Python 3 standard library
only; ffmpeg + ffprobe must be on PATH (or passed explicitly).
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

# --- converted layout constants (W14.24) ----------------------------------------

# Codec-free frame sequence: zero-based JPEG names under the output directory.
# The same pattern is the manifest's video_output_name for backend "frames"
# and is documented in docs/development.md + godot/scripts/movie_layer.gd.
FRAME_PATTERN = "frames/%05d.jpg"
# Fixed JPEG quality (FFmpeg mjpeg qscale, 2 = best practical). Native policy.
FRAME_JPEG_QUALITY = 2

# --- canonical FNV-1a-64 (same encoding as src/assets/fmv_manifest.cpp) --------

FNV_OFFSET_BASIS = 0xCBF29CE484222325
FNV_PRIME = 0x100000003B3
MASK64 = 0xFFFFFFFFFFFFFFFF


def fnv1a64(data: bytes) -> int:
    """Canonical repository hash over whole bytes. Deterministic."""
    return fnv1a64_update(FNV_OFFSET_BASIS, data)


def fnv1a64_update(state: int, data: bytes) -> int:
    """Streaming FNV-1a-64: continues a hash over more bytes.

    fnv1a64(part_a + part_b) == fnv1a64_update(fnv1a64_update(basis, part_a),
    part_b), so the aggregate video hash over a frame sequence equals the hash
    of the concatenated frame bytes without holding them all in memory.
    """
    hash_value = state
    for byte in data:
        hash_value ^= byte
        hash_value = (hash_value * FNV_PRIME) & MASK64
    return hash_value


def format_hash(value: int) -> str:
    """Canonical display form: "0x" + 16 lowercase hex digits."""
    return "0x%016x" % value


def file_bytes(path: Path) -> bytes:
    with path.open("rb") as handle:
        return handle.read()


# --- toolchain probes -----------------------------------------------------------


def run_tool(command: list[str]) -> subprocess.CompletedProcess:
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError(
            f"command failed ({result.returncode}): {' '.join(command)}\n"
            f"{result.stderr.strip()}"
        )
    return result


def probe_streams(ffprobe: str, source: Path) -> dict:
    """ffprobe enumeration: streams + format, as JSON."""
    result = run_tool(
        [ffprobe, "-v", "error", "-print_format", "json",
         "-show_streams", "-show_format", str(source)]
    )
    return json.loads(result.stdout)


def count_video_packets(ffprobe: str, source: Path, stream_index: int) -> int | None:
    """Decoded frame count via packet counting (demux only, no decode)."""
    result = run_tool(
        [ffprobe, "-v", "error", "-count_packets",
         "-show_entries", "stream=index,nb_read_packets",
         "-of", "csv=p=0", str(source)]
    )
    for line in result.stdout.splitlines():
        parts = line.split(",")
        if len(parts) >= 2 and parts[0].strip() == str(stream_index):
            value = parts[1].strip()
            if value.isdigit():
                return int(value)
    return None


def parse_rational(text: str | None) -> tuple[int, int] | None:
    """Parses an ffprobe rate string like "2997/100"; None for "0/0"/missing."""
    if not text or "/" not in text:
        return None
    numerator, denominator = text.split("/", 1)
    if not numerator.isdigit() or not denominator.isdigit():
        return None
    num, den = int(numerator), int(denominator)
    if num <= 0 or den <= 0:
        return None
    return num, den


def ffmpeg_version_line(ffmpeg: str) -> str:
    """First line of `ffmpeg -version` (toolchain provenance, native)."""
    result = run_tool([ffmpeg, "-version"])
    return result.stdout.splitlines()[0].strip()


def has_theora_encoder(encoders_text: str) -> bool:
    """True when `ffmpeg -encoders` output lists a Theora encoder.

    Pure text check (the driver passes `ffmpeg -encoders` stdout) so the
    preference rule is testable without FFmpeg. Godot 4.4 decodes Theora only,
    so this is the preferred video backend when available.
    """
    for line in encoders_text.splitlines():
        fields = line.split()
        if len(fields) >= 2 and "theora" in fields[1].lower():
            return True
    return False


def theora_encoder_available(ffmpeg: str) -> bool:
    """Probes the FFmpeg build for a Theora encoder (`-encoders` listing)."""
    result = run_tool([ffmpeg, "-hide_banner", "-encoders"])
    return has_theora_encoder(result.stdout)


# --- conversion -------------------------------------------------------------------


def video_stream(probe: dict) -> dict:
    for stream in probe.get("streams", []):
        if stream.get("codec_type") == "video":
            return stream
    raise RuntimeError("source has no video stream")


def audio_streams(probe: dict) -> list[dict]:
    """EVERY audio stream, in stream order — the full multi-track mapping."""
    return [s for s in probe.get("streams", []) if s.get("codec_type") == "audio"]


def frame_count_for(source: Path, ffprobe: str, vstream: dict,
                    fps: tuple[int, int]) -> int:
    """Decoded frame count: nb_frames, then packet count, then duration*fps."""
    nb_frames = vstream.get("nb_frames")
    if isinstance(nb_frames, str) and nb_frames.isdigit() and int(nb_frames) > 0:
        return int(nb_frames)
    packets = count_video_packets(ffprobe, source, int(vstream["index"]))
    if packets is not None and packets > 0:
        return packets
    duration = vstream.get("duration") or probe_duration(source, ffprobe)
    if duration is None:
        raise RuntimeError("cannot determine frame count (no nb_frames, "
                           "no packet count, no duration)")
    num, den = fps
    return max(1, round(float(duration) * num / den))


def probe_duration(source: Path, ffprobe: str) -> float | None:
    probe = probe_streams(ffprobe, source)
    duration = probe.get("format", {}).get("duration")
    return float(duration) if duration else None


def encode_video(ffmpeg: str, source: Path, output: Path, bitrate_kbs: int,
                 theora: bool) -> None:
    """Encodes the video stream at the authored frame timing; video only (-an).

    Theora (`libtheora`, .ogv) when the FFmpeg build has that encoder: Godot
    4.4's VideoStreamPlayer decodes Theora only, so it is the PREFERRED
    backend. Otherwise VP8/WebM via `libvpx` (the fallback, labelled by the
    player as unsupported). Fixed encoder settings + -threads 1 for maximum
    reproducibility; note the libvpx cross-run caveat in the module docstring
    — the driver keeps intact outputs instead of re-encoding them.
    """
    if theora:
        run_tool(
            [ffmpeg, "-hide_banner", "-y", "-i", str(source),
             "-map", "0:v:0", "-an",
             "-c:v", "libtheora", "-q:v", "7",
             "-pix_fmt", "yuv420p", "-threads", "1",
             str(output)]
        )
        return
    run_tool(
        [ffmpeg, "-hide_banner", "-y", "-i", str(source),
         "-map", "0:v:0", "-an",
         "-c:v", "libvpx", "-b:v", f"{bitrate_kbs}k",
         "-deadline", "realtime", "-cpu-used", "4", "-threads", "1",
         "-pix_fmt", "yuv420p",
         str(output)]
    )


def encode_frames(ffmpeg: str, source: Path, frames_dir: Path) -> None:
    """Decodes every source frame to frames/%05d.jpg (zero-based), no codec.

    No scaling: the JPEGs keep the source's decoded size. -fps_mode
    passthrough writes each decoded frame exactly once (the authored frame
    rate is presentation timing, not a filter), so the sequence length equals
    the probed frame count.
    """
    if frames_dir.exists():
        shutil.rmtree(frames_dir)
    frames_dir.mkdir(parents=True, exist_ok=True)
    run_tool(
        [ffmpeg, "-hide_banner", "-y", "-i", str(source),
         "-map", "0:v:0", "-an",
         "-fps_mode", "passthrough",
         "-start_number", "0", "-q:v", str(FRAME_JPEG_QUALITY),
         str(frames_dir / "%05d.jpg")]
    )


def verify_frame_sequence(frames_dir: Path, expected: int) -> list[Path]:
    """The frame files in order; fails unless exactly `expected` exist with
    the zero-based %05d.jpg names the manifest records."""
    files = sorted(frames_dir.glob("*.jpg"))
    if len(files) != expected:
        raise RuntimeError(f"frame sequence has {len(files)} jpg files, "
                           f"expected {expected}")
    for index, path in enumerate(files):
        if path.name != "%05d.jpg" % index:
            raise RuntimeError(f"frame sequence is not contiguous at {path.name} "
                               f"(expected {'%05d.jpg' % index})")
    return files


def encode_audio_track(ffmpeg: str, source: Path, audio_position: int,
                       output: Path) -> None:
    """One source audio track -> one PCM wav at its NATIVE sample rate.

    No resampling: the converted track keeps the decoded rate/channels the
    manifest records (the M01 movies mix 48 kHz and 44.1 kHz stereo tracks).
    """
    run_tool(
        [ffmpeg, "-hide_banner", "-y", "-i", str(source),
         "-map", f"0:a:{audio_position}",
         "-c:a", "pcm_s16le", "-f", "wav",
         str(output)]
    )


def recorded_matches_source(recorded: dict, facts: dict,
                            toolchain: str | None = None) -> bool:
    """True when a recorded metadata.json still describes `facts`.

    Checks the decoded facts the manifest claims (source hash, frame
    size/count, fps, and every track's index/name/rate/channels). The
    derived duration is recomputed from the recorded facts, not compared
    as stored text. `toolchain` is the current FFmpeg version line: when
    given, a recording made by a different encoder is stale (the manifest
    schema version is checked too, so source content hash + tool version +
    schema version form the invalidation key). None skips the tool check for
    pure callers.
    """
    if recorded.get("schema_version") != 1:
        return False
    if toolchain is not None and recorded.get("ffmpeg_version") != toolchain:
        return False
    # A recording from before the frames backend has no "backend" key: it is
    # the video-container backend. One output directory holds one backend.
    if recorded.get("backend", "video") != facts.get("backend", "video"):
        return False
    for key in ("source_path", "source_hash", "frame_width", "frame_height",
                "frame_count", "fps_num", "fps_den", "video_output_name"):
        if recorded.get(key) != facts[key]:
            return False
    recorded_tracks = recorded.get("audio_tracks")
    fact_tracks = facts["audio_tracks"]
    if not isinstance(recorded_tracks, list) or len(recorded_tracks) != len(fact_tracks):
        return False
    for recorded_track, fact_track in zip(recorded_tracks, fact_tracks):
        if not isinstance(recorded_track, dict):
            return False
        for key in ("source_index", "output_name", "sample_rate", "channels"):
            if recorded_track.get(key) != fact_track[key]:
                return False
    return True


def outputs_intact(out_dir: Path, recorded: dict) -> bool:
    """True when every recorded output exists with its recorded size and
    content hash. An intact, source-matching recording is never re-encoded:
    the output directory is stable across runs (see the determinism note in
    the module docstring). A frames recording is checked frame by frame
    against its per-frame hashes, plus the aggregate size."""
    if recorded.get("backend") == "frames":
        pattern = recorded.get("video_output_name")
        hashes = recorded.get("frame_hashes")
        count = recorded.get("frame_count")
        if (not isinstance(pattern, str) or not isinstance(hashes, list)
                or not isinstance(count, int) or len(hashes) != count):
            return False
        total = 0
        for index, expected in enumerate(hashes):
            path = out_dir / (pattern % index)
            if not path.exists():
                return False
            data = file_bytes(path)
            total += len(data)
            if format_hash(fnv1a64(data)) != expected:
                return False
        if total != recorded.get("video_size"):
            return False
    else:
        entries = [(recorded.get("video_output_name"),
                    recorded.get("video_size"),
                    recorded.get("video_content_hash"))]
        for name, size, content_hash in entries:
            if not isinstance(name, str) or not isinstance(size, int):
                return False
            path = out_dir / name
            if not path.exists() or path.stat().st_size != size:
                return False
            if format_hash(fnv1a64(file_bytes(path))) != content_hash:
                return False
    entries = [(track.get("output_name"), track.get("size"),
                track.get("content_hash"))
               for track in recorded.get("audio_tracks", [])]
    for name, size, content_hash in entries:
        if not isinstance(name, str) or not isinstance(size, int):
            return False
        path = out_dir / name
        if not path.exists() or path.stat().st_size != size:
            return False
        if format_hash(fnv1a64(file_bytes(path))) != content_hash:
            return False
    return True


def convert(source: Path, out_dir: Path, ffmpeg: str, ffprobe: str,
            bitrate_kbs: int, source_label: str, frames_mode: bool = False) -> dict:
    """Runs the full conversion and returns the metadata.json structure.

    frames_mode writes the codec-free JPEG sequence instead of a video
    container (see the module docstring); audio is the same per-track wav
    mapping in both modes.
    """
    source_hash = fnv1a64(file_bytes(source))
    probe = probe_streams(ffprobe, source)
    vstream = video_stream(probe)

    fps = parse_rational(vstream.get("avg_frame_rate"))
    if fps is None:
        fps = parse_rational(vstream.get("r_frame_rate"))
    if fps is None:
        raise RuntimeError("source video stream has no usable frame rate")
    fps_num, fps_den = fps

    width = int(vstream["width"])
    height = int(vstream["height"])
    frames = frame_count_for(source, ffprobe, vstream, fps)

    # Theora is preferred when the FFmpeg build can encode it (Godot 4.4
    # decodes Theora only); the frames backend needs no video encoder at all.
    theora = False if frames_mode else theora_encoder_available(ffmpeg)
    video_output_name = FRAME_PATTERN if frames_mode else (
        "video.ogv" if theora else "video.webm")

    tracks = audio_streams(probe)
    facts: dict = {
        "source_path": source_label,
        "source_hash": format_hash(source_hash),
        "frame_width": width,
        "frame_height": height,
        "frame_count": frames,
        "fps_num": fps_num,
        "fps_den": fps_den,
        "video_output_name": video_output_name,
        "backend": "frames" if frames_mode else "video",
        "audio_tracks": [
            {
                "source_index": int(track["index"]),
                "output_name": f"audio-{int(track['index'])}.wav",
                "sample_rate": int(track["sample_rate"]),
                "channels": int(track["channels"]),
            }
            for track in tracks
        ],
    }

    # Idempotence: an existing recording that still describes this source,
    # with every recorded output intact (size + content hash), is kept
    # byte-for-byte — nothing is re-encoded or rewritten.
    metadata_path = out_dir / "metadata.json"
    if metadata_path.exists():
        try:
            recorded = json.loads(metadata_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            recorded = None
        if (isinstance(recorded, dict)
                and recorded_matches_source(recorded, facts, ffmpeg_version_line(ffmpeg))
                and outputs_intact(out_dir, recorded)):
            print(f"convert_fmv: up-to-date {out_dir} (nothing re-encoded)")
            return recorded

    out_dir.mkdir(parents=True, exist_ok=True)

    metadata: dict = {
        "schema_version": 1,
        "source_path": facts["source_path"],
        "source_hash": facts["source_hash"],
        "frame_width": facts["frame_width"],
        "frame_height": facts["frame_height"],
        "frame_count": facts["frame_count"],
        "fps_num": facts["fps_num"],
        "fps_den": facts["fps_den"],
        # Derived, never probed: frames * den / num (same double math as the
        # C++ builder — 1563 * 100 / 2997 = 52.152152152152155 for M01Outro).
        "duration_seconds": facts["frame_count"] * facts["fps_den"] / facts["fps_num"],
        "video_output_name": facts["video_output_name"],
        "video_size": 0,
        "video_content_hash": "0x0000000000000000",
        "ffmpeg_version": ffmpeg_version_line(ffmpeg),
    }

    if frames_mode:
        # Per-frame hashes are the integrity record of the sequence; the
        # aggregate hash covers the frame bytes in order (same FNV encoding).
        metadata["backend"] = "frames"
        metadata["frame_hashes"] = []
        frames_dir = out_dir / "frames"
        encode_frames(ffmpeg, source, frames_dir)
        frame_files = verify_frame_sequence(frames_dir, frames)
        aggregate = FNV_OFFSET_BASIS
        total = 0
        for frame_path in frame_files:
            frame_bytes = file_bytes(frame_path)
            total += len(frame_bytes)
            aggregate = fnv1a64_update(aggregate, frame_bytes)
            metadata["frame_hashes"].append(format_hash(fnv1a64(frame_bytes)))
        metadata["video_size"] = total
        metadata["video_content_hash"] = format_hash(aggregate)
    else:
        video_path = out_dir / metadata["video_output_name"]
        encode_video(ffmpeg, source, video_path, bitrate_kbs, theora)
        video_bytes = file_bytes(video_path)
        metadata["video_size"] = len(video_bytes)
        metadata["video_content_hash"] = format_hash(fnv1a64(video_bytes))

    metadata["audio_tracks"] = []
    for position, track in enumerate(tracks):
        # EVERY source track gets its own wav, named by its source stream
        # index (audio-<track>.wav) — the full mapping, not first-only.
        track_index = int(track["index"])
        name = f"audio-{track_index}.wav"
        track_path = out_dir / name
        encode_audio_track(ffmpeg, source, position, track_path)
        track_bytes = file_bytes(track_path)
        metadata["audio_tracks"].append({
            "source_index": track_index,
            "output_name": name,
            "sample_rate": int(track["sample_rate"]),
            "channels": int(track["channels"]),
            "size": len(track_bytes),
            "content_hash": format_hash(fnv1a64(track_bytes)),
        })

    # Canonical text: fixed key order (insertion order above), 2-space
    # indent, trailing newline. No timestamps, no randomness.
    metadata_path = out_dir / "metadata.json"
    metadata_path.write_text(
        json.dumps(metadata, indent=2, ensure_ascii=True) + "\n",
        encoding="utf-8",
    )
    return metadata


def is_inside_directory(path: Path, root: Path) -> bool:
    """True when `path` resolves at or under `root` (both resolved).

    Used to refuse writing converted content into the original installation;
    a missing path still resolves lexically, so the check works before any
    output directory is created.
    """
    try:
        path.resolve().relative_to(root.resolve())
        return True
    except ValueError:
        return False


def default_source_label(source: Path) -> str:
    """Portable source_path label: relative to JC_GAME_ROOT when the source
    lives inside the original installation, else the normalized path."""
    root = os.environ.get("JC_GAME_ROOT")
    if root:
        try:
            return str(source.resolve().relative_to(Path(root).resolve()))
        except ValueError:
            pass
    return str(source)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source", required=True, type=Path,
                        help="source .bik file (read-only; never modified)")
    parser.add_argument("--output-dir", type=Path, default=None,
                        help="output directory (default: <repo>/build/import/"
                             "video/<source-hash>/)")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--video-bitrate", type=int, default=1500,
                        help="VP8 video bitrate in kbit/s (default 1500; "
                             "ignored with --frames and by the Theora backend)")
    parser.add_argument("--frames", action="store_true",
                        help="write the codec-free JPEG frame sequence "
                             "(frames/%%05d.jpg + per-frame hashes) instead of "
                             "a video container")
    args = parser.parse_args()

    source = args.source
    if not source.is_file():
        print(f"convert_fmv: no such source file: {source}", file=sys.stderr)
        return 1
    if source.suffix.lower() != ".bik":
        print(f"convert_fmv: refusing non-.bik source: {source}", file=sys.stderr)
        return 1

    if args.output_dir is not None:
        out_dir = args.output_dir
    else:
        repo_root = Path(__file__).resolve().parent.parent
        source_hash = fnv1a64(file_bytes(source))
        out_dir = repo_root / "build" / "import" / "video" / ("%016x" % source_hash)

    # The original installation is read-only by contract: refuse an output
    # path inside it (the default build/ path never is).
    install_root = os.environ.get("JC_GAME_ROOT")
    if install_root and is_inside_directory(out_dir, Path(install_root)):
        print(f"convert_fmv: refusing to write inside the original installation: "
              f"{out_dir} (JC_GAME_ROOT={install_root})", file=sys.stderr)
        return 1

    try:
        metadata = convert(source, out_dir, args.ffmpeg, args.ffprobe,
                           args.video_bitrate, default_source_label(source),
                           args.frames)
    except (RuntimeError, OSError, KeyError, ValueError) as error:
        print(f"convert_fmv: {error}", file=sys.stderr)
        return 1

    print(f"convert_fmv: OK {out_dir}")
    print(f"  source: {metadata['source_path']} {metadata['source_hash']}")
    backend = metadata.get("backend", "video")
    print(f"  backend: {backend}")
    print(f"  video:  {metadata['frame_width']}x{metadata['frame_height']} "
          f"{metadata['frame_count']} frames @ {metadata['fps_num']}/"
          f"{metadata['fps_den']} = {metadata['duration_seconds']!r} s "
          f"-> {metadata['video_output_name']} "
          f"({metadata['video_size']} B, {metadata['video_content_hash']})")
    if backend == "frames":
        print(f"  frames: {len(metadata['frame_hashes'])} per-frame hashes "
              f"({metadata['video_output_name']})")
    for track in metadata["audio_tracks"]:
        print(f"  audio:  track {track['source_index']} -> "
              f"{track['output_name']} {track['sample_rate']} Hz "
              f"{track['channels']} ch ({track['size']} B, "
              f"{track['content_hash']})")
    print(f"  toolchain: {metadata['ffmpeg_version']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
