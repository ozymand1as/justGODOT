#!/usr/bin/env python3
"""Stage a freshly built GDExtension library for the Godot project.

The CMake build writes the native library under ``build/`` (ignored). Godot
loads it from the ``res://bin/...`` path recorded in ``godot/*.gdextension``
(``godot/bin/`` is ignored as well). This script reads that declaration and
copies the matching built library to the ``res://bin/...`` paths that apply to
the selected platform, so the exact target/output name lives in one place: the
``.gdextension`` file.

Usage:
    python3 tools/stage_extension.py [--build-dir build] [--godot-dir godot]
                                     [--platform host|linux|macos|windows|all]
                                     [--allow-missing]

The default platform is the host OS. CI passes ``--platform linux``.

The current CMake build writes the library straight to ``godot/bin/``. In
that case this script reports the destination as already present (and skips
it if it is newer than anything found under the build directory).

Exit status:
    0  staged or found the library, or nothing applies yet
    1  a matching library is declared but no built shared library was found
       (pass --allow-missing to downgrade to a warning)

Python 3 standard library only.
"""

from __future__ import annotations

import argparse
import platform
import shutil
import sys
from pathlib import Path

SHARED_SUFFIXES = (".so", ".dylib", ".dll", ".bundle")

PLATFORM_TOKENS = (
    "linux",
    "macos",
    "windows",
    "android",
    "ios",
    "web",
    "freebsd",
    "openbsd",
    "netbsd",
)

ARCH_TOKENS = ("x86_64", "arm64", "aarch64", "x86", "arm32", "wasm32")


def host_platform() -> str:
    if sys.platform.startswith("linux"):
        return "linux"
    if sys.platform == "darwin":
        return "macos"
    if sys.platform in ("win32", "cygwin"):
        return "windows"
    return ""


def host_arch() -> str:
    machine = platform.machine().lower()
    if machine in ("x86_64", "amd64"):
        return "x86_64"
    if machine in ("arm64", "aarch64"):
        return "arm64"
    return machine


def find_built_libraries(build_dir: Path) -> list[Path]:
    """Return shared libraries under build_dir."""
    libraries: list[Path] = []
    for path in sorted(build_dir.rglob("*")):
        if not path.is_file() or path.is_symlink():
            continue
        if path.name.endswith(SHARED_SUFFIXES):
            libraries.append(path)
    return libraries


def parse_library_entries(extension_file: Path) -> list[tuple[str, str]]:
    """Return (key, res:// path) pairs from the [libraries] section."""
    entries: list[tuple[str, str]] = []
    in_libraries = False
    text = extension_file.read_text(encoding="utf-8")
    for raw in text.splitlines():
        line = raw.split(";", 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and line.endswith("]"):
            in_libraries = line[1:-1].strip().lower() == "libraries"
            continue
        if not in_libraries or "=" not in line:
            continue
        key, value = (part.strip() for part in line.split("=", 1))
        if value.startswith('"') and value.endswith('"'):
            value = value[1:-1]
        entries.append((key, value))
    return entries


def has_platform_token(key: str) -> bool:
    lowered = key.lower()
    return any(token in lowered for token in PLATFORM_TOKENS)


def key_matches(key: str, wanted_platform: str, wanted_arch: str) -> bool:
    """True when a [libraries] key applies to the wanted platform/arch."""
    lowered = key.lower()
    arch_tokens = [token for token in ARCH_TOKENS if token in lowered]
    if arch_tokens:
        normalised = {"aarch64": "arm64"}.get(wanted_arch, wanted_arch)
        if normalised not in arch_tokens:
            return False
    if wanted_platform == "all":
        return has_platform_token(key)
    platform_tokens = [token for token in PLATFORM_TOKENS if token in lowered]
    if not platform_tokens:
        return True  # architecture-only or plain entry: applies to every OS
    return wanted_platform in platform_tokens


def pick_source(libraries: list[Path], destination: Path) -> Path | None:
    """Choose the built library that best matches a destination name."""
    if not libraries:
        return None
    wanted = destination.name
    wanted_stem = wanted.split(".", 1)[0]

    def score(path: Path) -> tuple[int, int, str]:
        name = path.name
        if name == wanted:
            rank = 0
        elif name == f"{wanted_stem}{Path(wanted).suffix}":
            rank = 1
        elif name.startswith(f"{wanted_stem}."):
            rank = 2
        elif name.startswith(wanted_stem):
            rank = 3
        else:
            rank = 4
        # Prefer release builds when names tie, then deterministic order.
        release = 0 if "release" in name else 1
        return (rank, release, str(path))

    return sorted(libraries, key=score)[0]


def resolve_destination(godot_dir: Path, res_path: str) -> Path:
    prefix = "res://"
    relative = res_path[len(prefix) :] if res_path.startswith(prefix) else res_path.lstrip("/")
    return godot_dir / relative


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build"),
        help="CMake build directory to search for built libraries (default: build)",
    )
    parser.add_argument(
        "--godot-dir",
        type=Path,
        default=Path("godot"),
        help="Godot project directory containing *.gdextension (default: godot)",
    )
    parser.add_argument(
        "--platform",
        default="host",
        choices=("host", "linux", "macos", "windows", "all"),
        help="platform entries to stage (default: host)",
    )
    parser.add_argument(
        "--allow-missing",
        action="store_true",
        help="exit 0 with a warning when no built library is found",
    )
    args = parser.parse_args(argv)

    wanted_platform = host_platform() if args.platform == "host" else args.platform
    if not wanted_platform:
        print("stage_extension: cannot detect host platform; pass --platform", file=sys.stderr)
        return 1
    wanted_arch = host_arch()

    godot_dir: Path = args.godot_dir
    build_dir: Path = args.build_dir
    if not godot_dir.is_dir():
        print(f"error: Godot project directory not found: {godot_dir}", file=sys.stderr)
        return 1

    extension_files = sorted(godot_dir.glob("*.gdextension"))
    if not extension_files:
        print("stage_extension: no *.gdextension declared yet; nothing to stage")
        return 0

    libraries = find_built_libraries(build_dir) if build_dir.is_dir() else []
    staged = 0
    present = 0
    missing = 0

    for extension_file in extension_files:
        entries = parse_library_entries(extension_file)
        relevant = [
            (key, res_path)
            for key, res_path in entries
            if key_matches(key, wanted_platform, wanted_arch)
        ]
        if not relevant:
            print(
                f"stage_extension: {extension_file} declares no library for "
                f"{wanted_platform}/{wanted_arch}; skipping"
            )
            continue

        for key, res_path in relevant:
            if not res_path.endswith(SHARED_SUFFIXES):
                print(f"stage_extension: skipping non-library entry {key} = {res_path}")
                continue
            destination = resolve_destination(godot_dir, res_path)
            source = pick_source(libraries, destination)
            if source is None:
                if destination.is_file():
                    present += 1
                    print(f"stage_extension: already present: {destination}  [{key}]")
                else:
                    missing += 1
                    print(
                        f"stage_extension: missing built library for {res_path} "
                        f"(searched {build_dir})",
                        file=sys.stderr,
                    )
                continue
            if destination.is_file() and destination.stat().st_mtime >= source.stat().st_mtime:
                present += 1
                print(f"stage_extension: up to date: {destination}  [{key}]")
                continue
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
            staged += 1
            print(f"stage_extension: {source} -> {destination}  [{key}]")

    if missing and not args.allow_missing:
        return 1
    if staged == 0 and present == 0 and missing == 0:
        print("stage_extension: nothing staged")
    else:
        print(f"stage_extension: staged {staged}, already present {present}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
