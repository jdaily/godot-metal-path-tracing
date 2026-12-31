"""Regression checks for forced traversal image comparisons without a GPU."""

import json
import tempfile
import unittest
from pathlib import Path

from image_diff import write_rgba8_png
from verify_intersector_parity import FIXTURES, VerificationError, sha256, verify


class MaterialParityTest(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.fixture = "e2_materials"
        self.metrics = self.root / "e2_materials_intersector_intersector_parity_metrics.json"

    def capture(self, label, changes, *, samples_per_pixel=4, reloaded=True):
        contract = FIXTURES[self.fixture]
        captures = {}
        for kind in ("initial_beauty", "mutated_beauty", "initial_material_id", "mutated_material_id"):
            path = self.root / f"{self.fixture}_{label}_{kind}.png"
            # The material reload turns cyan. Keep the red channel free
            # for the one-pixel difference used by threshold tests.
            cyan = kind == "mutated_beauty" and reloaded
            pixel = [0, 255, 255, 255] if cyan else [0, 0, 0, 255]
            pixels = bytearray(pixel * (64 * 64))
            pixels[0] = changes.get(kind, 0)
            write_rgba8_png(path, 64, 64, bytes(pixels))
            captures[kind] = sha256(path)
        manifest = {
            "fixture": self.fixture,
            "fixture_revision": contract["revision"],
            "capture_label": label,
            "rendering_driver": "metal",
            "resolution": [64, 64],
            "format": "rgba8_png",
            "denoiser": "none",
            "samples_per_pixel": samples_per_pixel,
            "captures": captures,
        }
        (self.root / f"{self.fixture}_{label}_manifest.json").write_text(json.dumps(manifest), encoding="utf-8")

    def test_wavefront_compares_single_sample_captures(self):
        for label in ("cold", "query"):
            self.capture(label, {}, samples_per_pixel=1)
        self.assertEqual(verify(self.root, self.fixture, native_lane="wavefront"), 0)

    def test_partitioned_traversal_keeps_wavefront_on_both_sides(self):
        for label in ("cold", "query"):
            self.capture(label, {}, samples_per_pixel=1)
        for lane, mode in (("wavefront-full", "1"), ("wavefront-shadow", "shadow")):
            with self.subTest(lane=lane):
                self.assertEqual(verify(self.root, self.fixture, native_lane=lane), 0)
                metrics = json.loads(self.metrics.read_text(encoding="utf-8"))
                prefix = "GODOT_MTL_RT_WAVEFRONT=1 GODOT_MTL_RT_INTERSECTOR="
                self.assertEqual(metrics["default_lane"], prefix + mode)
                self.assertEqual(metrics["comparison_lane"], prefix + "0")

    def test_reject_mismatched_sampling_before_image_comparison(self):
        self.capture("cold", {}, samples_per_pixel=1)
        self.capture("query", {}, samples_per_pixel=4)
        with self.assertRaisesRegex(VerificationError, "samples_per_pixel"):
            verify(self.root, self.fixture, native_lane="wavefront")
        self.assertFalse(self.metrics.exists())

    def test_reject_matching_fallback_materials(self):
        for label in ("cold", "query"):
            self.capture(label, {}, reloaded=False)
        with self.assertRaisesRegex(VerificationError, "reloaded cyan material"):
            verify(self.root, self.fixture)

    def test_preserve_beauty_threshold(self):
        self.capture("cold", {})
        self.capture("query", {"mutated_beauty": 4})
        self.assertEqual(verify(self.root, self.fixture), 0)
        self.assertEqual(json.loads(self.metrics.read_text())["status"], "passed")

    def test_report_all_failed_images_including_ids(self):
        self.capture("cold", {})
        self.capture("query", {"mutated_beauty": 5, "initial_material_id": 1})
        with self.assertRaises(VerificationError):
            verify(self.root, self.fixture)
        report = json.loads(self.metrics.read_text())
        self.assertEqual(report["status"], "failed")
        self.assertEqual(len(report["failures"]), 2)
        self.assertEqual(len(report["comparison"]), 4)
        for item in report["comparison"].values():
            self.assertTrue((self.root / item["diff"]).is_file())
