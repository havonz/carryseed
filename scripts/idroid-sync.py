#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prepare individual iDroid backports without checking out or executing upstream code."""

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
URL = "https://github.com/tiann/iDroid"
# Explicit ownership. Unknown kernel files require review, including new platform helpers.
CORE = set("""
bsd bsd_aio bsd_fd bsd_fs bsd_lock bsd_misc bsd_net bsd_proc darwin fileport
fsevents ipc kevent mach memobj mig nosigpipe path persona proc shm threads trap vm
""".split())
DEVICE = set("battery bsd_if bsd_sysctl bundle_id identity iokit iosurface torch wifi".split())
LINK = set("display_link gpu gpu_link gpu_shm_rpc hostlink vt".split())
PLATFORM = set("entry isa_compat pidfd signals maps_reader".split())


def layer(path):
    if path.startswith("kernel/"):
        stem = Path(path).stem
        for group, label in [(CORE, "L1"), (DEVICE, "L2"), (LINK, "L3"), (PLATFORM, "L0")]:
            if stem in group and path.count("/") == 1:
                return label
        return "kernel-review"
    for prefix, label in [
        (("vm/", "docker/"), "L0"), (("app/", "tools/mac-panel/", "tools/panel.py"), "L4"),
        (("gpu/", "spikes/mac-gpu/"), "GPU"), ("tools/fwprep/", "fwprep"),
        ("tests/", "tests"), ("guest/", "guest"), (("docs/layers.md", "docs/contracts/"), "contracts"),
    ]:
        if path.startswith(prefix):
            return label
    return "other"


def eligible(path):
    return ((layer(path) == "L1" and path.endswith((".cpp", ".h"))) or
            re.fullmatch(r"tests/(?:host|abi|guest)/[\w.-]+\.(?:c|cpp|h|m|mm)", path, re.ASCII) or
            re.fullmatch(r"tests/abi/expected/[\w.-]+\.txt", path, re.ASCII))


def git(repo, *args, **kwargs):
    return subprocess.run(["git", "-C", repo, *args], stdout=subprocess.PIPE, check=True,
                          **kwargs).stdout


def changes(raw):
    fields = raw.lstrip(b"\n").split(b"\0") if raw else []
    if len(fields) % 2:
        raise ValueError("malformed raw Git diff")
    paths = []
    regular = True
    for meta, name in zip(fields[::2], fields[1::2]):
        regular &= meta.startswith((b":100644 100644 ", b":000000 100644 "))
        paths.append(os.fsdecode(name))
    return paths, regular


def candidate(upstream, repo, sha, env, out):
    diff = git(upstream, "diff", "--no-ext-diff", "--no-textconv", "--no-renames",
               "--full-index", sha + "^", sha)
    if b"\0" in diff or b"\nBinary files " in diff:
        return "review"

    def applies(*flags):
        return subprocess.run(["git", "-C", repo, "apply", "--cached", "--check", *flags],
                              input=diff, env=env, stderr=subprocess.PIPE).returncode == 0

    if applies("--reverse"):
        return "reverse-applies"
    if not applies():
        return "conflict"
    patch = git(upstream, "format-patch", "--stdout", "--no-signature", "--no-renames",
                "--full-index", "-1", sha)
    patch = git(repo, "interpret-trailers", "--trailer",
                f"Upstream-commit: {URL}/commit/{sha}", input=patch)
    (out / (sha + ".patch")).write_bytes(patch)
    return "ready"


def decisions(file):
    result = {}
    for line in file.read_text().splitlines():
        if line.startswith("#") or not line:
            continue
        sha, action, reason = line.split("\t")
        if (not re.fullmatch("[0-9a-f]{40}", sha) or action not in {"take", "adapt", "defer", "skip"}
                or sha in result or not reason.strip()):
            raise ValueError(f"invalid or duplicate decision: {line}")
        result[sha] = (action, reason)
    return result


def reviewed_prefix(base, rows, reviewed):
    for row in rows:
        if row["sha"] not in reviewed:
            break
        base = row["sha"]
    return base


def scan(repo, upstream, base, tip, out, reviewed=None):
    reviewed = reviewed or {}
    # Require the cursor on main's spine. A side-branch ancestor can drop part of a merge.
    if not re.fullmatch("[0-9a-f]{40}", base):
        raise ValueError("expected a full base commit ID")
    head = git(repo, "rev-parse", "HEAD").decode().strip()
    tip = git(upstream, "rev-parse", "--verify", "--end-of-options", tip + "^{commit}").decode().strip()
    spine = git(upstream, "rev-list", "--first-parent", tip).splitlines()
    if base.encode() not in spine:
        raise ValueError("base missing from first-parent history, check for a rewrite or shallow clone")
    # An extra NUL separates commits. Git terminates every path with a single NUL.
    history = git(upstream, "log", "--first-parent", "--reverse", "--diff-merges=first-parent",
                  "--format=%x00%H %P%x09%s", "--raw", "--no-renames", "-z", base + ".." + tip)
    commits = history[1:-1].split(b"\0\0") if history else []
    if len(commits) != spine.index(base.encode()):
        raise ValueError("unexpected first-parent history length")

    out.mkdir(parents=True, exist_ok=False)
    rows = []
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(tmp) / "index"))
        git(repo, "read-tree", head, env=env)
        for commit in commits:
            header, _, raw = commit.partition(b"\0")
            parents, subject = header.decode(errors="replace").split("\t", 1)
            ids = parents.split()
            sha = ids[0]
            paths, regular = changes(raw)
            layers = sorted(set(map(layer, paths)))
            status = "review"
            if sha in reviewed:
                status = reviewed[sha][0]
            elif len(ids) == 2 and regular and "L1" in layers and all(map(eligible, paths)):
                status = candidate(upstream, repo, sha, env, out)
            rows.append(dict(sha=sha, subject=subject, layers=layers, paths=paths, status=status))
            if sha in reviewed:
                rows[-1]["reason"] = reviewed[sha][1]
    cursor = reviewed_prefix(base, rows, reviewed)
    report = dict(source=URL, base=base, tip=tip, carryseed=head, commits=rows, reviewed_through=cursor)
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    counts = Counter(row["status"] for row in rows)
    lines = [f"Carryseed {head}", f"{URL}/compare/{base}...{tip}", f"{len(rows)} commits {dict(counts)}"]
    lines.append(f"Reviewed through {cursor}")
    for row in rows:
        lines.append(f"{row['status']:16} {','.join(row['layers']):20} {row['sha']} {row['subject']}")
    (out / "report.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(*lines[:4], sep="\n")
    print()
    for row in rows:
        if row["status"] == "ready":
            print(f"- {URL}/commit/{row['sha']}")
    return rows


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=ROOT / "work/idroid-sync.git",
                        help="local upstream Git repository")
    parser.add_argument("--base", default=Path(__file__).with_name("idroid-base").read_text().strip())
    parser.add_argument("--decisions", type=Path, default=Path(__file__).with_name("idroid-reviewed.tsv"))
    parser.add_argument("--tip", default="refs/heads/main")
    parser.add_argument("--out", type=Path, required=True, help="new output directory")
    args = parser.parse_args()
    scan(ROOT, args.repo, args.base, args.tip, args.out, decisions(args.decisions))
