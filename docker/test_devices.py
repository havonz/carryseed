# SPDX-License-Identifier: GPL-3.0-or-later
"""The model table (tools/fwprep/devices.json), as the VM's scripts read it."""
import importlib.util
import io
import json
import os
import re
import plistlib
import tempfile
import subprocess
import sys
import unittest
from unittest.mock import patch
from contextlib import redirect_stdout
from pathlib import Path

import devices

HERE = Path(__file__).resolve().parent
REPO = HERE.parent

spec = importlib.util.spec_from_file_location("fetch", HERE / "fetch-firmware.py")
fetch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fetch)


class ModelTableTests(unittest.TestCase):
    def test_one_file(self):
        # fwprep embeds this file, the image has it where devices.py looks first, and the Mac
        # app's bundle gets a copy: the three read the same table.
        self.assertEqual(devices.table_path(), REPO / "tools/fwprep/devices.json")
        self.assertIn("//go:embed devices.json", (REPO / "tools/fwprep/devices.go").read_text())
        self.assertIn("COPY tools/fwprep/devices.json /opt/idroid/devices.json", (REPO / "Dockerfile").read_text())
        self.assertIn("tools/fwprep/devices.json", (REPO / "tools/mac-panel/build.sh").read_text())
        self.assertIn("devices.json", (REPO / "tools/fwprep/with-apfs.sh").read_text())

    def test_models(self):
        table = devices.load()
        self.assertEqual(list(table), ["iPhone14,7", "iPhone14,5", "iPhone14,8", "iPhone19,2", "iPhone19,3", "iPhone19,4",
                                       "iPad14,1", "iPad16,8", "Watch7,1", "RealityDevice14,1", "AppleTV14,1",
                                       "HomeAccessory17,1"])
        self.assertIn(devices.DEFAULT, table)
        for identifier, device in table.items():
            with self.subTest(identifier):
                members = devices.members(device)
                if "ota" in device:
                    # Not an IPSW: the OTA update, downloaded whole and checked by its SHA-1.
                    ota = device["ota"]
                    self.assertEqual(members, {os.path.basename(ota["url"]): ota["size"]})
                    self.assertEqual(fetch.DEVICES[identifier], dict(name=devices.title(device), url=ota["url"],
                                                                     members=members, sha1=ota["sha1"]))
                    self.assertEqual(fetch.ota_plan(fetch.DEVICES[identifier])[0]["csize"], ota["size"])
                    self.assertAlmostEqual(device["firstStart"]["downloadGB"], ota["size"] / 1e9, delta=1.0)
                    continue
                tree = device["ipsw"]["deviceTree"]["name"]
                self.assertEqual(tree, f"Firmware/all_flash/DeviceTree.{device['board'].lower()}.im4p")
                self.assertEqual(list(members)[0], tree)
                self.assertEqual(len(members), 2 + ("cryptex" in device["ipsw"]) + ("appCryptex" in device["ipsw"]) + ("exclave" in device["ipsw"]))
                self.assertLess(sum(members.values()), device["ipsw"]["size"])
                self.assertEqual("exclave" in device["ipsw"], device["generation"] == "arm64e_x1")
                self.assertEqual(fetch.DEVICES[identifier],
                                 dict(name=devices.title(device), url=device["ipsw"]["url"], members=members, sha1=None))
                # The first start's text agrees with what is downloaded.
                self.assertAlmostEqual(device["firstStart"]["downloadGB"], sum(members.values()) / 1e9, delta=1.0)

    def test_download_plans(self):
        self.assertEqual(fetch.DEVICES["iPhone14,7"]["members"], {
            "Firmware/all_flash/DeviceTree.d27ap.im4p": 51588,
            "141-08824-252.dmg": 8965061,
            "141-09773-235.dmg.aea": 2415919104,
            "141-10327-223.dmg.aea": 8388608000,
        })
        self.assertEqual(fetch.DEVICES["iPhone19,4"]["members"], {
            "Firmware/all_flash/DeviceTree.v68ap.im4p": 74466,
            "141-28395-112.dmg": 8957299,
            "141-27521-110.dmg.aea": 553648128,
            "141-28400-104.dmg.aea": 2415919104,
            "141-28898-100.dmg.aea": 9529458688,
        })
        self.assertEqual(fetch.DEVICES["Watch7,1"]["members"], {
            "Firmware/all_flash/DeviceTree.n207sap.im4p": 39628,
            "141-08453-168.dmg.aea": 5033164800,
        })
        self.assertEqual(fetch.DEVICES["iPhone14,7"]["name"], "iPhone 14 (iOS 27.2.1 / 24B156)")
        # Two models of one IPSW take their own trees from it.
        pro, pro_max = fetch.DEVICES["iPhone19,2"], fetch.DEVICES["iPhone19,3"]
        self.assertEqual(pro["url"], pro_max["url"])
        self.assertEqual(set(pro["members"]) ^ set(pro_max["members"]),
                         {"Firmware/all_flash/DeviceTree.v63ap.im4p", "Firmware/all_flash/DeviceTree.v64ap.im4p"})

    def test_ios26_download_plan(self):
        with patch.dict(os.environ, IDROID_DEVICE="iPhone14,7", IDROID_BUILD="23G90"):
            phone = devices.load()["iPhone14,7"]
        self.assertEqual(devices.title(phone), "iPhone 14 (iOS 26.6.2 / 23G90)")
        self.assertEqual(devices.members(phone), {
            "Firmware/all_flash/DeviceTree.d27ap.im4p": 51407,
            "094-96441-094.dmg": 7254358,
            "094-96468-092.dmg.aea": 2013265920,
            "094-95912-090.dmg.aea": 7784628224,
        })

    def test_disk_build_is_pinned(self):
        with tempfile.TemporaryDirectory() as folder, patch.dict(
                os.environ, IDROID_DATA=folder, IDROID_DEVICE=devices.DEFAULT, IDROID_BUILD="23G90"):
            root = Path(folder) / "root"
            version = root / "System/Library/CoreServices/SystemVersion.plist"
            version.parent.mkdir(parents=True)
            (root / ".system-volume").touch()
            version.write_bytes(plistlib.dumps({"ProductBuildVersion": "23G90"}))
            self.assertEqual(self.shell("shell", devices.DEFAULT)[0], 0)
            with patch.dict(os.environ, IDROID_BUILD="24B156"):
                self.assertEqual(self.shell("shell", devices.DEFAULT), (1, []))
            with patch.dict(os.environ, IDROID_BUILD="19G82"):
                with self.assertRaises(ValueError):
                    devices.load()

    def test_generations(self):
        # What a generation asks of the Mac is something fw/isa_census.py counts in a cache.
        table = json.loads(devices.table_path().read_text())
        census = (REPO / "fw/isa_census.py").read_text()
        self.assertEqual(table["generations"]["arm64e"]["cpuFeatures"], [])
        self.assertEqual(table["generations"]["arm64e_x1"]["cpuFeatures"], [])
        for generation in table["generations"].values():
            for feature in generation["cpuFeatures"]:
                self.assertIn(f'"{feature}"', census)
        for device in table["devices"]:
            self.assertIn(device["generation"], table["generations"])

    def shell(self, *args):
        out = io.StringIO()
        with redirect_stdout(out):
            status = devices.main(["devices.py", *args])
        return status, out.getvalue().split()

    def test_shell(self):
        self.assertEqual(self.shell("shell", "iPhone14,7"),
                         (0, ["MODEL_FAMILY=phone", "MODEL_PACKAGES=true", "MODEL_EXCLAVE=''", "MODEL_APP_CRYPTEX=141-08824-252.dmg"]))
        self.assertEqual(self.shell("shell", "iPhone19,2"),
                         (0, ["MODEL_FAMILY=phone", "MODEL_PACKAGES=true", "MODEL_EXCLAVE=141-68945-116.dmg.aea",
                              "MODEL_APP_CRYPTEX=141-08824-252.dmg"]))
        self.assertEqual(self.shell("shell", "Watch7,1")[1][0], "MODEL_FAMILY=watch")
        self.assertEqual(self.shell("shell", "iPhone1,1"), (1, []))
        self.assertEqual(self.shell("known", "iPad14,1"), (0, []))
        self.assertEqual(self.shell("known", "iPad1,1"), (1, []))
        # As entrypoint.sh runs it: isolated, and what it prints is the shell's to eval.
        run = subprocess.run([sys.executable, "-I", str(HERE / "devices.py"), "shell", "iPhone19,4"],
                             capture_output=True, text=True, check=True)
        for line in run.stdout.splitlines():
            self.assertRegex(line, r"^MODEL_[A-Z_]+=[A-Za-z0-9.'-]*$")

    def test_scripts_ask_the_table(self):
        # No model is named in the scripts but the first iPhone, the default.
        for script in ("docker/entrypoint.sh", "vm/init", "docker/fetch-firmware.py"):
            names = set(re.findall(r"\b(?:iPhone|iPad|Watch)\d+,\d+", (REPO / script).read_text()))
            self.assertLessEqual(names, {"iPhone14,7"}, script)


if __name__ == "__main__":
    unittest.main()
