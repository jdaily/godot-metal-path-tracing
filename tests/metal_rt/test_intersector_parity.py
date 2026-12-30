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

    def capture(self, label, changes):
        contract = FIXTURES[self.fixture]
        captures = {}
        for kind in ("initial_beauty", "mutated_beauty", "initial_material_id", "mutated_material_id"):
            path = self.root / f"{self.fixture}_{label}_{kind}.png"
            pixels = bytearray([0, 0, 0, 255] * (64 * 64))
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
            "captures": captures,
        }
        (self.root / f"{self.fixture}_{label}_manifest.json").write_text(json.dumps(manifest), encoding="utf-8")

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
