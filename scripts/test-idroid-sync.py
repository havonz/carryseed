# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the backport workflow with local Git histories."""

from pathlib import Path
import runpy
import tempfile
import unittest

sync = runpy.run_path(str(Path(__file__).with_name("idroid-sync.py")))
git = sync["git"]
scan = sync["scan"]


def commit(repo, files):
    for name, contents in files.items():
        path = repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)
    git(repo, "add", ".")
    git(repo, "commit", "-qm", "test change", "--allow-empty", "-s")
    return git(repo, "rev-parse", "HEAD").decode().strip()


class Backports(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.host = self.root / "host"
        self.up = self.root / "up"
        for repo in (self.host, self.up):
            git(self.root, "init", "-q", "-b", "main", repo)
            git(repo, "config", "user.name", "Tester")
            git(repo, "config", "user.email", "test@example.org")
            git(repo, "config", "commit.gpgsign", "false")
        self.base = commit(self.up, {"kernel/bsd.cpp": "base\n"})
        commit(self.host, {"kernel/bsd.cpp": "local\n"})
        self.out = self.root / "out"

    def test_independent_patches(self):
        sha = commit(self.up, {"kernel/ipc.cpp": "one\n", "tests/abi/check.c": "test\n"})
        commit(self.up, {"kernel/bsd.cpp": "changed\n"})
        commit(self.up, {"kernel/kevent.cpp": "two\n", "kernel/hostlink.h": "wire\n"})
        commit(self.up, {"kernel/unknown.cpp": "new\n"})
        commit(self.up, {"kernel/vm.cpp": "binary\0data"})
        commit(self.up, {})
        commit(self.up, {"kernel/path.cpp": "present\n"})
        commit(self.host, {"kernel/path.cpp": "present\n"})
        (self.host / "kernel/bsd.cpp").write_text("staged\n")
        git(self.host, "add", ".")
        before = git(self.host, "diff", "--cached")
        rows = scan(self.host, self.up, self.base, "main", self.out)
        self.assertEqual([r["status"] for r in rows], [
            "ready", "conflict", "review", "review", "review", "review", "reverse-applies"])
        self.assertEqual(rows[2]["layers"], ["L1", "L3"])
        self.assertEqual(before, git(self.host, "diff", "--cached"))
        patch = self.out / (sha + ".patch")
        self.assertEqual(list(self.out.glob("*.patch")), [patch])
        git(self.host, "restore", "--staged", "kernel/bsd.cpp")
        git(self.host, "am", "-s", patch)
        message = git(self.host, "log", "-1", "--format=%B").decode()
        self.assertIn(f"Upstream-commit: {sync['URL']}/commit/{sha}", message)
        self.assertEqual((self.host / "kernel/ipc.cpp").read_text(), "one\n")

    def test_noncontiguous_reviews(self):
        a, b, c = [commit(self.up, {f"kernel/{n}.cpp": "file"}) for n in ["ipc", "vm", "path"]]
        ledger = self.root / "decisions"
        ledger.write_text(f"{a}\ttake\tchecked\n{c}\tdefer\tneeds tests\n")
        reviewed = sync["decisions"](ledger)
        rows = scan(self.host, self.up, self.base, "main", self.out, reviewed)
        self.assertEqual([r["status"] for r in rows], ["take", "ready", "defer"])
        self.assertEqual(sync["reviewed_prefix"](self.base, rows, reviewed), a)
        self.assertTrue((self.out / (b + ".patch")).exists())
        self.assertFalse((self.out / (c + ".patch")).exists())
        ledger.write_text(ledger.read_text() * 2)
        with self.assertRaises(ValueError):
            sync["decisions"](ledger)

    def test_minimal_export(self):
        subset = runpy.run_path(str(Path(__file__).with_name("idroid-export.py")))["subset"]
        name = "tests/abi/demo.c"
        sha = commit(self.host, {name: "// SPDX-License-Identifier: GPL-3.0-or-later\n",
                                 "tools/mac-panel/Mac.swift": "unrelated", "kernel/vm.cpp": "binary\0"})
        patch = subset(self.host, sha, [name])
        self.assertIn(name.encode(), patch)
        self.assertNotIn(b"unrelated", patch)
        for path in ["tools/mac-panel/Mac.swift", "kernel/vm.cpp", "kernel/../vm.cpp", "tests/abi/no.c"]:
            with self.assertRaises(ValueError):
                subset(self.host, sha, [path])

    def test_cursor(self):
        git(self.up, "checkout", "-qb", "topic")
        side = commit(self.up, {"kernel/ipc.cpp": "branch\n"})
        git(self.up, "checkout", "-q", "main")
        git(self.up, "merge", "--no-ff", "-qm", "merge topic", "topic")
        with self.assertRaises(ValueError):
            scan(self.host, self.up, side, "main", self.out)
        rows = scan(self.host, self.up, self.base, "main", self.out)
        self.assertEqual([r["status"] for r in rows], ["review"])
        self.assertEqual(rows[0]["paths"], ["kernel/ipc.cpp"])
        self.assertEqual(scan(self.host, self.up, rows[0]["sha"], "main", self.root / "empty"), [])


if __name__ == "__main__":
    unittest.main()
