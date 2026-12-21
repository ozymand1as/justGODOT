#!/usr/bin/env python3
"""Headless self-checks for tools/frame4230_gate.py (STEP 12 PART 2).

Synthetic images only — no original assets, no GPU, no network. Run:

    python3 -m unittest discover -s tests/python -v
    # or: python3 tests/python/test_frame4230_gate.py

The tool is stdlib-only Python, so these checks run anywhere Python 3 does
(CI-safe). They cover: known-value PSNR/SSIM/mean_abs, PNG/PPM readers,
ROI independence, world-mask excludes (cross-checked against the decoded
640x480 world pixel count 244850 from the original tree's compare-world.json),
baseline pass/fail direction, determinism, and the CLI exit codes.
"""

from __future__ import annotations

import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

sys.dont_write_bytecode = True  # keep the tree free of __pycache__

_REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
_TOOLS_DIR = os.path.join(_REPO_ROOT, "tools")
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

import frame4230_gate as gate  # noqa: E402  (path set above)

TOOL = os.path.join(_TOOLS_DIR, "frame4230_gate.py")


# ---------------------------------------------------------------------------
# Synthetic image helpers (deterministic; no wall-clock, no random module).


def make_image(width, height, pixel_fn):
    """(width, height, rgb_bytes) from pixel_fn(x, y) -> (r, g, b)."""
    data = bytearray(width * height * 3)
    for y in range(height):
        for x in range(width):
            r, g, b = pixel_fn(x, y)
            base = (y * width + x) * 3
            data[base] = r & 0xFF
            data[base + 1] = g & 0xFF
            data[base + 2] = b & 0xFF
    return width, height, bytes(data)


def gradient(width=16, height=16):
    return make_image(width, height, lambda x, y: (
        (x * 7) % 256, (y * 11) % 256, ((x + y) * 5) % 256))


def lcg_noise(width, height, seed=12345):
    """Deterministic LCG noise field in 0..255 (no random module)."""
    state = seed

    def nxt():
        nonlocal state
        state = (1103515245 * state + 12345) & 0x7FFFFFFF
        return state

    return make_image(width, height, lambda x, y: (
        nxt() % 256, nxt() % 256, nxt() % 256))


def encode_png(width, height, rgb, color_type=2, bit_depth=8):
    """Minimal PNG encoder (filter 0) for round-trip tests."""
    channels = {0: 1, 2: 3, 6: 4}[color_type]

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data
                + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type,
                       0, 0, 0)
    stride = width * channels * (bit_depth // 8)
    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter none
        row = rgb[y * width * 3:(y + 1) * width * 3]
        if color_type == 6:
            for x in range(width):
                raw += row[x * 3:x * 3 + 3] + b"\xff"
        elif color_type == 0:
            for x in range(width):
                raw.append(row[x * 3])
        else:
            raw += row
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(bytes(raw)))
            + chunk(b"IEND", b""))


def write_ppm(path, image):
    width, height, rgb = image
    with open(path, "wb") as handle:
        handle.write(b"P6\n%d %d\n255\n" % (width, height))
        handle.write(rgb)


class MetricMathTest(unittest.TestCase):
    def test_identical_images(self):
        img = gradient()
        m = gate.compute_metrics(img, img)
        self.assertEqual(m["psnr_db"], math.inf)
        self.assertEqual(m["ssim"], 1.0)
        self.assertEqual(m["mean_abs_delta"], 0.0)
        self.assertEqual(m["mse"], 0.0)
        self.assertEqual(m["analysed_pixels"], 16 * 16)

    def test_known_offset_psnr(self):
        # Uniform 100 vs 110: MSE = 100 -> PSNR = 10*log10(255^2/100).
        flat_a = make_image(8, 8, lambda x, y: (100, 100, 100))
        flat_b = make_image(8, 8, lambda x, y: (110, 110, 110))
        m = gate.compute_metrics(flat_a, flat_b)
        expected = 10.0 * math.log10((255.0 * 255.0) / 100.0)
        self.assertAlmostEqual(m["psnr_db"], expected, places=9)
        self.assertAlmostEqual(m["mean_abs_delta"], 10.0, places=9)
        # Zero variance + zero covariance: the single-window SSIM collapses
        # to the luminance term (2*ux*uy + C1) / (ux^2 + uy^2 + C1).
        ux, uy = 100.0, 110.0  # Rec.709 luma of (100,100,100)/(110,110,110)
        c1 = (0.01 * 255.0) ** 2
        expected_ssim = (2 * ux * uy + c1) / (ux * ux + uy * uy + c1)
        self.assertAlmostEqual(m["ssim"], expected_ssim, places=9)

    def test_known_mean_abs_and_psnr_hand_computed(self):
        # 2x2 RGB image (12 bytes): B = A with every channel +1.
        a = (2, 2, bytes([10, 20, 30, 40, 50, 60,
                          70, 80, 90, 100, 110, 120]))
        b = (2, 2, bytes([11, 21, 31, 41, 51, 61,
                          71, 81, 91, 101, 111, 121]))
        m = gate.compute_metrics(a, b)
        # Every channel differs by exactly 1 -> mean_abs = 1, MSE = 1.
        self.assertAlmostEqual(m["mean_abs_delta"], 1.0, places=9)
        self.assertAlmostEqual(m["mse"], 1.0, places=9)
        self.assertAlmostEqual(
            m["psnr_db"], 10.0 * math.log10(255.0 * 255.0), places=9)
        # SSIM on Rec.709 luma: identical structure, constant +1 luma shift.
        self.assertLess(m["ssim"], 1.0)  # variance present -> not degenerate
        self.assertGreater(m["ssim"], 0.99)

    def test_ssim_formula_matches_spec(self):
        # Independent recomputation of the render_compare.py global-window
        # formula on Rec.709 luma for a small pair.
        a = gradient(8, 8)
        b = make_image(8, 8, lambda x, y: (
            min(255, (x * 7) % 256 + 5), (y * 11) % 256,
            ((x + y) * 5) % 256))
        m = gate.compute_metrics(a, b)
        width, height, adata = a
        luma_a, luma_b = [], []
        for i in range(width * height):
            ar, ag, ab = adata[3 * i], adata[3 * i + 1], adata[3 * i + 2]
            br, bg, bb = b[2][3 * i], b[2][3 * i + 1], b[2][3 * i + 2]
            luma_a.append(0.2126 * ar + 0.7152 * ag + 0.0722 * ab)
            luma_b.append(0.2126 * br + 0.7152 * bg + 0.0722 * bb)
        n = len(luma_a)
        mx = sum(luma_a) / n
        my = sum(luma_b) / n
        vx = sum((v - mx) ** 2 for v in luma_a) / n
        vy = sum((v - my) ** 2 for v in luma_b) / n
        cxy = sum((p - mx) * (q - my) for p, q in zip(luma_a, luma_b)) / n
        c1 = (0.01 * 255.0) ** 2
        c2 = (0.03 * 255.0) ** 2
        expected = ((2 * mx * my + c1) * (2 * cxy + c2)) / (
            (mx * mx + my * my + c1) * (vx + vy + c2))
        self.assertAlmostEqual(m["ssim"], expected, places=12)

    def test_shifted_and_wrong_colour_images_fail(self):
        # A one-pixel horizontal shift and a red/blue channel swap must both
        # stop being a pass: finite PSNR, non-zero error and SSIM < 1.
        width, height = 32, 24
        base = gradient(width, height)
        shifted = make_image(width, height, lambda x, y: (
            ((x - 1) * 7) % 256, (y * 11) % 256, ((x + y) * 5) % 256))
        swapped = make_image(width, height, lambda x, y: (
            ((x + y) * 5) % 256, (y * 11) % 256, (x * 7) % 256))
        for label, other in (("shifted", shifted), ("wrong colour", swapped)):
            m = gate.compute_metrics(base, other)
            self.assertTrue(math.isfinite(m["psnr_db"]), label)
            self.assertGreater(m["mean_abs_delta"], 0.0, label)
            self.assertLess(m["ssim"], 0.999, label)


class RoiAndMaskTest(unittest.TestCase):
    def test_roi_subregions_independent(self):
        width, height = 16, 16
        base = gradient(width, height)
        degraded = make_image(width, height, lambda x, y: (
            ((x * 7) + (99 if x >= width // 2 else 0)) % 256,
            (y * 11) % 256, ((x + y) * 5) % 256))
        left = gate.compute_metrics(
            base, degraded,
            gate.build_mask(width, height, masks=[(0, 0, width // 2, height)]))
        right = gate.compute_metrics(
            base, degraded,
            gate.build_mask(width, height,
                            masks=[(width // 2, 0, width // 2, height)]))
        self.assertEqual(left["psnr_db"], math.inf)
        self.assertEqual(left["mean_abs_delta"], 0.0)
        self.assertTrue(math.isfinite(right["psnr_db"]))
        self.assertGreater(right["mean_abs_delta"], 0.0)
        self.assertLess(right["psnr_db"], left["psnr_db"])

    def test_world_excludes_match_decoded_pixel_count(self):
        # 640x480 world region must analyse exactly 244850 pixels
        # (307200 - 100*112 - 165*310), the count recorded in the original
        # tree's compare-world.json for the decoded world mask.
        width, height = 640, 480
        img = make_image(width, height, lambda x, y: (x % 256, y % 256,
                                                      (x + y) % 256))
        excludes = gate.world_exclude_rects(width, height)
        self.assertEqual(excludes, [(540, 0, 100, 112), (240, 170, 165, 310)])
        mask = gate.build_mask(width, height, excludes=excludes)
        m = gate.compute_metrics(img, img, mask)
        self.assertEqual(m["analysed_pixels"], 244850)
        self.assertEqual(m["total_pixels"], 307200)

    def test_rect_clamping_and_parse(self):
        self.assertEqual(gate.parse_rect("5,6,7,8"), (5, 6, 7, 8))
        for bad in ("5,6,7", "5,6,7,8,9", "a,b,c,d", "5,6,0,8"):
            with self.assertRaises(ValueError):
                gate.parse_rect(bad)
        # Out-of-bounds rects clamp without error.
        mask = gate.build_mask(10, 10, masks=[(-5, -5, 100, 100)])
        self.assertEqual(sum(mask), 100)
        mask = gate.build_mask(10, 10, excludes=[(0, 0, 10, 10)])
        self.assertEqual(sum(mask), 0)
        with self.assertRaises(ValueError):
            gate.compute_metrics((2, 2, b"\x00" * 12),
                                 (2, 2, b"\x00" * 12), mask)

    def test_scale_rect_proportional(self):
        self.assertEqual(gate.scale_rect((540, 0, 100, 112), (640, 480),
                                         (1280, 960)),
                         (1080, 0, 200, 224))
        self.assertEqual(gate.scale_rect((540, 0, 100, 112), (640, 480),
                                         (640, 480)),
                         (540, 0, 100, 112))

    def test_default_roi_table_refined_against_oracle(self):
        # W2.9 refinement (oracle-sw-4230.ppm row scan): the terrain band is
        # everything above the decoded interior band, the water band starts
        # at y160 (the old y140..159 band was the shore/water transition).
        rois = {roi["name"]: gate.norm_rect_to_pixels(roi["rect_norm"],
                                                     640, 480)
                for roi in gate.DEFAULT_ROIS}
        self.assertEqual(rois["terrain"], (0, 0, 640, 160))
        self.assertEqual(rois["water"], (0, 160, 640, 320))
        # The bands tile the frame without overlap or hole.
        self.assertEqual(rois["terrain"][1] + rois["terrain"][3],
                         rois["water"][1])
        self.assertEqual(rois["water"][1] + rois["water"][3], 480)
        # The water band is the decoded m11 interior band.
        self.assertEqual(rois["water"], rois["interior"])
        # The player ROI is the decoded world-mask rectangle.
        self.assertEqual(rois["player"], (240, 170, 165, 310))
        self.assertEqual(rois["player"],
                         gate.world_exclude_rects(640, 480)[1])
        # The minimap ROI is the decoded world-mask minimap rectangle.
        self.assertEqual(rois["hud"], gate.world_exclude_rects(640, 480)[0])
        # The decoded beach band sits inside the terrain band.
        self.assertGreaterEqual(rois["beach"][1], rois["terrain"][1])
        self.assertLessEqual(rois["beach"][1] + rois["beach"][3],
                             rois["terrain"][1] + rois["terrain"][3])
        # No sky ROI: the horizon is off-screen at the decoded pitch.
        self.assertNotIn("sky", rois)
        for name, (x, y, width, height) in rois.items():
            self.assertGreaterEqual(x, 0, name)
            self.assertGreaterEqual(y, 0, name)
            self.assertGreater(width, 0, name)
            self.assertGreater(height, 0, name)
            self.assertLessEqual(x + width, 640, name)
            self.assertLessEqual(y + height, 480, name)
        self.assertEqual(rois["terrain"][:2], (0, 0))
        self.assertEqual(rois["beach"][0], 0)

    def test_default_roi_table_pinned(self):
        # The frozen table: (name, kind, rect_norm, provenance) for every row,
        # in declaration order. This pin FAILS on any rect, kind, name, order
        # or provenance change: a re-derivation must update the table, its
        # derivation comment and this pin in the same change.
        expected = (
            ("terrain", "derived", (0.0, 0.0, 1.0, 160.0 / 480.0),
             "DERIVED (oracle row scan @640x480): rows 0..159 mean luma "
             "121.84 vs 53.78 for rows 160..479; boundary y160 = decoded m11 "
             "interior-band start (shore ramp y140..159 = 100.40)"),
            ("water", "derived", (0.0, 160.0 / 480.0, 1.0, 320.0 / 480.0),
             "DERIVED (oracle row scan @640x480): rows 160..479 mean luma "
             "53.78 (ramp y160..179 67.89, open water y180..479 52.84) vs "
             "121.84 above; boundary y160 = decoded m11 interior-band start"),
            ("shadow", "diagnostic",
             (15.0 / 1024.0, 104.0 / 1024.0, 822.0 / 1024.0,
              797.0 / 1024.0),
             "DIAGNOSTIC-ONLY (not a screen rect): decoded 1024^2 "
             "shadow-mask bbox x15..836,y104..900 is in mask TEXTURE space; "
             "no screen projection is decoded (C2 shadows.projected_mask "
             "open), so no oracle row scan can derive it; not a gate input"),
            ("hud", "decoded",
             (540.0 / 640.0, 0.0, 100.0 / 640.0, 112.0 / 480.0),
             "DECODED: minimap rect 540,0,100,112 @640x480 from the world "
             "mask (m11 doc); oracle scan confirms the bottom edge y112 "
             "(132.10 above vs 59.49 below); full HUD ROI extent needs "
             "frontend confirmation"),
            ("beach", "decoded", (0.0, 20.0 / 480.0, 1.0, 120.0 / 480.0),
             "DECODED: m11 doc region table row 'beach y20..139' (rows "
             "20..139 inclusive @640x480); oracle scan mean luma 130.68 vs "
             "90.30 above and 100.40 below"),
            ("interior", "decoded",
             (0.0, 160.0 / 480.0, 1.0, 320.0 / 480.0),
             "DECODED: m11 doc region table row 'interior y160..479' (rows "
             "160..479 inclusive @640x480); oracle scan mean luma 53.78"),
            ("player", "decoded",
             (240.0 / 640.0, 170.0 / 480.0, 165.0 / 640.0, 310.0 / 480.0),
             "DECODED: player rectangle 240,170,165,310 @640x480 from the "
             "world mask (m11 doc); oracle scan confirms the top edge y170 "
             "(119.52 above vs 48.29 below); the oracle's parachute/player "
             "silhouette is inside it"),
        )
        table = tuple((roi["name"], roi["kind"], roi["rect_norm"],
                       roi["provenance"]) for roi in gate.DEFAULT_ROIS)
        self.assertEqual(table, expected)
        # No screen rect is left approximate; the shadow row is diagnostic.
        self.assertNotIn("approx", [roi["kind"] for roi in gate.DEFAULT_ROIS])
        shadow = [roi for roi in gate.DEFAULT_ROIS
                  if roi["name"] == "shadow"][0]
        self.assertEqual(shadow["kind"], "diagnostic")
        self.assertIn("not a gate input", shadow["provenance"])

    def test_roi_stats_band_means(self):
        # 64x48: the terrain band is the top 16 rows, the water band the
        # bottom 32 (160/480 and 320/480 fractions).
        white_top = make_image(64, 48, lambda x, y: (
            (255, 255, 255) if y < 16 else (0, 0, 0)))
        rows = {row["name"]: row for row in gate.roi_stats(white_top)}
        self.assertEqual(rows["terrain"]["pixels"], 64 * 16)
        self.assertEqual(rows["water"]["pixels"], 64 * 32)
        self.assertAlmostEqual(rows["terrain"]["mean_luma"], 255.0, places=6)
        self.assertAlmostEqual(rows["water"]["mean_luma"], 0.0, places=6)
        self.assertEqual(rows["terrain"]["rect"], (0, 0, 64, 16))
        # Every default ROI is present, in declaration order.
        self.assertEqual([row["name"] for row in gate.roi_stats(white_top)],
                         [roi["name"] for roi in gate.DEFAULT_ROIS])


class ImageReaderTest(unittest.TestCase):
    def test_ppm_roundtrip(self):
        img = gradient(8, 6)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "a.ppm")
            write_ppm(path, img)
            self.assertEqual(gate.read_image(path), img)

    def test_png_roundtrip_rgb(self):
        img = gradient(9, 7)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "a.png")
            with open(path, "wb") as handle:
                handle.write(encode_png(9, 7, img[2], color_type=2))
            self.assertEqual(gate.read_image(path), img)

    def test_png_roundtrip_rgba_drops_alpha(self):
        img = gradient(5, 5)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "a.png")
            with open(path, "wb") as handle:
                handle.write(encode_png(5, 5, img[2], color_type=6))
            self.assertEqual(gate.read_image(path), img)

    def test_png_roundtrip_gray(self):
        img = make_image(6, 4, lambda x, y: (x * 40 % 256,) * 3)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "a.png")
            with open(path, "wb") as handle:
                handle.write(encode_png(6, 4, img[2], color_type=0))
            self.assertEqual(gate.read_image(path), img)

    def test_png_16bit_truncates_high_byte(self):
        width, height = 4, 4
        rgb = bytearray(width * height * 3)
        for i in range(width * height):
            rgb[3 * i] = 0xAB
            rgb[3 * i + 1] = 0x12
            rgb[3 * i + 2] = 0xFF
        # 16-bit samples: high byte first, low byte arbitrary.
        raw = bytearray()
        for y in range(height):
            raw.append(0)
            for x in range(width):
                i = y * width + x
                raw += struct.pack(">HHH", rgb[3 * i] << 8 | 0x34,
                                   rgb[3 * i + 1] << 8 | 0x56,
                                   rgb[3 * i + 2] << 8 | 0x78)

        def chunk(tag, data):
            return (struct.pack(">I", len(data)) + tag + data
                    + struct.pack(">I", zlib.crc32(tag + data)
                                  & 0xFFFFFFFF))

        png = (b"\x89PNG\r\n\x1a\n"
               + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 16,
                                            2, 0, 0, 0))
               + chunk(b"IDAT", zlib.compress(bytes(raw)))
               + chunk(b"IEND", b""))
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "a.png")
            with open(path, "wb") as handle:
                handle.write(png)
            w, h, data = gate.read_image(path)
            self.assertEqual((w, h), (width, height))
            self.assertEqual(list(data), list(rgb))

    def test_png_rejects_interlaced_and_bad_crc(self):
        with tempfile.TemporaryDirectory() as tmp:
            img = gradient(4, 4)
            good = encode_png(4, 4, img[2], color_type=2)
            # Flip the IHDR interlace byte (last byte of IHDR data).
            bad_interlace = bytearray(good)
            ihdr_data_start = good.index(b"IHDR") + 4
            bad_interlace[ihdr_data_start + 12] = 1
            bad_path = os.path.join(tmp, "interlaced.png")
            with open(bad_path, "wb") as handle:
                handle.write(bytes(bad_interlace))
            with self.assertRaises(gate.ImageError):
                gate.read_image(bad_path)
            # Corrupt one IDAT byte -> CRC failure.
            bad_crc = bytearray(good)
            idat_pos = good.index(b"IDAT") + 4
            bad_crc[idat_pos] ^= 0xFF
            bad_path = os.path.join(tmp, "badcrc.png")
            with open(bad_path, "wb") as handle:
                handle.write(bytes(bad_crc))
            with self.assertRaises(gate.ImageError):
                gate.read_image(bad_path)

    def test_rejects_garbage(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "junk.png")
            with open(path, "wb") as handle:
                handle.write(b"not an image at all")
            with self.assertRaises(gate.ImageError):
                gate.read_image(path)


class BaselineGateTest(unittest.TestCase):
    def test_baselines_encoded_from_evidence(self):
        # Values quoted from jcause-rework m11 doc / decoding-reference 5.2.
        self.assertEqual(gate.BASELINES["composition-sun"],
                         {"psnr": 16.3561, "ssim": 0.604380,
                          "mean_abs": 19.6193})
        self.assertEqual(gate.BASELINES["stand-in"],
                         {"psnr": 16.3449, "ssim": 0.555720,
                          "mean_abs": 22.4097})

    def test_gate_pass_direction(self):
        metrics = {"psnr_db": 17.0, "ssim": 0.65, "mean_abs_delta": 19.0}
        result = gate.evaluate_gate(metrics, "composition-sun")
        self.assertTrue(result["passed"])
        self.assertTrue(all(c["passed"] for c in result["checks"].values()))

    def test_gate_fail_each_metric(self):
        base = {"psnr_db": 17.0, "ssim": 0.65, "mean_abs_delta": 19.0}
        for key, value in (("psnr_db", 16.0), ("ssim", 0.5),
                           ("mean_abs_delta", 20.0)):
            metrics = dict(base)
            metrics[key] = value
            result = gate.evaluate_gate(metrics, "composition-sun")
            self.assertFalse(result["passed"], key)
            self.assertFalse(result["checks"][
                {"psnr_db": "psnr", "ssim": "ssim",
                 "mean_abs_delta": "mean_abs"}[key]]["passed"], key)

    def test_gate_boundary_is_inclusive(self):
        baseline = gate.BASELINES["composition-sun"]
        metrics = {"psnr_db": baseline["psnr"],
                   "ssim": baseline["ssim"],
                   "mean_abs_delta": baseline["mean_abs"]}
        self.assertTrue(gate.evaluate_gate(metrics, "composition-sun")
                        ["passed"])

    def test_stand_in_is_worse_reference(self):
        # composition+sun must beat stand-in on psnr/ssim and mean_abs.
        better = gate.BASELINES["composition-sun"]
        worse = gate.BASELINES["stand-in"]
        self.assertGreater(better["psnr"], worse["psnr"])
        self.assertGreater(better["ssim"], worse["ssim"])
        self.assertLess(better["mean_abs"], worse["mean_abs"])


class DeterminismTest(unittest.TestCase):
    def test_same_input_same_output(self):
        a = gradient(32, 24)
        b = lcg_noise(32, 24)
        first = gate.compute_metrics(a, b)
        for _ in range(3):
            self.assertEqual(repr(gate.compute_metrics(a, b)),
                             repr(first))

    def test_cli_output_byte_identical_across_runs(self):
        with tempfile.TemporaryDirectory() as tmp:
            ref = make_image(64, 48, lambda x, y: (
                (x * 3) % 256, (y * 5) % 256, ((x + y) * 7) % 256))
            rendered = make_image(64, 48, lambda x, y: (
                ((x * 3) + 4) % 256, (y * 5) % 256,
                ((x + y) * 7) % 256))
            ref_path = os.path.join(tmp, "ref.ppm")
            ren_path = os.path.join(tmp, "ren.png")
            write_ppm(ref_path, ref)
            with open(ren_path, "wb") as handle:
                handle.write(encode_png(64, 48, rendered[2], color_type=2))
            outputs = []
            for _ in range(2):
                proc = subprocess.run(
                    [sys.executable, TOOL, "--rendered", ren_path,
                     "--reference", ref_path, "--baseline", "off"],
                    capture_output=True, text=True, check=False)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                outputs.append(proc.stdout)
            self.assertEqual(outputs[0], outputs[1])
            self.assertIn("psnr_dB", outputs[0])


class CliTest(unittest.TestCase):
    def _run(self, args, **kw):
        return subprocess.run([sys.executable, TOOL] + args,
                              capture_output=True, text=True, check=False,
                              **kw)

    def test_help(self):
        proc = self._run(["--help"])
        self.assertEqual(proc.returncode, 0)
        self.assertIn("--rendered", proc.stdout)
        self.assertIn("--reference", proc.stdout)

    def test_self_test_flag(self):
        proc = self._run(["--self-test"])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("PASS", proc.stdout)

    def test_list_roi(self):
        proc = self._run(["--list-roi"])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        for name in ("terrain", "water", "shadow", "hud", "beach",
                     "interior"):
            self.assertIn(name, proc.stdout)
        self.assertNotIn("APPROX", proc.stdout)
        self.assertIn("DERIVED", proc.stdout)
        self.assertIn("DIAGNOSTIC-ONLY", proc.stdout)
        self.assertIn("DECODED", proc.stdout)

    def test_roi_stats_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "stats.ppm")
            write_ppm(path, make_image(64, 48, lambda x, y: (
                (255, 255, 255) if y < 16 else (0, 0, 0))))
            proc = self._run(["--roi-stats", path])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("ROI stats:", proc.stdout)
            self.assertIn("mean_luma", proc.stdout)
            for name in ("terrain", "water", "hud", "beach", "interior",
                         "player"):
                self.assertIn(name, proc.stdout)
            # A missing file is a usage/IO error, not a crash.
            proc = self._run(["--roi-stats", os.path.join(tmp, "missing.ppm")])
            self.assertEqual(proc.returncode, 2)

    def test_missing_reference_errors(self):
        env = dict(os.environ)
        env.pop("JC_FRAME4230_REFERENCE", None)
        with tempfile.TemporaryDirectory() as tmp:
            ren = os.path.join(tmp, "r.png")
            with open(ren, "wb") as handle:
                handle.write(encode_png(4, 4, bytes(48), color_type=2))
            proc = self._run(["--rendered", ren], env=env)
            self.assertEqual(proc.returncode, 2)
            self.assertIn("--reference", proc.stderr)

    def test_end_to_end_pass_and_fail(self):
        with tempfile.TemporaryDirectory() as tmp:
            # Reference: 640x480 gradient (oracle-like size).
            ref = make_image(640, 480, lambda x, y: (
                (x * 3) % 256, (y * 5) % 256, ((x + y) * 7) % 256))
            ref_path = os.path.join(tmp, "ref.ppm")
            write_ppm(ref_path, ref)

            # Near-identical render -> world metrics far above baseline.
            near = make_image(640, 480, lambda x, y: (
                ((x * 3) + 1) % 256, (y * 5) % 256, ((x + y) * 7) % 256))
            near_path = os.path.join(tmp, "near.png")
            with open(near_path, "wb") as handle:
                handle.write(encode_png(640, 480, near[2], color_type=2))
            json_path = os.path.join(tmp, "report.json")
            proc = self._run(["--rendered", near_path,
                              "--reference", ref_path,
                              "--json", json_path])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("RESULT: PASS", proc.stdout)
            self.assertIn("world", proc.stdout)
            self.assertIn("terrain", proc.stdout)
            with open(json_path, "r", encoding="utf-8") as handle:
                report = json.load(handle)
            self.assertEqual(report["size"], [640, 480])
            self.assertEqual(report["regions"]["world"]["analysed_pixels"],
                             244850)
            self.assertEqual(report["baseline"], "composition-sun")
            self.assertTrue(report["gate"]["passed"])

            # Heavily degraded render -> gate FAIL, exit code 1.
            noise = lcg_noise(640, 480, seed=999)
            noise_path = os.path.join(tmp, "noise.png")
            with open(noise_path, "wb") as handle:
                handle.write(encode_png(640, 480, noise[2], color_type=2))
            proc = self._run(["--rendered", noise_path,
                              "--reference", ref_path])
            self.assertEqual(proc.returncode, 1, proc.stderr)
            self.assertIn("RESULT: FAIL", proc.stdout)

            # --baseline off -> report only, exit 0 even when failing.
            proc = self._run(["--rendered", noise_path,
                              "--reference", ref_path,
                              "--baseline", "off"])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertNotIn("RESULT:", proc.stdout)

    def test_roi_override_and_exclude(self):
        with tempfile.TemporaryDirectory() as tmp:
            ref = make_image(64, 48, lambda x, y: (x % 256, y % 256,
                                                   (x + y) % 256))
            ren = make_image(64, 48, lambda x, y: (
                (x + 2) % 256, y % 256, (x + y) % 256))
            ref_path = os.path.join(tmp, "ref.ppm")
            ren_path = os.path.join(tmp, "ren.ppm")
            write_ppm(ref_path, ref)
            write_ppm(ren_path, ren)
            roi_path = os.path.join(tmp, "roi.json")
            with open(roi_path, "w", encoding="utf-8") as handle:
                json.dump({"myroi": {"norm": [0.0, 0.0, 0.5, 1.0]},
                           "pixroi": [0, 0, 32, 48]}, handle)
            proc = self._run(["--rendered", ren_path,
                              "--reference", ref_path,
                              "--roi-config", roi_path,
                              "--roi", "cli=0,0,64,48",
                              "--exclude", "0,0,8,8",
                              "--baseline", "off"])
            self.assertEqual(proc.returncode, 0, proc.stderr)
            for name in ("myroi", "pixroi", "cli"):
                self.assertIn(name, proc.stdout)
            # Decoded default ROIs still present alongside the overrides.
            self.assertIn("beach", proc.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
