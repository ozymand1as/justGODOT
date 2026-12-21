#!/usr/bin/env python3
"""Check that every platform export list mirrors the GDExtension entry point.

The macOS exported-symbols list, the Linux version script and the Windows
``.def`` file must all expose exactly one symbol: the ``entry_symbol`` declared
in ``godot/just_godot.gdextension``. Everything else (JoltPhysics, godot-cpp,
the JC libraries) must stay private so the host's own JoltPhysics cannot
interleave with the pinned version linked into the extension.

Platform spelling differs by object format, not by intent:

* Mach-O decorates C symbols with a leading underscore
  (``_just_godot_library_init``);
* ELF and COFF x64 use the plain name (``just_godot_library_init``).

Usage:
    python3 tools/check_exported_symbols.py [--root PATH] [--macos-list FILE]

``--macos-list`` is the generated ``just_godot_exports.list`` in the build
directory; it is checked only when given (macOS builds). Exit status is 0 when
all lists agree, 1 otherwise. Python 3 standard library only.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

GDEXTENSION_FILE = Path("godot") / "just_godot.gdextension"
LINUX_MAP_FILE = Path("cmake") / "just_godot_exports.linux.map"
WINDOWS_DEF_FILE = Path("cmake") / "just_godot_exports.windows.def"


class CheckError(Exception):
    """A platform export list does not match the entry point."""


def read_entry_symbol(root: Path) -> str:
    text = (root / GDEXTENSION_FILE).read_text(encoding="utf-8")
    match = re.search(r'^\s*entry_symbol\s*=\s*"([^"]+)"', text, re.MULTILINE)
    if not match:
        raise CheckError(f"{GDEXTENSION_FILE}: no entry_symbol declared")
    return match.group(1)


def parse_macos_list(text: str) -> tuple[str, ...]:
    symbols = []
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if line:
            symbols.append(line)
    return tuple(symbols)


def _strip_script_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    return re.sub(r"#[^\n]*", "", text)


def parse_linux_map(text: str) -> tuple[tuple[str, ...], tuple[str, ...]]:
    body = _strip_script_comments(text)
    if body.count("{") != 1 or body.count("}") != 1:
        raise CheckError("Linux version script must contain exactly one block")
    # A clause runs until the next clause or the closing brace; each symbol
    # inside it is terminated by ';'.
    global_match = re.search(r"\bglobal\s*:\s*(.*?)(?=\blocal\s*:|\})", body, re.DOTALL)
    local_match = re.search(r"\blocal\s*:\s*(.*?)\}", body, re.DOTALL)
    if not global_match:
        raise CheckError("Linux version script has no 'global:' clause")
    if not local_match:
        raise CheckError("Linux version script has no 'local:' clause")

    def symbols(clause: str) -> tuple[str, ...]:
        return tuple(part for part in re.split(r"[\s;]+", clause) if part)

    return symbols(global_match.group(1)), symbols(local_match.group(1))


def parse_windows_def(text: str) -> tuple[str, ...]:
    lines = []
    for raw in text.splitlines():
        line = raw.split(";", 1)[0].strip()
        if line:
            lines.append(line)
    if not lines or lines[0].upper() != "EXPORTS":
        raise CheckError("Windows .def must start with an EXPORTS section")

    exports = []
    for line in lines[1:]:
        # name[=internal][@ordinal [NONAME]] [DATA] [PRIVATE]
        token = line.split()[0]
        exports.append(token.split("=", 1)[0].split("@", 1)[0])
    return tuple(exports)


def check(root: Path, macos_list: Path | None) -> list[str]:
    entry = read_entry_symbol(root)
    checked = []

    linux_global, linux_local = parse_linux_map(
        (root / LINUX_MAP_FILE).read_text(encoding="utf-8")
    )
    if linux_global != (entry,):
        raise CheckError(
            f"{LINUX_MAP_FILE}: global symbols {linux_global} != ('{entry}',)"
        )
    if linux_local != ("*",):
        raise CheckError(
            f"{LINUX_MAP_FILE}: local clause must be '*' to hide everything else, "
            f"got {linux_local}"
        )
    checked.append("linux")

    windows_exports = parse_windows_def(
        (root / WINDOWS_DEF_FILE).read_text(encoding="utf-8")
    )
    if windows_exports != (entry,):
        raise CheckError(
            f"{WINDOWS_DEF_FILE}: exports {windows_exports} != ('{entry}',)"
        )
    checked.append("windows")

    if macos_list is not None:
        macos_symbols = parse_macos_list(macos_list.read_text(encoding="utf-8"))
        expected = (f"_{entry}",)
        if macos_symbols != expected:
            raise CheckError(f"{macos_list}: symbols {macos_symbols} != {expected}")
        checked.append("macos")

    return checked


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="repository root (default: parent of this script)",
    )
    parser.add_argument(
        "--macos-list",
        type=Path,
        default=None,
        help="generated macOS exported-symbols list to check (optional)",
    )
    args = parser.parse_args(argv)

    try:
        checked = check(args.root.resolve(), args.macos_list)
    except (CheckError, OSError) as error:
        print(f"exported symbols: FAIL: {error}", file=sys.stderr)
        return 1

    entry = read_entry_symbol(args.root.resolve())
    print(f"exported symbols: OK: {entry} only [{', '.join(checked)}]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
