#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A private, disposable Carryseed VM per run. Run from the repository root."""
import argparse
from contextlib import contextmanager, ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import plistlib
import re
import shutil
import subprocess as sp
import tempfile
import threading
import time
import uuid

APP = Path("build/lab-panel/Carryseed.app/Contents").resolve()
RES = APP / "Resources"
FS = Path(os.getenv("E2FS", "/opt/homebrew/opt/e2fsprogs/sbin"))
CLONE_LOCK = threading.Lock()
CONTRACT = ["kernel/main.cpp", "kernel/hostlink.h", "kernel/gpu_link.h", "kernel/shm.h",
            "tools/fwprep", "docker/entrypoint.sh", "vm/init"]


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1048576), b""):
            h.update(chunk)
    return h.hexdigest()


def save(path, data):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n")
    tmp.replace(path)


def git(*args):
    return sp.check_output(["git", *args]).decode().strip()


def locked(path):
    f = path.open("rb")
    try:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        f.close()
        raise
    return f


def clone(source, dest):
    # clonefile fails closed on other volumes. No 64 GiB copy fallback.
    import ctypes
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.clonefile(os.fsencode(source), os.fsencode(dest), 0):
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err), str(source))


def image(folder, binary):
    root = folder / "rootfs.img"
    clone(RES / "vm/rootfs.img", root)
    root.chmod(0o600)
    entry = "/opt/idroid/docker/entrypoint.sh"

    def debug(commands):
        sp.run([FS / "debugfs", "-w", "-f", "-", root], cwd=folder,
               input=commands, text=True, stdout=sp.DEVNULL, check=True)

    debug(f"dump {entry} entry\n")
    script = (folder / "entry").read_text()
    marker = 'exec "$IKERNEL" "${KERNEL_ARGS[@]}" "${BOOT_ARGS[@]}"'
    if script.count(marker) != 1:
        raise ValueError("unsupported VM entrypoint")
    # Bash keeps $$ equal to the parent's pid inside (...) even after exec.
    probe = '''(
    for i in {1..500}; do
        if [ "$(readlink /proc/$$/exe)" = /usr/local/bin/ikernel ]; then
            echo "LAB_RUNNING $(sha256sum /proc/$$/exe)" >/dev/hvc0
            exit
        fi
        sleep .02
    done
) &
'''
    files = [("ikernel", "/usr/local/bin/ikernel"), ("entry", entry)]
    (folder / "entry").write_text(script.replace(marker, probe + marker))
    shutil.copyfile(binary, folder / "ikernel")
    for name, path in files:
        debug(f"rm {path}\nwrite {name} {path}\nset_inode_field {path} mode 0100755\ndump {path} check-{name}\n")
        if digest(folder / name) != digest(folder / ("check-" + name)):
            raise ValueError("rootfs injection failed")
    sp.run([FS / "e2fsck", "-fn", root], check=True, stdout=sp.DEVNULL)
    root.chmod(0o400)


class Device:
    def __init__(self, folder, socket):
        self.folder = folder
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("CARRYSEED_")}
        self.env.update(CARRYSEED_DATA_DIR=str(folder), CARRYSEED_CONTROL_SOCKET=socket,
                        CARRYSEED_DEVICES=str(folder / "models.json"), CARRYSEED_AGENT="develop",
                        CARRYSEED_AUTOSTART="1", CARRYSEED_KEEP_CONNECTED="1", CARRYSEED_KERNEL_ARGS="--log,missing",
                        CARRYSEED_PACKAGES="develop", CFFIXED_USER_HOME=str(folder), HOME=str(folder))

    def sample_memory(self):
        # RSS is a sampled upper estimate: processes may map the same pages.
        rows = sp.check_output(["ps", "-ax", "-o", "pid=,ppid=,rss="], text=True).splitlines()
        tree = [tuple(map(int, row.split())) for row in rows if len(row.split()) == 3]
        children = {self.pid}
        while True:
            new = {pid for pid, parent, _ in tree if parent in children} - children
            if not new:
                break
            children.update(new)
        rss = sum(size for pid, _, size in tree if pid in children)
        self.meta["sampled_peak_rss_kib"] = max(rss, self.meta.get("sampled_peak_rss_kib", 0))

    def call(self, op, *args, timeout=60):
        target = [] if op == "devices" else ["device=" + self.folder.name]
        r = sp.run([APP / "MacOS/carryseed", op, *target, *args], timeout=timeout,
                   env=self.env, capture_output=True, text=True)
        try:
            answer = json.loads(r.stdout)
        except ValueError:
            raise RuntimeError(f"{op}: {r.stderr[:200]}")
        if not answer.get("ok"):
            raise RuntimeError(f"{op}: {answer.get('error')}")
        return answer

    def boot(self):
        log = self.folder / "vm.log"
        for attempt in range(20):
            try:
                self.call("start", "timeout=180", timeout=200)
                break
            except RuntimeError as error:
                if "no such device" not in str(error) or attempt == 19:
                    raise
                time.sleep(.5)
        ids = re.findall(r"LAB_RUNNING ([0-9a-f]{64})", log.read_text(errors="replace"))
        if ids != [self.expected]:
            raise RuntimeError(f"unverified VM kernel {ids}")
        self.meta["boots"].extend(ids)
        self.sample_memory()
        save(self.folder / "run.json", self.meta)

    def snapshot(self):
        self.stack.close()
        target = self.folder / "prepared"
        target.mkdir(mode=0o700)
        with locked(self.folder / "data.img"):
            clone(self.folder / "data.img", target / "data.img")
        (target / "vm.lock").touch(mode=0o600)
        (target / "device.plist").write_bytes(plistlib.dumps(
            dict(model=self.meta["environment"]["model"], build=self.meta["environment"]["firmware"]["build"],
                 snapshot=self.meta["id"])))

    def reboot(self):
        self.stack.close()
        self.stack.enter_context(self.running())

    @contextmanager
    def running(self):
        old = self.folder / "vm.log"
        if old.exists():
            old.rename(self.folder / f"vm-{time.time_ns()}.log")
        Path(self.env["CARRYSEED_CONTROL_SOCKET"]).unlink(missing_ok=True)
        with (self.folder / "panel.log").open("a") as log:
            p = sp.Popen([APP / "MacOS/mac-panel", "-packagesRoothide", "NO", "-packagesSileo",
                          "NO", "-packagesTweaks", "NO"], env=self.env, stdout=log, stderr=log)
            self.pid = p.pid
            try:
                for _ in range(100):
                    if p.poll() is not None:
                        raise RuntimeError("panel exited")
                    if Path(self.env["CARRYSEED_CONTROL_SOCKET"]).exists():
                        break
                    time.sleep(.2)
                devices = self.call("devices")["devices"]
                if [d["id"] for d in devices] != [self.folder.name]:
                    raise RuntimeError("unexpected device")
                if devices[0]["build"] != self.meta["environment"]["firmware"]["build"]:
                    raise RuntimeError("unexpected firmware build")
                self.boot()
                yield self
            finally:
                if p.poll() is None:
                    try:
                        self.call("stop", timeout=90)
                    except RuntimeError as error:
                        if "not running" not in str(error):
                            raise
                    finally:
                        p.terminate()
                        p.wait(timeout=30)


def firmware_for(source, info, model):
    # Match DeviceStore for disks created before the build field existed.
    # A saved snapshot must retain the chosen build even outside its library.
    build = info.get("build")
    if build is None and model["identifier"] == "iPhone14,7":
        old = re.fullmatch(r"Carryseed-[a-zA-Z0-9_-]+26", source.parent.parent.name)
        build = "23G90" if old else "24B156"
    for release in [model, *model.get("versions", [])]:
        if build is None or release["os"]["build"] == build:
            return release["os"]
    raise ValueError(f"unknown firmware {build} for {model['identifier']}")


@contextmanager
def session(source, rev, out):
    source, out = source.resolve(), out.resolve()
    out.mkdir(parents=True, mode=0o700)
    kernel = Path("build/ikernel") / git("rev-parse", "--verify", "--end-of-options", rev + "^{commit}")
    build = json.loads((kernel / "build.json").read_text())
    binary = kernel / "ikernel"
    if build["commit"] != kernel.name or digest(binary) != build["sha256"]:
        raise ValueError("build manifest mismatch")
    base = (APP.parents[1] / "lab.commit").read_text().strip()
    if git("diff", "--name-only", kernel.name, base, "--", *CONTRACT) or git(
            "diff", "--name-only", base, "--", *CONTRACT):
        raise ValueError("VM contract changed, review before running")
    table = json.loads((RES / "devices.json").read_text())
    with tempfile.TemporaryDirectory(dir="/tmp") as sockets:
        dev = Device(out, sockets + "/cli.sock")
        dev.expected = build["sha256"]
        try:
            with CLONE_LOCK, locked(source / "vm.lock"), locked(source / "data.img") as disk:
                info = plistlib.loads((source / "device.plist").read_bytes())
                model = info["model"]
                st = os.fstat(disk.fileno())
                origin = [st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, info.get("snapshot")]
                clone(source / "data.img", out / "data.img")
            table["devices"].sort(key=lambda d: d["identifier"] != model)
            first = table["devices"][0]
            if first["identifier"] != model:
                raise ValueError("unknown device")
            firmware = firmware_for(source, info, first)
            dev.env.update(CARRYSEED_DEVICE=model, CARRYSEED_BUILD=firmware["build"])
            table["devices"] = [first]
            save(out / "models.json", table)
            image(out, binary)
            files = ["MacOS/mac-panel", "MacOS/carryseed", "Resources/vm/rootfs.img", "Resources/vm/Image",
                     "Resources/gpu/bin/gpu-host", "Resources/gpu/bin/krun-vm",
                     "Resources/gpu/lib/libreims_vgpu.dylib", "Resources/gpu/lib/libkrun.dylib"]
            dev.meta = dict(id=uuid.uuid4().hex, kernel=build, boots=[], image=digest(out / "rootfs.img"),
                            panel_commit=base, checkout=git("rev-parse", "HEAD"), changes=git("status", "--short"),
                            diff=hashlib.sha256(sp.check_output(["git", "diff", "HEAD"])).hexdigest(),
                            runner={p.name: digest(p) for p in Path(__file__).parent.glob("*.py")},
                            environment=dict(origin=origin, model=model, firmware=firmware, packages="develop",
                                             host=platform.platform(), chip=sp.check_output(
                                                 ["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip(),
                                             files={f: digest(APP / f) for f in files}))
            save(out / "run.json", dev.meta)
            with ExitStack() as stack:
                dev.stack = stack
                stack.enter_context(dev.running())
                yield dev
                save(dev.folder / "run.json", dev.meta)
        finally:
            disk = out / "data.img"
            if disk.exists():
                with locked(disk):
                    disk.unlink()
            (out / "rootfs.img").unlink(missing_ok=True)


def abi(dev, test):
    if not re.fullmatch("[a-zA-Z0-9_]+", test):
        raise ValueError(test)
    binary = Path("build/guest/abi-" + test).resolve()
    path = "/var/mobile/abi-" + test
    dev.call("push", "file=" + str(binary), "path=" + path, "mode=755")
    r = dev.call("exec", "timeout=45", "user=mobile", "--", path)
    records = "".join(line[2:] + "\n" for line in r["output"].splitlines() if line.startswith("@ "))
    (dev.folder / (test + ".txt")).write_text(records)
    if r.get("code") != 0 or not records.endswith("end: reached\n"):
        raise RuntimeError("incomplete ABI run")
    if not Path(f"tests/abi/expected/{test}.txt").is_file():
        raise RuntimeError("no XNU reference for " + test)
    check = sp.run(["python3", "scripts/abi-compare.py", "--kernel", "ikernel", "--deviations",
                    "tests/abi/deviations.txt", "tests/abi/expected", dev.folder, test])
    check_state = {0: "pass", 1: "fail"}[check.returncode]
    return dict(status=check_state, binary=digest(binary), records=records)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("revision")
    parser.add_argument("output", type=Path)
    parser.add_argument("tests", nargs="+")
    args = parser.parse_args()
    with session(args.source, args.revision, args.output) as device:
        results = {name: abi(device, name) for name in args.tests}
        save(device.folder / "abi.json", results)
        raise SystemExit(int(any(r["status"] != "pass" for r in results.values())))
