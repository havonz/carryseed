#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Export a reviewed source subset to a temporary iDroid branch. Never publish."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

sync = runpy.run_path(str(Path(__file__).with_name("idroid-sync.py")))
git = sync["git"]
ROOT = sync["ROOT"]


def resolve(repo, rev):
    return git(repo, "rev-parse", "--verify", "--end-of-options", rev + "^{commit}").decode().strip()


def subset(repo, rev, paths):
    if not paths or any(not sync["eligible"](p) or not re.fullmatch(r"[\w./-]+", p, re.ASCII)
                        or ".." in p or p.startswith("/") for p in paths):
        raise ValueError("only L1 source and portable tests are exportable")
    flags = ["--no-ext-diff", "--no-textconv", "--no-renames"]
    revisions = [rev + "^", rev, "--", *paths]
    changed, regular = sync["changes"](git(repo, "diff", *flags, "--raw", "-z", *revisions).removesuffix(b"\0"))
    if not regular or set(changed) != set(paths):
        raise ValueError("expected added or changed regular files from one commit")
    for path in paths:
        data = git(repo, "show", rev + ":" + path)
        if b"\0" in data or b"PRIVATE KEY" in data or len(data) > 2**20:
            raise ValueError("not a small text source")
        if path.startswith("tests/abi/expected/"):
            if not data.endswith(b"end: reached\n") or any(b": " not in line for line in data.splitlines()):
                raise ValueError("not an ABI record")
        elif b"SPDX-License-Identifier:" not in data.splitlines()[0]:
            raise ValueError("missing SPDX license")
    return git(repo, "diff", *flags, "--full-index", *revisions)


def evidence(test, source, upstream, run, replay):
    result = {"Mac XNU": "not run", "Carryseed": "not run", "iDroid": "not run"}
    if not test:
        if run or replay:
            raise ValueError("evidence requires --abi")
        return result
    if not re.fullmatch(r"[A-Za-z0-9_]+", test):
        raise ValueError("invalid ABI test name")
    expected = git(ROOT, "show", source + f":tests/abi/expected/{test}.txt")
    for path in [f"tests/abi/{test}.c", f"tests/abi/expected/{test}.txt", "tests/abi/abi.h"]:
        if (ROOT / path).read_bytes() != git(ROOT, "show", source + ":" + path):
            raise ValueError("local test differs from export")
    if git(upstream[0], "show", upstream[1] + ":tests/abi/abi.h") != (ROOT / "tests/abi/abi.h").read_bytes():
        raise ValueError("upstream ABI harness differs")
    binary = sha256((ROOT / "build/guest" / ("abi-" + test)).read_bytes()).hexdigest()
    subprocess.run(["scripts/test-abi.sh", "xnu", test], cwd=ROOT, check=True)
    result["Mac XNU"] = "pass"
    if run:
        meta = json.loads((run / "run.json").read_text())
        data = json.loads((run / "abi.json").read_text())[test]
        if (not meta["boots"] or set(meta["boots"]) != {meta["kernel"]["sha256"]} or
                data["binary"] != binary or data["records"].encode() != expected or data["status"] != "pass"):
            raise ValueError("Carryseed evidence mismatch")
        result["Carryseed"] = "pass at " + meta["kernel"]["commit"]
    if replay:
        data = json.loads((replay / "result.json").read_text())
        if (data["test"] != test or data["binary"] != binary or data["status"] != 0 or
                data.get("upstream") != upstream[1] or data["xnu"] != sha256(expected).hexdigest() or
                (replay / (test + ".txt")).read_bytes() != expected):
            raise ValueError("upstream evidence mismatch")
        result["iDroid"] = "pass on arm64 Linux, engine SHA-256 " + data["engine"]
    return result


def export(args):
    rev = resolve(ROOT, args.commit)
    base = resolve(args.repo, args.tip)
    if args.abi:
        if not re.fullmatch("[A-Za-z0-9_]+", args.abi):
            raise ValueError("invalid ABI test")
        args.paths.extend([f"tests/abi/{args.abi}.c", f"tests/abi/expected/{args.abi}.txt"])
    diff = subset(ROOT, rev, args.paths)
    author = git(ROOT, "show", "-s", "--format=%an <%ae>", rev).decode().strip()
    trailers = git(ROOT, "show", "-s", "--format=%(trailers:key=Signed-off-by)", rev).decode().strip()
    if not trailers:
        raise ValueError("unsigned source commit")
    if not args.title.strip() or "\n" in args.title:
        raise ValueError("single-line title required")
    source = f"https://github.com/everettjf/carryseed/commit/{rev}"
    with tempfile.TemporaryDirectory() as tmp:
        branch = Path(tmp)
        git(branch, "init", "-q")
        git(branch, "fetch", "-q", "--no-tags", "--depth=1", args.repo.resolve(), base)
        git(branch, "switch", "-qc", "carryseed-export", "FETCH_HEAD")
        git(branch, "apply", "--check", "--index", input=diff)
        git(branch, "apply", "--index", input=diff)
        git(branch, "diff", "--cached", "--check")
        results = evidence(args.abi, rev, (args.repo, base), args.run, args.replay)
        git(branch, "commit", "-q", "-s", "--author", author, "-m", args.title,
            "-m", f"Source: {source}\n{trailers}")
        patch = git(branch, "format-patch", "--stdout", "--no-signature", "-1")
    args.out.mkdir(parents=True, mode=0o700)
    (args.out / "change.patch").write_bytes(patch)
    checks = "\n".join(f"- {k} — {v}" for k, v in results.items())
    notes = ""
    if args.abi == "renamenofollow":
        notes = """
The existing renameflags test covers the flag on ordinary paths. This test puts a
symlink in each parent path separately. Both calls must return ELOOP and leave
the source in place. A third call uses real directories and must move the file.
It adds coverage for iDroid #1991 without changing the kernel.
"""
    how = ""
    if args.abi:
        how = f"""
After building the guest tests, run `scripts/test-abi.sh xnu {args.abi}` on macOS and
`IDROID_TARGET=local scripts/test-abi.sh {args.abi}` on a prepared arm64 Linux runner.
"""
    (args.out / "PR.md").write_text(f"""# {args.title}

Prepared against [iDroid {base[:10]}]({sync['URL']}/commit/{base}).
[Carryseed source]({source}) includes related work outside this patch.

{notes}
## Verification
{checks}
{how}
## Limits
The Linux replay uses a minimal read-only firmware environment. Full device boot
on iDroid and Android integration were not tested. No post-fix iDroid build was tested.
Review the selected diff, authorship, licensing and any existing upstream coverage before posting.
""")
    print(args.out / "PR.md")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("commit")
    p.add_argument("paths", nargs="*")
    p.add_argument("--abi")
    p.add_argument("--title", required=True)
    p.add_argument("--repo", type=Path, default=ROOT / "work/idroid-sync.git")
    p.add_argument("--tip", default="refs/heads/main")
    p.add_argument("--out", required=True, type=Path)
    p.add_argument("--run", type=Path)
    p.add_argument("--replay", type=Path)
    export(p.parse_args())
