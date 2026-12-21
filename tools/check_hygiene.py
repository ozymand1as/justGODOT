#!/usr/bin/env python3
"""Repository hygiene check for justGODOT.

Fails when something that must never be committed would be committed:

* files under original-installation, build-output or capture directories
  (``game/``, ``build/``, ``out/``, ``godot/bin/``, ``captures/``, ``dumps/``,
  Godot/Python caches);
* files larger than ``--max-bytes`` (default 5 MiB);
* original or binary asset types outside ``tests/fixtures/`` (``.bik``,
  ``.arc``, ``pc.tab``, ``.dds``, executables, saves, ...);
* CRLF line endings in text files;
* hardcoded personal/source-tree absolute paths (``/Users/<name>/``,
  ``/home/<name>/``, ``C:\\Users\\<name>\\``) in text files;
* a malformed ``godot-version.txt``;
* ignore rules that no longer cover the paths above.

The file list comes from git (staged plus untracked-but-not-ignored files), so
the check sees exactly what a ``git add -A`` would pick up. It falls back to a
directory walk when git is unavailable.

Usage:
    python3 tools/check_hygiene.py [--root PATH] [--max-bytes N] [--quiet]

Exit status: 0 clean (warnings allowed), 1 violations found.
Python 3 standard library only; no third-party packages.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

DEFAULT_MAX_BYTES = 5 * 1024 * 1024

# Relative directory prefixes that must never contain committed files.
FORBIDDEN_PREFIXES = (
    "game/",
    "build/",
    "out/",
    "captures/",
    "dumps/",
    "converted/",
    "cache/",
    "godot/bin/",
    "godot/.godot/",
    ".godot/",
    "__pycache__/",
)

# Paths that must be ignored by git. Checked with `git check-ignore`.
REQUIRED_IGNORES = (
    "build/probe.txt",
    # W13.4: converted content (FMV manifests/video/audio) stays under
    # build/import/ and is never committed.
    "build/import/video/probe/metadata.json",
    "build/import/video/probe/video.webm",
    "out/probe.txt",
    "godot/bin/libprobe.so",
    "godot/.godot/probe.txt",
    "game/pc.tab",
    "captures/probe.png",
    "dumps/probe.bin",
    ".DS_Store",
    "__pycache__/probe.pyc",
    "converted/video.ogv",
)

# Must NOT be ignored: synthetic fixtures and docs stay trackable.
REQUIRED_TRACKED = (
    "docs/development.md",
    "tests/fixtures/README.md",
    "godot-version.txt",
)

# Suffix -> reason. Only checked outside tests/fixtures/, which holds small
# synthetic bytes and is allowed to reuse format extensions.
PROPRIETARY_SUFFIXES = {
    ".arc": "original archive volume",
    ".bik": "original Bink video",
    ".bk2": "original Bink video",
    ".dds": "original texture",
    ".exe": "executable binary",
    ".dll": "compiled binary",
    ".dylib": "compiled binary",
    ".so": "compiled binary",
    ".pdb": "debug symbols",
    ".pfx": "original physics data",
    ".sav": "original save file",
    ".sarc": "original archive",
    ".tab": "original pc.tab index",
    ".wad": "original game data",
}

TEXT_SUFFIXES = {
    ".c",
    ".cc",
    ".cfg",
    ".clang-format",
    ".clang-tidy",
    ".cmake",
    ".cpp",
    ".css",
    ".editorconfig",
    ".gdextension",
    ".gd",
    ".gdlintrc",
    ".gitignore",
    ".gitattributes",
    ".h",
    ".hh",
    ".hpp",
    ".html",
    ".import",
    ".inl",
    ".json",
    ".md",
    ".py",
    ".sh",
    ".toml",
    ".tres",
    ".tscn",
    ".txt",
    ".xml",
    ".yml",
    ".yaml",
}

TEXT_NAMES = {
    "CMakeLists.txt",
    "Dockerfile",
    "LICENSE",
    "Makefile",
    "README",
}

VERSION_RE = re.compile(r"^\d+\.\d+(?:\.\d+)?\.(?:stable|beta|rc\d*)(?:\.mono)?\.official\.[0-9a-f]{9}$")

FIXTURES_PREFIX = "tests/fixtures/"

# Absolute personal/source-tree paths that must never be committed. A path
# into a developer's home directory pins the machine (and often the checkout)
# it was written on; shipped code, tools, tests and docs must use a relative
# path, JC_GAME_ROOT or a placeholder instead. Synthetic fixture paths such as
# "C:\\build\\delta.pfx" (the original build machine layout) are NOT personal
# paths and do not match; neither does a conventional tool location like
# /Applications/Godot_mono.app.
SOURCE_TREE_PATH_PATTERNS = (
    re.compile(r"/Users/[^/\s\"'`]+/"),
    re.compile(r"/home/[^/\s\"'`]+/"),
    re.compile(r"[A-Za-z]:\\Users\\[^\\\s\"']+\\"),
)

# Cap for the source-tree path scan: every committed file is already bounded
# by --max-bytes (5 MiB default); the scan reads at most this much so a huge
# file can never stall the check.
PATH_SCAN_BYTES = 2 * 1024 * 1024

# Files that contain the path shapes by design and are not shipped code:
# the rule and its self-check quote the patterns, and the running work log
# records historical absolute paths (not an artifact). Everything else,
# including docs, is scanned.
PATH_SCAN_EXEMPT = (
    "WORKLOG.md",
    "tools/check_hygiene.py",
    "tests/python/test_hygiene.py",
)


class Report:
    def __init__(self) -> None:
        self.errors: list[str] = []
        self.warnings: list[str] = []
        self.checked = 0

    def error(self, path: str, message: str) -> None:
        self.errors.append(f"{path}: {message}")

    def warn(self, path: str, message: str) -> None:
        self.warnings.append(f"{path}: {message}")

    def print(self, quiet: bool) -> None:
        for line in self.errors:
            print(f"error: {line}")
        for line in self.warnings:
            print(f"warning: {line}")
        if not quiet or self.errors:
            state = "FAIL" if self.errors else "ok"
            print(
                f"hygiene: {state} - {self.checked} file(s) checked, "
                f"{len(self.errors)} error(s), {len(self.warnings)} warning(s)"
            )


def git(root: Path, *args: str) -> subprocess.CompletedProcess[bytes] | None:
    try:
        return subprocess.run(
            ["git", "-C", str(root), *args],
            capture_output=True,
            check=False,
        )
    except OSError:
        return None


def is_git_repo(root: Path) -> bool:
    result = git(root, "rev-parse", "--is-inside-work-tree")
    return result is not None and result.returncode == 0


def list_files(root: Path, report: Report) -> list[str]:
    """Return repo-relative paths that git would commit, or a tree walk."""
    if is_git_repo(root):
        result = git(root, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
        if result is not None and result.returncode == 0:
            raw = result.stdout.decode("utf-8", "surrogateescape")
            return sorted({entry for entry in raw.split("\0") if entry})
        report.warn(".", "git ls-files failed; falling back to a directory walk")
    else:
        report.warn(".", "not a git work tree; using a directory walk")

    skipped = {
        ".git",
        ".godot",
        "build",
        "out",
        "game",
        "captures",
        "dumps",
        "converted",
        "cache",
        "third_party",
        "godot-cpp",
        "__pycache__",
        ".venv",
        "venv",
        ".idea",
        ".vscode",
    }
    found: list[str] = []
    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = Path(dirpath).relative_to(root).as_posix()
        dirnames[:] = sorted(
            name
            for name in dirnames
            if name not in skipped and not (rel_dir == "godot" and name == "bin")
        )
        for name in filenames:
            rel = name if rel_dir == "." else f"{rel_dir}/{name}"
            found.append(rel)
    return sorted(found)


def suffix_of(path: str) -> str:
    return Path(path).suffix.lower()


def is_text_file(path: str) -> bool:
    name = Path(path).name
    if name in TEXT_NAMES:
        return True
    if name.startswith((".clang", ".gdlint", ".editorconfig", ".git")):
        return True
    return suffix_of(path) in TEXT_SUFFIXES


def find_source_tree_paths(text: str) -> list[str]:
    """Returns the personal/source-tree absolute path prefixes found in text.

    Matches a POSIX home directory (``/Users/<name>/``, ``/home/<name>/``) and
    a Windows profile (``C:\\Users\\<name>\\``). Deduplicated in first-seen
    pattern order. Pure string logic: no filesystem access.
    """
    found: list[str] = []
    for pattern in SOURCE_TREE_PATH_PATTERNS:
        for match in pattern.finditer(text):
            value = match.group(0)
            if value not in found:
                found.append(value)
    return found


def check_source_tree_paths(full: Path, rel: str, report: Report) -> None:
    """Errors on hardcoded personal/source-tree paths inside one text file."""
    if rel in PATH_SCAN_EXEMPT:
        return
    try:
        with full.open("rb") as handle:
            raw = handle.read(PATH_SCAN_BYTES)
    except OSError:
        report.warn(rel, "unreadable while checking source-tree paths")
        return
    text = raw.decode("utf-8", "replace")
    for prefix in find_source_tree_paths(text):
        line = text.count("\n", 0, text.find(prefix)) + 1
        report.error(
            rel,
            f"hardcoded source-tree path {prefix!r} at line {line}; "
            "use JC_GAME_ROOT, a relative path or a placeholder",
        )


def check_ignores(root: Path, report: Report) -> None:
    if not is_git_repo(root):
        report.warn(".gitignore", "skipped ignore probe: not a git work tree")
        return

    for probe in REQUIRED_IGNORES:
        result = git(root, "check-ignore", "-q", "--no-index", probe)
        if result is None or result.returncode != 0:
            report.error(".gitignore", f"does not ignore {probe!r}")

    for probe in REQUIRED_TRACKED:
        if not (root / probe).exists():
            report.warn(probe, "expected file is missing")
        result = git(root, "check-ignore", "-q", "--no-index", probe)
        if result is not None and result.returncode == 0:
            report.error(".gitignore", f"unexpectedly ignores tracked path {probe!r}")

    fixtures_probe = "tests/fixtures/synthetic_probe.bin"
    result = git(root, "check-ignore", "-q", "--no-index", fixtures_probe)
    if result is not None and result.returncode == 0:
        report.error(".gitignore", f"unexpectedly ignores synthetic fixture {fixtures_probe!r}")


def check_version_file(root: Path, report: Report) -> None:
    path = root / "godot-version.txt"
    if not path.is_file():
        report.error("godot-version.txt", "missing; record the pinned Godot version here")
        return

    data = path.read_bytes()
    text = data.decode("utf-8", "replace")
    if not data.endswith(b"\n"):
        report.error("godot-version.txt", "must end with a single newline")
    lines = text.splitlines()
    if len(lines) != 1:
        report.error("godot-version.txt", f"must contain exactly one line, found {len(lines)}")
        return
    value = lines[0]
    if value != value.strip():
        report.error("godot-version.txt", "leading or trailing whitespace")
        return
    if not VERSION_RE.match(value):
        report.error(
            "godot-version.txt",
            f"{value!r} is not a full Godot version string "
            "(expected e.g. 4.4.stable.mono.official.4c311cbee)",
        )


def check_file(root: Path, rel: str, max_bytes: int, report: Report) -> None:
    report.checked += 1
    full = root / rel

    for prefix in FORBIDDEN_PREFIXES:
        if rel.startswith(prefix):
            report.error(rel, f"lives under {prefix!r}, which must never be committed")
            return

    try:
        stat = full.stat()
    except OSError:
        report.warn(rel, "listed by git but not readable in the working tree")
        return

    if stat.st_size > max_bytes:
        report.error(
            rel,
            f"{stat.st_size} bytes exceeds the {max_bytes} byte limit "
            "(move it to an ignored directory or justify it in tests/fixtures/README.md)",
        )

    in_fixtures = rel.startswith(FIXTURES_PREFIX)
    if not in_fixtures:
        suffix = suffix_of(rel)
        reason = PROPRIETARY_SUFFIXES.get(suffix)
        if reason:
            report.error(rel, f"looks like {reason}; keep it outside the repository")

    if not is_text_file(rel) or stat.st_size == 0:
        return

    try:
        with full.open("rb") as handle:
            sample = handle.read(64 * 1024)
    except OSError:
        report.warn(rel, "unreadable while checking line endings")
        return

    if b"\0" in sample:
        report.warn(rel, "text file contains NUL bytes")
        return
    if b"\r\n" in sample:
        report.error(rel, "CRLF line endings; use LF (see .editorconfig)")
    if not sample.endswith(b"\n") and stat.st_size <= 64 * 1024:
        report.warn(rel, "no trailing newline")
    check_source_tree_paths(full, rel, report)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Check justGODOT for files that must never be committed.",
    )
    parser.add_argument(
        "--root",
        default=Path(__file__).resolve().parent.parent,
        type=Path,
        help="repository root (default: parent of tools/)",
    )
    parser.add_argument(
        "--max-bytes",
        default=DEFAULT_MAX_BYTES,
        type=int,
        help=f"largest allowed committed file in bytes (default: {DEFAULT_MAX_BYTES})",
    )
    parser.add_argument("--quiet", action="store_true", help="print only problems and the summary")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    if not root.is_dir():
        print(f"error: root {root} is not a directory", file=sys.stderr)
        return 2

    report = Report()
    files = list_files(root, report)
    for rel in files:
        check_file(root, rel, args.max_bytes, report)
    check_ignores(root, report)
    check_version_file(root, report)

    report.print(args.quiet)
    return 1 if report.errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
