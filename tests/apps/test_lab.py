# SPDX-License-Identifier: GPL-3.0-or-later
"""No SDK, Docker, device data or network needed."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import batch
import compare
import fixtures
import lab
import report

SAMPLE = dict(bundle="org.carryseed.fixture.000", version="1.0", build="1", scenario="storage-v1")


class Fake:
    def __init__(self, folder):
        self.folder = folder
        self.rebooted = False
        self.taps = 0
        self.restore = "12345678"
        self.front = SAMPLE["bundle"]

    def call(self, op, *args, **kwargs):
        if op == "apps":
            return {"apps": [dict(SAMPLE, kind="installed")]}
        if op == "screen":
            text = "Restored" if self.rebooted else "Saved" if self.taps == 2 else "Ready"
            return dict(frame=self.taps, app=self.front, texts=[dict(text=text)])
        if op == "tap":
            self.taps += 1
            if self.taps == 1:
                raise RuntimeError("screen changed, nothing was done")
        if op == "stacks":
            return dict(processes=[])
        if op == "log":
            return dict(lines=["LabRestored " + self.restore if self.rebooted else "LabSaved 12345678"])
        if op == "crash":
            return dict(reports=[dict(file="old")])
        if op == "kill":
            return dict(result="ended 0")
        if op not in ("key", "open", "tap"):
            raise AssertionError(op)
        return {}

    def sample_memory(self):
        pass

    def reboot(self):
        self.rebooted = True


class Lab(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.dev = Fake(self.folder)

    def execute(self, rows, mode="installed"):
        with redirect_stdout(StringIO()):
            result = batch.run(self.dev, rows, self.folder, mode)
        self.assertTrue(result["complete"])
        self.assertEqual(result["new_crashes"], [])
        return result["cases"]

    def test_firmware_tracks_device_and_snapshot(self):
        model = dict(identifier="iPhone14,7", os=dict(build="24B156"),
                     versions=[dict(os=dict(build="23G90"))])
        old = self.folder / "Carryseed-Phone26/Devices/phone"
        current = self.folder / "Carryseed/Devices/phone"
        self.assertEqual(lab.firmware_for(old, {}, model)["build"], "23G90")
        self.assertEqual(lab.firmware_for(current, {}, model)["build"], "24B156")
        self.assertEqual(lab.firmware_for(old, {"build": "24B156"}, model)["build"], "24B156")
        with self.assertRaises(ValueError):
            lab.firmware_for(current, {"build": "unknown"}, model)
        dev = lab.Device(self.folder, str(self.folder / "test.sock"))
        dev.stack = lab.ExitStack()
        dev.meta = dict(id="test", environment=dict(model=model["identifier"], firmware=model["versions"][0]["os"]))
        (self.folder / "data.img").touch()
        with patch.object(lab, "clone"):
            dev.snapshot()
        snapshot = self.folder / "prepared"
        info = lab.plistlib.loads((snapshot / "device.plist").read_bytes())
        self.assertEqual(lab.firmware_for(snapshot, info, model)["build"], "23G90")

    def test_roundtrip(self):
        case, = self.execute([SAMPLE])
        self.assertEqual(case["task"]["stale_frames"], 1)
        self.assertEqual(case["reopen"]["status"], "pass")
        self.assertNotIn("12345678", json.dumps(case))
        self.assertTrue(self.dev.rebooted)

    def test_wrong_value_and_retry(self):
        self.dev.restore = "12345679"
        case, = self.execute([SAMPLE])
        self.assertEqual(case["reopen"]["reason"], "wrong_token")
        path = self.folder / "manifest.json"
        lab.save(path, [SAMPLE])
        self.assertEqual(batch.select(path, [self.folder / "results.json"]), [SAMPLE])
        lab.save(path, [dict(SAMPLE, build="2")])
        with self.assertRaises(ValueError):
            batch.select(path, [self.folder / "results.json"])

    def test_coverage(self):
        rows = [dict(SAMPLE, build="2"), dict(SAMPLE, bundle="missing")]
        cases = self.execute(rows)
        self.assertEqual([c["install"]["reason"] for c in cases], ["version_mismatch", "absent"])
        self.assertFalse(self.dev.rebooted)
        self.assertEqual(batch.summarize(cases, 1)["counts"]["cold"], {"not_run": 2})
        cases = self.execute([SAMPLE, rows[1]], "install")
        self.assertEqual([c["install"]["reason"] for c in cases], ["already_installed", "missing_ipa"])

    def test_foreground(self):
        self.dev.front = "another"
        with patch.object(batch.time, "sleep"), patch.object(batch.time, "monotonic", side_effect=[0, 1, 30]):
            with self.assertRaisesRegex(batch.Failure, "not_foreground"):
                batch.screen(self.dev, SAMPLE, "Ready")

    def test_fixed_catalog(self):
        rows = [dict(bundleId=f"test.{i}", n=i, version="1", build="1") for i in reversed(range(101))]
        path = self.folder / "apps.json"
        lab.save(path, rows)
        catalog = fixtures.catalog(path)
        self.assertEqual(len(catalog), 100)
        self.assertEqual(catalog[0]["bundle"], "test.0")
        self.assertEqual(catalog[-1]["bundle"], "test.99")
        lab.save(path, [rows[1]] * 100)
        with self.assertRaises(ValueError):
            fixtures.catalog(path)

    def test_compare(self):
        folders = [self.folder / str(i) for i in range(4)]
        for i, folder in enumerate(folders):
            folder.mkdir()
            engine = str(i // 2)
            lab.save(folder / "run.json", dict(id=i, environment={"os": "test"}, boots=[engine],
                                              kernel=dict(sha256=engine)))
            lab.save(folder / "abi.json", dict(probe=dict(binary="same", records=engine,
                                                         status="pass" if i < 2 else "fail")))
        self.assertEqual(compare.compare(folders)["counts"], {"regression": 1})
        self.assertEqual(compare.compare(folders[::-1])["counts"], {"fixed": 1})
        with self.assertRaises(ValueError):
            compare.compare(folders[:2] * 2)
        path = folders[-1] / "run.json"
        meta = json.loads(path.read_text())
        lab.save(path, dict(meta, boots=[]))
        with self.assertRaises(ValueError):
            compare.compare(folders)
        lab.save(path, dict(meta, environment={"os": "different"}))
        with self.assertRaises(ValueError):
            compare.compare(folders)

    def test_classification(self):
        p, f, b = ("pass", ""), ("fail", "timeout"), ("blocked", "account")
        self.assertEqual(compare.classify(p, f, f, f), "unstable")
        self.assertEqual(compare.classify(p, p, b, b), "inconclusive")
        self.assertEqual(compare.classify(f, f, f, f), "both_fail")
        self.assertEqual(compare.classify(p, p, f, ("fail", "crash")), "unstable")

    def test_worker_reports(self):
        folders = []
        for i in range(4):
            folder = self.folder / str(i)
            folders.append(folder)
            for n in range(2):
                worker = folder / f"worker-{n}"
                worker.mkdir(parents=True)
                engine = str(i // 2)
                lab.save(worker / "run.json", dict(id=f"{i}-{n}", environment={"os": "same"},
                                                   boots=[engine, engine], kernel=dict(sha256=engine)))
                sample = dict(SAMPLE, bundle=f"sample.{n}")
                case = {p: dict(status="pass") for p in batch.PHASES}
                if i < 2 and n == 1:
                    case["reopen"] = dict(status="fail", reason="wrong_token")
                lab.save(worker / "results.json", dict(complete=True, mode="install", cases=[dict(case, sample=sample)]))
        self.assertEqual(compare.compare(folders)["counts"], {"unchanged": 7, "fixed": 1})
        rows = [dict(SAMPLE, bundle=f"sample.{n}") for n in range(2)]
        with self.assertRaises(ValueError):
            report.aggregate(rows, [folders[0], folders[2]])
        for folder in folders[2:]:
            for file in folder.glob("worker-*/run.json"):
                meta = json.loads(file.read_text())
                lab.save(file, dict(meta, kernel=dict(sha256="0"), boots=["0", "0"]))
        self.assertEqual(compare.compare(folders)["counts"], {"unchanged": 7, "unstable": 1})
        result = report.aggregate(rows, [folders[0], folders[2]])
        self.assertEqual((result["first_pass"], result["latest_pass"]), (1, 2))
        self.assertEqual(result["changed"], ["sample.1"])
        with self.assertRaises(ValueError):
            report.aggregate(rows, [folders[0], folders[0]])

    def test_locks(self):
        disk = self.folder / "data.img"
        disk.touch()
        with lab.locked(disk):
            with self.assertRaises(BlockingIOError):
                lab.locked(disk)
        with lab.locked(disk):
            pass


if __name__ == "__main__":
    unittest.main()
