#!/usr/bin/env python3
"""Self-checks for the W13.4 converted-content cache key in
tools/convert_fmv.py: the source/schema/toolchain freshness rule, the output
integrity check and the installation write guard.

No FFmpeg, no original assets: the pure helpers are exercised directly.
"""

import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parents[2] / "tools"
sys.path.insert(0, str(TOOLS))

import convert_fmv  # noqa: E402


def _facts() -> dict:
    return {
        "source_path": "PC/FMV/M01Intro.bik",
        "source_hash": "0x0123456789abcdef",
        "frame_width": 1280,
        "frame_height": 720,
        "frame_count": 247,
        "fps_num": 2997,
        "fps_den": 100,
        "video_output_name": "video.webm",
        "audio_tracks": [
            {"source_index": 1, "output_name": "audio-1.wav",
             "sample_rate": 48000, "channels": 2},
        ],
    }


def _recorded(toolchain: str = "ffmpeg version test") -> dict:
    recorded = {
        "schema_version": 1,
        "ffmpeg_version": toolchain,
        "video_size": 4,
        "video_content_hash": "0x0000000000000000",
    }
    recorded.update(_facts())
    return recorded


class RecordedMatchesSourceTest(unittest.TestCase):
    def test_matching_source_schema_and_toolchain_is_fresh(self) -> None:
        self.assertTrue(convert_fmv.recorded_matches_source(
            _recorded(), _facts(), "ffmpeg version test"))

    def test_changed_toolchain_invalidates(self) -> None:
        self.assertFalse(convert_fmv.recorded_matches_source(
            _recorded(), _facts(), "ffmpeg version other"))

    def test_none_toolchain_skips_the_tool_check(self) -> None:
        self.assertTrue(convert_fmv.recorded_matches_source(_recorded(), _facts()))

    def test_changed_schema_version_invalidates(self) -> None:
        recorded = _recorded()
        recorded["schema_version"] = 2
        self.assertFalse(convert_fmv.recorded_matches_source(
            recorded, _facts(), "ffmpeg version test"))

    def test_changed_source_fact_invalidates(self) -> None:
        facts = _facts()
        facts["frame_count"] = 248
        self.assertFalse(convert_fmv.recorded_matches_source(
            _recorded(), facts, "ffmpeg version test"))


class OutputsIntactTest(unittest.TestCase):
    def test_intact_outputs_are_kept_and_tampering_invalidates(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            out_dir = Path(directory)
            video = b"converted video bytes"
            audio = b"converted audio bytes"
            (out_dir / "video.webm").write_bytes(video)
            (out_dir / "audio-1.wav").write_bytes(audio)
            recorded = {
                "video_output_name": "video.webm",
                "video_size": len(video),
                "video_content_hash": convert_fmv.format_hash(
                    convert_fmv.fnv1a64(video)),
                "audio_tracks": [{
                    "output_name": "audio-1.wav",
                    "size": len(audio),
                    "content_hash": convert_fmv.format_hash(
                        convert_fmv.fnv1a64(audio)),
                }],
            }
            self.assertTrue(convert_fmv.outputs_intact(out_dir, recorded))
            (out_dir / "video.webm").write_bytes(b"tampered")
            self.assertFalse(convert_fmv.outputs_intact(out_dir, recorded))
            (out_dir / "audio-1.wav").unlink()
            self.assertFalse(convert_fmv.outputs_intact(out_dir, recorded))


class InstallationGuardTest(unittest.TestCase):
    def test_inside_directory(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertTrue(convert_fmv.is_inside_directory(root, root))
            self.assertTrue(convert_fmv.is_inside_directory(root / "a" / "b", root))
            self.assertFalse(convert_fmv.is_inside_directory(
                root.parent / "sibling", root))

    def test_default_output_directory_is_outside_the_installation(self) -> None:
        # The default is <repo>/build/import/video/<hash>/, never the install.
        with tempfile.TemporaryDirectory() as directory:
            install = Path(directory) / "JustCause"
            install.mkdir()
            default_out = TOOLS.parent / "build" / "import" / "video" / "0123"
            self.assertFalse(convert_fmv.is_inside_directory(default_out, install))

    def test_main_refuses_to_write_inside_the_installation(self) -> None:
        # End to end through main(): a valid .bik source, an output directory
        # inside JC_GAME_ROOT -> exit 1 before any conversion, no output
        # directory created (FFmpeg is never invoked).
        with tempfile.TemporaryDirectory() as directory:
            install = Path(directory) / "JustCause"
            source = install / "PC" / "FMV" / "M01Intro.bik"
            source.parent.mkdir(parents=True)
            source.write_bytes(b"BIK synthetic")
            for output in (install, install / "build" / "video"):
                argv = ["convert_fmv", "--source", str(source),
                        "--output-dir", str(output)]
                with mock.patch.object(sys, "argv", argv), \
                        mock.patch.dict(os.environ, {"JC_GAME_ROOT": str(install)}):
                    self.assertEqual(convert_fmv.main(), 1)
                self.assertFalse(output.exists() and output != install)


if __name__ == "__main__":
    unittest.main()
