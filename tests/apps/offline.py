#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay one ABI binary in a fresh networkless Linux process. Never mount a device."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

from lab import digest, git, save

ROOT = Path(__file__).resolve().parents[2]


def trial(engine, firmware, test, out):
    if not re.fullmatch("[A-Za-z0-9_]+", test):
        raise ValueError(test)
    out.mkdir(mode=0o700, parents=True)
    binary = (ROOT / "build/guest" / ("abi-" + test)).resolve()
    expected = ROOT / "tests/abi/expected" / (test + ".txt")
    if not expected.is_file() or not binary.is_file() or not engine.is_file():
        raise ValueError("missing test, XNU record or engine")
    provenance = engine.with_name("upstream.json")
    source = None
    if provenance.exists():
        data = json.loads(provenance.read_text())
        if digest(engine) != data["sha256"]:
            raise ValueError("upstream manifest mismatch")
        source = data["upstream"]
    loader = firmware / "usr/lib/dyld"
    cache = firmware / "System/Library/Caches/com.apple.dyld"
    if not loader.is_file() or not (cache / "dyld_shared_cache_arm64e").is_file():
        raise ValueError("missing firmware")
    if any(p.is_symlink() or not p.is_file() or not re.fullmatch(r"dyld_shared_cache_arm64e[.\w]*", p.name)
           for p in cache.iterdir()):
        raise ValueError("cache must contain only system cache files")
    cmd = ["docker", "run", "--rm", "--network", "none", "--user", "65534:65534", "--cap-drop", "ALL",
           "--security-opt", "no-new-privileges", "--read-only", "--tmpfs", "/tmp:exec", "--shm-size=1g",
           "--pids-limit=128", "--memory=3g", "--tmpfs", "/ios/tmp:mode=1777"]
    guest = "/usr/local/bin/abi-" + test
    for file, target in [(binary, "/ios" + guest), (engine, "/ik"), (loader, "/ios/usr/lib/dyld"),
                         (cache, "/ios/System/Library/Caches/com.apple.dyld")]:
        cmd.extend(["--mount", f"type=bind,source={file.resolve()},target={target},readonly"])
    cmd.extend(["debian:bookworm", "timeout", "-k", "5", "45", "/ik", "--root", "/ios", "--panel-port", "0", guest])
    r = sp.run(cmd, capture_output=True, text=True, errors="replace", timeout=90)
    (out / "stderr.log").write_text(r.stderr)
    records = "".join(line[2:] + "\n" for line in r.stdout.splitlines() if line.startswith("@ "))
    (out / (test + ".txt")).write_text(records)
    status = 125
    if r.returncode == 0 and records.endswith("end: reached\n"):
        result = sp.run([sys.executable, "scripts/abi-compare.py", "--kernel", "ikernel", "--deviations",
                         "tests/abi/deviations.txt", expected.parent, out, test])
        if result.returncode in (0, 1):
            status = result.returncode
    save(out / "result.json", dict(test=test, upstream=source, engine=digest(engine), binary=digest(binary), xnu=digest(expected),
                                   loader=digest(loader), cache=digest(cache / "dyld_shared_cache_arm64e"),
                                   exit=r.returncode, status=status))
    return status, records


def verdict(rev, args):
    try:
        folder = args.out / rev
        folder.mkdir(parents=True, mode=0o700)
        with (folder / "build.log").open("w") as log:
            sp.run(["scripts/build-ikernel.sh", rev], stdout=log, stderr=log, check=True, timeout=600)
        engine = ROOT / "build/ikernel" / rev / "ikernel"
        results = [trial(engine, args.firmware, args.test, folder / str(i)) for i in range(2)]
        if results[0] != results[1] or results[0][0] == 125:
            return 125
        return results[0][0] ^ int(args.fix)
    except (OSError, ValueError, sp.SubprocessError) as error:
        print(error, file=sys.stderr)
        return 125


def bisect_range(args):
    old, new = [git("rev-parse", "--verify", "--end-of-options", s + "^{commit}") for s in args.range]
    if old == new or old not in git("rev-list", "--first-parent", new).splitlines():
        raise ValueError("expected distinct first-parent endpoints")
    args.out.mkdir(mode=0o700, parents=True)
    if verdict(old, args) != 0 or verdict(new, args) != 1:
        raise ValueError("range endpoints did not reproduce twice")
    # Keep both the developer's working tree and any ongoing bisect untouched.
    with tempfile.TemporaryDirectory() as repo:
        sp.run(["git", "clone", "-q", "--shared", "--no-checkout", ROOT, repo], check=True)
        cmd = ["git", "-C", repo, "bisect"]
        sp.run(cmd + ["start", "--no-checkout", "--first-parent", new, old], check=True)
        run = cmd + ["run", sys.executable, str(Path(__file__).resolve()), args.test, str(args.firmware),
                     str(args.out), "--step"]
        if args.fix:
            run.append("--fix")
        result = sp.run(run, capture_output=True, text=True)
        (args.out / "bisect.log").write_text(result.stdout + result.stderr)
        history = sp.check_output(cmd + ["log"], env={**os.environ, "LC_ALL": "C"}, text=True)
        (args.out / "range.log").write_text(history)
        matches = re.findall(r"^# first bad commit: \[([a-f0-9]{40})\]", history, re.M)
        boundary = matches[0] if result.returncode == 0 and len(matches) == 1 else None
        save(args.out / "boundary.json", dict(test=args.test, change="fix" if args.fix else "regression",
                                             start=old, end=new, first=boundary,
                                             skipped=re.findall(r"^git bisect skip ([a-f0-9]{40})", history, re.M)))
        if boundary:
            print("First", "fix" if args.fix else "regression", boundary)
        print(result.stdout, result.stderr)
        return result.returncode


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("test")
    parser.add_argument("firmware", type=Path)
    parser.add_argument("out", type=Path)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--engine", type=Path)
    group.add_argument("--range", nargs=2)
    group.add_argument("--step", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--fix", action="store_true", help="find the first passing revision")
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.firmware = args.firmware.resolve()
    if args.step:
        rev = git("rev-parse", "BISECT_HEAD")
        os.chdir(ROOT)
        for key in sp.check_output(["git", "rev-parse", "--local-env-vars"], text=True).splitlines():
            os.environ.pop(key, None)
        sys.exit(verdict(rev, args))
    if args.engine:
        sys.exit(trial(args.engine, args.firmware, args.test, args.out)[0])
    sys.exit(bisect_range(args))
