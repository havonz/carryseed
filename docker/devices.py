#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The models Carryseed offers: tools/fwprep/devices.json, the table fwprep and the Mac app read too.

In the VM's image it is /opt/idroid/devices.json (Dockerfile); from a checkout, fwprep's own copy.
For the shell (entrypoint.sh):

    devices.py known MODEL    exits 0 when the table has the model
    devices.py shell MODEL    prints MODEL_FAMILY, MODEL_PACKAGES and MODEL_EXCLAVE to eval
"""

import json
import os
import plistlib
import re
import shlex
import sys
from pathlib import Path

DEFAULT = "iPhone14,7"


def table_path() -> Path:
    here = Path(__file__).resolve().parent
    for path in (os.environ.get("IDROID_DEVICES"), here.parent / "devices.json",
                 here.parent / "tools/fwprep/devices.json"):
        if path and Path(path).is_file():
            return Path(path)
    raise FileNotFoundError("devices.json")


def load() -> dict:
    with open(table_path(), encoding="utf-8") as f:
        table = json.load(f)
    models = {d["identifier"]: d for d in table["devices"]}
    build = os.environ.get("IDROID_BUILD")
    identifier = os.environ.get("IDROID_DEVICE") or DEFAULT
    if build:
        model = models[identifier]
        if model["os"]["build"] != build:
            version = next((v for v in model.get("versions", []) if v["os"]["build"] == build), None)
            if not version:
                raise ValueError(f"Unknown firmware {build} for {identifier}")
            model.update(version)
    return models


def title(device: dict) -> str:
    os_ = device["os"]
    return f"{device['name']} ({os_['name']} {os_['version']} / {os_['build']})"


def members(device: dict) -> dict[str, int]:
    """The IPSW members the first start downloads, by name, with their sizes in the IPSW; for a
    model installed from its OTA update (the Apple TV), the update, downloaded whole."""
    if "ota" in device:
        return {os.path.basename(device["ota"]["url"]): device["ota"]["size"]}
    ipsw = device["ipsw"]
    out = {ipsw["deviceTree"]["name"]: ipsw["deviceTree"]["packed"]}
    for part in ("exclave", "appCryptex", "cryptex", "system"):
        if part in ipsw:
            out[ipsw[part]["name"]] = ipsw[part].get("packed", ipsw[part]["size"])
    return out


def main(argv: list[str]) -> int:
    if len(argv) != 3 or argv[1] not in ("known", "shell"):
        print(__doc__, file=sys.stderr)
        return 2
    try:
        device = load().get(argv[2])
    except (ValueError, KeyError) as error:
        print(error, file=sys.stderr)
        return 1
    if device is None:
        return 1
    if argv[1] == "shell":
        # A device copied or opened by an older panel may still have the
        # right hardware identifier but an entirely different system volume.
        root = Path(os.environ.get("IDROID_DATA", "/data")) / "root"
        if device.get("versions") and (root / ".system-volume").is_file():
            try:
                with (root / "System/Library/CoreServices/SystemVersion.plist").open("rb") as f:
                    installed = plistlib.load(f)["ProductBuildVersion"]
            except (OSError, ValueError, KeyError, plistlib.InvalidFileException) as error:
                print(f"Cannot verify installed firmware: {error}", file=sys.stderr)
                return 1
            if installed != device["os"]["build"]:
                print(f"Disk contains {installed}, expected {device['os']['build']}", file=sys.stderr)
                return 1
        exclave = device.get("ipsw", {}).get("exclave", {}).get("name", "")
        app = device.get("ipsw", {}).get("appCryptex", {}).get("name", "")
        if not re.fullmatch(r"[a-z]+", device["family"]) or not re.fullmatch(r"[A-Za-z0-9. -]*", f"{exclave} {app}"):
            return 1
        if device["os"]["name"] == "iOS":
            major = int(device["os"]["version"].split(".")[0])
            if major < 26:
                print("MODEL_LEGACY_GPU=true")
            # iOS 26 needs IORegistryEntryPropertyKeys to read the chip identity.
            if major in (16, 17, 26):
                print("MODEL_LOCAL_KERNEL=true")
        print(f"MODEL_FAMILY={shlex.quote(device['family'])}")
        print(f"MODEL_PACKAGES={'true' if device['capabilities']['packages'] else 'false'}")
        print(f"MODEL_EXCLAVE={shlex.quote(exclave)}")
        print(f"MODEL_APP_CRYPTEX={shlex.quote(app)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
