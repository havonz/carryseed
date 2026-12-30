# AGENTS.md

Guidance for coding agents working in the Carryseed repository: iOS, iPadOS, watchOS, tvOS and
visionOS user space on Apple silicon Macs (see `PLAN.md` and `docs/user-guide.md`). It began as a
fork of iDroid, which runs on Android; it is not merged with it any more, single changes are
picked by hand, and code only Android needs is removed when met. Read this file first; load the
deeper references under `docs/` and `gpu/` only when your task touches those areas.

## Project overview

Carryseed runs the user space of an unmodified firmware (`iOS 27.2.1` / `24B156` for the
`iPhone14,7`, and the models in `tools/mac-panel/Models.swift`) natively on arm64, in a small
Linux VM (libkrun) the Mac app starts:

- **`ikernel`** (`kernel/`, C++20) stands in for XNU, trapping guest `svc #0x80` via
  `seccomp` and answering BSD syscalls, Mach traps, Mach IPC/MIG, `kqueue`/`kevent`,
  pthread workqueues, and IOKit.
- **Processes & state:** each iOS process is a Linux process (`fork`); shared kernel state
  (ports, messages, process table, surfaces) lives in one shared memory arena.
- **Firmware preparation:** `tools/fwprep` (Go) unpacks the IPSW's AEA/APFS images,
  prepares the dyld shared cache, builds the IOKit registry from the device tree, and
  initializes the Data volume. It runs in the VM.
- **Hardware rendering:** iOS's Metal is carried to the Mac's own Metal by `reims-vgpu` and
  `gpu-host` (`gpu/`). There is no CPU fallback.
- **The Mac app** (`tools/mac-panel`, Swift) shows the devices' windows and holds the control
  service behind the `carryseed` command and its MCP server.

## Non-negotiable rules

- **Nothing of Apple's & license compatibility ([CONTRIBUTING.md](CONTRIBUTING.md)).**
  Never commit firmware binaries, libraries, shared cache, plists, image files, device trees,
  anything extracted/decrypted/disassembled from firmware, keys/certificates, protection
  bypasses, code under a GPL-3.0-incompatible license, or code copied from Apple's APSL
  open sources (XNU, dyld, libdispatch, CF, etc.). Read Apple's open sources (e.g. under
  `work/src/`) only to understand behavior, then write clean-room code. Interface names,
  syscall/MIG numbers, and struct layouts are allowed when the file documents their origin
  (e.g. `kernel/gen/` from `tools/gen_*_names.py`).
  The rule is about the firmware (which users download themselves) and code: screenshots and
  recordings of a device running in Carryseed are not firmware and may be committed, e.g.
  for the site and docs.
- **License header on every new source file.** Put `SPDX-License-Identifier:` on line 1 (or
  line 2 after `#!`):
  - `GPL-3.0-or-later` everywhere by default.
  - `GPL-2.0-or-later OR LGPL-3.0-or-later` under `gpu/patches/` and `gpu/bundle/compat/`.
  - `MIT` under `tools/fwprep/aea/`.
  - Code from another project (under a GPL-3.0-compatible license) keeps its copyright and
    license notice, and the commit states where it came from.
- **DCO sign-off.** Every commit must include a `Signed-off-by:` trailer (`git commit -s`).
- **Match XNU and firmware behavior.** Judge changes by what the firmware actually does.
  Behavior that differs from XNU needs a clear reason. Vendor- or device-specific switches
  on product paths need evidence that a general fix is not possible.
- **Keep `tools/fwprep` as the single source of truth** for firmware preparation. Put new
  shared-cache code patches in the model's list in `tools/fwprep/cache.go`, and raise its
  version there so that roots prepared before take them at their next boot.
- **GPU patches live in `gpu/patches/`,** a series per upstream source
  (`gpu/patches/NAME/NNNN-*.patch`, one change a patch). Work in `work/src/reims-vgpu` and
  `work/src/metal2vulkan` on the branch `idroid`, where each patch is a commit: a new change is
  a new commit, a change to an existing patch a `--fixup` of its commit squashed in
  (`git rebase -i --autosquash refs/idroid/base`). Then run `scripts/gpu-sources.sh save` to
  export the patches ([gpu/README.md](gpu/README.md), "The patches"). Never commit anything
  under `work/` or `build/`.

## Repository map

| Path | Role |
| --- | --- |
| `kernel/` | `ikernel` (C++20 static arm64 binary): traps, BSD, Mach/IPC/MIG, VM, IOKit, IOSurface, host links; `kernel/gen/` holds generated tables |
| `gpu/` | Hardware rendering: `gpu-host`, patches to `reims-vgpu`/`metal2vulkan`, Metal bundle compat stubs |
| `vm/`, `docker/` | The Linux VM's kernel and root image, and what boots iOS in it (`docker/entrypoint.sh`) |
| `guest/` | iDroid code running inside iOS (arm64e, iOS SDK): speaker audio and haptics plugin (`guest/audio/`), IPv4 DNS bridge (`guest/dns/`), IPA installer daemon (`guest/installer/`), what `carryseed views` and `classes` look with (`guest/look/`) |
| `tools/fwprep/` | Firmware preparation tool (Go + cgo LZFSE), built for the VM and the host |
| `tools/gdbserve/` | The debugger's server for lldb (C++20, ptrace), run in the VM on an iOS process (`carryseed app debug`, `debug`) |
| `tools/mac-panel/` | The Mac app (Swift, `build.sh`): windows, VM, devices, the assistant (`Assistant*.swift`), snapshots of a device (`Snapshots*.swift`), its files (`DeviceFiles.swift`, `FilesWindow.swift`; the VM's side is `docker/devicefiles.py`), and the device control service for agents (`ControlService.swift`) with its `carryseed` command and MCP server (`cli/`) |
| `tools/` | `panel.py` (panel/audio client), `gen_*_names.py` |
| `fw/` | Firmware analysis (`isa_census.py`) |
| `scripts/` | Build, test and symbolication scripts |
| `tests/` | `tests/guest/` (arm64e iOS self-checking tests), `tests/abi/` (programs run on both XNU and ikernel, whose records must agree), `tests/host/` (ikernel unit tests on device) and `tests/perf/` (`rtbench`, kernel-call timings for `scripts/perf.py`) `tests/agent/` (how often a coding agent with the skill gets tasks done on a device; run by hand) `tests/devices/` (one list of checks run on every model before a release), and `tests/assistant/` (what the app's assistant says when its model, voice or account fails, with stand-ins for all three, and whether its taps, scrolls and typing do what a model asks; run by hand) |
| `docs/` | Developer documentation (`architecture.md`, `development.md`, `vm.md`, `mac-gpu.md`) |
| `skills/` | Skills for users' coding agents: `carryseed/SKILL.md` teaches one to operate a device with the `carryseed` command; the Mac app carries it (`carryseed skill install`) and the site serves it at `/skills/carryseed/SKILL.md` |
| `examples/` | Things for users to start from: `examples/tweaks/` holds small tweaks built with the iOS SDK alone and installed with `carryseed tweak install` (`docs/tweak-development.md`) |
| `site/` | Project website ([carryseed.com](https://carryseed.com/)), Docusaurus: home page, blog, and the docs built from `docs/` (`site/README.md`) |
| `spikes/mac-gpu/` | Builds of `gpu-host` and libkrun for the Mac |
| `work/`, `build/` | Git-ignored working files (firmware, rootfs, `work/src/` reference repos) and build outputs |

## Quick commands

```sh
# Build (order matters: each step packs what the ones before made; docs/vm.md has the first setup)
scripts/build-gpu.sh bundle         # iOS's Metal driver -> build/gpu
scripts/build-camera.sh             # camera plug-in; build-audio.sh, build-dns.sh, build-installer.sh, build-look.sh
vm/build-rootfs.sh                  # ikernel, fwprep and the guest helpers -> build/vm/rootfs.img
spikes/mac-gpu/build-gpu-host.sh    # gpu-host and libreims_vgpu
tools/mac-panel/build.sh            # build/mac-panel/Carryseed.app

# Test
(cd tools/fwprep && go test ./...)
scripts/build-guest.sh              # tests/guest and tests/abi -> build/guest (needs iOS SDK)
scripts/test-abi.sh xnu|record      # on a Mac: check / rewrite the ABI records from its XNU
scripts/test-guest.sh               # on arm64 Linux, as the CI runs it

# Debug a running device
carryseed log | stacks | crash list | crash show
CARRYSEED_KERNEL_ARGS=--log,missing # in the app's environment: ikernel's options, by commas
scripts/sym.sh 0x18053efd8          # symbolize guest address against work/fw shared cache
```

## Gotchas (things that cost time)

- **Where a program stops:** `carryseed stacks` writes every guest thread's PC and backtrace;
  resolve addresses with `scripts/sym.sh`. It freezes the process for several seconds. ikernel's
  `--probe ADDR` logs the registers where a guest address runs, which finds the call that
  answers nil faster than reading code does.
- **Guest `stderr` and `os_log`:** only reach the log with `--log trap` for programs named
  by `--only`. Add `--guest-env OS_ACTIVITY_DT_MODE=1` to route `os_log` to `stderr`.
- **Diagnosing slow boots:** a slow boot usually means a hung or crash-looping daemon, not
  heavy work. Check which daemon is restarting and watch for watchdogs at 10, 60, 240, and
  300 seconds.
- **First boot of a fresh Data volume:** migrates 49 system apps and takes minutes.
- **`launchd` job cache:** this firmware's `launchd` loads jobs **only** from
  `/System/Library/xpc/launchd.plist`. Dropping a plist in `LaunchDaemons` is ignored. Use
  `fwprep job`.
- **Code signing:** `dyld` refuses unsigned binaries inside the root; ad hoc signing
  (`codesign -s -`) is enough.

## Read more when needed (progressive disclosure)

Load only the document that matches your current task:

| When your task involves… | Read |
| --- | --- |
| Layer boundaries, reviewing and importing individual iDroid changes | [docs/layers.md](docs/layers.md) |
| `kernel/` internals, file-by-file breakdown, panel/audio links, `fwprep` pipeline | [docs/architecture.md](docs/architecture.md) |
| Building the app from scratch | [docs/vm.md](docs/vm.md) |
| Host-side `work/` firmware layout, `fwprep` CLI | [docs/building.md](docs/building.md) |
| `ikernel` CLI flags (`--log`, `--probe`, `--poke`, etc.), tests, `panel.py`, `fwprep cache -patch-only` | [docs/development.md](docs/development.md) |
| Hardware rendering: sources, patches, debugging; how it runs on the Mac | [gpu/README.md](gpu/README.md), [docs/mac-gpu.md](docs/mac-gpu.md) |
| Known user-facing bugs, per model | [KNOWN-ISSUES.md](KNOWN-ISSUES.md) |
| Checking a kernel behavior against real XNU, adding an ABI test, listing a deviation | [tests/abi/README.md](tests/abi/README.md) |
| A change made for speed: measuring a device's idle CPU, start time and kernel-call timings before and after | [docs/performance.md](docs/performance.md) |
| License exceptions, DCO sign-off, clean-room policy, trademark rules | [CONTRIBUTING.md](CONTRIBUTING.md), [TRADEMARKS.md](TRADEMARKS.md) |
