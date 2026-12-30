# SPDX-License-Identifier: GPL-3.0-or-later
"""Conservative symptom labels. Keep diagnostic material in the private run."""
import struct
import subprocess
import time

from lab import save

NETWORK = {"network unavailable", "no internet connection", "the internet connection appears to be offline",
           "网络连接失败", "网络不可用", "无法连接到网络"}
LOADING = {"loading", "starting", "please wait", "正在加载", "加载中", "正在启动"}
ERRORS = (RuntimeError, OSError, ValueError, subprocess.SubprocessError, KeyError, IndexError, TypeError)


def white(path):
    # sips decodes the CLI JPEG on macOS. Exclude system status and home bars.
    bmp = path.with_suffix(".bmp")
    try:
        subprocess.run(["/usr/bin/sips", "-s", "format", "bmp", path, "--out", bmp],
                       capture_output=True, check=True, timeout=10)
        return white_pixels(bmp.read_bytes())
    finally:
        bmp.unlink(missing_ok=True)


def white_pixels(data):
    if len(data) < 54 or data[:2] != b"BM":
        return False
    offset, _, width, height, _, bits, compression = struct.unpack_from("<IIiiHHI", data, 10)
    height = abs(height)
    if bits not in (24, 32) or min(width, height) < 50 or compression:
        return False
    stride = ((width * bits + 31) // 32) * 4
    if len(data) < offset + stride * height:
        return False
    dark = total = center_dark = center = 0
    for y in range(height // 8, height * 7 // 8, 4):
        for x in range(0, width, 4):
            i = offset + stride * y + x * (bits // 8)
            ink = min(data[i:i+3]) < 245
            dark += ink
            # iPad window borders and controls may remain at the sides.
            if width * 15 // 100 <= x < width * 85 // 100:
                center += 1
                center_dark += ink
            total += 1
    return dark * 100 <= total and center_dark * 1000 <= center


def symptom(frames):
    if len(frames) != 2:
        return "unknown"
    words = [{t.strip().casefold().rstrip(".… 。") for t in texts} for texts, _ in frames]
    common = words[0] & words[1]
    if common & NETWORK:
        return "network_error"
    if common & LOADING and words[0] == words[1]:
        return "stalled_launch"
    if all(blank for _, blank in frames):
        return "white_screen"
    return "unknown"


def collect(device, row, phase, before, after):
    folder = device.folder / "evidence" / row["bundle"] / phase
    folder.mkdir(parents=True, mode=0o700)
    b = row["bundle"]
    result = dict(symptom="unknown", evidence=[], crash_check=before is not None and after is not None)

    def record(key, value):
        save(folder / (key + ".json"), value)
        result["evidence"].append(key)

    if result["crash_check"]:
        for file, item in after.items():
            if file in before or item.get("bundle") not in (None, b):
                continue
            executable = row.get("executable")
            if not item.get("bundle") and not executable:
                continue
            try:
                detail = device.call("crash", "action=show", "report=" + file, timeout=15)
                # ikernel reports may omit bundleID. Require the exact app path
                # and executable from the pinned IPA in that case.
                if not item.get("bundle") and not detail["summary"][0].endswith("/" + executable):
                    continue
                result["symptom"] = "crash"
                record("crash", detail)
                return result
            except ERRORS:
                if item.get("bundle") == b:
                    result["symptom"] = "crash"
                    return result
    frames = []
    for n in range(2):
        path = folder / f"screen-{n}.jpg"
        try:
            image = device.call("screen", "out=" + str(path), timeout=20)
            if image.get("app") != b:
                path.unlink(missing_ok=True)
                break
            texts = [t["text"] for t in image.get("texts", [])]
            blank = False
            if path.is_file():
                result["evidence"].append(path.name)
                try:
                    blank = white(path)
                except ERRORS:
                    pass
            frames.append((texts, blank))
            if not n:
                time.sleep(1)
        except ERRORS:
            break
    result["symptom"] = symptom(frames)
    for op in ("stacks", "log"):
        try:
            record(op, device.call(op, "bundle=" + b, timeout=30))
        except ERRORS:
            continue
    return result


def verify_faults(folder):
    """Accept only complete fault runs with independent evidence on disk."""
    import json
    report = json.loads((folder / "results.json").read_text())
    meta = json.loads((folder / "run.json").read_text())
    expected = {"white_screen", "stalled_launch", "network_error", "crash"}
    if not report["complete"] or set(meta["boots"]) != {meta["kernel"]["sha256"]}:
        raise ValueError("unfinished or unverified run")
    if len(report["cases"]) != 4 or {c["sample"]["expected"] for c in report["cases"]} != expected:
        raise ValueError("need four fault cases")
    for case in report["cases"]:
        row, result = case["sample"], case["cold"]
        target = row["expected"]
        if (case["install"]["status"] != "pass" or result["status"] != "fail"
                or result.get("diagnosis", {}).get("symptom") != target):
            raise ValueError(f"missed {target}")
        evidence = folder / "evidence" / row["bundle"] / "cold"
        if target == "crash":
            summary = json.loads((evidence / "crash.json").read_text())["summary"]
            if not any("frame" in line.lower() or line.lstrip().startswith("0 ") for line in summary):
                raise ValueError("missing crash frames")
        else:
            stacks = json.loads((evidence / "stacks.json").read_text())
            if not any(t["frames"] for p in stacks["processes"] for t in p["threads"]):
                raise ValueError("missing live frames")
            for i in range(2):
                if not (evidence / f"screen-{i}.jpg").stat().st_size:
                    raise ValueError("missing screen")
        print(target, "verified")


if __name__ == "__main__":
    import argparse
    from pathlib import Path
    parser = argparse.ArgumentParser()
    parser.add_argument("folder", type=Path)
    verify_faults(parser.parse_args().folder)
