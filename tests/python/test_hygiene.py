#!/usr/bin/env python3
"""Self-checks for the W13.4 source-tree path rule in tools/check_hygiene.py.

Pure stdlib unittest: no original assets and no git repository are needed
(check_file takes explicit paths and Report is constructed directly).
"""

import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[2] / "tools"
sys.path.insert(0, str(TOOLS))

import check_hygiene  # noqa: E402


class SourceTreePathDetectionTest(unittest.TestCase):
    def test_detects_posix_home_paths(self) -> None:
        self.assertEqual(
            check_hygiene.find_source_tree_paths(
                'const String ROOT = "/Users/alice/justGODOT/game";'),
            ["/Users/alice/"],
        )
        self.assertEqual(
            check_hygiene.find_source_tree_paths("# /home/bob/checkout/tools/x.py"),
            ["/home/bob/"],
        )

    def test_detects_windows_profile_paths(self) -> None:
        text = r'var root := "C:\Users\carol\JustCause\Archives"'
        self.assertEqual(check_hygiene.find_source_tree_paths(text), ["C:\\Users\\carol\\"])

    def test_detects_each_prefix_once(self) -> None:
        text = "/Users/alice/a\n/Users/alice/b\n/Users/dave/c\n"
        self.assertEqual(
            check_hygiene.find_source_tree_paths(text),
            ["/Users/alice/", "/Users/dave/"],
        )

    def test_ignores_placeholders_and_synthetic_paths(self) -> None:
        for text in (
            'export JC_GAME_ROOT="/path/to/JustCause"',
            "godot --headless --path godot",
            "res://scripts/game_root.gd",
            "user://saves",
            '"C:\\\\build\\\\missions\\\\a1m1_mission.bl"',
            '"/Applications/Godot_mono.app/Contents/MacOS/Godot"',
            '"<dev-tree>/out/render-origin/oracle-sw-4230.ppm"',
        ):
            self.assertEqual(check_hygiene.find_source_tree_paths(text), [], text)


class CheckFileReportTest(unittest.TestCase):
    def test_clean_file_has_no_errors(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "clean.gd").write_text('const ROOT := "res://game"\n', encoding="utf-8")
            report = check_hygiene.Report()
            check_hygiene.check_file(root, "clean.gd", check_hygiene.DEFAULT_MAX_BYTES, report)
            self.assertEqual(report.errors, [])

    def test_home_path_is_an_error(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "leak.cpp").write_text(
                "// built at /Users/alice/justGODOT\nint x = 1;\n", encoding="utf-8")
            report = check_hygiene.Report()
            check_hygiene.check_file(root, "leak.cpp", check_hygiene.DEFAULT_MAX_BYTES, report)
            self.assertEqual(len(report.errors), 1)
            self.assertIn("/Users/alice/", report.errors[0])
            self.assertIn("line 1", report.errors[0])


if __name__ == "__main__":
    unittest.main()
