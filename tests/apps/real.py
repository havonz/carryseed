#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage matching, locally authorized IPAs without altering the fixed catalog."""
import argparse
from collections import Counter
from pathlib import Path
import shutil

from batch import Blocked, metadata, select, verify
from lab import digest, save


def stage(manifest, directory, out):
    rows = select(manifest)
    wanted = {r["bundle"]: r for r in rows}
    matches = {}
    status = {b: "missing_ipa" for b in wanted}
    for path in sorted(directory.glob("*.ipa")):
        if path.is_symlink() or not path.is_file():
            continue
        try:
            info, executable = metadata(path)
        except Blocked:
            continue
        bundle = info.get("CFBundleIdentifier")
        if bundle not in wanted:
            continue
        row = wanted[bundle]
        try:
            verify(row, dict(version=info.get("CFBundleShortVersionString"), build=info.get("CFBundleVersion")))
        except Blocked:
            if bundle not in matches:
                status[bundle] = "version_mismatch"
            continue
        sha = digest(path)
        if row.get("sha256", sha) != sha:
            status[bundle] = "hash_mismatch"
            continue
        if bundle in matches and matches[bundle][1] != sha:
            raise ValueError(f"conflicting IPAs for {bundle}")
        matches[bundle] = (path, sha, executable)
    out.mkdir(mode=0o700, parents=True)
    samples = []
    for b, row in wanted.items():
        if b not in matches:
            continue
        path, sha, executable = matches[b]
        copy = out / (b + ".ipa")
        shutil.copyfile(path, copy)
        if digest(copy) != sha:
            raise ValueError("package changed during copy")
        sample = dict(row, sha256=sha, executable=executable)
        if row["scenario"] == "inventory-v1":
            sample["scenario"] = "launch-v1"
        samples.append(sample)
        status[b] = "staged"
    summary = dict(total=len(rows), catalog=digest(manifest), counts=dict(Counter(status.values())),
                   status=status, executed=0)
    save(out / "availability.json", summary)
    save(out / "samples.json", samples)
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if not args.directory.is_dir():
        parser.error("missing IPA directory")
    summary = stage(args.manifest, args.directory, args.output)
    print(summary["counts"])
    raise SystemExit(int(summary["counts"].get("staged", 0) != summary["total"]))
