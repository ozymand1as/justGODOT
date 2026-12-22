#!/usr/bin/env python3
"""Compare the captured minimap crop with the oracle minimap crop.

The minimap rect is the decoded HUD rectangle (normalised to the 640x480
oracle frame); both images are cropped with the same rounding rule and the
metric is the recorded gate tolerance: per-channel MAE <= 24 and nearest-rank
p95 <= 48 over the pooled 8-bit channel differences.

Usage:
  python3 tools/minimap_oracle_compare.py \
      --rendered build/progress_shots/.../hud.png \
      --reference <dev-tree>/out/render-origin/oracle-sw-4230.ppm \
      [--rect 0.874,0.00995,0.112,0.16] [--dump-crop DIR] [--json]

Reads PPM (P6, maxval 255) and 8-bit non-interlaced PNG (grey/RGB/RGBA) with
the standard library only. Exit codes: 0 pass, 1 fail, 2 usage/read error.
The oracle image is external; nothing here embeds it.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
import zlib

# The decoded minimap rect on the 640x480 oracle frame (x, y, w, h as
# fractions). Kept in sync with the HUD layout by the capture report.
DEFAULT_RECT = (0.874, 0.00995, 0.112, 0.16)
DEFAULT_SIZE = (640, 480)
TOLERANCE_MAE = 24.0
TOLERANCE_P95 = 48.0


class Image:
    """8-bit RGBA raster, rows top-down, no colour management."""

    def __init__(self, width: int, height: int, pixels: list[tuple[int, int, int, int]]):
        self.width = width
        self.height = height
        self.pixels = pixels

    def crop(self, x: int, y: int, w: int, h: int) -> "Image":
        out = []
        for row in range(y, y + h):
            base = row * self.width
            out.extend(self.pixels[base + x:base + x + w])
        return Image(w, h, out)

    def write_ppm(self, path: str) -> None:
        with open(path, "wb") as handle:
            handle.write(b"P6\n%d %d\n255\n" % (self.width, self.height))
            for r, g, b, _a in self.pixels:
                handle.write(bytes((r, g, b)))


def _read_token(handle) -> bytes:
    token = b""
    while True:
        char = handle.read(1)
        if not char:
            raise ValueError("unexpected end of header")
        if char in b" \t\r\n":
            if token:
                return token
            continue
        if char == b"#" and not token:
            handle.readline()
            continue
        token += char


def read_ppm(path: str) -> Image:
    with open(path, "rb") as handle:
        magic = _read_token(handle)
        if magic != b"P6":
            raise ValueError("only binary PPM (P6) is supported: %s" % path)
        width = int(_read_token(handle))
        height = int(_read_token(handle))
        maxval = int(_read_token(handle))
        if maxval != 255:
            raise ValueError("only 8-bit PPM is supported (maxval %d)" % maxval)
        data = handle.read(width * height * 3)
    if len(data) != width * height * 3:
        raise ValueError("truncated PPM pixel data")
    pixels = [(data[i], data[i + 1], data[i + 2], 255) for i in range(0, len(data), 3)]
    return Image(width, height, pixels)


def read_png(path: str) -> Image:
    with open(path, "rb") as handle:
        data = handle.read()
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise ValueError("not a PNG: %s" % path)
    pos = 8
    width = height = bit_depth = colour_type = interlace = 0
    compressed = bytearray()
    palette = b""
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, bit_depth, colour_type, _c, _f, interlace = struct.unpack(
                ">IIBBBBB", body)
        elif kind == b"PLTE":
            palette = body
        elif kind == b"IDAT":
            compressed.extend(body)
        elif kind == b"IEND":
            break
    if bit_depth != 8 or interlace != 0:
        raise ValueError("only 8-bit non-interlaced PNG is supported")
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}.get(colour_type)
    if channels is None or colour_type == 3 and not palette:
        raise ValueError("unsupported PNG colour type %d" % colour_type)
    raw = zlib.decompress(bytes(compressed))
    stride = width * channels
    rows = []
    previous = bytearray(stride)
    offset = 0
    for _row in range(height):
        filter_type = raw[offset]
        line = bytearray(raw[offset + 1:offset + 1 + stride])
        offset += 1 + stride
        if filter_type == 1:  # Sub
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 0xFF
        elif filter_type == 2:  # Up
            for i in range(stride):
                line[i] = (line[i] + previous[i]) & 0xFF
        elif filter_type == 3:  # Average
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + ((left + previous[i]) >> 1)) & 0xFF
        elif filter_type == 4:  # Paeth
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                up = previous[i]
                upleft = previous[i - channels] if i >= channels else 0
                p = left + up - upleft
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - upleft)
                predictor = left if pa <= pb and pa <= pc else (up if pb <= pc else upleft)
                line[i] = (line[i] + predictor) & 0xFF
        elif filter_type != 0:
            raise ValueError("bad PNG filter type %d" % filter_type)
        rows.append(bytes(line))
        previous = line
    pixels = []
    for row in rows:
        for i in range(0, stride, channels):
            if colour_type == 0:
                grey = row[i]
                pixels.append((grey, grey, grey, 255))
            elif colour_type == 4:
                grey = row[i]
                pixels.append((grey, grey, grey, row[i + 1]))
            elif colour_type == 2:
                pixels.append((row[i], row[i + 1], row[i + 2], 255))
            elif colour_type == 6:
                pixels.append((row[i], row[i + 1], row[i + 2], row[i + 3]))
            else:  # palette
                index = row[i]
                pixels.append((palette[index * 3], palette[index * 3 + 1],
                               palette[index * 3 + 2], 255))
    return Image(width, height, pixels)


def load_image(path: str) -> Image:
    lower = path.lower()
    if lower.endswith(".ppm") or lower.endswith(".pgm"):
        return read_ppm(path)
    return read_png(path)


def crop_rect(image: Image, rect: tuple[float, float, float, float],
              size: tuple[int, int] | None = None) -> tuple[int, int, int, int]:
    """Normalised rect -> integer (x, y, w, h), rounded and clamped."""
    base_w = size[0] if size else image.width
    base_h = size[1] if size else image.height
    x = round(rect[0] * base_w)
    y = round(rect[1] * base_h)
    w = round(rect[2] * base_w)
    h = round(rect[3] * base_h)
    x = max(0, min(x, image.width - 1))
    y = max(0, min(y, image.height - 1))
    w = max(1, min(w, image.width - x))
    h = max(1, min(h, image.height - y))
    return x, y, w, h


def nearest_rank_p95(values: list[int]) -> int:
    """Nearest-rank percentile: sorted index ceil(0.95 * N) - 1."""
    ordered = sorted(values)
    rank = max(1, -(-95 * len(ordered) // 100))
    return ordered[rank - 1]


def compare(rendered: Image, reference: Image,
            rect: tuple[float, float, float, float]) -> dict:
    rect_ref = crop_rect(reference, rect)
    rect_rendered = crop_rect(rendered, rect, (reference.width, reference.height))
    crop_a = rendered.crop(*rect_rendered)
    crop_b = reference.crop(*rect_ref)
    if crop_a.width != crop_b.width or crop_a.height != crop_b.height:
        raise ValueError("crop sizes differ: %dx%d vs %dx%d" % (
            crop_a.width, crop_a.height, crop_b.width, crop_b.height))
    diffs: list[int] = []
    channel_sums = [0, 0, 0]
    for (r1, g1, b1, _a1), (r2, g2, b2, _a2) in zip(crop_a.pixels, crop_b.pixels):
        for channel, (v1, v2) in enumerate(((r1, r2), (g1, g2), (b1, b2))):
            delta = abs(v1 - v2)
            channel_sums[channel] += delta
            diffs.append(delta)
    count = len(crop_a.pixels)
    channel_mae = [s / count for s in channel_sums]
    mae = sum(diffs) / len(diffs)
    p95 = nearest_rank_p95(diffs)
    return {
        "crop": {"x": rect_ref[0], "y": rect_ref[1],
                 "w": rect_ref[2], "h": rect_ref[3]},
        "pixels": count,
        "mae": mae,
        "channel_mae": {"r": channel_mae[0], "g": channel_mae[1],
                        "b": channel_mae[2]},
        "p95": p95,
        "max": max(diffs),
        "tolerance": {"mae": TOLERANCE_MAE, "p95": TOLERANCE_P95},
        "pass": mae <= TOLERANCE_MAE and p95 <= TOLERANCE_P95,
    }


def _synthetic_self_test() -> int:
    width, height = 32, 32
    base = Image(width, height, [(40, 140, 60, 255)] * (width * height))
    same = compare(base, base, (0.5, 0.5, 0.5, 0.5))
    assert same["mae"] == 0.0 and same["p95"] == 0 and same["pass"]
    shifted = Image(width, height, [(64, 164, 84, 255)] * (width * height))
    delta = compare(shifted, base, (0.5, 0.5, 0.5, 0.5))
    assert abs(delta["mae"] - 24.0) < 1e-9, delta
    assert delta["p95"] == 24 and delta["pass"], delta
    worse = Image(width, height, [(104, 204, 124, 255)] * (width * height))
    fail = compare(worse, base, (0.5, 0.5, 0.5, 0.5))
    assert abs(fail["mae"] - 64.0) < 1e-9 and fail["p95"] == 64 and not fail["pass"], fail
    # Nearest-rank on a known sample: N=20 -> rank ceil(19) = 19 -> index 18.
    assert nearest_rank_p95(list(range(20))) == 18
    assert nearest_rank_p95(list(range(100))) == 94
    print("minimap_oracle_compare self-test: PASS (4 checks)")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--rendered", help="captured 640x480 frame (PNG)")
    parser.add_argument("--reference", help="oracle frame (PPM)")
    parser.add_argument("--rect", default=",".join(str(v) for v in DEFAULT_RECT),
                        help="normalised x,y,w,h of the minimap crop")
    parser.add_argument("--dump-crop", default="",
                        help="write the two crops as PPM into this directory")
    parser.add_argument("--json", action="store_true", help="print JSON")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        return _synthetic_self_test()
    if not args.rendered or not args.reference:
        parser.error("--rendered and --reference are required")
    rect = tuple(float(part) for part in args.rect.split(","))
    if len(rect) != 4:
        parser.error("--rect needs four comma-separated fractions")
    try:
        rendered = load_image(args.rendered)
        reference = load_image(args.reference)
    except (OSError, ValueError) as error:
        print("minimap_oracle_compare: ERROR %s" % error, file=sys.stderr)
        return 2
    if (rendered.width, rendered.height) != DEFAULT_SIZE:
        print("minimap_oracle_compare: WARNING rendered size %dx%d is not the "
              "oracle %dx%d; the rect scales with the reference" % (
                  rendered.width, rendered.height, DEFAULT_SIZE[0], DEFAULT_SIZE[1]),
              file=sys.stderr)
    result = compare(rendered, reference, rect)
    result["rendered"] = args.rendered
    result["reference"] = args.reference
    if args.dump_crop:
        x, y, w, h = crop_rect(reference, rect)
        rendered.crop(*crop_rect(rendered, rect, (reference.width, reference.height))).write_ppm(
            "%s/rendered_crop.ppm" % args.dump_crop)
        reference.crop(x, y, w, h).write_ppm("%s/oracle_crop.ppm" % args.dump_crop)
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        print("minimap crop %dx%d at (%d,%d)" % (
            result["crop"]["w"], result["crop"]["h"],
            result["crop"]["x"], result["crop"]["y"]))
        print("MAE %.2f (tolerance %.0f)  p95 %d (tolerance %.0f)  max %d" % (
            result["mae"], TOLERANCE_MAE, result["p95"], TOLERANCE_P95,
            result["max"]))
        print("per-channel MAE r %.2f  g %.2f  b %.2f" % (
            result["channel_mae"]["r"], result["channel_mae"]["g"],
            result["channel_mae"]["b"]))
        print("PASS" if result["pass"] else "FAIL")
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
