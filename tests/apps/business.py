#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Local-only tasks for the clean, English iPhone Duo pilot snapshot."""
import argparse
import time
from pathlib import Path

from lab import save

PILOT = [
    ("com.terrychou.ivim", "2.55", "4", "esc"),
    ("dk.simonbs.RunestoneEditor", "1.6.2", "1", "Runestone with Premium"),
    ("com.everettjf.scriptwidget", "27.2.11", "27035", "Widgets"),
]


def samples():
    return [dict(bundle=b, version=v, build=n, scenario="business-v1", ready=ready, timeout=30)
            for b, v, n, ready in PILOT]


def run_task(device, row, reopen, wait, blocked):
    if row not in samples():
        raise blocked("unverified_recipe")

    def current():
        s = device.call("screen", "image=false")
        if s.get("app") != row["bundle"]:
            raise blocked("foreground_changed")
        if (s.get("width"), s.get("height")) != (1078, 1568):
            raise blocked("unexpected_layout")
        return s

    def act(op, *args, label=None):
        s = current()
        if label and label not in [word["text"] for word in s.get("texts", [])]:
            raise blocked("screen_changed")
        if op in ("tap", "swipe"):
            args += ("frame=" + str(s["frame"]),)
        device.call(op, *args)

    def tap(label, *coords):
        for attempt in range(3):
            wait(label)
            try:
                if coords:
                    act("tap", "x=" + str(coords[0]), "y=" + str(coords[1]), label=label)
                else:
                    act("tap", "text=" + label)
                return
            except RuntimeError as e:
                if attempt == 2 or "nothing was done" not in str(e):
                    raise
                time.sleep(.6)

    bundle = row["bundle"]
    if bundle == PILOT[0][0]:
        wait("esc")
        time.sleep(1.5)  # Allow the first responder to finish attaching.
        if not reopen:
            act("type", "text=i")
            act("type", "text=Carryseed Orchard")
            act("key", "name=escape")
            wait("Carryseed Orchard")
        # Let Vim switch input modes before sending the command body.
        act("type", "text=:")
        act("type", "text=" + ("edit orchard.txt" if reopen else "write orchard.txt"))
        act("key", "name=return")
        wait("Carryseed Orchard")
    elif bundle == PILOT[1][0]:
        if not reopen:
            tap(row["ready"], 85, 105)
            tap("New File")
            wait("Plain Text")
            tap("Save")
            wait("Done")
            wait("Ln 1, Col 1")
            time.sleep(1.5)  # The navigation bar appears before the keyboard.
            act("type", "text=Summer Garden")
            wait("Summer Garden")
            tap("Done")
        wait("New File")
        if not reopen:
            tap("Browse")
        wait("13 bytes")
        if reopen:
            # The filename enters rename mode. Tap the icon above it.
            tap("Untitled.txt", 448, 1000)
            wait("Summer Garden")
        else:
            wait("Untitled.txt")
    else:
        wait("Widgets")
        wait("How it works")
        # A swipe during the initial transition can leave the list at the top.
        # Only repeat the scroll when both header labels are still present.
        for attempt in range(3):
            act("swipe", "x=401", "y=1330", "x1=401", "y1=420", label="How it works")
            time.sleep(1)
            words = {t["text"] for t in current()["texts"]}
            if "An Empty Widget" in words or not {"Widgets", "How it works"} <= words:
                break
        tap("An Empty Widget")
        wait("Layout")
        time.sleep(1)  # The template editor slides in over the list.
        tap("Assets", 730, 110)
        wait("Widget Preview")
        wait("Your next idea")
    return True


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.output.exists():
        parser.error("choose a new manifest path")
    save(args.output, samples())
