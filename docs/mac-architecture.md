<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Architecture on the Mac

This page shows the pieces of Carryseed 0.4 on the Mac and how they connect. For the ideas behind
them, read [How it works](how-it-works.md) first.

![How Carryseed works: Carryseed.app starts a Linux VM with libkrun where unmodified iOS processes run natively and ikernel answers their system calls; their Metal calls go over vsock to gpu-host on the Mac, which runs them on the Mac's own Metal; Irisin, Procursus packages and ElleKit tweaks can run in iOS when turned on](../site/static/diagrams/architecture.svg)

## On the Mac

| Piece | What it does | Source |
| --- | --- | --- |
| **Carryseed.app** | The window (screen, touch, keys), sound, installing `.ipa` files, Settings, first-run setup and updates | `tools/mac-panel/` (Swift) |
| **krun-vm** | Starts the Linux VM with libkrun on Apple's Hypervisor framework. The VM's memory is shared memory that `gpu-host` maps too | `spikes/mac-gpu/krun-vm.c` |
| **gvproxy** | The default network, through the Mac's NAT | gvisor-tap-vsock |
| **socket_vmnet** | Optional bridged networking using a Mac interface | [lima-vm/socket_vmnet](https://github.com/lima-vm/socket_vmnet) |
| **gpu-host** | Runs iOS's Metal calls on the Mac's Metal and draws the screen into the window; video through VideoToolbox | `gpu/`, reims-vgpu with a Metal backend |
| **data.img** | iOS's disk: the prepared firmware, iOS's data and `/var/jb`. A sparse file in `~/Library/Application Support/Carryseed/`, up to 64 GiB | |

All of these ship inside Carryseed.app, together with the VM's Linux kernel and its root file
system (Debian 12). Only bridging can require installing a background service.

## In the VM

| Piece | What it does | Source |
| --- | --- | --- |
| **init** | Checks and mounts the data disk, starts the network and the vsock relays, starts the service, and shuts iOS down cleanly when the app quits | `vm/init` |
| **Carryseed service** | Prepares the firmware on first run (`fwprep`), sets up packages when they are on (`fwprep jb`), and starts `ikernel` with the right options | `docker/entrypoint.sh` |
| **fwprep** | Unpacks the firmware, prepares the shared cache, the IOKit registry and the Data volume; downloads and unpacks the Procursus bootstrap and Irisin | `tools/fwprep/` (Go) |
| **ikernel** | Stands in for XNU: traps and answers every system call of every iOS process | `kernel/` (C++20) |
| **iOS** | The unmodified firmware's user space, from `launchd` to SpringBoard and the apps | downloaded from Apple |
| **Carryseed's helpers in iOS** | The installer daemon (`.ipa` install, uninstall, packages, shutdown), the DNS helper, sound and haptics, the camera | `guest/` |
| **Packages and tweaks** (optional) | Irisin (Sileo on a device set up before 0.10), Procursus in `/var/jb` and ElleKit tweaks, when turned on ([Packages and tweaks](packages.md)) | downloaded from their projects |

## The links between them

The app and the VM talk over vsock. The service's ports in the VM appear to the app as local ports:

| Port in the VM | Carries |
| --- | --- |
| 27042 | The panel: the screen's state, touch, keys and buttons |
| 27043 | Sound from iOS |
| 8080 | The web panel: installing apps, the list of installed apps, packages |
| 27045 | iOS's volume level |
| 27046 | The camera |
| 27048 | Forwards (`carryseed forward`): a connection names a TCP port and becomes that port's at 127.0.0.1 in the VM |

Metal calls go over their own vsock connection, from `ikernel` to `gpu-host`. The network goes
through virtio-net to gvproxy by default, or to a
[bridged socket_vmnet service](vm.md#bridged-networking) on the Mac.

## From a click to the Home Screen

1. **Start iOS** in the app starts `krun-vm`, which boots the VM's Linux kernel.
2. `init` checks and mounts `data.img`, brings up the network and starts the service.
3. On the first run, the service downloads the firmware from Apple and `fwprep` prepares it.
   With packages on, `fwprep jb` sets up `/var/jb` (first time only).
4. The service starts `ikernel`, which starts iOS's `launchd`. From there iOS boots as on a phone:
   daemons, backboardd (the display server), SpringBoard.
5. iOS's frames go to `gpu-host` and into the window. Touch, keys and sound go over vsock.

After the first setup, iOS reaches the Home Screen in under 10 seconds.

## Logs

Each device (since 0.6.3 there can be several, each its own VM; its disk is
`~/Library/Application Support/Carryseed/Devices/<UUID>/data.img`) logs to
`~/Library/Logs/Carryseed/<UUID>/`: the VM's log is `vm.log` there (the run before is
`vm.previous.log`), and `gpu-host` writes `gpu-host.log` beside it. With `CARRYSEED_DATA_DIR` the
app runs that one folder's disk and logs to `~/Library/Logs/Carryseed/` itself. Building it all yourself is in
[Build Carryseed](vm.md).
