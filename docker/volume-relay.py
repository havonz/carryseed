#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Serves ikernel's volume link over TCP, for the Mac app.

volume-relay.py SOCKET PORT: each connection to TCP PORT is joined to the Unix socket SOCKET
(ikernel's volume link: 8-byte records, u32 'IDVL' and f32 0..1, one each time iOS's volume
changes, the latest one first). The app sets the level of the sound it plays to it, so the
volume buttons and Control Center's slider are heard. The link is ikernel's only when it is
up, so a connection made before is closed and the app tries again."""
import os
import socket
import sys
import threading


def pump(src, dst):
    try:
        while True:
            data = src.recv(4096)
            if not data:
                break
            dst.sendall(data)
    except OSError:
        pass
    for s in (src, dst):
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def serve(client, path):
    link = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        link.connect(path)
    except OSError:
        client.close()
        link.close()
        return
    threads = [threading.Thread(target=pump, args=pair, daemon=True)
               for pair in ((client, link), (link, client))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    client.close()
    link.close()


def main():
    path, port = sys.argv[1], int(sys.argv[2])
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind((os.environ.get("IDROID_PANEL_BIND", "0.0.0.0"), port))
    ls.listen(4)
    while True:
        client, _ = ls.accept()
        threading.Thread(target=serve, args=(client, path), daemon=True).start()


if __name__ == "__main__":
    main()
