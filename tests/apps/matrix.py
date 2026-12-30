#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Repeat each kernel twice on private copies of one prepared snapshot."""
import argparse
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from batch import run, select, summarize, verify_snapshot
from compare import compare
from lab import save, session


def matrix(source, baseline, candidate, output, manifest, parallel=2):
    rows = select(manifest)
    if any(r["scenario"] == "inventory-v1" for r in rows):
        raise ValueError("select runnable scenarios")
    verify_snapshot(source, rows)
    output.mkdir(mode=0o700, parents=True)
    folders = [output / label for label in ("a1", "a2", "b1", "b2")]

    def repeat(folder, revision):
        start = time.monotonic()
        # Sessions share the lab's clone lock only while cloning the source.
        with session(source, revision, folder) as device:
            report = run(device, rows, manifest.parent, "installed")
        save(folder / "summary.json", summarize(report["cases"], time.monotonic() - start, "installed"))

    with ThreadPoolExecutor(max_workers=parallel) as pool:
        for revision, pair in ((baseline, folders[:2]), (candidate, folders[2:])):
            list(pool.map(repeat, pair, [revision, revision]))
    result = compare(folders)
    save(output / "comparison.json", result)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("baseline")
    parser.add_argument("candidate")
    parser.add_argument("output", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--parallel", type=int, choices=[1, 2], default=2)
    args = parser.parse_args()
    result = matrix(**vars(args))
    print(result["counts"])
    raise SystemExit(int(any(k in result["counts"] for k in ("regression", "unstable", "both_fail", "inconclusive"))))
