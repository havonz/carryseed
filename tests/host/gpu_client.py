# SPDX-License-Identifier: GPL-3.0-or-later
"""Run against a built Mac gpu-host. Exercise a single client's independent channels."""

import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# Stream request and reply layouts and operation numbers in kernel/gpu_link.h.
REQUEST = struct.Struct("<IIQQIIIIQ16Q2Q")
REPLY = struct.Struct("<iIIIQQQQ16Q")
HELLO, OPEN, ATTACH = 1, 2, 3
REGION = 1 << 30


def connect(path):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(10)
    sock.connect(path)
    return sock


def call(sock, op, client=0, key=0):
    sock.sendall(REQUEST.pack(0x4B4C4749, op, client, key, *([0] * 21), REGION, 0))
    with sock.makefile("rb", buffering=0) as stream:
        def read(size):
            result = bytearray()
            while len(result) < size:
                part = stream.read(size - len(result))
                if not part:
                    raise EOFError("host disconnected")
                result.extend(part)
            return result
        reply = REPLY.unpack(read(REPLY.size))
        read(reply[2])
        return reply[0], reply[4], reply[5]


def check(path):
    with connect(path) as first, connect(path) as second:
        if call(first, HELLO)[0]:
            raise RuntimeError("GPU handshake failed")
        status, client, key = call(first, OPEN)
        if status or not client:
            raise RuntimeError("could not open GPU client")
        if call(second, ATTACH, client, key)[0]:
            raise RuntimeError("could not attach second channel")
        first.close()
        # Repeatedly close a sibling while the second channel remains open.
        for _ in range(32):
            time.sleep(0.01)
            with connect(path) as sibling:
                if call(sibling, ATTACH, client, key)[0]:
                    raise RuntimeError("lost live client after a sibling disconnected")
    # Once all channels have drained the original client must be gone.
    for _ in range(50):
        time.sleep(0.02)
        with connect(path) as probe:
            if call(probe, ATTACH, client, key)[0] == -536870195:  # kIOReturnNotOpen
                return
    raise RuntimeError("last channel did not retire client")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir="/tmp") as directory:
        ram = Path(directory) / "ram"
        with ram.open("wb") as f:
            f.truncate(REGION)
        path = directory + "/gpu"
        with subprocess.Popen([sys.argv[1], "--unix", path, "--guest-ram", ram]) as host:
            try:
                for _ in range(500):
                    if Path(path).exists() or host.poll() is not None:
                        break
                    time.sleep(0.01)
                check(path)
                print("GPU client channel lifetime: ok")
            finally:
                host.terminate()
