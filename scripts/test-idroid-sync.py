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

    def test_followup_and_prerequisites(self):
        flow = runpy.run_path(str(Path(__file__).with_name("idroid-flow.py")))
        first = commit(self.up, {"kernel/bsd.cpp": 'check("com.apple.decmpfs");\n'})
        commit(self.up, {"kernel/path.cpp": "unrelated\n"})
        second = commit(self.up, {"kernel/bsd.cpp": 'reject("com.apple.decmpfs");\n'})
        self.assertEqual(flow["related"](self.up, first, second), [second])
        entries = []
        for sha in [first, second]:
            git(self.host, "commit", "--allow-empty", "-qs", "-m", "import", "-m",
                f"Upstream-commit: {sync['URL']}/commit/{sha}")
            local = flow["resolve"](self.host, "HEAD")
            entries.append(dict(local=local, upstream=sha, scope="whole",
                                requires=[] if sha == first else [first]))
        links = dict(inbound=entries, outbound=[])
        flow["check_links"](self.host, self.up, local, second, links)
        entries.reverse()
        with self.assertRaisesRegex(ValueError, "prerequisite"):
            flow["check_links"](self.host, self.up, local, second, links)
        entries.reverse()
        entries[1]["local"] = entries[0]["local"]
        with self.assertRaisesRegex(ValueError, "provenance"):
            flow["check_links"](self.host, self.up, local, second, links)

    def test_outgoing_applicability(self):
        flow = runpy.run_path(str(Path(__file__).with_name("idroid-flow.py")))
        path = "tests/guest/demo.c"
        files = {path: "// SPDX-License-Identifier: GPL-3.0-or-later\n"}
        rev = commit(self.host, files)
        row = dict(local=rev, paths=[path], status="candidate")
        flow["applicability"](self.host, self.up, self.base, [row])
        self.assertEqual(row["status"], "candidate")
        other = commit(self.up, {path: "different\n"})
        flow["applicability"](self.host, self.up, other, [row])
        self.assertEqual(row["status"], "conflict")
        row["status"] = "candidate"
        same = commit(self.up, files)
        flow["applicability"](self.host, self.up, same, [row])
        self.assertEqual(row["status"], "reverse-applies")
        self.assertEqual(git(self.up, "status", "--porcelain"), b"")

    def test_lifecycle(self):
        from unittest.mock import patch
        state = runpy.run_path(str(Path(__file__).with_name("idroid-flow.py")))["state"]
        with patch("subprocess.check_output") as request:
            self.assertEqual(state(None, True), "draft-local")
            self.assertEqual(state(1, False), "linked")
            request.assert_not_called()
            for expected, data in [
                ("draft", b'{"state":"open","draft":true,"merged_at":null}'),
                ("open", b'{"state":"open","draft":false,"merged_at":null}'),
                ("closed", b'{"state":"closed","merged_at":null}'),
                ("merged", b'{"state":"closed","merged_at":"date"}'),
            ]:
                request.return_value = data
                self.assertEqual(state(1, True), expected)

    def test_app_gate(self):
        import json
        verify = runpy.run_path(str(Path(__file__).with_name("idroid-verify.py")))
        sample = dict(bundle="test.app", version="1", build="1", scenario="storage-v1")
        manifest = self.root / "samples.json"
        manifest.write_text(json.dumps([sample]))
        folders = [self.root / str(i) for i in range(4)]
        for i, folder in enumerate(folders):
            folder.mkdir()
            sha = str(i // 2)
            run = dict(id=i, environment={}, boots=[sha, sha], kernel=dict(sha256=sha))
            (folder / "run.json").write_text(json.dumps(run))
            case = {p: {"status": "pass"} for p in verify["PHASES"]}
            data = dict(complete=True, mode="installed", new_crashes=[], cases=[dict(case, sample=sample)])
            (folder / "results.json").write_text(json.dumps(data))
        self.assertEqual(verify["verify_apps"](folders, manifest)["counts"], {"unchanged": 4})
        for crashes in [None, [{"process": "app"}]]:
            data["new_crashes"] = crashes
            (folders[0] / "results.json").write_text(json.dumps(data))
            with self.assertRaisesRegex(ValueError, "crash"):
                verify["verify_apps"](folders, manifest)
        data["new_crashes"] = []
        data["cases"][0]["task"]["status"] = "blocked"
        (folders[0] / "results.json").write_text(json.dumps(data))
        with self.assertRaisesRegex(ValueError, "incomplete"):
            verify["verify_apps"](folders, manifest)

    def test_proof_requires_actual_reproducer(self):
        import json
        from unittest.mock import patch
        verify = runpy.run_path(str(Path(__file__).with_name("idroid-verify.py")))
        check = verify["check_reproducer"]
        guest = self.root / "build/guest/decmpfs"
        guest.parent.mkdir(parents=True)
        guest.write_bytes(b"fixture")
        report = self.root / "guest.json"
        logs = self.root / "guest.log"
        with patch.dict(check.__globals__, ROOT=self.root):
            data = dict(test="decmpfs", binary=verify["digest"](guest), code=1, passed=False)
            report.write_text(json.dumps(data))
            logs.write_text("unrelated failure\n")
            with self.assertRaisesRegex(ValueError, "observations"):
                check(self.root, "decmpfs", False)
            logs.write_text("unexpected volume compression capability\n"
                            "setxattr did not refuse compression\nfsetxattr did not refuse compression\n")
            check(self.root, "decmpfs", False)
            report.write_text(json.dumps(dict(data, code=0, passed=True)))
            with self.assertRaisesRegex(ValueError, "observations"):
                check(self.root, "decmpfs", True)
            logs.write_text("done\n")
            check(self.root, "decmpfs", True)
            guest.write_bytes(b"different test")
            with self.assertRaisesRegex(ValueError, "reproducible"):
                check(self.root, "decmpfs", True)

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
