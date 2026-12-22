#!/usr/bin/env python3
"""Convert the FMV movies one mission needs (playability plan W11.1).

A thin driver over tools/convert_fmv.py: it resolves the mission's movie names
to source .bik files under the original installation, then runs the one-movie
converter for each. The output layout is the converter's canonical
build/import/video/<source-hash>/{video.webm,audio-<track>.wav,metadata.json}
(untracked; the installation is read-only).

Mission -> movie table (NATIVE configuration, never promoted to decoded):
the A1M1 mission `.bl` names the play/stop tokens of its two CGuiFMVObject
rows (a1m1_intro_sequence / A1M1_fmvoutro_relayed_play) but ships no .bik file
name. The intro/outro movie pairing below is the original game's naming
convention and the playability plan's stated mapping (A1M1: M01Intro.bik,
M01Outro.bik), so it is labelled native tooling/config policy, not an
oracle-measured fact.

The same native table maps each movie to the mission VM subjects that request
it. After conversion (or with --index-only, from an existing conversion) the
driver writes build/import/video/mission_movies.json: the index
JCGameRoot.register_mission_movies reads to register a converted movie under
its mission subject. One index entry per subject, paths relative to the video
root; the mapping lives here only, never copied into GDScript.

Usage:
    python3 tools/convert_mission_fmv.py --mission A1M1
        [--game-root DIR] [--ffmpeg PATH] [--ffprobe PATH]
        [--video-bitrate KBS] [--frames] [--index-only] [--dry-run]

--frames passes the codec-free frame-sequence backend to the converter (needed
on an FFmpeg without a Theora encoder). --index-only writes no media: it only
refreshes the subject index from conversions already under the video root.

Exit status: 0 when every movie converted (or --dry-run printed the plan) and
the index was refreshed, 1 when a movie is missing or a conversion failed.
Missing content is reported per movie with a "skip:" line; nothing is
fabricated.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

# Mission id -> (movie names, in intro/outro order). Native configuration:
# see the module docstring for the provenance note.
MISSION_MOVIES: dict[str, tuple[str, ...]] = {
    "A1M1": ("M01Intro", "M01Outro"),
}

# Mission id -> movie name -> the mission VM subjects that request it. Native
# configuration with the same provenance as the table above: the A1M1
# CGuiFMVObject rows name these play tokens. A1M1_fmvoutro_play is the
# safehouse trigger token that relays to the outro row, so it names the same
# M01Outro conversion.
MISSION_MOVIE_SUBJECTS: dict[str, dict[str, tuple[str, ...]]] = {
    "A1M1": {
        "M01Intro": ("a1m1_intro_sequence",),
        "M01Outro": ("A1M1_fmvoutro_relayed_play", "A1M1_fmvoutro_play"),
    },
}

INDEX_NAME = "mission_movies.json"
INDEX_SCHEMA_VERSION = 1

REPO_ROOT = Path(__file__).resolve().parent.parent
CONVERTER = REPO_ROOT / "tools" / "convert_fmv.py"
VIDEO_ROOT = REPO_ROOT / "build" / "import" / "video"


def movie_source(game_root: Path, movie: str) -> Path:
    """The shipped .bik path for one mission movie name."""
    return game_root / "PC" / "FMV" / f"{movie}.bik"


def converter_command(source: Path, ffmpeg: str, ffprobe: str, bitrate: int,
                      frames: bool = False) -> list[str]:
    """The one-movie converter command line (one driver path, never a copy)."""
    command = [
        sys.executable,
        str(CONVERTER),
        "--source",
        str(source),
        "--ffmpeg",
        ffmpeg,
        "--ffprobe",
        ffprobe,
        "--video-bitrate",
        str(bitrate),
    ]
    if frames:
        command.append("--frames")
    return command


def movie_name(source_path: str) -> str:
    """The .bik stem of a manifest source path (POSIX or Windows separators)."""
    name = source_path.replace("\\", "/").rsplit("/", 1)[-1]
    return name[:-4] if name.lower().endswith(".bik") else name


def converted_manifest(video_root: Path, movie: str) -> Path | None:
    """The metadata.json of the conversion whose source stem is `movie`.

    The output directory is the source content hash, so scanning the manifest's
    recorded source path is the only reliable lookup (no second hash
    implementation here). Sorted iteration keeps the pick deterministic.
    """
    if not video_root.is_dir():
        return None
    for directory in sorted(video_root.iterdir()):
        metadata = directory / "metadata.json"
        if not directory.is_dir() or not metadata.is_file():
            continue
        try:
            recorded = json.loads(metadata.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if isinstance(recorded, dict) and movie_name(
                str(recorded.get("source_path", ""))) == movie:
            return metadata
    return None


def mission_index_entries(video_root: Path, mission: str) -> list[dict]:
    """One index entry per mission subject whose movie conversion exists."""
    entries: list[dict] = []
    subjects = MISSION_MOVIE_SUBJECTS.get(mission, {})
    for movie in MISSION_MOVIES.get(mission, ()):
        metadata_path = converted_manifest(video_root, movie)
        if metadata_path is None:
            continue
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
        manifest = metadata_path.relative_to(video_root).as_posix()
        for subject in subjects.get(movie, ()):
            entries.append({
                "subject": subject,
                "movie": movie,
                "manifest": manifest,
                "backend": str(metadata.get("backend", "video")),
                "frame_count": int(metadata.get("frame_count", 0)),
            })
    entries.sort(key=lambda entry: (entry["movie"], entry["subject"]))
    return entries


def read_index(index_path: Path) -> dict:
    """The existing index, or a fresh one; malformed content is an error."""
    if not index_path.is_file():
        return {"schema_version": INDEX_SCHEMA_VERSION, "missions": {}}
    parsed = json.loads(index_path.read_text(encoding="utf-8"))
    if not isinstance(parsed, dict) or not isinstance(parsed.get("missions"), dict):
        raise ValueError(f"malformed movie index: {index_path}")
    parsed["schema_version"] = INDEX_SCHEMA_VERSION
    return parsed


def write_mission_index(video_root: Path, mission: str, entries: list[dict]) -> Path:
    """Merge one mission's entries into the video-root index (deterministic)."""
    index_path = video_root / INDEX_NAME
    index = read_index(index_path)
    if entries:
        index["missions"][mission] = entries
    else:
        index["missions"].pop(mission, None)
    video_root.mkdir(parents=True, exist_ok=True)
    temporary = index_path.with_suffix(".json.tmp")
    temporary.write_text(json.dumps(index, indent=2, sort_keys=True) + "\n",
                         encoding="utf-8")
    temporary.replace(index_path)
    return index_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--mission", required=True, choices=sorted(MISSION_MOVIES),
                        help="mission id whose movies to convert")
    parser.add_argument("--game-root", type=Path, default=None,
                        help="original installation root (default: JC_GAME_ROOT)")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--video-bitrate", type=int, default=1500)
    parser.add_argument("--frames", action="store_true",
                        help="convert to the codec-free frame sequence")
    parser.add_argument("--index-only", action="store_true",
                        help="write no media: refresh the subject index from existing conversions")
    parser.add_argument("--dry-run", action="store_true",
                        help="print the converter commands instead of running them")
    args = parser.parse_args()

    movies = MISSION_MOVIES[args.mission]
    converted = 0
    missing = 0
    failed = 0
    if not args.index_only:
        game_root = args.game_root
        if game_root is None:
            root = os.environ.get("JC_GAME_ROOT")
            if not root:
                print("convert_mission_fmv: set JC_GAME_ROOT or pass --game-root",
                      file=sys.stderr)
                return 1
            game_root = Path(root)
        for movie in movies:
            source = movie_source(game_root, movie)
            if not source.is_file():
                print(f"skip: {movie}.bik not under {game_root}")
                missing += 1
                continue
            command = converter_command(source, args.ffmpeg, args.ffprobe,
                                        args.video_bitrate, args.frames)
            if args.dry_run:
                print("run:", " ".join(command))
                converted += 1
                continue
            print(f"convert: {movie} ({source})")
            if subprocess.run(command).returncode != 0:
                print(f"failed: {movie}.bik", file=sys.stderr)
                failed += 1
            else:
                converted += 1

    if args.dry_run:
        print(f"convert_mission_fmv: {args.mission}: {converted}/{len(movies)} planned")
        return 0

    try:
        entries = mission_index_entries(VIDEO_ROOT, args.mission)
        index_path = write_mission_index(VIDEO_ROOT, args.mission, entries)
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f"convert_mission_fmv: movie index failed: {error}", file=sys.stderr)
        return 1
    print(f"index: {args.mission}: {len(entries)} subject(s) -> {index_path}")
    if args.index_only:
        return 0 if entries else 1

    print(f"convert_mission_fmv: {args.mission}: {converted}/{len(movies)} converted"
          f"{', ' + str(missing) + ' missing' if missing else ''}"
          f"{', ' + str(failed) + ' failed' if failed else ''}")
    return 0 if missing == 0 and failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
