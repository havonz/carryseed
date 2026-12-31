#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import argparse
import json
from pathlib import Path
import plistlib
import shutil
import subprocess as sp
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED

from lab import digest, save


def fixtures(out, faults=False, append=False):
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp)
        sp.run(["xcrun", "-sdk", "iphoneos", "swiftc", "-parse-as-library", "-O", "-target",
                "arm64-apple-ios17.0", Path(__file__).with_name("Sample.swift"), "-o", src / "Sample"], check=True)
        rows = []
        symptoms = ["white_screen", "stalled_launch", "network_error", "crash"]
        for i in range(len(symptoms) if faults else (10 if append else 100)):
            bundle = f"org.carryseed.fixture.{i:03}"
            if faults:
                bundle = f"org.carryseed.fault.{i:03}"
            if append:
                bundle = f"org.carryseed.append.{i * 10:03}"
            app = src / "Payload" / f"Sample{i:03}.app"
            app.mkdir(parents=True)
            shutil.copy2(src / "Sample", app / "Sample")
            info = dict(CFBundleIdentifier=bundle, CFBundleExecutable="Sample", CFBundleName=f"Sample{i:03}",
                        CFBundlePackageType="APPL", CFBundleVersion="1", CFBundleShortVersionString="1.0",
                        MinimumOSVersion="17.0", CFBundleSupportedPlatforms=["iPhoneOS"], DTPlatformName="iphoneos",
                        UIDeviceFamily=[1, 2], UILaunchScreen={},
                        UIApplicationSceneManifest=dict(UIApplicationSupportsMultipleScenes=False))
            (app / "Info.plist").write_bytes(plistlib.dumps(info))
            sp.run(["codesign", "-f", "-s", "-", app], check=True, stderr=sp.PIPE)
            ipa = out / (bundle + ".ipa")
            with ZipFile(ipa, "w", ZIP_DEFLATED) as z:
                for f in sorted(app.rglob("*")):
                    if f.is_file():
                        z.write(f, f.relative_to(src))
            rows.append(dict(bundle=bundle, version="1.0", build="1", scenario="storage-v1",
                             sha256=digest(ipa)))
            if faults:
                rows[-1].update(scenario="launch-v1", ready="Ready", timeout=7,
                                executable=app.name + "/Sample", expected=symptoms[i])
        return rows


def catalog(path):
    rows = sorted(json.loads(path.read_text()), key=lambda r: r["n"])[:100]
    if len({r["bundleId"] for r in rows}) != 100:
        raise ValueError("need 100 distinct apps")
    return [dict(bundle=r["bundleId"], version=r["version"], build=r["build"], scenario="inventory-v1")
            for r in rows]


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("out", type=Path)
    group = p.add_mutually_exclusive_group()
    group.add_argument("--faults", action="store_true")
    group.add_argument("--append", action="store_true", help="backpatch an append-only log header")
    group.add_argument("--catalog", type=Path)
    a = p.parse_args()
    a.out.mkdir(mode=0o700, parents=True)
    save(a.out / "samples.json", catalog(a.catalog) if a.catalog else fixtures(a.out, a.faults, a.append))
