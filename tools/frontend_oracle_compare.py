#!/usr/bin/env python3
"""Per-page front-end oracle comparison for justGODOT.

Compares the nine front-end pages captured by ``tools/capture_frontend.gd``
(PNG, 640x360 by default) against oracle PPM frames from the jcause remaster
frontend viewer, and reports one row per page with a recorded threshold.

The nine pages are the reference front-end page order
(``godot/scripts/frontend_menu.gd`` PAGE_ORDER, matching the
``frontend_plan.cpp`` / ``frontend_pc.bl`` page objects):

    main options saveload missions general hud video audio controls

Oracle generation (jcause remaster viewer, EXTERNAL output directory; oracle
images are never committed)::

    ORACLE_DIR="${TMPDIR:-/tmp}/justgodot_frontend_oracle"
    mkdir -p "$ORACLE_DIR"
    for page in main options saveload missions general hud video audio controls; do
      <jcause-tree>/build-remaster/jc2026_viewer \\
        --frontend --headless --menu-config off --no-audio \\
        --menu-background off --menu-page "$page" --menu-select 0 \\
        --window-size 640x360 --stop-after-frames 1 \\
        --screenshot "$ORACLE_DIR/$page.ppm" --root "$JC_GAME_ROOT"
    done

``$JC_GAME_ROOT`` is the directory holding ``pc.tab`` and ``pc*.arc`` (the
same convention as every other corpus tool; the jcause viewer needs that
directory itself, while justGODOT's archive reader also accepts the install
root that contains ``Archives/``). Repeated runs of one page are
byte-identical (checked with ``cmp``).

Capture side (needs a desktop GPU; the headless dummy renderer only skips)::

    godot --path godot --script ../tools/capture_frontend.gd -- \\
        --page=main --output=build/frontend_capture

Then::

    python3 tools/frontend_oracle_compare.py \\
        --oracle "$ORACLE_DIR" --capture build/frontend_capture

Metrics per page (RGB, 0..255):

* ``mae``  mean absolute error over every RGB sample,
* ``p95``  nearest-rank 95th percentile of the per-pixel max-channel error,
* ``nonblank`` / ``distinct``  capture sanity counters (a black frame can
  have a tiny MAE against a dark oracle; it must never pass).

Thresholds are per page in ``PAGE_THRESHOLDS``: ``mae_max``, ``p95_max``,
``min_nonblank``, ``min_distinct``. They keep the tolerance shape of the
desktop-capture cards (MAE <= 24/255, p95 <= 48/255). The W14.17 desktop run
(decoded plan + shipped art) first measured MAE 64.0-78.3 and p95 246-247;
after the front-end parity fixes (contained + dimmed static background,
standard DXT3 block order, alpha-only glyph tint, native Mission Select
composition) all nine pages pass at MAE 4.3-12.3 and p95 16. Do not raise
these numbers to force a pass: re-pin them only from measured front-end
parity.

A missing capture or oracle is reported as SKIP with the reason, never
counted as a pass. Exit status: 0 every page compared and passed, 1 a
compared page failed, 2 an image is missing (unless ``--allow-missing``).

``--self-test`` runs the comparison on synthetic PPM/PNG images, so the
metric and threshold logic is verified on this host even when no capture can
exist. Language: Python 3, standard library only (image decoding is shared
with tools/frame4230_gate.py).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import struct
import sys
import tempfile
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from frame4230_gate import ImageError, read_image  # noqa: E402

PAGES: tuple = (
    "main",
    "options",
    "saveload",
    "missions",
    "general",
    "hud",
    "video",
    "audio",
    "controls",
)

# Per-page acceptance thresholds in 0..255 RGB units. min_nonblank and
# min_distinct mirror the viewer's ppm_check sanity floor (1000 pixels,
# 16 colors) so an empty/black capture can never pass. After the W14.17
# parity fixes the desktop run measures MAE 4.3-12.3 and p95 16: these
# numbers must not be raised to force a pass (see the module docstring).
DEFAULT_THRESHOLD: dict = {
    "mae_max": 24.0,
    "p95_max": 48.0,
    "min_nonblank": 1000,
    "min_distinct": 16,
}
PAGE_THRESHOLDS: dict = {
    "main": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "options": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "saveload": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "missions": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "general": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "hud": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "video": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "audio": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
    "controls": {"mae_max": 24.0, "p95_max": 48.0, "min_nonblank": 1000, "min_distinct": 16},
}


# ---------------------------------------------------------------------------
# Image statistics and comparison.


def image_stats(image: tuple) -> dict:
    """Non-blank pixel count and distinct RGB colors (a dark frame is fine,
    an empty one is not: 'blank' means every channel <= 8)."""
    width, height, data = image
    nonblank = 0
    distinct = set()
    for index in range(0, width * height * 3, 3):
        red = data[index]
        green = data[index + 1]
        blue = data[index + 2]
        if red > 8 or green > 8 or blue > 8:
            nonblank += 1
        distinct.add((red, green, blue))
    return {"nonblank": nonblank, "distinct": len(distinct)}


def percentile(values: list, fraction: float) -> float:
    """Nearest-rank percentile (rank = ceil(fraction * n), 1-based)."""
    if not values:
        return 0.0
    ordered = sorted(values)
    rank = max(1, math.ceil(fraction * len(ordered)))
    return float(ordered[min(rank, len(ordered)) - 1])


def compare_images(capture: tuple, oracle: tuple) -> dict:
    """Metric block for two same-size images (never raises on size)."""
    capture_w, capture_h, capture_data = capture
    oracle_w, oracle_h, oracle_data = oracle
    metrics: dict = {
        "oracle_size": (oracle_w, oracle_h),
        "capture_size": (capture_w, capture_h),
        "size_match": (capture_w, capture_h) == (oracle_w, oracle_h),
    }
    if not metrics["size_match"]:
        return metrics
    total = capture_w * capture_h
    per_pixel_max = []
    absolute_sum = 0
    for pixel in range(total):
        base = pixel * 3
        red = abs(capture_data[base] - oracle_data[base])
        green = abs(capture_data[base + 1] - oracle_data[base + 1])
        blue = abs(capture_data[base + 2] - oracle_data[base + 2])
        absolute_sum += red + green + blue
        per_pixel_max.append(max(red, green, blue))
    metrics["mae"] = absolute_sum / float(total * 3)
    metrics["p95"] = percentile(per_pixel_max, 0.95)
    return metrics


def evaluate_page(page: str, oracle_path: Path, capture_path: Path,
                  threshold: dict) -> dict:
    """One report row. Missing images are SKIP with a reason, never a pass."""
    row: dict = {
        "page": page,
        "threshold": dict(threshold),
        "oracle_path": str(oracle_path),
        "capture_path": str(capture_path),
        "oracle_sha256": "",
        "capture_sha256": "",
        "oracle_size": (),
        "capture_size": (),
        "mae": None,
        "p95": None,
        "nonblank": None,
        "distinct": None,
        "failures": [],
        "status": "",
        "reason": "",
    }
    if not oracle_path.is_file():
        row["status"] = "missing_oracle"
        row["reason"] = "no oracle image: run the viewer command in the docstring"
        return row
    row["oracle_sha256"] = hashlib.sha256(oracle_path.read_bytes()).hexdigest()
    try:
        oracle = read_image(str(oracle_path))
    except ImageError as error:
        row["status"] = "unreadable"
        row["reason"] = "oracle: " + str(error)
        return row
    row["oracle_size"] = (oracle[0], oracle[1])
    if not capture_path.is_file():
        row["status"] = "missing_capture"
        row["reason"] = ("no capture: run tools/capture_frontend.gd on a "
                         "desktop GPU")
        return row
    row["capture_sha256"] = hashlib.sha256(capture_path.read_bytes()).hexdigest()
    try:
        capture = read_image(str(capture_path))
    except ImageError as error:
        row["status"] = "unreadable"
        row["reason"] = "capture: " + str(error)
        return row
    metrics = compare_images(capture, oracle)
    row["oracle_size"] = metrics["oracle_size"]
    row["capture_size"] = metrics["capture_size"]
    stats = image_stats(capture)
    row["nonblank"] = stats["nonblank"]
    row["distinct"] = stats["distinct"]
    if not metrics["size_match"]:
        row["status"] = "failed"
        row["failures"].append(
            "size %dx%d != oracle %dx%d" % (
                metrics["capture_size"][0], metrics["capture_size"][1],
                metrics["oracle_size"][0], metrics["oracle_size"][1]))
        return row
    row["mae"] = metrics["mae"]
    row["p95"] = metrics["p95"]
    if metrics["mae"] > float(threshold["mae_max"]):
        row["failures"].append(
            "mae %.4f > %.4f" % (metrics["mae"], float(threshold["mae_max"])))
    if metrics["p95"] > float(threshold["p95_max"]):
        row["failures"].append(
            "p95 %.1f > %.1f" % (metrics["p95"], float(threshold["p95_max"])))
    if stats["nonblank"] < int(threshold["min_nonblank"]):
        row["failures"].append(
            "nonblank %d < %d" % (stats["nonblank"],
                                  int(threshold["min_nonblank"])))
    if stats["distinct"] < int(threshold["min_distinct"]):
        row["failures"].append(
            "distinct %d < %d" % (stats["distinct"],
                                  int(threshold["min_distinct"])))
    row["status"] = "failed" if row["failures"] else "passed"
    return row


# ---------------------------------------------------------------------------
# Report formatting.


def _size_text(size: tuple) -> str:
    return "%dx%d" % size if size else "-"


def format_report(rows: list, oracle_dir: str, capture_dir: str) -> str:
    lines = [
        "frontend oracle compare",
        "oracle:  %s" % oracle_dir,
        "capture: %s" % capture_dir,
        "",
        "%-10s %-9s %-9s %8s %8s %9s %8s %-18s %s" % (
            "page", "oracle", "capture", "mae", "p95", "nonblank",
            "distinct", "threshold", "status"),
    ]
    compared = passed = failed = missing = 0
    for row in rows:
        threshold = row["threshold"]
        threshold_text = "%.1f/%.1f" % (float(threshold["mae_max"]),
                                        float(threshold["p95_max"]))
        status = row["status"].upper()
        if row["status"] == "passed":
            compared += 1
            passed += 1
        elif row["status"] == "failed":
            compared += 1
            failed += 1
            status = "FAIL (" + "; ".join(row["failures"]) + ")"
        elif row["status"] == "unreadable":
            missing += 1
            status = "SKIP (unreadable: %s)" % row["reason"]
        elif row["status"] == "missing_capture":
            missing += 1
            status = "SKIP (no capture)"
        elif row["status"] == "missing_oracle":
            missing += 1
            status = "SKIP (no oracle)"
        lines.append("%-10s %-9s %-9s %8s %8s %9s %8s %-18s %s" % (
            row["page"],
            _size_text(row["oracle_size"]),
            _size_text(row["capture_size"]),
            "-" if row["mae"] is None else "%.4f" % row["mae"],
            "-" if row["p95"] is None else "%.1f" % row["p95"],
            "-" if row["nonblank"] is None else str(row["nonblank"]),
            "-" if row["distinct"] is None else str(row["distinct"]),
            threshold_text,
            status,
        ))
    lines.append("")
    lines.append("summary: %d pages, %d compared (%d passed, %d failed), "
                 "%d missing/unreadable" % (
                     len(rows), compared, passed, failed, missing))
    if missing:
        lines.append("narrowed: %d page(s) still need a desktop-GPU capture; "
                     "see tools/capture_frontend.gd" % missing)
    return "\n".join(lines)


def rows_json(rows: list) -> str:
    encoded = []
    for row in rows:
        item = dict(row)
        item["oracle_size"] = list(item["oracle_size"])
        item["capture_size"] = list(item["capture_size"])
        encoded.append(item)
    return json.dumps({"pages": encoded}, indent=2, sort_keys=True)


# ---------------------------------------------------------------------------
# Self-test on synthetic images (stdlib PPM/PNG writers).


def _pattern(width: int, height: int, offset: int = 0) -> tuple:
    data = bytearray(width * height * 3)
    for y in range(height):
        for x in range(width):
            base = (y * width + x) * 3
            data[base] = (x * 7 + offset) % 256
            data[base + 1] = (y * 11 + offset * 3) % 256
            data[base + 2] = ((x + y) * 5 + offset * 13) % 256
    return width, height, bytes(data)


def _write_ppm(path: Path, image: tuple) -> None:
    width, height, data = image
    path.write_bytes(b"P6\n%d %d\n255\n" % (width, height) + data)


def _png_chunk(kind: bytes, payload: bytes) -> bytes:
    return (struct.pack(">I", len(payload)) + kind + payload +
            struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def _write_png(path: Path, image: tuple) -> None:
    width, height, data = image
    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)
        raw += data[y * stride:(y + 1) * stride]
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(
        b"\x89PNG\r\n\x1a\n" +
        _png_chunk(b"IHDR", ihdr) +
        _png_chunk(b"IDAT", zlib.compress(bytes(raw), 9)) +
        _png_chunk(b"IEND", b""))


def _degrade(image: tuple, block: tuple, delta: int) -> tuple:
    width, height, data = image
    left, top, block_w, block_h = block
    out = bytearray(data)
    for y in range(top, min(top + block_h, height)):
        for x in range(left, min(left + block_w, width)):
            base = (y * width + x) * 3
            for channel in range(3):
                out[base + channel] = max(
                    0, min(255, out[base + channel] + delta))
    return width, height, bytes(out)


def _black(width: int, height: int) -> tuple:
    return width, height, bytes(width * height * 3)


def _self_test() -> int:
    checks = []

    def check(name: str, condition: bool, detail: str = "") -> None:
        checks.append((name, condition, detail))

    loose = {"mae_max": 10.0, "p95_max": 64.0,
             "min_nonblank": 1000, "min_distinct": 16}
    strict = {"mae_max": 0.5, "p95_max": 32.0,
              "min_nonblank": 1000, "min_distinct": 16}
    with tempfile.TemporaryDirectory(prefix="frontend_oracle_selftest_") as tmp:
        root = Path(tmp)
        oracle_dir = root / "oracle"
        capture_dir = root / "capture"
        oracle_dir.mkdir()
        capture_dir.mkdir()

        base = _pattern(64, 40)
        # 1. Same pixels, different file formats: PPM oracle, PNG capture.
        _write_ppm(oracle_dir / "main.ppm", base)
        _write_png(capture_dir / "main.png", base)
        row = evaluate_page("main", oracle_dir / "main.ppm",
                            capture_dir / "main.png", strict)
        check("identical pixels pass (PPM vs PNG)",
              row["status"] == "passed" and row["mae"] == 0.0 and
              row["p95"] == 0.0,
              str((row["status"], row["mae"], row["p95"])))

        # 2. Colored oracle (values <= 199), a 16x16 block +10 (10% of the
        #    pixels, no clamping): mae is exactly 1.0 and p95 exactly 10.
        colored = _pattern(64, 40, offset=0)
        colored = (64, 40, bytes(min(199, value) for value in colored[2]))
        degraded = _degrade(colored, (8, 8, 16, 16), 10)
        _write_ppm(oracle_dir / "options.ppm", colored)
        _write_png(capture_dir / "options.png", degraded)
        row = evaluate_page("options", oracle_dir / "options.ppm",
                            capture_dir / "options.png", loose)
        check("known block mae and p95",
              row["status"] == "passed" and
              abs(row["mae"] - 1.0) < 1e-9 and row["p95"] == 10.0,
              str((row["status"], row["mae"], row["p95"])))
        row = evaluate_page("options", oracle_dir / "options.ppm",
                            capture_dir / "options.png", strict)
        check("strict threshold rejects the same block",
              row["status"] == "failed",
              str((row["status"], row["failures"])))

        # 3. A black capture fails the non-blank floor even with a loose
        #    threshold: an empty frame is never a pass.
        _write_ppm(oracle_dir / "saveload.ppm", base)
        _write_png(capture_dir / "saveload.png", _black(64, 40))
        row = evaluate_page("saveload", oracle_dir / "saveload.ppm",
                            capture_dir / "saveload.png", loose)
        check("black capture fails min_nonblank",
              row["status"] == "failed" and
              any("nonblank" in failure for failure in row["failures"]),
              str(row["failures"]))

        # 4. Size mismatch is a failure with both sizes, no metrics.
        _write_ppm(oracle_dir / "missions.ppm", base)
        _write_png(capture_dir / "missions.png", _pattern(32, 40))
        row = evaluate_page("missions", oracle_dir / "missions.ppm",
                            capture_dir / "missions.png", loose)
        check("size mismatch fails with sizes",
              row["status"] == "failed" and row["mae"] is None and
              any("size" in failure for failure in row["failures"]),
              str(row["failures"]))

        # 5. Missing capture / missing oracle are SKIPs, never passes.
        _write_ppm(oracle_dir / "video.ppm", base)
        row = evaluate_page("video", oracle_dir / "video.ppm",
                            capture_dir / "video.png", loose)
        check("missing capture skips", row["status"] == "missing_capture",
              row["status"])
        row = evaluate_page("audio", oracle_dir / "audio.ppm",
                            capture_dir / "audio.png", loose)
        check("missing oracle skips", row["status"] == "missing_oracle",
              row["status"])

        # 6. Determinism: the same inputs produce the same row twice.
        first = evaluate_page("main", oracle_dir / "main.ppm",
                              capture_dir / "main.png", strict)
        second = evaluate_page("main", oracle_dir / "main.ppm",
                               capture_dir / "main.png", strict)
        check("deterministic row", repr(first) == repr(second))

        # 7. Report: one line per page plus the summary.
        rows = [
            evaluate_page("main", oracle_dir / "main.ppm",
                          capture_dir / "main.png", strict),
            evaluate_page("video", oracle_dir / "video.ppm",
                          capture_dir / "video.png", loose),
        ]
        report = format_report(rows, str(oracle_dir), str(capture_dir))
        check("report has a row per page and a summary",
              report.count("\nmain ") >= 1 and "summary: 2 pages" in report,
              report.splitlines()[-2:])

        # 8. Threshold table covers exactly the nine pages.
        check("threshold table covers the nine pages",
              tuple(PAGE_THRESHOLDS) == PAGES and
              all(PAGE_THRESHOLDS[page] == DEFAULT_THRESHOLD
                  for page in PAGES),
              str(tuple(PAGE_THRESHOLDS)))

    failed = 0
    for name, condition, detail in checks:
        print("self-test: %s %s%s" % (
            "PASS" if condition else "FAIL", name,
            "" if condition else " (%s)" % detail))
        failed += 0 if condition else 1
    print("frontend_oracle_compare self-test: %s (%d checks)" % (
        "PASS" if failed == 0 else "FAIL", len(checks)))
    return 0 if failed == 0 else 1


# ---------------------------------------------------------------------------
# CLI.


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Compare front-end page captures against jcause oracle "
                    "PPMs, one thresholded row per page.")
    parser.add_argument("--oracle", default="",
                        help="oracle directory with <page>.ppm (external; "
                             "default $JC_FRONTEND_ORACLE)")
    parser.add_argument("--capture", default="build/frontend_capture",
                        help="capture directory with <page>.png "
                             "(default build/frontend_capture)")
    parser.add_argument("--page", action="append", choices=PAGES,
                        help="restrict to one page (repeatable)")
    parser.add_argument("--report", default="",
                        help="write the text report to this path")
    parser.add_argument("--json", default="",
                        help="write the machine-readable report to this path")
    parser.add_argument("--allow-missing", action="store_true",
                        help="do not exit 2 when a capture/oracle is missing")
    parser.add_argument("--list-pages", action="store_true",
                        help="print the nine page names and exit")
    parser.add_argument("--self-test", action="store_true",
                        help="run the synthetic-image self-test and exit")
    args = parser.parse_args(argv)

    if args.list_pages:
        for page in PAGES:
            print(page)
        return 0
    if args.self_test:
        return _self_test()

    oracle_dir = args.oracle or os.environ.get("JC_FRONTEND_ORACLE", "")
    if not oracle_dir:
        parser.error("no oracle directory: pass --oracle DIR or set "
                     "JC_FRONTEND_ORACLE (see the docstring command)")
    pages = tuple(args.page) if args.page else PAGES
    rows = [
        evaluate_page(page, Path(oracle_dir) / (page + ".ppm"),
                      Path(args.capture) / (page + ".png"),
                      PAGE_THRESHOLDS[page])
        for page in pages
    ]
    report = format_report(rows, oracle_dir, args.capture)
    print(report)
    if args.report:
        Path(args.report).write_text(report + "\n", encoding="utf-8")
    if args.json:
        Path(args.json).write_text(rows_json(rows) + "\n", encoding="utf-8")
    if any(row["status"] == "failed" for row in rows):
        return 1
    if any(row["status"].startswith("missing") or
           row["status"] == "unreadable" for row in rows):
        return 0 if args.allow_missing else 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
