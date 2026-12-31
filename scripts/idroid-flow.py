#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Read-only review in both directions. Never execute or publish a candidate."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
exporter = runpy.run_path(str(HERE / "idroid-export.py"))
sync = exporter["sync"]
git, ROOT = sync["git"], sync["ROOT"]


def resolve(repo, rev):
    return exporter["resolve"](repo, rev)


def ancestor(repo, rev, head):
    if not re.fullmatch("[a-f0-9]{40}", rev):
        raise ValueError("need full commit ID")
    git(repo, "merge-base", "--is-ancestor", rev, head)


def check_links(repo, upstream, head, tip, links):
    seen = {}
    for item in links["inbound"]:
        sha, local = item["upstream"], item["local"]
        ancestor(upstream, sha, tip)
        ancestor(repo, local, head)
        if sha in seen or not item["scope"].strip():
            raise ValueError("duplicate or missing import scope")
        trailers = git(repo, "show", "-s", "--format=%(trailers:key=Upstream-commit,valueonly)", local)
        if f"{sync['URL']}/commit/{sha}" not in trailers.decode().splitlines():
            raise ValueError("missing provenance on " + local)
        for dep in item["requires"]:
            if dep not in seen:
                raise ValueError("missing or unordered prerequisite " + dep)
            ancestor(repo, seen[dep], local + "^")
        seen[sha] = local
    names = set()
    for item in links["outbound"]:
        ancestor(repo, item["local"], head)
        name, pr = item["abi"], item["pr"]
        if name in names or not re.fullmatch("[A-Za-z0-9_]+", name):
            raise ValueError("invalid or duplicate outbound test")
        if pr is not None and (type(pr) is not int or pr < 1):
            raise ValueError("invalid PR number")
        names.add(name)


def related(upstream, sha, tip):
    # Follow distinctive names across later hunks. A match is a review hint,
    # never an instruction to take a mixed-layer commit.
    diff = git(upstream, "show", "--format=", "-U0", sha, "--", "kernel").decode(errors="replace")
    names = sorted(set(re.findall(r'\b(?:[a-z]+\.){2,}[a-zA-Z0-9_-]+\b|\b[A-Z][A-Z0-9_]{7,}\b',
                                  "\n".join(l for l in diff.splitlines() if l.startswith("+")))))
    names = ([n for n in names if "." in n] or names)[:12]
    if not names:
        return []
    pattern = "|".join(n.replace(".", r"\.") for n in names)
    return git(upstream, "log", "--first-parent", "--format=%H", "-G" + pattern,
               sha + ".." + tip, "--", "kernel").decode().splitlines()


def state(number, refresh):
    if number is None:
        return "draft-local"
    if not refresh:
        return "linked"
    data = json.loads(subprocess.check_output(["gh", "api", f"repos/tiann/iDroid/pulls/{number}"], timeout=30))
    if data["merged_at"]:
        return "merged"
    return "draft" if data["state"] == "open" and data["draft"] else data["state"]


def kernel_changes(repo, fork, head):
    history = git(repo, "log", "--first-parent", "--no-merges", "--format=%H",
                  fork + ".." + head, "--", "kernel").decode().splitlines()
    for rev in history:
        msg = git(repo, "show", "-s", "--format=%B", rev)
        if b"Upstream-commit:" in msg or b"Upstream sources" in msg or b"Signed-off-by:" not in msg:
            continue
        names = git(repo, "diff", "--name-only", "--no-renames", rev + "^", rev).decode().splitlines()
        paths = [p for p in names if p.startswith("kernel/") and sync["eligible"](p)]
        if paths:
            yield dict(local=rev, paths=paths, status="review" if paths != names else "candidate")


def applicability(repo, upstream, tip, rows):
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(os.environ, GIT_INDEX_FILE=str(Path(tmp) / "index"))
        git(upstream, "read-tree", tip, env=env)
        for row in rows:
            if row["status"] != "candidate":
                continue
            try:
                patch = exporter["subset"](repo, row["local"], row["paths"])
            except ValueError:
                row["status"] = "review"
                continue
            def applies(*extra):
                return subprocess.run(["git", "-C", upstream, "apply", "--check", "--cached", *extra],
                                      input=patch, env=env, stderr=subprocess.PIPE).returncode == 0
            if applies("--reverse"):
                row["status"] = "reverse-applies"
            elif not applies():
                row["status"] = "conflict"


def outbound(repo, upstream, head, tip, links, refresh=False):
    # Use the fork point, independent of the moving inbound review cursor.
    fork = (HERE / "idroid-fork").read_text().strip()
    ancestor(repo, fork, head)
    ancestor(upstream, fork, tip)
    tracked = {i["abi"]: i for i in links["outbound"]}
    remote = set(git(upstream, "ls-tree", "-r", "--name-only", tip, "--", "tests").decode().splitlines())
    new = set(git(repo, "diff", "--name-only", "--diff-filter=A", "--no-renames", fork, head,
                  "--", "tests/abi", "tests/guest", "tests/host").decode().splitlines())
    rows = []
    for path in sorted(new):
        if not sync["eligible"](path) or path.startswith("tests/abi/expected/"):
            continue
        test = Path(path).stem if path.startswith("tests/abi/") and path.endswith(".c") else None
        item = tracked.get(test)
        paths = [path] + ([f"tests/abi/expected/{test}.txt"] if test else [])
        if not item and path in remote:
            continue
        rev = git(repo, "log", "-1", "--format=%H", head, "--", *paths).decode().strip()
        if item and item["local"] != rev:
            raise ValueError("tracked source changed, review " + path)
        status = "overlap" if remote.intersection(paths) else "review"
        if status == "review" and set(paths) <= new and git(repo, "show", "-s", "--format=%(trailers:key=Signed-off-by)", rev).strip():
            status = "candidate"
        row = dict(local=rev, paths=paths, status=status)
        if item:
            row.update(pr=item["pr"], lifecycle=state(item["pr"], refresh))
        rows.append(row)
    if set(tracked) - {Path(r["paths"][0]).stem for r in rows if "lifecycle" in r}:
        raise ValueError("missing tracked source")
    rows.extend(kernel_changes(repo, fork, head))
    applicability(repo, upstream, tip, rows)
    return rows


def review(args):
    head, tip = resolve(ROOT, "HEAD"), resolve(args.repo, args.tip)
    links = json.loads((HERE / "idroid-links.json").read_text())
    check_links(ROOT, args.repo, head, tip, links)
    rows = sync["scan"](ROOT, args.repo, (HERE / "idroid-base").read_text().strip(), tip,
                        args.out, sync["decisions"](HERE / "idroid-reviewed.tsv"))
    hints = {r["sha"] for r in rows if r["status"] == "ready"}
    hints.update(i["upstream"] for i in links["inbound"])
    outgoing = outbound(ROOT, args.repo, head, tip, links, args.refresh)
    report = dict(carryseed=head, upstream=tip, imports=links["inbound"],
                  followups={sha: related(args.repo, sha, tip) for sha in sorted(hints)}, outbound=outgoing)
    (args.out / "flow.json").write_text(json.dumps(report, indent=2) + "\n")
    print("Outbound", dict(Counter(r["status"] for r in outgoing)))
    for row in outgoing:
        if "lifecycle" in row:
            print(row["paths"][0], row["status"], row["lifecycle"])


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--repo", type=Path, default=ROOT / "work/idroid-sync.git")
    p.add_argument("--tip", default="refs/heads/main")
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--refresh", action="store_true", help="read linked PR states using gh api")
    review(p.parse_args())
