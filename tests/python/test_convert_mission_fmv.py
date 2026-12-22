#!/usr/bin/env python3
"""Self-checks for the mission movie subject index in
tools/convert_mission_fmv.py: the source-stem lookup, the native subject
mapping rows and the deterministic merge into mission_movies.json.

No FFmpeg, no original assets: the pure helpers are exercised on a temporary
video root with synthetic metadata.json files.
"""

import json
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[2] / "tools"
sys.path.insert(0, str(TOOLS))

import convert_mission_fmv  # noqa: E402


def _metadata(video_root: Path, source: str, frame_count: int,
              backend: str = "frames") -> Path:
    stem = source.replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".bik")
    directory = video_root / ("converted-" + stem)
    directory.mkdir(parents=True)
    metadata = directory / "metadata.json"
    metadata.write_text(json.dumps({
        "schema_version": 1,
        "source_path": source,
        "frame_count": frame_count,
        "backend": backend,
    }), encoding="utf-8")
    return metadata


class MovieNameTest(unittest.TestCase):
    def test_posix_and_windows_source_paths(self) -> None:
        self.assertEqual(convert_mission_fmv.movie_name("PC/FMV/M01Intro.bik"), "M01Intro")
        self.assertEqual(convert_mission_fmv.movie_name(r"PC\FMV\M01Outro.bik"), "M01Outro")
        self.assertEqual(convert_mission_fmv.movie_name(""), "")


class ConvertedManifestTest(unittest.TestCase):
    def test_finds_the_conversion_by_source_stem(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            video_root = Path(directory)
            _metadata(video_root, "PC/FMV/M01Intro.bik", 2470)
            _metadata(video_root, "PC/FMV/M01Outro.bik", 1563)
            found = convert_mission_fmv.converted_manifest(video_root, "M01Outro")
            self.assertIsNotNone(found)
            self.assertEqual(found.parent.name, "converted-M01Outro")

    def test_missing_root_or_movie_is_none(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            self.assertIsNone(convert_mission_fmv.converted_manifest(
                Path(directory) / "absent", "M01Intro"))
            self.assertIsNone(convert_mission_fmv.converted_manifest(
                Path(directory), "M01Intro"))

    def test_malformed_metadata_is_ignored(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            video_root = Path(directory)
            broken = video_root / "broken"
            broken.mkdir()
            (broken / "metadata.json").write_text("{not json", encoding="utf-8")
            _metadata(video_root, "PC/FMV/M01Intro.bik", 2470)
            self.assertIsNotNone(convert_mission_fmv.converted_manifest(
                video_root, "M01Intro"))


class MissionIndexEntriesTest(unittest.TestCase):
    def test_a1m1_maps_each_movie_to_its_subjects(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            video_root = Path(directory)
            intro = _metadata(video_root, "PC/FMV/M01Intro.bik", 2470)
            outro = _metadata(video_root, "PC/FMV/M01Outro.bik", 1563)
            entries = convert_mission_fmv.mission_index_entries(video_root, "A1M1")
            subjects = {entry["subject"] for entry in entries}
            self.assertEqual(subjects, {
                "a1m1_intro_sequence",
                "A1M1_fmvoutro_relayed_play",
                "A1M1_fmvoutro_play",
            })
            by_subject = {entry["subject"]: entry for entry in entries}
            self.assertEqual(by_subject["a1m1_intro_sequence"]["manifest"],
                             intro.relative_to(video_root).as_posix())
            self.assertEqual(by_subject["A1M1_fmvoutro_relayed_play"]["manifest"],
                             outro.relative_to(video_root).as_posix())
            self.assertEqual(by_subject["a1m1_intro_sequence"]["frame_count"], 2470)
            self.assertEqual(by_subject["A1M1_fmvoutro_play"]["backend"], "frames")
            self.assertEqual(entries, sorted(entries,
                             key=lambda entry: (entry["movie"], entry["subject"])))

    def test_no_conversion_means_no_entries(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            self.assertEqual(convert_mission_fmv.mission_index_entries(
                Path(directory), "A1M1"), [])


class WriteMissionIndexTest(unittest.TestCase):
    def test_merges_missions_and_keeps_other_rows(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            video_root = Path(directory)
            first = [{"subject": "a1m1_intro_sequence", "movie": "M01Intro",
                      "manifest": "aaa/metadata.json"}]
            second = [{"subject": "b", "movie": "M02", "manifest": "bbb/metadata.json"}]
            path = convert_mission_fmv.write_mission_index(video_root, "A1M1", first)
            convert_mission_fmv.write_mission_index(video_root, "B2M1", second)
            index = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(index["schema_version"],
                             convert_mission_fmv.INDEX_SCHEMA_VERSION)
            self.assertEqual(index["missions"]["A1M1"], first)
            self.assertEqual(index["missions"]["B2M1"], second)
            self.assertEqual(path.read_text(encoding="utf-8"),
                             json.dumps(index, indent=2, sort_keys=True) + "\n")

    def test_empty_entries_remove_the_mission(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            video_root = Path(directory)
            convert_mission_fmv.write_mission_index(video_root, "A1M1", [
                {"subject": "a", "movie": "M01Intro", "manifest": "aaa/metadata.json"}])
            convert_mission_fmv.write_mission_index(video_root, "A1M1", [])
            index = json.loads((video_root / convert_mission_fmv.INDEX_NAME).read_text(
                encoding="utf-8"))
            self.assertNotIn("A1M1", index["missions"])

    def test_malformed_index_is_an_error(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            video_root = Path(directory)
            (video_root / convert_mission_fmv.INDEX_NAME).write_text("[]", encoding="utf-8")
            with self.assertRaises(ValueError):
                convert_mission_fmv.write_mission_index(video_root, "A1M1", [])


if __name__ == "__main__":
    unittest.main()
