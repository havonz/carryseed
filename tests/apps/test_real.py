# SPDX-License-Identifier: GPL-3.0-or-later
import plistlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from zipfile import ZipFile

import batch
import lab
import real
from test_lab import Fake, SAMPLE


class Real(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.row = dict(SAMPLE, scenario="launch-v1", ready="Ready", restored="Restored")

    @patch("builtins.print")
    def test_launch_and_capture(self, _):
        dev = Fake(self.root)
        capture = batch.run(dev, [self.row], self.root, "capture")
        self.assertFalse(dev.rebooted)
        self.assertTrue(batch.passed_case(capture["cases"][0], "capture"))
        cases = batch.run(dev, [self.row], self.root, "installed")["cases"]
        summary = batch.summarize(cases, 1, "installed")
        self.assertEqual((summary["ready_pass"], summary["full_pass"], dev.taps), (1, 0, 0))
        self.assertEqual(cases[0]["task"]["status"], "not_run")

    def test_stage(self):
        manifest = self.root / "catalog.json"
        lab.save(manifest, [dict(self.row, scenario="inventory-v1"), dict(self.row, bundle="other")])
        initial = lab.digest(manifest)
        path = self.root / "user.ipa"
        info = dict(CFBundleIdentifier=self.row["bundle"], CFBundleExecutable="Test",
                    CFBundleVersion="2", CFBundleShortVersionString="1.0")
        for version, expected in [("2", "version_mismatch"), ("1", "staged")]:
            info["CFBundleVersion"] = version
            with ZipFile(path, "w") as ipa:
                ipa.writestr("Payload/Test.app/Info.plist", plistlib.dumps(info))
            out = self.root / version
            result = real.stage(manifest, self.root, out)
            self.assertEqual(result["counts"], {expected: 1, "missing_ipa": 1})
            self.assertEqual(result["executed"], 0)
        sample, = batch.select(out / "samples.json")
        self.assertEqual(sample["sha256"], lab.digest(path))
        self.assertEqual(sample["executable"], "Test.app/Test")
        self.assertEqual(lab.digest(manifest), initial)

    def test_snapshot_identity(self):
        lab.save(self.root / "samples.json", [self.row])
        batch.verify_snapshot(self.root, [dict(self.row, restored="New File")])
        for key in ("bundle", "build", "version", "sha256", "executable"):
            with self.assertRaises(ValueError):
                batch.verify_snapshot(self.root, [dict(self.row, **{key: "changed"})])
