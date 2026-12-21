#!/usr/bin/env python3
"""HEADLESS frame-4230 metric gate for justGODOT (docs/next-steps.md step 12,
"Frame-4230 gates" bullet; docs/decoding-reference.md section 5.2).

Computes the gate metrics between a RENDERED frame image and a REFERENCE
image, then compares them against the NAMED BASELINES from the frame-4230
re-measure. The gate itself needs a rendered frame (GPU/frontend); this tool
is the headless half: metric computation + baseline comparison. Rendering is
deferred to the user (see "Run procedure" below).

Metric conventions (MIRROR of tools/render_compare.py in the jcause-rework
tree, which produced the named baselines — cited, not copied):
  psnr      10*log10(255^2 / MSE), MSE over every RGB channel; inf if equal
  ssim      ONE GLOBAL window on Rec.709 luma
            Y = 0.2126 R + 0.7152 G + 0.0722 B (0..255)
            SSIM = (2*ux*uy + C1)(2*cov + C2) /
                   ((ux^2 + uy^2 + C1)(sx^2 + sy^2 + C2))
            with population mean/variance, C1=(0.01*255)^2, C2=(0.03*255)^2.
            This is the single-window (global) form, NOT the 11x11 local
            windows of Wang et al. — the baseline convention is the
            single-window form and is what the gate must match.
  mean_abs  mean |a-b| over every channel (an ERROR: lower is better)

Named baselines (world region, 640x480 oracle frame, world mask excludes the
minimap 540,0,100,112 and the player rectangle 240,170,165,310):
  composition+sun  PSNR 16.3561  SSIM 0.604380  mean_abs 19.6193   <- gate
  stand-in         PSNR 16.3449  SSIM 0.555720  mean_abs 22.4097   (worse)
Evidence: jcause-rework/docs/m11-terrain-composition.md (re-measure table,
"composition + sun" row) and docs/decoding-reference.md section 5.2 ("Rework
M11 made composition + sun the default after a frame-4230 re-measure"). The
stand-in is the worse reference; the gate requires the rendered frame to MEET
or EXCEED composition+sun: psnr >= 16.3561, ssim >= 0.604380,
mean_abs <= 19.6193 (mean_abs is an error, so "exceed" means lower).

ROIs: the full frame and the world region (full frame minus the decoded world
mask excludes) are always computed. Named ROIs (terrain, water, shadow, hud,
plus the decoded beach/interior bands and the player rect) use the table below.
terrain and water are DERIVED from the oracle row scan (band means + the
decoded interior-band boundary); the shadow ROI is DIAGNOSTIC-ONLY (its bbox
is in mask TEXTURE space, no screen projection decoded); hud, beach, interior
and player are DECODED (cited per row). All ROIs are stored as normalized
fractions of the image, so they scale to any capture resolution; override with
--roi / --roi-config.

Language: Python 3, standard library ONLY (same contract as
tools/check_hygiene.py). No PIL/numpy/skimage/cv2 is installed in this
environment (verified 2026-12-18, Python 3.15), and the two input formats
needed — binary P6 PPM (the oracle capture) and non-interlaced PNG (Godot
frontend screenshots) — decode with stdlib zlib/struct alone. A C++ tool
would require a new build target and a hand-written PNG decoder with zero
benefit; this tool adds no build-system surface and cannot regress the C++
suite. PNG reader supports bit depths 8/16 and color types 0 (gray), 2 (RGB),
3 (palette), 4 (gray+alpha), 6 (RGBA); alpha is dropped (metrics are RGB);
interlaced (Adam7) PNGs are rejected with a clear message.

Run procedure (how the user obtains the two images):
  1. REFERENCE (frame-4230 oracle): the original-tree capture
     out/render-origin/oracle-sw-4230.ppm (640x480 binary P6 PPM, SHA-256
     fe59a861...01eb88, matching the jcause-rework m11 doc citation; "not
     committed" per that doc). It is NOT in this repo and NOT under
     JC_GAME_ROOT, so no in-repo default exists. Pass it explicitly:
       --reference <dev-tree>/out/render-origin/oracle-sw-4230.ppm
     or export JC_FRAME4230_REFERENCE=<that path> (the tool's only default
     lookup). The original installation is READ-ONLY: this tool only reads it.
     Regenerate the oracle with the jcause software-renderer pipeline
     (jcause docs/jc2026-remaster.md; read-only over the installation):
       JCAUSE_AUDIO=0 native_image_n3 --image game/JustCause.exe \
         --renderer software --clock fixed --fixed-step 1/30 \
         --replay-input <route.jcin> --render-from <N-10> \
         --present-path-at <N>:<out.ppm> --camera-at <N-1>:<cam.txt> \
         --stop-after-present <N>
  2. RENDERED (Godot frontend capture of frame 4230): run the game frontend
     (NOT --headless; the gate metrics need a real GPU-presented frame), seek
     to the frame-4230 camera state — eye (14803.628,123.680,-13790.794),
     target (14607.6937,-103.3252,-13799.6454), FOV 65 (decoding-reference
     sections 5.2/7) — and capture a 640x480 PNG screenshot to match the
     oracle. The in-repo capture path is the W2.9 game_root mode:
       godot --path godot -- --frame4230=build/frame4230_capture.png \
           [--frame4230-mission=A1M1] [--frame4230-keep-hud] \
           [--frame4230-keep-player]
     or the standalone driver
       godot --path godot --script ../tools/capture_frame4230.gd -- \
           --frame4230=build/frame4230_capture.png
     It places the live Camera3D at the decoded transform (the same
     JCWorldAssembler.frame_camera_params composition as the
     "Frame4230Camera" scene node), waits a fixed warm-up and saves one PNG.
     Without a display server it prints a labelled SKIP and writes nothing.
     The rendered and reference images must have the SAME dimensions (the
     metric compares pixel for pixel): capture at 640x480 like the oracle.
     Other sizes work only when both images share them; the baselines were
     measured at 640x480, so the tool flags non-640x480 comparisons as
     indicative.
  3. Run:
       python3 tools/frame4230_gate.py --rendered frame4230.png \
           --reference oracle-sw-4230.ppm
     Optional: --roi-config roi.json ({"name":[x,y,w,h]} pixels or
     {"name":{"norm":[x,y,w,h]}}), repeated --roi name=x,y,w,h (pixels),
     repeated --exclude x,y,w,h (extra world exclusions), --mask x,y,w,h
     (restrict analysis), --no-world-excludes, --baseline
     {composition-sun,stand-in,off}, --json PATH (strict JSON; psnr written
     as the string "inf" when infinite), --list-roi, --roi-stats PATH
     (measure the default ROIs on one image: reprints the row-scan bands),
     --self-test.

Exit status: 0 gate PASS (or --baseline off), 1 gate FAIL, 2 usage/IO error.

Determinism: identical inputs -> byte-identical output. Pure arithmetic in a
fixed iteration order (same accumulation order as render_compare.py), no
wall-clock, no map-iteration-order dependence, no randomness.

Provenance labels appear on every decoded/derived value and every diagnostic
rect (see BASELINES / DEFAULT_ROIS / WORLD_EXCLUDES below).

DEFERRED (needs a rendered frame / GPU / frontend — this tool only computes
their ROI metrics once a frame is supplied): the frame-4230 render itself;
the projected shadow-mask 1024^2 X8R8G8B8 exact-receiver-UV verification and
the TerrainDetailHighEnd overlay pixel check (decoding-reference section
5.6); any GPU work.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
import zlib

# --- metric constants (render_compare.py convention; cited in the docstring)
C1 = (0.01 * 255.0) ** 2
C2 = (0.03 * 255.0) ** 2
LUMA_R = 0.2126  # Rec.709
LUMA_G = 0.7152
LUMA_B = 0.0722

# --- named baselines (DECODED; evidence in the module docstring) ------------
# World region, 640x480 oracle, excludes minimap+player (WORLD_EXCLUDES).
# Source: jcause-rework/docs/m11-terrain-composition.md re-measure table;
# docs/decoding-reference.md section 5.2 "Rework M11" paragraph.
# mean_abs is an ERROR (lower is better): the m11 doc says the decoded
# composition "improves structure (SSIM) and mean error".
BASELINES = {
    # DECODED: the better reference; the gate target.
    "composition-sun": {"psnr": 16.3561, "ssim": 0.604380, "mean_abs": 19.6193},
    # DECODED: the worse reference (stand-in terrain, no decoded sun).
    "stand-in": {"psnr": 16.3449, "ssim": 0.555720, "mean_abs": 22.4097},
}
DEFAULT_BASELINE = "composition-sun"

# --- world mask excludes (DECODED; m11 doc + compare-world.json) ------------
# x,y,w,h in the 640x480 oracle frame: minimap and player rectangles removed
# from the world region. Scaled proportionally for other capture sizes.
WORLD_EXCLUDES = (
    {"name": "minimap", "rect": (540, 0, 100, 112)},   # DECODED (m11 doc)
    {"name": "player", "rect": (240, 170, 165, 310)},  # DECODED (m11 doc)
)
ORACLE_SIZE = (640, 480)

# --- default named ROIs ------------------------------------------------------
# rect_norm = (x, y, w, h) as fractions of the image (640x480 oracle space,
# scaled to any size). Every row carries a derivation comment naming its
# source. kind semantics:
#   "decoded"    rect comes from decoded game data (m11 region table / world
#                mask), cited in the provenance; the oracle scan is a check.
#   "derived"    rect comes from the oracle row scan itself (band means and a
#                named boundary), re-measured with --roi-stats.
#   "diagnostic" not a screen-space metric rect (reported, never a gate
#                input); the shadow mask bbox is in mask TEXTURE space.
# The oracle (oracle-sw-4230.ppm) is external and never committed;
# --roi-stats reprints every measurement for any image, so each derivation is
# repeatable.
#
# No sky ROI: the decoded pitch is -49.17 deg and the 65 deg FOV is vertical
# (half-FOV 32.5 deg), so the horizon stays off-screen above the frame; the
# oracle's top rows are shore terrain. A sky rectangle would select no pixels.
#
# Reference composition (oracle-sw-4230.ppm, 640x480, measured with
# --roi-stats): rows 0..159 mean Rec.709 luma 121.84 (shore/beach terrain),
# rows 160..479 mean 53.78 (water). The shore-to-water ramp is gradual
# (rows 140..159 mean 100.40, rows 160..179 mean 67.89, rows 180..479 mean
# 52.84; steepest single-row drop 4.4), so no sharp luma edge exists: the
# band boundary y160 is the decoded m11 interior-band start, which the band
# means confirm.
DEFAULT_ROIS = (
    {
        "name": "terrain",
        # Oracle row scan (640x480): rows 0..159 mean Rec.709 luma 121.84
        # (beach subset y20..139 130.68; shore ramp y140..159 100.40), rows
        # 160..479 mean 53.78. Boundary y160 = first row of the decoded m11
        # interior band; the scan has no sharper edge (max row drop 4.4).
        "rect_norm": (0.0, 0.0, 1.0, 160.0 / 480.0),
        "kind": "derived",
        "provenance": ("DERIVED (oracle row scan @640x480): rows 0..159 mean "
                       "luma 121.84 vs 53.78 for rows 160..479; boundary "
                       "y160 = decoded m11 interior-band start (shore ramp "
                       "y140..159 = 100.40)"),
    },
    {
        "name": "water",
        # Oracle row scan: rows 160..479 mean luma 53.78 (ramp y160..179
        # 67.89; open water y180..479 52.84), rows 0..159 mean 121.84.
        # Boundary y160 = decoded m11 interior-band start; the ramp is
        # gradual, so the decoded band edge is the boundary, not a luma edge.
        "rect_norm": (0.0, 160.0 / 480.0, 1.0, 320.0 / 480.0),
        "kind": "derived",
        "provenance": ("DERIVED (oracle row scan @640x480): rows 160..479 "
                       "mean luma 53.78 (ramp y160..179 67.89, open water "
                       "y180..479 52.84) vs 121.84 above; boundary y160 = "
                       "decoded m11 interior-band start"),
    },
    {
        "name": "shadow",
        # NOT derivable from the oracle: the decoded bbox is in 1024^2 mask
        # TEXTURE space (x15..836, y104..900; decoding-reference section
        # 5.6) and no screen projection is decoded yet (C2 open). Kept as a
        # diagnostic report only, never a gate input.
        "rect_norm": (15.0 / 1024.0, 104.0 / 1024.0,
                      822.0 / 1024.0, 797.0 / 1024.0),
        "kind": "diagnostic",
        "provenance": ("DIAGNOSTIC-ONLY (not a screen rect): decoded 1024^2 "
                       "shadow-mask bbox x15..836,y104..900 is in mask "
                       "TEXTURE space; no screen projection is decoded "
                       "(C2 shadows.projected_mask open), so no oracle row "
                       "scan can derive it; not a gate input"),
    },
    {
        "name": "hud",
        # Decoded minimap rect from the world mask (540,0,100,112 @640x480).
        # Oracle scan confirms the bottom edge: rows 0..111 over x540..639
        # mean luma 132.10 vs 59.49 for rows 112..479; the x540 left edge is
        # from the mask, not luma (137.12 just left of it). Full HUD extent
        # (action/subtitle/combat/objective panel rects, decoding-reference
        # section 6.6, are given only at 640x360/1280x720 element level) is
        # NOT decoded as a metric ROI.
        "rect_norm": (540.0 / 640.0, 0.0, 100.0 / 640.0, 112.0 / 480.0),
        "kind": "decoded",
        "provenance": ("DECODED: minimap rect 540,0,100,112 @640x480 from "
                       "the world mask (m11 doc); oracle scan confirms the "
                       "bottom edge y112 (132.10 above vs 59.49 below); full "
                       "HUD ROI extent needs frontend confirmation"),
    },
    {
        "name": "beach",
        # Decoded m11 region table row 'beach y20..139'. Oracle scan: rows
        # 20..139 mean luma 130.68 vs 90.30 for rows 0..19 and 100.40 for
        # rows 140..159, so both row boundaries are scan-visible.
        "rect_norm": (0.0, 20.0 / 480.0, 1.0, 120.0 / 480.0),
        "kind": "decoded",
        "provenance": ("DECODED: m11 doc region table row 'beach y20..139' "
                       "(rows 20..139 inclusive @640x480); oracle scan mean "
                       "luma 130.68 vs 90.30 above and 100.40 below"),
    },
    {
        "name": "interior",
        # Decoded m11 region table row 'interior y160..479'. Oracle scan:
        # rows 160..479 mean luma 53.78 (the same band as water).
        "rect_norm": (0.0, 160.0 / 480.0, 1.0, 320.0 / 480.0),
        "kind": "decoded",
        "provenance": ("DECODED: m11 doc region table row 'interior "
                       "y160..479' (rows 160..479 inclusive @640x480); "
                       "oracle scan mean luma 53.78"),
    },
    {
        "name": "player",
        # Decoded player rectangle from the world mask (m11 doc). Oracle
        # scan confirms the top edge: rows 0..169 over x240..404 mean luma
        # 119.52 vs 48.29 for rows 170..479; the horizontal extent is from
        # the mask, not luma. The oracle's parachute-lines + body silhouette
        # sits inside it.
        "rect_norm": (240.0 / 640.0, 170.0 / 480.0,
                      165.0 / 640.0, 310.0 / 480.0),
        "kind": "decoded",
        "provenance": ("DECODED: player rectangle 240,170,165,310 @640x480 "
                       "from the world mask (m11 doc); oracle scan confirms "
                       "the top edge y170 (119.52 above vs 48.29 below); the "
                       "oracle's parachute/player silhouette is inside it"),
    },
)


class ImageError(Exception):
    """Raised for unreadable/unsupported image files."""


# ---------------------------------------------------------------------------
# Image readers (stdlib only): binary P6 PPM + non-interlaced PNG.


def _read_ppm(path: str) -> tuple:
    """Return (width, height, rgb_bytes) for a binary P6 PPM (maxval 255).

    Mirrors render_compare.py's reader: one whitespace-separated field per
    header item, '#' comments to end-of-line, maxval must be 255.
    """
    with open(path, "rb") as handle:
        raw = handle.read()
    if len(raw) < 2 or raw[:2] != b"P6":
        raise ImageError(f"{path}: not a binary PPM (P6)")
    pos = 2
    fields = []
    while len(fields) < 3:
        while pos < len(raw) and raw[pos:pos + 1].isspace():
            pos += 1
        if pos >= len(raw):
            raise ImageError(f"{path}: truncated header")
        if raw[pos:pos + 1] == b"#":
            newline = raw.find(b"\n", pos)
            if newline < 0:
                raise ImageError(f"{path}: truncated comment")
            pos = newline + 1
            continue
        end = pos
        while end < len(raw) and not raw[end:end + 1].isspace():
            end += 1
        fields.append(int(raw[pos:end]))
        pos = end
    pos += 1  # single whitespace after maxval
    width, height, maxval = fields
    if width <= 0 or height <= 0:
        raise ImageError(f"{path}: empty image {width}x{height}")
    if maxval != 255:
        raise ImageError(f"{path}: maxval {maxval} is not 255")
    expected = width * height * 3
    pixels = raw[pos:pos + expected]
    if len(pixels) != expected:
        raise ImageError(
            f"{path}: {len(pixels)} pixel bytes, expected {expected}")
    return width, height, pixels


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _png_unfilter(data: bytes, width: int, height: int,
                  bpp: int, stride: int) -> bytearray:
    """Reverse PNG row filters. data = raw scanlines WITH filter byte."""
    out = bytearray(stride * height)
    prev = bytearray(stride)
    pos = 0
    for _y in range(height):
        filter_type = data[pos]
        pos += 1
        line = bytearray(data[pos:pos + stride])
        pos += stride
        if len(line) != stride:
            raise ImageError("PNG: truncated IDAT stream")
        if filter_type == 1:  # Sub
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xFF
        elif filter_type == 2:  # Up
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif filter_type == 3:  # Average
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif filter_type == 4:  # Paeth
            for i in range(stride):
                left = line[i - bpp] if i >= bpp else 0
                up = prev[i]
                upleft = prev[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + _paeth(left, up, upleft)) & 0xFF
        elif filter_type != 0:  # None
            raise ImageError(f"PNG: unknown row filter {filter_type}")
        out[_y * stride:(_y + 1) * stride] = line
        prev = line
    return out


def _read_png(path: str) -> tuple:
    """Return (width, height, rgb_bytes) for a non-interlaced PNG.

    Supports bit depths 8/16 and color types 0 (gray), 2 (RGB), 3 (palette),
    4 (gray+alpha), 6 (RGBA). 16-bit samples are truncated to their high
    byte; alpha is dropped (metrics are RGB). Interlaced (Adam7) PNGs are
    rejected. Chunk CRCs are verified.
    """
    with open(path, "rb") as handle:
        raw = handle.read()
    if not raw.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ImageError(f"{path}: not a PNG")
    pos = 8
    width = height = bit_depth = color_type = None
    interlace = None
    palette = b""
    idat = bytearray()
    while pos + 8 <= len(raw):
        (length,) = struct.unpack(">I", raw[pos:pos + 4])
        chunk_type = raw[pos + 4:pos + 8]
        data = raw[pos + 8:pos + 8 + length]
        pos += 12 + length
        if len(data) != length:
            raise ImageError(f"{path}: truncated chunk {chunk_type!r}")
        (crc_stored,) = struct.unpack(">I", raw[pos - 4:pos])
        if zlib.crc32(chunk_type + data) & 0xFFFFFFFF != crc_stored:
            raise ImageError(f"{path}: bad CRC in chunk {chunk_type!r}")
        if chunk_type == b"IHDR":
            if length != 13:
                raise ImageError(f"{path}: malformed IHDR")
            (width, height, bit_depth, color_type,
             compression, filter_method, interlace) = struct.unpack(
                ">IIBBBBB", data)
            if compression != 0:
                raise ImageError(f"{path}: PNG compression {compression}")
            if filter_method != 0:
                raise ImageError(f"{path}: PNG filter method {filter_method}")
            if interlace != 0:
                raise ImageError(
                    f"{path}: interlaced (Adam7) PNGs are not supported; "
                    "re-save non-interlaced")
            if bit_depth not in (8, 16):
                raise ImageError(
                    f"{path}: bit depth {bit_depth} (only 8/16 supported)")
            if color_type not in (0, 2, 3, 4, 6):
                raise ImageError(f"{path}: color type {color_type}")
        elif chunk_type == b"PLTE":
            palette = data
        elif chunk_type == b"IDAT":
            idat += data
        elif chunk_type == b"IEND":
            break
    if width is None or idat == b"":
        raise ImageError(f"{path}: missing IHDR or IDAT")

    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[color_type]
    if color_type == 3 and (not palette or
                            len(palette) < 3 * (1 << bit_depth)):
        raise ImageError(f"{path}: palette PNG without a full PLTE")
    sample_bytes = bit_depth // 8
    bpp = max(1, channels * sample_bytes)
    stride = (width * channels * bit_depth + 7) // 8
    try:
        inflated = zlib.decompress(bytes(idat))
    except zlib.error as exc:
        raise ImageError(f"{path}: IDAT zlib error: {exc}") from exc
    if len(inflated) != (stride + 1) * height:
        raise ImageError(
            f"{path}: inflated {len(inflated)} bytes, expected "
            f"{(stride + 1) * height}")
    scanlines = _png_unfilter(inflated, width, height, bpp, stride)

    # Convert to 8-bit RGB (drop alpha; truncate 16-bit samples).
    rgb = bytearray(width * height * 3)
    for y in range(height):
        row = scanlines[y * stride:(y + 1) * stride]
        for x in range(width):
            base = x * channels * sample_bytes
            if color_type == 3:  # palette
                if bit_depth == 8:
                    index = row[base]
                else:
                    (index,) = struct.unpack(">H", row[base:base + 2])
                out_base = (y * width + x) * 3
                rgb[out_base] = palette[index * 3]
                rgb[out_base + 1] = palette[index * 3 + 1]
                rgb[out_base + 2] = palette[index * 3 + 2]
                continue
            if bit_depth == 16:
                (sample,) = struct.unpack(">H", row[base:base + 2])
                value = sample >> 8
            else:
                value = row[base]
            out_base = (y * width + x) * 3
            if color_type in (0, 4):  # gray / gray+alpha: drop alpha
                rgb[out_base] = rgb[out_base + 1] = rgb[out_base + 2] = value
            else:  # color_type 2 (RGB) / 6 (RGBA): drop alpha, per channel
                for channel in range(3):
                    offset = base + channel * sample_bytes
                    if bit_depth == 16:
                        (sample,) = struct.unpack(
                            ">H", row[offset:offset + 2])
                        value = sample >> 8
                    else:
                        value = row[offset]
                    rgb[out_base + channel] = value
    return width, height, bytes(rgb)


def read_image(path: str) -> tuple:
    """Return (width, height, rgb_bytes) for a P6 PPM or non-interlaced PNG."""
    with open(path, "rb") as handle:
        magic = handle.read(8)
    if magic.startswith(b"\x89PNG\r\n\x1a\n"):
        return _read_png(path)
    return _read_ppm(path)


# ---------------------------------------------------------------------------
# Region masks (render_compare.py semantics: x,y,w,h, clamped, union/minusex).


def build_mask(width: int, height: int,
               masks=(), excludes=()) -> bytearray:
    """Bytearray, 1 for analysed pixels. masks = union rects, excludes remove."""
    selected = bytearray(b"\x01") * (width * height)
    if masks:
        selected = bytearray(width * height)
        for x, y, w, h in masks:
            x0, y0 = max(0, x), max(0, y)
            x1, y1 = min(width, x + w), min(height, y + h)
            for row in range(y0, y1):
                base = row * width
                for column in range(x0, x1):
                    selected[base + column] = 1
    for x, y, w, h in excludes:
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(width, x + w), min(height, y + h)
        for row in range(y0, y1):
            base = row * width
            for column in range(x0, x1):
                selected[base + column] = 0
    return selected


def parse_rect(text: str) -> tuple:
    parts = text.split(",")
    if len(parts) != 4:
        raise ValueError(f"rectangle '{text}' is not x,y,w,h")
    try:
        values = [int(part) for part in parts]
    except ValueError:
        raise ValueError(f"rectangle '{text}' has a non-integer field")
    if values[2] <= 0 or values[3] <= 0:
        raise ValueError(f"rectangle '{text}' has a non-positive size")
    return tuple(values)


def scale_rect(rect: tuple, from_size: tuple, to_size: tuple) -> tuple:
    """Scale a pixel rect proportionally between image sizes."""
    fx, fy = to_size[0] / from_size[0], to_size[1] / from_size[1]
    x, y, w, h = rect
    return (int(round(x * fx)), int(round(y * fy)),
            int(round(w * fx)), int(round(h * fy)))


def norm_rect_to_pixels(rect_norm: tuple, width: int, height: int) -> tuple:
    x, y, w, h = rect_norm
    return (int(round(x * width)), int(round(y * height)),
            int(round(w * width)), int(round(h * height)))


def roi_stats(image: tuple) -> list:
    """Per default ROI measurements for one image.

    Returns one dict per DEFAULT_ROIS entry: name, kind, rect (pixels),
    pixels (selected count), mean_rgb (0..255 floats) and mean_luma
    (Rec.709). Deterministic and stdlib-only; used by --roi-stats to
    re-measure the row-scan bands and the decoded rects on the oracle or a
    capture.
    """
    width, height, data = image
    rows = []
    for roi in DEFAULT_ROIS:
        rect = norm_rect_to_pixels(roi["rect_norm"], width, height)
        mask = build_mask(width, height, masks=[rect])
        selected = 0
        sum_r = sum_g = sum_b = sum_luma = 0.0
        for pixel in range(width * height):
            if not mask[pixel]:
                continue
            base = pixel * 3
            red, green, blue = data[base], data[base + 1], data[base + 2]
            sum_r += red
            sum_g += green
            sum_b += blue
            sum_luma += LUMA_R * red + LUMA_G * green + LUMA_B * blue
            selected += 1
        if selected:
            mean_rgb = (sum_r / selected, sum_g / selected, sum_b / selected)
            mean_luma = sum_luma / selected
        else:
            mean_rgb = (0.0, 0.0, 0.0)
            mean_luma = 0.0
        rows.append({
            "name": roi["name"],
            "kind": roi["kind"],
            "rect": rect,
            "pixels": selected,
            "mean_rgb": mean_rgb,
            "mean_luma": mean_luma,
        })
    return rows


# ---------------------------------------------------------------------------
# Metrics (exact mirror of render_compare.py's accumulate-then-divide order).


def compute_metrics(a: tuple, b: tuple, mask=None) -> dict:
    """PSNR/SSIM/mean_abs for two (width, height, rgb) images over mask."""
    aw, ah, adata = a
    bw, bh, bdata = b
    if (aw, ah) != (bw, bh):
        raise ValueError(
            f"dimensions differ: {aw}x{ah} vs {bw}x{bh}")
    width, height = aw, ah
    total = width * height
    if mask is None:
        mask = bytearray(b"\x01") * total

    analysed = 0
    for value in mask:
        analysed += value
    if analysed == 0:
        raise ValueError("the mask/exclude set selects no pixels")

    sum_a = [0, 0, 0]
    sum_b = [0, 0, 0]
    sum_abs = 0
    sum_sq = 0
    channel_bytes = 0
    luma_a = []
    luma_b = []

    for pixel in range(total):
        if not mask[pixel]:
            continue
        base = pixel * 3
        ar, ag, ab = adata[base], adata[base + 1], adata[base + 2]
        br, bg, bb = bdata[base], bdata[base + 1], bdata[base + 2]
        sum_a[0] += ar
        sum_a[1] += ag
        sum_a[2] += ab
        sum_b[0] += br
        sum_b[1] += bg
        sum_b[2] += bb
        for left, right in ((ar, br), (ag, bg), (ab, bb)):
            delta = left - right
            magnitude = -delta if delta < 0 else delta
            sum_abs += magnitude
            sum_sq += delta * delta
            channel_bytes += 1
        luma_a.append(LUMA_R * ar + LUMA_G * ag + LUMA_B * ab)
        luma_b.append(LUMA_R * br + LUMA_G * bg + LUMA_B * bb)

    mean_a = [value / analysed for value in sum_a]
    mean_b = [value / analysed for value in sum_b]
    mean_abs = sum_abs / channel_bytes
    mse = sum_sq / channel_bytes
    psnr = math.inf if mse == 0.0 else 10.0 * math.log10((255.0 * 255.0) / mse)

    mean_la = sum(luma_a) / analysed
    mean_lb = sum(luma_b) / analysed
    var_a = sum((value - mean_la) ** 2 for value in luma_a) / analysed
    var_b = sum((value - mean_lb) ** 2 for value in luma_b) / analysed
    cov = sum(
        (left - mean_la) * (right - mean_lb)
        for left, right in zip(luma_a, luma_b)) / analysed
    numerator = (2.0 * mean_la * mean_lb + C1) * (2.0 * cov + C2)
    denominator = ((mean_la * mean_la + mean_lb * mean_lb + C1)
                   * (var_a + var_b + C2))
    ssim = numerator / denominator if denominator else 0.0

    return {
        "analysed_pixels": analysed,
        "total_pixels": total,
        "mean_rgb_a": mean_a,
        "mean_rgb_b": mean_b,
        "mse": mse,
        "psnr_db": psnr,
        "ssim": ssim,
        "mean_abs_delta": mean_abs,
    }


# ---------------------------------------------------------------------------
# Gate logic.


def world_exclude_rects(width: int, height: int) -> list:
    """Decoded world excludes, scaled to the image size."""
    rects = []
    for entry in WORLD_EXCLUDES:
        if (width, height) == ORACLE_SIZE:
            rects.append(entry["rect"])
        else:
            rects.append(scale_rect(entry["rect"], ORACLE_SIZE,
                                    (width, height)))
    return rects


def evaluate_gate(metrics: dict, baseline_name: str) -> dict:
    """PASS/FAIL of world metrics against the named baseline.

    psnr/ssim must MEET or EXCEED (>=); mean_abs is an error and must be
    <= the baseline (lower is better).
    """
    baseline = BASELINES[baseline_name]
    checks = {
        "psnr": {
            "computed": metrics["psnr_db"],
            "baseline": baseline["psnr"],
            "op": ">=",
            "passed": metrics["psnr_db"] >= baseline["psnr"],
        },
        "ssim": {
            "computed": metrics["ssim"],
            "baseline": baseline["ssim"],
            "op": ">=",
            "passed": metrics["ssim"] >= baseline["ssim"],
        },
        "mean_abs": {
            "computed": metrics["mean_abs_delta"],
            "baseline": baseline["mean_abs"],
            "op": "<=",
            "passed": metrics["mean_abs_delta"] <= baseline["mean_abs"],
        },
    }
    return {
        "baseline": baseline_name,
        "checks": checks,
        "passed": all(check["passed"] for check in checks.values()),
    }


# ---------------------------------------------------------------------------
# Output.


def format_number(value: float) -> str:
    if math.isinf(value):
        return "inf"
    return f"{value:.6f}"


def format_table(rows: list) -> str:
    """rows: list of (label, metrics, provenance_note_or_None)."""
    lines = [
        f"{'region':<12} {'pixels':>8} {'psnr_dB':>10} {'ssim':>10} "
        f"{'mean_abs':>10}",
    ]
    for label, metrics, _note in rows:
        lines.append(
            f"{label:<12} {metrics['analysed_pixels']:>8} "
            f"{format_number(metrics['psnr_db']):>10} "
            f"{format_number(metrics['ssim']):>10} "
            f"{format_number(metrics['mean_abs_delta']):>10}")
    return "\n".join(lines)


def json_safe(metrics: dict) -> dict:
    out = dict(metrics)
    if math.isinf(out["psnr_db"]):
        out["psnr_db"] = "inf"
    return out


def gate_json_safe(gate: dict) -> dict:
    """Strict-JSON view of the gate result (psnr 'inf' as a string)."""
    checks = {}
    for key, check in gate["checks"].items():
        entry = dict(check)
        if math.isinf(entry["computed"]):
            entry["computed"] = "inf"
        checks[key] = entry
    return {"baseline": gate["baseline"], "checks": checks,
            "passed": gate["passed"]}


# ---------------------------------------------------------------------------
# Self-test (synthetic images only; mirrors render_compare.py --self-test).


def _self_test() -> int:
    def image(width, height, pixel_fn):
        data = bytearray(width * height * 3)
        for y in range(height):
            for x in range(width):
                r, g, b = pixel_fn(x, y)
                base = (y * width + x) * 3
                data[base] = r
                data[base + 1] = g
                data[base + 2] = b
        return width, height, bytes(data)

    width, height = 16, 16
    gradient = image(width, height, lambda x, y: ((x * 7) % 256,
                                                  (y * 11) % 256,
                                                  ((x + y) * 5) % 256))
    # 1. identical images -> psnr inf, ssim 1.0, mean_abs 0.0
    m = compute_metrics(gradient, gradient)
    assert m["psnr_db"] == math.inf, m
    assert m["ssim"] == 1.0, m
    assert m["mean_abs_delta"] == 0.0, m

    # 2. known offset: uniform 100 vs 110 -> MSE 100, psnr exact; zero
    # variance + zero covariance collapse the single-window SSIM to the
    # luminance term (2*ux*uy + C1) / (ux^2 + uy^2 + C1).
    flat_a = image(width, height, lambda x, y: (100, 100, 100))
    flat_b = image(width, height, lambda x, y: (110, 110, 110))
    m = compute_metrics(flat_a, flat_b)
    expected_psnr = 10.0 * math.log10((255.0 * 255.0) / 100.0)
    assert abs(m["psnr_db"] - expected_psnr) < 1e-9, m
    assert abs(m["mean_abs_delta"] - 10.0) < 1e-9, m
    ux = 100.0  # Rec.709 luma of (100,100,100)
    uy = 110.0
    expected_ssim = (2.0 * ux * uy + C1) / (ux * ux + uy * uy + C1)
    assert abs(m["ssim"] - expected_ssim) < 1e-9, m

    # 3. ROI independence: degrade only the right half.
    degraded = image(width, height, lambda x, y: (
        (x * 7 + (17 if x >= width // 2 else 0)) % 256,
        (y * 11) % 256,
        ((x + y) * 5) % 256))
    left_rect = (0, 0, width // 2, height)
    right_rect = (width // 2, 0, width // 2, height)
    m_left = compute_metrics(gradient, degraded,
                             build_mask(width, height, masks=[left_rect]))
    m_right = compute_metrics(gradient, degraded,
                              build_mask(width, height, masks=[right_rect]))
    assert m_left["psnr_db"] == math.inf, m_left
    assert math.isfinite(m_right["psnr_db"]), m_right

    # 4. determinism: identical inputs -> identical output, twice.
    m1 = compute_metrics(gradient, degraded)
    m2 = compute_metrics(gradient, degraded)
    assert repr(m1) == repr(m2)

    # 5. an exclude set covering everything is rejected (render_compare rule).
    try:
        compute_metrics(gradient, gradient,
                        build_mask(width, height,
                                   excludes=[(0, 0, width, height)]))
    except ValueError:
        pass
    else:
        raise AssertionError("full exclusion must raise")

    print("frame4230_gate self-test: PASS")
    return 0


# ---------------------------------------------------------------------------
# CLI.


def _default_reference() -> str:
    """Default reference lookup: $JC_FRAME4230_REFERENCE only.

    The frame-4230 oracle (out/render-origin/oracle-sw-4230.ppm in the
    jcause dev tree) is not committed and not under JC_GAME_ROOT, so there
    is no in-repo default; the docstring documents its known location.
    """
    path = os.environ.get("JC_FRAME4230_REFERENCE", "")
    return path


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Headless frame-4230 metric gate: PSNR/SSIM/mean_abs of a "
            "rendered frame vs a reference, full-frame + world + named ROIs, "
            "compared against the named composition+sun baselines. See the "
            "module docstring for the run procedure (rendered frame = Godot "
            "frontend capture; reference = frame-4230 oracle PPM)."))
    parser.add_argument("--rendered", metavar="PATH",
                        help="rendered frame image (PNG or P6 PPM)")
    parser.add_argument("--reference", metavar="PATH",
                        help="reference frame image; default "
                             "$JC_FRAME4230_REFERENCE")
    parser.add_argument("--roi-config", metavar="PATH",
                        help='JSON: {"name": [x,y,w,h]} pixels or '
                             '{"name": {"norm": [x,y,w,h]}}')
    parser.add_argument("--roi", metavar="NAME=X,Y,W,H", action="append",
                        default=[],
                        help="override/add an ROI rect (pixels, x,y,w,h); "
                             "repeatable")
    parser.add_argument("--exclude", metavar="X,Y,W,H", action="append",
                        default=[],
                        help="extra rectangle removed from the world region")
    parser.add_argument("--mask", metavar="X,Y,W,H", action="append",
                        default=[],
                        help="restrict analysis to the union of rectangles")
    parser.add_argument("--no-world-excludes", action="store_true",
                        help="do not remove the decoded minimap/player "
                             "rects from the world region")
    parser.add_argument("--baseline", choices=sorted(BASELINES) + ["off"],
                        default=DEFAULT_BASELINE,
                        help="named baseline for pass/fail (default: "
                             "%s; 'off' reports without gating)"
                             % DEFAULT_BASELINE)
    parser.add_argument("--json", metavar="PATH",
                        help="also write a strict-JSON report (psnr 'inf' "
                             "as a string; deterministic key order)")
    parser.add_argument("--list-roi", action="store_true",
                        help="print the default ROI table with provenance "
                             "and exit")
    parser.add_argument("--roi-stats", metavar="PATH",
                        help="measure the default ROIs on one image (pixel "
                             "counts, mean RGB/luma) and exit; use it to "
                             "re-measure the row-scan bands on the oracle or "
                             "a Godot capture")
    parser.add_argument("--self-test", action="store_true",
                        help="run the built-in synthetic self-test and exit")
    args = parser.parse_args(argv)

    if args.self_test:
        return _self_test()

    if args.list_roi:
        for roi in DEFAULT_ROIS:
            rect = norm_rect_to_pixels(roi["rect_norm"], *ORACLE_SIZE)
            print(f"{roi['name']:<10} {roi['kind']:<8} {rect}  "
                  f"{roi['provenance']}")
        return 0

    if args.roi_stats:
        try:
            image = read_image(args.roi_stats)
        except (ImageError, OSError) as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        print(f"ROI stats: {args.roi_stats} ({image[0]}x{image[1]})")
        print(f"{'region':<10} {'kind':<8} {'rect':>20} {'pixels':>8} "
              f"{'mean_rgb':>22} {'mean_luma':>9}")
        for row in roi_stats(image):
            rgb = "(%6.1f,%6.1f,%6.1f)" % row["mean_rgb"]
            print(f"{row['name']:<10} {row['kind']:<8} "
                  f"{str(row['rect']):>20} {row['pixels']:>8} {rgb:>22} "
                  f"{row['mean_luma']:>9.2f}")
        return 0

    if not args.rendered:
        parser.error("--rendered is required (unless --self-test/--list-roi)")
    reference = args.reference or _default_reference()
    if not reference:
        parser.error(
            "--reference is required: the frame-4230 oracle PPM is not in "
            "this repo; pass --reference <dev-tree>/out/render-origin/"
            "oracle-sw-4230.ppm or set JC_FRAME4230_REFERENCE (see the "
            "module docstring)")

    try:
        rendered = read_image(args.rendered)
        ref = read_image(reference)
    except (ImageError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    width, height, _ = rendered
    if (rendered[0], rendered[1]) != (ref[0], ref[1]):
        print(f"error: dimensions differ: {rendered[0]}x{rendered[1]} vs "
              f"{ref[0]}x{ref[1]}", file=sys.stderr)
        return 2

    # ROI table: defaults + overrides (pixel rects from --roi/--roi-config).
    rois = {roi["name"]: dict(roi) for roi in DEFAULT_ROIS}
    if args.roi_config:
        try:
            with open(args.roi_config, "r", encoding="utf-8") as handle:
                config = json.load(handle)
        except (OSError, ValueError) as exc:
            print(f"error: cannot read --roi-config: {exc}", file=sys.stderr)
            return 2
        if not isinstance(config, dict):
            print("error: --roi-config must be a JSON object",
                  file=sys.stderr)
            return 2
        for name, spec in config.items():
            if name in ("full", "world"):
                print(f"error: ROI name '{name}' is reserved",
                      file=sys.stderr)
                return 2
            if isinstance(spec, dict) and "norm" in spec:
                rect_norm = tuple(spec["norm"])
                rect = norm_rect_to_pixels(rect_norm, width, height)
                kind = "config"
                provenance = "user config (normalized)"
            else:
                rect = tuple(spec)
                kind = "config"
                provenance = "user config (pixels)"
            rois[name] = {"name": name, "kind": kind,
                          "provenance": provenance, "rect": rect}
    for override in args.roi:
        try:
            name, _, rect_text = override.partition("=")
            if not name or not rect_text:
                raise ValueError(f"--roi '{override}' is not NAME=X,Y,W,H")
            if name in ("full", "world"):
                raise ValueError(f"ROI name '{name}' is reserved")
            rect = parse_rect(rect_text)
        except ValueError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        rois[name] = {"name": name, "kind": "config",
                      "provenance": "user config (pixels)", "rect": rect}

    try:
        extra_excludes = [parse_rect(text) for text in args.exclude]
        masks = [parse_rect(text) for text in args.mask]
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    regions = []  # (label, metrics, note)
    full_mask = build_mask(width, height, masks=masks)
    regions.append(("full", compute_metrics(rendered, ref, full_mask),
                    None))

    if not args.no_world_excludes:
        excludes = world_exclude_rects(width, height) + extra_excludes
        scaled = (width, height) != ORACLE_SIZE
        note = ("world excludes: decoded minimap+player rects"
                + (" (scaled)" if scaled else " (exact @640x480)"))
        world_mask = build_mask(width, height, masks=masks,
                                excludes=excludes)
        regions.append(("world", compute_metrics(rendered, ref, world_mask),
                        note))
    elif extra_excludes:
        world_mask = build_mask(width, height, masks=masks,
                                excludes=extra_excludes)
        regions.append(("world", compute_metrics(rendered, ref, world_mask),
                        "world excludes: user --exclude only"))

    for name in sorted(rois):
        roi = rois[name]
        rect = roi.get("rect") or norm_rect_to_pixels(roi["rect_norm"],
                                                      width, height)
        roi_mask = build_mask(width, height, masks=masks + [rect])
        try:
            metrics = compute_metrics(rendered, ref, roi_mask)
        except ValueError:
            regions.append((name, None, "ROI selects no pixels"))
            continue
        regions.append((name, metrics, f"{roi['kind']}: {roi['provenance']}"))

    # Gate on the world region (the baselines were measured there).
    gate = None
    world_metrics = next((m for label, m, _ in regions
                          if label == "world" and m is not None), None)
    if world_metrics is None:
        world_metrics = regions[0][1]  # --no-world-excludes: gate on full
    if args.baseline != "off":
        gate = evaluate_gate(world_metrics, args.baseline)

    # Report (deterministic; no timestamps).
    print("frame4230 gate (headless metric tool)")
    print(f"rendered : {args.rendered} ({width}x{height})")
    print(f"reference: {reference} ({ref[0]}x{ref[1]})")
    if args.baseline != "off":
        baseline = BASELINES[args.baseline]
        print(f"baseline : {args.baseline} (world PSNR/SSIM/mean_abs "
              f"{baseline['psnr']}/{baseline['ssim']}/{baseline['mean_abs']})")
        other = "stand-in" if args.baseline == "composition-sun" \
            else "composition-sun"
        ob = BASELINES[other]
        print(f"           {other} (worse reference): {ob['psnr']}/"
              f"{ob['ssim']}/{ob['mean_abs']}")
    else:
        print("baseline : off (report only)")
    if (width, height) != ORACLE_SIZE:
        print(f"note: baselines were measured at 640x480; this image is "
              f"{width}x{height} — gate result is indicative only")
    print()
    print(format_table([(label, m, note) for label, m, note in regions
                        if m is not None]))
    for label, m, note in regions:
        if m is None:
            print(f"{label}: {note}")
    if gate is not None:
        region_label = ("world" if any(label == "world" and m is not None
                                       for label, m, _ in regions)
                        else "full")
        print()
        print(f"gate ({region_label} vs {gate['baseline']}):")
        for key in ("psnr", "ssim", "mean_abs"):
            check = gate["checks"][key]
            print(f"  {key:<9} {format_number(check['computed'])} "
                  f"{check['op']} {check['baseline']}  "
                  f"{'PASS' if check['passed'] else 'FAIL'}")
        print(f"RESULT: {'PASS' if gate['passed'] else 'FAIL'}")

    if args.json:
        report = {
            "rendered": args.rendered,
            "reference": reference,
            "size": [width, height],
            "baseline": args.baseline if gate else "off",
            "regions": {label: json_safe(m)
                        for label, m, _ in regions if m is not None},
            "gate": gate_json_safe(gate) if gate else None,
            "provenance": {
                "conventions": "render_compare.py (Rec.709 luma, global "
                               "single-window SSIM, per-channel MSE PSNR, "
                               "mean_abs error)",
                "baselines": "jcause-rework/docs/m11-terrain-composition.md "
                             "re-measure table; docs/decoding-reference.md "
                             "section 5.2",
                "world_excludes": [
                    {"name": e["name"], "rect": r}
                    for e, r in zip(WORLD_EXCLUDES,
                                    world_exclude_rects(width, height))],
                "rois": {name: {"kind": roi["kind"],
                                "rect": roi.get("rect") or
                                norm_rect_to_pixels(roi["rect_norm"],
                                                    width, height),
                                "provenance": roi["provenance"]}
                         for name, roi in sorted(rois.items())},
            },
        }
        try:
            with open(args.json, "w", encoding="utf-8", newline="\n") as fh:
                json.dump(report, fh, indent=2)
                fh.write("\n")
        except OSError as exc:
            print(f"error: cannot write --json: {exc}", file=sys.stderr)
            return 2

    if gate is None:
        return 0
    return 0 if gate["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
