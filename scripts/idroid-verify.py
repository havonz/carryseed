#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bind a local export to imported commits and verified kernel and app runs."""
import argparse
import json
from pathlib import Path
import runpy
import sys

HERE = Path(__file__).resolve().parent
flow = runpy.run_path(str(HERE / "idroid-flow.py"))
ROOT = flow["ROOT"]
sys.path.insert(0, str(ROOT / "tests/apps"))
from batch import PHASES, select
from compare import compare, load_worker
from lab import digest, git, save


def read(folder, name):
    return json.loads((folder / name).read_text())


def verify_apps(folders, manifest):
    comparison = compare(folders)
    expected = select(manifest)
    for folder in folders:
        data = read(folder, "results.json")
        if (data["mode"] != "installed" or data["new_crashes"] != [] or
                [c["sample"] for c in data["cases"]] != expected or
                any(c[p]["status"] != "pass" for c in data["cases"] for p in PHASES)):
            raise ValueError("incomplete app tasks, missing crash data or new crashes")
    if comparison["counts"] != {"unchanged": len(expected) * len(PHASES)}:
        raise ValueError("unexpected app comparison")
    return comparison


def check_reproducer(folder, guest, candidate):
    probe = read(folder, "guest.json")
    if (probe["test"] != guest or probe["binary"] != digest(ROOT / "build/guest" / guest)
            or probe["passed"] != candidate or probe["code"] != (0 if candidate else 1)):
        raise ValueError("need a reproducible guest failure followed by a pass")
    if guest == "decmpfs":
        expected = {"done"} if candidate else {
            "unexpected volume compression capability",
            "setxattr did not refuse compression",
            "fsetxattr did not refuse compression",
        }
        if not expected.issubset((folder / "guest.log").read_text().splitlines()):
            raise ValueError("missing decmpfs observations")


def verify_controls(folders, kernels, apps, guest, required):
    seen = set()
    reference = None
    for i, folder in enumerate(folders + apps):
        meta, cases, _ = load_worker(folder)
        identity = (meta["environment"], meta["runner"])
        if reference is None:
            reference = identity
        side = i if i < 2 else (i - 2) // 2
        if meta["id"] in seen or identity != reference or meta["kernel"] != kernels[side]:
            raise ValueError("reused or mismatched device run")
        seen.add(meta["id"])
        if i >= 2:
            continue
        check_reproducer(folder, guest, bool(i))
        if set(cases) != set(required):
            raise ValueError("ABI coverage mismatch")
        for name, (binary, (status, records)) in cases.items():
            if status != "pass" or binary != digest(ROOT / "build/guest" / ("abi-" + name)):
                raise ValueError("failed or stale ABI control")
            if i and baseline[name][1][1] != records:
                raise ValueError("ABI records changed")
        if not i:
            baseline = cases


def verify(args):
    links = read(HERE, "idroid-links.json")
    tracked = next((i for i in links["outbound"] if i["abi"] == args.abi), None)
    if not tracked:
        raise ValueError("select a tracked export")
    report = read(args.scan, "flow.json")
    tip = flow["resolve"](args.repo, args.tip)
    head = flow["resolve"](ROOT, "HEAD")
    if tip != report["upstream"] or head != report["carryseed"] or report["imports"] != links["inbound"]:
        raise ValueError("refresh the scan against these exact revisions")
    flow["check_links"](ROOT, args.repo, head, tip, links)
    if not any(r["local"] == tracked["local"] and r["status"] == "candidate" and r.get("pr") == tracked["pr"]
               and f"tests/abi/{args.abi}.c" in r["paths"] for r in report["outbound"]):
        raise ValueError("outbound patch needs review")
    apps = [args.matrix / name for name in ("a1", "a2", "b1", "b2")]
    comparison = verify_apps(apps, args.manifest)
    kernels = comparison["kernels"]
    base, candidate = [k["commit"] for k in kernels]
    if (base != flow["resolve"](ROOT, args.baseline) or candidate != flow["resolve"](ROOT, args.candidate)
            or kernels[0]["sha256"] == kernels[1]["sha256"] or kernels[0]["compiler"] != kernels[1]["compiler"]):
        raise ValueError("wrong revision pair, identical engines or different compiler")
    flow["ancestor"](ROOT, base, candidate)
    flow["ancestor"](ROOT, candidate, head)
    if git("diff", "--name-only", candidate, "--", "kernel", "CMakeLists.txt"):
        raise ValueError("kernel changed after verification")
    commits = set(git("rev-list", base + ".." + candidate).splitlines())
    imports = [item for item in links["inbound"] if item["local"] in commits]
    if not imports:
        raise ValueError("no tracked import in the tested range")
    for k in kernels:
        folder = ROOT / "build/ikernel" / k["commit"]
        if k != read(folder, "build.json") or digest(folder / "ikernel") != k["sha256"]:
            raise ValueError("kernel artifact mismatch")
    folders = [args.controls / name for name in ("base", "candidate")]
    verify_controls(folders, kernels, apps, args.guest, args.controls_list)
    replay = read(args.replay, "result.json")
    upstream_build = ROOT / "build/idroid-lab" / tip
    provenance = read(upstream_build, "upstream.json")
    if (provenance["upstream"] != tip or provenance["sha256"] != replay["engine"]
            or digest(upstream_build / "ikernel") != replay["engine"]):
        raise ValueError("wrong upstream engine")
    if tracked["pr"] is None:
        flow["exporter"]["export"](argparse.Namespace(commit=tracked["local"], paths=[], abi=args.abi,
            title=tracked["title"], repo=args.repo, tip=tip, run=folders[1], replay=args.replay, out=args.out))
        patch = digest(args.out / "change.patch")
    else:
        # Replay the pinned source and engine without preparing a duplicate submission.
        flow["exporter"]["evidence"](args.abi, tracked["local"], (args.repo, tip), folders[1], args.replay)
        args.out.mkdir(mode=0o700, parents=True)
        patch = None
        print(f"Tracked PR: https://github.com/tiann/iDroid/pull/{tracked['pr']}")
    save(args.out / "verification.json", dict(upstream=tip, carryseed=head, imports=imports, kernels=kernels,
        guest=args.guest, abi=sorted(args.controls_list), app_manifest=digest(args.manifest),
        phases=comparison["counts"], runs=[read(f, "run.json")["id"] for f in folders + apps],
        export=tracked, patch=patch, replay=replay["engine"]))


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("scan", "controls", "matrix", "manifest", "replay", "out"):
        p.add_argument("--" + name, type=Path, required=True)
    for name in ("baseline", "candidate", "guest", "abi"):
        p.add_argument("--" + name, required=True)
    p.add_argument("--controls-list", nargs="+", required=True)
    p.add_argument("--repo", type=Path, default=ROOT / "work/idroid-sync.git")
    p.add_argument("--tip", default="refs/heads/main")
    verify(p.parse_args())
