#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare two pairs of independent runs in the same environment."""
import argparse
import json
from pathlib import Path
from collections import Counter
from batch import PHASES


def classify(a, b, c, d):
    if a != b or c != d:
        return "unstable"
    if a[0] not in ("pass", "fail") or c[0] not in ("pass", "fail"):
        return "inconclusive"
    if a[0] == c[0]:
        return "unchanged" if a[0] == "pass" else "both_fail"
    return "regression" if a[0] == "pass" else "fixed"


def load_worker(folder):
    meta = json.loads((folder / "run.json").read_text())
    if not meta["boots"] or set(meta["boots"]) != {meta["kernel"]["sha256"]}:
        raise ValueError("unverified boot")
    cases, seconds = {}, {}
    if (folder / "abi.json").exists():
        for name, result in json.loads((folder / "abi.json").read_text()).items():
            cases[name] = (result["binary"], (result["status"], result["records"]))
    else:
        report = json.loads((folder / "results.json").read_text())
        if not report["complete"]:
            raise ValueError("unfinished run")
        for c in report["cases"]:
            if c["reopen"]["status"] == "pass" and len(meta["boots"]) < 2:
                raise ValueError("reopen without verified reboot")
            for phase in PHASES:
                key = c["sample"]["bundle"] + "/" + phase
                if key in cases:
                    raise ValueError("duplicate sample")
                result = c[phase]
                value = (result["status"], result.get("reason"), result.get("diagnosis", {}).get("symptom"))
                cases[key] = ((report["mode"], c["sample"]), value)
                seconds[key] = c[phase].get("seconds")
    return meta, cases, seconds


def load(folder, seen):
    workers = sorted(folder.glob("worker-*")) or [folder]
    combined, times, layout = {}, {}, []
    first = None
    for worker in workers:
        meta, cases, seconds = load_worker(worker)
        if meta["id"] in seen or combined.keys() & cases.keys():
            raise ValueError("overlapping workers or cases")
        seen.add(meta["id"])
        if first is None:
            first = meta
        elif any(first[k] != meta[k] for k in ("kernel", "environment")):
            raise ValueError("worker environment mismatch")
        layout.append(list(cases))
        combined.update(cases)
        times.update(seconds)
    first["environment"]["layout"] = layout
    first["environment"]["runner"] = first.get("runner")
    return first, combined, times


def compare(folders):
    seen = set()
    runs = [load(f, seen) for f in folders]
    meta, cases, times = zip(*runs)
    if len(runs) != 4 or any(m["environment"] != meta[0]["environment"] for m in meta):
        raise ValueError("need four independent runs with matching environments")
    for i in [0, 2]:
        if meta[i]["kernel"] != meta[i+1]["kernel"]:
            raise ValueError("kernel mismatch within a repeat pair")
    if not cases[0] or any(c.keys() != cases[0].keys() for c in cases):
        raise ValueError("case coverage differs")
    rows = []
    for name in cases[0]:
        if any(c[name][0] != cases[0][name][0] for c in cases):
            raise ValueError(f"{name} changed")
        values = [c[name][1] for c in cases]
        identity = cases[0][name][0]
        skipped = (isinstance(identity, tuple) and identity[1]["scenario"] == "launch-v1"
                   and name.endswith("/task") and all(v[0] == "not_run" for v in values))
        verdict = "skipped" if skipped else classify(*values)
        if meta[0]["kernel"]["sha256"] == meta[2]["kernel"]["sha256"] and len(set(values)) > 1:
            verdict = "unstable"
        rows.append(dict(case=name, verdict=verdict, results=values, seconds=[t.get(name) for t in times]))
    return dict(kernels=[meta[i]["kernel"] for i in [0, 2]], counts=dict(Counter(r["verdict"] for r in rows)),
                cases=rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("runs", type=Path, nargs=4, help="baseline A/A followed by candidate B/B")
    args = parser.parse_args()
    print(json.dumps(compare(args.runs), indent=2))
