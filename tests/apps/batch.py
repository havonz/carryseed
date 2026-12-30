#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run pinned samples on disposable VM disks. Reports never contain OCR or log text."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from collections import Counter
import json
import plistlib
from zipfile import ZipFile, BadZipFile
from pathlib import Path
import re
import subprocess
import time

import business
import diagnostics
from lab import digest, save, session

PHASES = ("install", "cold", "task", "reopen")


class Blocked(Exception):
    pass


class Failure(Exception):
    pass


def inventory(device):
    return {a["bundle"]: a for a in device.call("apps")["apps"] if a["kind"] == "installed"}


def verify(row, app):
    if not app:
        raise Blocked("absent")
    if any(row[k] != app.get(k) for k in ("version", "build")):
        raise Blocked("version_mismatch")


def metadata(path):
    try:
        with ZipFile(path) as ipa:
            entries = [i for i in ipa.namelist() if re.fullmatch(r"Payload/[^/]+\.app/Info.plist", i)]
            if len(entries) != 1 or ipa.getinfo(entries[0]).file_size > 1024 * 1024:
                raise Blocked("invalid_ipa")
            info = plistlib.loads(ipa.read(entries[0]))
    except (BadZipFile, plistlib.InvalidFileException, ValueError, RuntimeError, OSError):
        raise Blocked("invalid_ipa")
    if not isinstance(info, dict) or not isinstance(info.get("CFBundleIdentifier"), str):
        raise Blocked("invalid_ipa")
    name = info.get("CFBundleExecutable")
    if not isinstance(name, str) or not name or "/" in name:
        raise Blocked("invalid_ipa")
    return info, entries[0].split("/")[1] + "/" + name


def install(device, row, folder, apps, mode):
    bundle = row["bundle"]
    if mode == "capture" and row.get("sha256"):
        raise Blocked("cannot_verify_installed_ipa_hash")
    if mode in ("installed", "capture"):
        verify(row, apps.get(bundle))
        return
    if bundle in apps:
        raise Blocked("already_installed")
    path = folder / (bundle + ".ipa")
    if not path.is_file():
        raise Blocked("missing_ipa")
    if digest(path) != row.get("sha256"):
        raise Blocked("hash_mismatch")
    info, executable = metadata(path)
    if row.get("executable", executable) != executable:
        raise Blocked("executable_mismatch")
    if info.get("CFBundleIdentifier") != bundle:
        raise Blocked("bundle_mismatch")
    verify(row, dict(version=info.get("CFBundleShortVersionString"), build=info.get("CFBundleVersion")))
    receipt = device.call("install", "file=" + str(path.resolve()), timeout=180)
    if receipt.get("bundle", bundle) != bundle:
        raise Failure("wrong_bundle")
    apps.update(inventory(device))
    if bundle not in apps:
        raise Failure("not_installed")
    verify(row, apps[bundle])


def screen(device, row, target):
    deadline = time.monotonic() + row.get("timeout", 16)
    reason = "not_foreground"
    stable = None
    while time.monotonic() < deadline:
        s = device.call("screen", "image=false", timeout=20)
        if s.get("app") == row["bundle"]:
            words = [t["text"] for t in s.get("texts", [])]
            if "Failed" in words and row["scenario"] == "storage-v1":
                raise Failure("data_mismatch")
            for name, text in row.get("blockers", {}).items():
                if text in words:
                    raise Blocked(name)
            if target is None:
                now = time.monotonic()
                if stable is None:
                    stable = now
                if now - stable >= 3:
                    return s["frame"]
            elif target in words:
                return s["frame"]
            reason = "no_text" if not words else "unexpected_screen"
        else:
            stable = None
            reason = "not_foreground"
        time.sleep(.45)
    raise Failure(reason)


def tap(device, row, frame):
    for attempt in range(3):
        try:
            device.call("tap", "text=" + row.get("tap", "Save"), "frame=" + str(frame))
            return attempt
        except RuntimeError as e:
            # Retry only when the service explicitly declined a stale frame.
            if attempt == 2 or "nothing was done" not in str(e):
                raise
            frame = screen(device, row, row.get("ready", "Ready"))


def token(device, bundle, label):
    for _ in range(6):
        log = device.call("log", "bundle=" + bundle)["lines"]
        found = re.findall(r"Lab" + label + r" (\d{8})", "\n".join(log))
        if found:
            return found[-1]
        time.sleep(.4)
    raise Failure("missing_token")


def run(device, rows, folder, mode):
    start = time.monotonic()
    apps = inventory(device)
    report = {"mode": mode, "cases": [], "complete": False}
    pending = []

    def crashes():
        try:
            return {r["file"]: r for r in device.call("crash", "action=list").get("reports", [])}
        except (RuntimeError, subprocess.TimeoutExpired):
            return None

    before = crashes()
    if mode == "installed" and any(r["scenario"] != "inventory-v1" for r in rows):
        # First OCR and the foreground service can still be starting when
        # SpringBoard is ready. Separate that cost from the first cold launch.
        begin = time.monotonic()
        device.call("screen", "image=false", timeout=60)
        report["screen_ready_seconds"] = round(time.monotonic() - begin, 2)

    def checkpoint():
        report["elapsed"] = round(time.monotonic() - start, 2)
        report["counts"] = {p: dict(Counter(c[p]["status"] for c in report["cases"])) for p in PHASES}
        save(device.folder / "results.json", report)

    def phase(case, name, action):
        begin = time.monotonic()
        result = case[name]
        baseline = crashes() if name != "install" else None
        try:
            value = action()
            result.update(status="pass")
            return value
        except Blocked as e:
            result.update(status="blocked", reason=str(e))
        except Failure as e:
            result.update(status="fail", reason=str(e))
        except subprocess.TimeoutExpired as error:
            result.update(status="blocked", reason="control_timeout", operation=error.cmd[1])
        except RuntimeError as e:
            with (device.folder / "errors.log").open("a") as f:
                print(case["sample"]["bundle"], name, str(e)[:300], file=f)
            result.update(status="blocked", reason="control_error")
        finally:
            result["seconds"] = round(time.monotonic() - begin, 2)
            if name != "install" and (result["status"] == "fail" or
                                      result.get("reason") in ("control_error", "control_timeout")):
                try:
                    result["diagnosis"] = diagnostics.collect(device, case["sample"], name, baseline, crashes())
                except diagnostics.ERRORS:
                    result["diagnosis"] = dict(symptom="unknown", collection_failed=True)
            print(case["sample"]["bundle"], name, result, flush=True)
            checkpoint()

    for row in rows:
        report["cases"].append(dict(sample=row, **{p: dict(status="not_run") for p in PHASES}))
    checkpoint()
    for case in report["cases"]:
        row = case["sample"]
        bundle = row["bundle"]
        if row["scenario"] != "inventory-v1":
            device.sample_memory()
        arg = "bundle=" + bundle
        phase(case, "install", lambda: install(device, row, folder, apps, mode))
        if mode in ("prepare", "capture") or case["install"]["status"] != "pass" or row["scenario"] == "inventory-v1":
            continue

        def cold():
            if mode == "installed":
                reply = device.call("kill", arg)
                if not re.fullmatch(r"ended [0-9]+", reply.get("result", "")):
                    raise Blocked("cold_start_unverified")
            device.call("open", arg)
            return screen(device, row, row.get("ready") if launch else row.get("ready", "Ready"))

        launch = row["scenario"] == "launch-v1"
        frame = phase(case, "cold", cold)
        if frame is None:
            continue

        def task():
            if row["scenario"] == "business-v1":
                return business.run_task(device, row, False, lambda text: screen(device, row, text), Blocked)
            case["task"]["stale_frames"] = tap(device, row, frame)
            screen(device, row, row.get("done", "Saved"))
            if row["scenario"] == "storage-v1":
                return token(device, bundle, "Saved")
            return row["restored"]

        saved = True if launch else phase(case, "task", task)
        if saved is not None:
            pending.append((case, saved))
        device.call("key", "name=home")

    if pending:
        device.reboot()
    for case, saved in pending:
        row = case["sample"]
        bundle = row["bundle"]

        def reopen():
            device.call("open", "bundle=" + bundle)
            if row["scenario"] == "business-v1":
                return business.run_task(device, row, True, lambda text: screen(device, row, text), Blocked)
            target = row.get("ready") if row["scenario"] == "launch-v1" else "Restored"
            screen(device, row, row.get("restored", target))
            if row["scenario"] == "storage-v1" and token(device, bundle, "Restored") != saved:
                raise Failure("wrong_token")

        phase(case, "reopen", reopen)
        device.call("key", "name=home")
    after = crashes()
    report["new_crashes"] = None
    if before is not None and after is not None:
        report["new_crashes"] = [dict(process=after[k].get("process"), exception=after[k].get("exception"))
                                 for k in sorted(after.keys() - before.keys())]
    report["complete"] = True
    checkpoint()
    return report


def select(path, retry=None):
    rows = json.loads(path.read_text())
    if not rows or len({r["bundle"] for r in rows}) != len(rows):
        raise ValueError("empty or duplicate bundles")
    for row in rows:
        if not re.fullmatch(r"[a-zA-Z0-9-]+(?:[.][a-zA-Z0-9-]+)*", row["bundle"]) or not row["version"] or not row["build"]:
            raise ValueError("invalid sample")
        if row.get("executable") and not re.fullmatch(r"[^/]+[.]app/[^/]+", row["executable"]):
            raise ValueError("invalid executable")
        if row["scenario"] == "business-v1" and row in business.samples():
            continue
        if row["scenario"] not in ("inventory-v1", "storage-v1", "launch-v1"):
            if row["scenario"] != "tap-v1" or not all(row.get(k) for k in ("ready", "tap", "done", "restored")):
                raise ValueError("incomplete scenario")
    if retry:
        failed = []
        for file in retry:
            previous = json.loads(file.read_text())
            failed.extend(c["sample"] for c in previous["cases"] if not passed_case(c, previous["mode"]))
        if len({r["bundle"] for r in failed}) != len(failed):
            raise ValueError("overlapping retry selections")
        if any(r not in rows for r in failed):
            raise ValueError("changed retry samples")
        return failed
    return rows


def passed_case(case, mode):
    if mode in ("prepare", "capture") or case["sample"]["scenario"] == "inventory-v1":
        return case["install"]["status"] == "pass"
    if case["sample"]["scenario"] == "launch-v1":
        return all(case[p]["status"] == "pass" for p in ("install", "cold", "reopen"))
    return all(case[p]["status"] == "pass" for p in PHASES)


def coverage(cases):
    launches = [c for c in cases if c["sample"]["scenario"] == "launch-v1"]
    return dict(launch_only=len(launches),
                foreground_pass=sum(not c["sample"].get("ready") and passed_case(c, "installed") for c in launches),
                ready_pass=sum(bool(c["sample"].get("ready")) and passed_case(c, "installed") for c in launches),
                symptoms=dict(Counter(c[p]["diagnosis"]["symptom"] for c in cases for p in PHASES
                                      if "diagnosis" in c[p])))


def summarize(cases, elapsed, mode="install"):
    passed = sum(passed_case(c, mode) for c in cases)
    tested = sum(c["reopen"]["status"] in ("pass", "fail") for c in cases)
    return dict(**coverage(cases), total=len(cases), mode=mode, passed=passed, seconds=round(elapsed, 2),
                inventory_only=sum(c["sample"]["scenario"] == "inventory-v1" for c in cases),
                full_pass=sum(all(c[p]["status"] == "pass" for p in PHASES) for c in cases),
                control_timeouts=sum(c[p].get("reason") == "control_timeout" for c in cases for p in PHASES),
                completed_per_hour=round(tested * 3600 / elapsed, 2),
                counts={p: dict(Counter(c[p]["status"] for c in cases)) for p in PHASES})


def verify_snapshot(source, samples):
    pinned = {r["bundle"]: r for r in select(source / "samples.json")}
    for row in samples:
        original = pinned.get(row["bundle"])
        keys = ("version", "build", "sha256", "executable")
        if not original or any(row.get(k) != original.get(k) for k in keys):
            raise ValueError("sample not pinned by snapshot")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("revision")
    parser.add_argument("output", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--mode", choices=["install", "installed", "prepare", "capture"], default="install")
    parser.add_argument("--retry", type=Path, action="append")
    parser.add_argument("--limit", type=int)
    parser.add_argument("--offset", type=int, default=0)
    parser.add_argument("--workers", type=int, choices=range(1, 5), default=1)
    args = parser.parse_args()
    if args.offset < 0 or (args.limit is not None and args.limit < 1):
        parser.error("invalid offset or limit")
    samples = select(args.manifest, args.retry)[args.offset:][:args.limit]
    preparing = args.mode in ("prepare", "capture")
    if preparing and args.workers != 1:
        parser.error("a reusable snapshot needs one worker")
    if args.mode == "installed" and (args.source / "samples.json").exists():
        verify_snapshot(args.source, samples)
    if samples:
        workers = min(len(samples), args.workers)
        started = time.monotonic()

        def worker(i):
            folder = args.output if workers == 1 else args.output / f"worker-{i}"
            with session(args.source, args.revision, folder) as dev:
                report = run(dev, samples[i::workers], args.manifest.parent, args.mode)
                if preparing and all(passed_case(c, args.mode) for c in report["cases"]):
                    dev.snapshot()
                    save(dev.folder / "prepared" / "samples.json", samples)
                return report

        if workers > 1:
            args.output.mkdir(mode=0o700, parents=True)
        with ThreadPoolExecutor(max_workers=workers) as pool:
            reports = list(pool.map(worker, range(workers)))
        cases = [c for r in reports for c in r["cases"]]
        elapsed = time.monotonic() - started
        summary = summarize(cases, elapsed, args.mode)
        save(args.output / "summary.json", summary)
        print(summary)
        raise SystemExit(int(summary["passed"] != len(cases)))
