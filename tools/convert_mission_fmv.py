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

Usage:
    python3 tools/convert_mission_fmv.py --mission A1M1
        [--game-root DIR] [--ffmpeg PATH] [--ffprobe PATH]
        [--video-bitrate KBS] [--dry-run]

Exit status: 0 when every movie converted (or --dry-run printed the plan),
1 when a movie is missing or a conversion failed. Missing content is reported
per movie with a "skip:" line; nothing is fabricated.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

# Mission id -> (movie names, in intro/outro order). Native configuration:
# see the module docstring for the provenance note.
MISSION_MOVIES: dict[str, tuple[str, ...]] = {
    "A1M1": ("M01Intro", "M01Outro"),
}

REPO_ROOT = Path(__file__).resolve().parent.parent
CONVERTER = REPO_ROOT / "tools" / "convert_fmv.py"


def movie_source(game_root: Path, movie: str) -> Path:
    """The shipped .bik path for one mission movie name."""
    return game_root / "PC" / "FMV" / f"{movie}.bik"


def converter_command(source: Path, ffmpeg: str, ffprobe: str, bitrate: int) -> list[str]:
    """The one-movie converter command line (one driver path, never a copy)."""
    return [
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


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--mission", required=True, choices=sorted(MISSION_MOVIES),
                        help="mission id whose movies to convert")
    parser.add_argument("--game-root", type=Path, default=None,
                        help="original installation root (default: JC_GAME_ROOT)")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    parser.add_argument("--video-bitrate", type=int, default=1500)
    parser.add_argument("--dry-run", action="store_true",
                        help="print the converter commands instead of running them")
    args = parser.parse_args()

    game_root = args.game_root
    if game_root is None:
        root = os.environ.get("JC_GAME_ROOT")
        if not root:
            print("convert_mission_fmv: set JC_GAME_ROOT or pass --game-root",
                  file=sys.stderr)
            return 1
        game_root = Path(root)

    movies = MISSION_MOVIES[args.mission]
    converted = 0
    missing = 0
    failed = 0
    for movie in movies:
        source = movie_source(game_root, movie)
        if not source.is_file():
            print(f"skip: {movie}.bik not under {game_root}")
            missing += 1
            continue
        command = converter_command(source, args.ffmpeg, args.ffprobe, args.video_bitrate)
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

    print(f"convert_mission_fmv: {args.mission}: {converted}/{len(movies)} converted"
          f"{', ' + str(missing) + ' missing' if missing else ''}"
          f"{', ' + str(failed) + ' failed' if failed else ''}")
    if args.dry_run:
        return 0
    return 0 if missing == 0 and failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
