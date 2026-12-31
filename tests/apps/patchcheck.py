#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare a guest reproducer and ABI controls on disposable Carryseed clones."""
import argparse
from pathlib import Path
import re

from lab import abi, digest, git, save, session


def guest(device, name):
    if not re.fullmatch("[A-Za-z0-9_]+", name):
        raise ValueError("invalid guest test")
    binary = Path("build/guest", name).resolve()
    target = "/var/mobile/" + name
    device.call("push", "file=" + str(binary), "path=" + target, "mode=755")
    r = device.call("exec", "timeout=45", "user=mobile", "--", target)
    (device.folder / "guest.log").write_text(r["output"])
    passed = r["code"] == 0 and "done" in r["output"].splitlines()
    return dict(test=name, binary=digest(binary), code=r["code"], passed=passed)


def check(args):
    args.output.mkdir(mode=0o700, parents=True)
    for label, rev in (("base", args.baseline), ("candidate", args.candidate)):
        with session(args.source, rev, args.output / label) as dev:
            if label == "candidate" and git("diff", "--name-only", dev.meta["kernel"]["commit"],
                                             "--", "kernel", "CMakeLists.txt"):
                raise ValueError("candidate differs from local kernel sources")
            result = guest(dev, args.guest)
            save(dev.folder / "guest.json", result)
            print(label, result, flush=True)
            controls = {test: abi(dev, test) for test in args.abi}
            save(dev.folder / "abi.json", controls)
            if any(t["status"] != "pass" for t in controls.values()):
                raise ValueError("ABI control failed")
            if label == "base":
                if result["code"] != 1 or result["passed"]:
                    raise ValueError("baseline did not reproduce the expected failure")
                baseline = result
            elif not result["passed"] or result["binary"] != baseline["binary"]:
                raise ValueError("candidate failed or guest binary changed")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("source", type=Path)
    p.add_argument("baseline")
    p.add_argument("candidate")
    p.add_argument("output", type=Path)
    p.add_argument("guest")
    p.add_argument("abi", nargs="+")
    check(p.parse_args())
