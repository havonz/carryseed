# Carryseed documentation

Developer and technical documentation for Carryseed, a fork of [iDroid](https://github.com/tiann/iDroid).
To set up and use Carryseed on a Mac, read the [user guide](user-guide.md). These files are also
published at [carryseed.com/docs](https://carryseed.com/docs/).

## Carryseed on the Mac

- [User guide](user-guide.md): installing, the controls, installing apps, packages and tweaks, and
  what to do when something goes wrong.
- [Packages and tweaks](packages.md): Irisin (Sileo before 0.10), Procursus and ElleKit tweaks (0.4),
  the developer tools tried on a device, and reaching a port of the device from the Mac (0.10).
- [Developing tweaks](tweak-development.md): install, logs, crash reports, examples, and Apelin on
  the device (0.9, 0.10).
- [Tools on the device](device-tools.md): Irisin, Apelin, iGhostVT, Inspector, Fila, Xrash and
  OpenSSH: what each is, its project, how to install and use it (0.10).
- [Agents](agents.md): the `carryseed` command and MCP server an AI operates a device with (0.7).
- [How it works](how-it-works.md): the ideas, from trapped system calls to the Mac's GPU.
- [Kernel regression and iDroid collaboration plan](kernel-regression-plan.md) (中文)
- [Architecture on the Mac](mac-architecture.md): the pieces on the Mac and in the VM.
- [Build Carryseed for Apple silicon](vm.md): building Carryseed.app yourself.
- [A Metal device for iOS on the Mac](mac-gpu.md): the VM and the GPU path on the Mac.
- [The Metal backend](metal-backend-plan.md): how iOS's Metal came to run on the Mac's Metal (0.3).
- [Environments on the Apple Vision Pro](vision-environments.md): what kept them from opening,
  and what each part needed.

The documents below began as iDroid's and describe the parts Carryseed took from it: `ikernel`,
`fwprep` and the guest helpers.

## Documents

- [Layers and iDroid backports](layers.md) — boundaries, weekly reports and taking one patch.
- [Architecture & layout](architecture.md) — how `ikernel`, firmware preparation (`fwprep`) and
  the links to the host work, plus the full repository layout.
- [Firmware files and tools](building.md) — the host-side `work/` firmware paths and `fwprep`'s
  commands (building the app is in [vm.md](vm.md)).
- [Development & debugging](development.md) — running tests, `ikernel` CLI options, `fwprep
  data`/`cache` workflows, and common debugging pitfalls.
- [Hardware rendering](../gpu/README.md) — the GPU sources, patches and debugging.

## Top-level project files

- [README.md](../README.md) — user-facing overview, demo, requirements, and quick start.
  [README.zh-CN.md](../README.zh-CN.md) is its Simplified Chinese version.
- [AGENTS.md](../AGENTS.md) — concise entry point and progressive-disclosure guide for
  coding agents.
- [KNOWN-ISSUES.md](../KNOWN-ISSUES.md) — known user-facing issues, and how to report one.
- [CONTRIBUTING.md](../CONTRIBUTING.md) — license headers, DCO sign-off, and clean-room
  rules.
- [TRADEMARKS.md](../TRADEMARKS.md) — iDroid's rules for its name and logo, which is why this fork has its own name.
