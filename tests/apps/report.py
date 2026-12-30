#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Aggregate disjoint shards and explicit retries without hiding coverage gaps."""
import argparse
from collections import Counter
import json
from pathlib import Path

from batch import PHASES, coverage, passed_case, select, verify, Blocked


def available(rows, inventory):
    apps = {a["bundle"]: a for a in inventory["apps"] if a["kind"] == "installed"}
    counts = Counter()
    for row in rows:
        try:
            verify(row, apps.get(row["bundle"]))
            counts["available"] += 1
        except Blocked as e:
            counts[str(e)] += 1
    return dict(total=len(rows), inventory=dict(counts), executed=0)


def aggregate(rows, folders):
    by_id = {r["bundle"]: r for r in rows}
    history = {b: [] for b in by_id}
    reference = None
    seen = set()
    for folder in folders:
        folders_in_run = sorted(folder.glob("worker-*")) or [folder]
        for worker in folders_in_run:
            run = json.loads((worker / "run.json").read_text())
            data = json.loads((worker / "results.json").read_text())
            if not data["complete"] or not run["boots"] or set(run["boots"]) != {run["kernel"]["sha256"]}:
                raise ValueError("incomplete or unverified run")
            if run["id"] in seen:
                raise ValueError("duplicate run")
            seen.add(run["id"])
            identity = (run["environment"], run["kernel"], data["mode"])
            if reference is not None and identity != reference:
                raise ValueError("do not pool kernels, snapshots or modes")
            reference = identity
            for case in data["cases"]:
                row = case["sample"]
                b = row["bundle"]
                if by_id.get(b) != row:
                    raise ValueError("sample mismatch")
                if case["reopen"]["status"] == "pass" and len(run["boots"]) < 2:
                    raise ValueError("reopen without verified reboot")
                history[b].append(case)
    mode = reference[2]
    first = [v[0] for v in history.values() if v]
    last = [v[-1] for v in history.values() if v]
    counts = {p: dict(Counter(c[p]["status"] for c in last)) for p in PHASES}
    return dict(**coverage(last), total=len(rows), missing=len(rows) - len(last), mode=mode,
                first_pass=sum(passed_case(c, mode) for c in first),
                latest_pass=sum(passed_case(c, mode) for c in last),
                full_pass=sum(all(c[p]["status"] == "pass" for p in PHASES) for c in last),
                retried=sum(len(v) > 1 for v in history.values()),
                changed=[b for b, v in history.items() if len({tuple(c[p]["status"] for p in PHASES) for c in v}) > 1],
                counts=counts, remaining=[b for b, v in history.items() if not v or not passed_case(v[-1], mode)])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("manifest", type=Path)
    parser.add_argument("runs", type=Path, nargs="*")
    parser.add_argument("--inventory", type=Path, help="availability only, from carryseed apps")
    args = parser.parse_args()
    if bool(args.runs) == bool(args.inventory):
        parser.error("provide runs in chronological order or one inventory")
    samples = select(args.manifest)
    result = (available(samples, json.loads(args.inventory.read_text())) if args.inventory
              else aggregate(samples, args.runs))
    print(json.dumps(result, indent=2))
