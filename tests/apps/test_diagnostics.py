# SPDX-License-Identifier: GPL-3.0-or-later
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import Mock, patch

import batch
import diagnostics
import lab
from test_lab import Fake, SAMPLE


class Diagnostics(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.row = dict(SAMPLE, scenario="launch-v1", ready="Ready", restored="Restored")

    def test_screens(self):
        for text, value in [("Loading…", "stalled_launch"), ("网络不可用", "network_error"),
                            ("No recent items", "unknown"), ("", "unknown")]:
            self.assertEqual(diagnostics.symptom([([text], False)] * 2), value)
        self.assertEqual(diagnostics.symptom([([], True)] * 2), "white_screen")
        self.assertEqual(diagnostics.symptom([([], True)]), "unknown")
        self.assertEqual(diagnostics.symptom([(["Loading"], False), (["Ready"], False)]), "unknown")

    def test_pixels(self):
        data = bytearray(54) + bytearray([255] * (100 * 100 * 3))
        data[:2] = b"BM"
        struct.pack_into("<IIiiHHI", data, 10, 54, 40, 100, -100, 1, 24, 0)
        self.assertTrue(diagnostics.white_pixels(data))
        self.assertFalse(diagnostics.white_pixels(data[:-1]))
        data[15000:16000] = bytes(1000)
        self.assertFalse(diagnostics.white_pixels(data))

    def test_crash_attribution(self):
        dev = Mock(folder=self.root)
        dev.call.side_effect = [dict(summary=["Process: X /Other.app/X"]),
                                dict(summary=["Process: X /Sample.app/X"])]
        row = dict(self.row, executable="Sample.app/X")
        result = diagnostics.collect(dev, row, "cold", {"old": {}},
                                     {"old": {}, "foreign": {"bundle": "other"}, "a": {}, "b": {}})
        self.assertEqual(result["symptom"], "crash")
        self.assertEqual(dev.call.call_count, 2)
        self.assertNotIn("Process", json.dumps(result))

    def test_unavailable_evidence(self):
        dev = Mock(folder=self.root)
        dev.call.side_effect = RuntimeError("unavailable")
        result = diagnostics.collect(dev, self.row, "cold", None, {"new": {"bundle": self.row["bundle"]}})
        self.assertEqual(result["symptom"], "unknown")
        self.assertFalse(result["crash_check"])

    def test_matrix(self):
        from contextlib import contextmanager
        import matrix

        @contextmanager
        def session(source, rev, folder):
            folder.mkdir()
            yield Fake(folder)
            lab.save(folder / "run.json", dict(id=folder.name, environment={"model": "test"},
                                               boots=[rev, rev], kernel=dict(sha256=rev)))

        manifest = self.root / "samples.json"
        lab.save(manifest, [self.row])
        with patch.object(matrix, "session", session), patch("builtins.print"):
            result = matrix.matrix(self.root, "old", "new", self.root / "runs", manifest)
        self.assertEqual(result["counts"], {"skipped": 1, "unchanged": 3})
        self.assertTrue((self.root / "runs" / "comparison.json").is_file())
