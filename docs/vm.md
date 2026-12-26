<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Build Carryseed for Apple silicon

The upstream release requires macOS 27 or later on Apple silicon. This fork also builds for
macOS 26. Carryseed starts its own arm64 Debian 12 guest
under libkrun (Hypervisor.framework), with gpu-host drawing iOS's Metal on the Mac's GPU
([mac-gpu.md](mac-gpu.md)). Docker is a build dependency only. The bundle contains no iOS
firmware.

## macOS 26 and iOS 26

Use an Apple silicon Mac with Xcode. The following builds were tested on macOS 26.7.4
with Xcode 26.3. Place an unmodified, signed upstream Carryseed 0.16.6 application
in `work/runtime/Carryseed.app`, or point `CARRYSEED_RUNTIME` at its location. Run
these commands from the repository root. The first command prepares the pinned GPU headers.

```sh
scripts/gpu-sources.sh reims-vgpu
CARRYSEED_RUNTIME="$PWD/work/runtime/Carryseed.app" tools/mac-panel/build.sh
CARRYSEED_IOS=26 CARRYSEED_RUNTIME="$PWD/work/runtime/Carryseed.app" tools/mac-panel/build.sh
```

| iPhone 14 system | Local app | Folder under `~/Library/Application Support/` |
| --- | --- | --- |
| iOS 27.2.1 (24B156), default | `build/mac-panel/Carryseed.app` | `Carryseed` |
| iOS 26.6.2 (23G90) | `build/mac-panel-ios26/Carryseed-iOS26.app` | `Carryseed-XXTouch26` |

The host build checks the upstream app's signature and build number and recompiles the
panel, CLI, GPU host and VM launcher. The default build copies both VM images unchanged.
On macOS 26 the [Metal adapter](mac-gpu.md#macos-26-compatibility-build) supports the
iPhone 14 shaders tested so far. Apple TV OTA installation requires macOS 27 for LZRaven.

The iOS 26 build also requires Python 3, the iOS SDK and an arm64 Docker engine. It replaces
only the iPhone 14 firmware selection in the model table. Other models keep their usual
firmware. The panel and the VM use the same generated table. The script updates the copy
of `rootfs.img` with the table, `fwprep` and `idroid-installd`, and checks that `ikernel`
is unchanged. The iOS version and dpkg firmware packages report 26.6.2. The upstream
kernel still reports Darwin 27.2.0 via `uname -r`.

Each build has its own app identifier, logs and control socket. Use the corresponding
app's `Contents/MacOS/carryseed` CLI. Keep the two device directories separate, including
when overriding `CARRYSEED_DATA_DIR`. The local apps are ad hoc signed. Installing an
upstream update replaces the local changes.

## Build from the repository root

Leave `CARRYSEED_RUNTIME` unset to bundle locally built VM images and GPU libraries.
This includes this fork's changes to recursive IOKit property lookup and paired IPv4/IPv6
listeners in `ikernel`. Set `CARRYSEED_IOS=26` on the final panel build for iOS 26.
The full toolchain below uses newer SDKs for some guest targets.

Use an Apple silicon Mac with Xcode and the iOS SDK used by the guest helpers,
plus a running Docker engine with native linux/arm64 builds. Allow several GiB
in Docker for kernel extraction and compilation. The Mac's GPU side also needs Rust (with the
`aarch64-unknown-linux-musl` target), Go, and Homebrew's `llvm`, `lld` and `xz`.

```sh
scripts/build-dns.sh
scripts/build-audio.sh
scripts/build-installer.sh
scripts/build-look.sh
scripts/build-camera.sh
scripts/gpu-sources.sh reims-vgpu metal2vulkan
scripts/build-gpu.sh                    # the Metal bundle for iOS
spikes/mac-gpu/build-gpu-host.sh        # gpu-host for the Mac
spikes/mac-gpu/build-libkrun.sh         # libkrun with our patch, krun-vm and gvproxy
vm/build-kernel.sh
vm/build-rootfs.sh
tools/mac-panel/build.sh
```

- The kernel builder verifies the cached tarball under `build/vm/src/`, builds in
  the container, and exports an **uncompressed** `build/vm/Image`, the final
  `kernel.config` and `kernel-version.txt`. Rebuild after changing the fragment.
  To change versions, set `LINUX_VERSION` and `LINUX_SHA256` for that command.
  An override without a digest prints the hash without verifying it.
- The root builder layers `vm/Dockerfile.vm` on the existing runtime image, exports
  it and adds only its helper files (init, DHCP hook, vsock relay). It builds `build/vm/rootfs.img` in a Linux
  container without mounting a loop device. Rebuild for changes to the runtime,
  helpers, DHCP or init. Docker volumes and local firmware are excluded.
- Rebuild the app after either image changes. `tools/mac-panel/build.sh` stops when an image
  or a GPU part is missing. `bundle-gpu.sh` copies gpu-host, krun-vm, gvproxy, libkrun and
  their Homebrew libraries into `Contents/Resources/gpu` and signs them; the two images are
  sealed bundle resources. Use `tools/mac-panel/package.sh` with its documented signing
  environment for a Developer ID release.

## Operator smoke test

1. Run `python3 docker/test_install.py` and
   `codesign --verify --strict --deep build/mac-panel/Carryseed.app`.
   Then `open build/mac-panel/Carryseed.app`.
2. Confirm **Start Linux** in setup.
   Follow `tail -f ~/Library/Logs/Carryseed/<device UUID>/vm.log` (and `gpu-host.log` beside it) through DHCP, disk formatting
   on first boot, download, preparation and iOS boot. The first download is about
   11 GB. Check input, audio, networking, battery changes and a test IPA.
3. Quit normally. Check the log for the shutdown and poweroff messages. Reopen,
   check that the previous log rotated to `vm.previous.log`, and verify data
   persisted. Test CPU and memory changes after relaunch. Test **Reset iOS…**
   only with disposable data. It permanently removes the entire built-in disk.

Linux boots directly from the read-only ext4 root on vda. A sparse 64 GiB vdb
holds /data. The app binds ephemeral IPv4 loopback ports for the display, audio,
web, volume and camera links. Through krun-vm's Unix socket for each, vsock connects them to guest ports 27042, 27043, 8080, 27045 and 27046, where
`vm/vsock-relay` connects each to the service. Both relays copy each direction on its own
thread, so the display stream never delays touches and keys. (The app does not dial the
VM's NAT address: macOS Local Network privacy refuses that without a prompt.)
On quit the app connects to a guest-only vsock listener on 27044 to signal PID 1 directly.
vsock port 27048 is the one for forwards (`carryseed forward`): the app listens on a port of
the Mac's loopback, and each connection there names a TCP port to `vm/vsock-relay`, which
connects it to that port at 127.0.0.1 in the VM. ikernel keeps iOS's listening sockets on the
VM's loopback interface, so this is the only way in to them.
After 15 seconds it ends krun-vm if needed. Check the log for failed mounts or missing poweroff messages.

## Kernel source and redistribution

The default is [Linux 6.12.121](https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.121.tar.xz)
under GPL-2.0-only, with the patches in `vm/patches/`. The [kernel.org checksum list](https://cdn.kernel.org/pub/linux/kernel/v6.x/sha256sums.asc)
gives SHA-256 `7b2d2012e6ec4014dd5c4762100e110bc48ee03852ca687afde8a21e85d62608`.
The builder starts with arm64 defconfig, trims board and modular drivers, merges
[our fragment](../vm/kernel.config) and runs olddefconfig. The app records the
actual version and source URL in `Contents/Resources/vm/SOURCES.txt`.

For a downloadable release, publish the exact source archive, patches, configuration,
build scripts and license alongside the binary with equivalent access. Retain
the corresponding source for each shipped version. If using the written-offer
option under [GPLv2 section 3](https://opensource.org/license/GPL-2.0), include
the offer with the binary, make it valid for at least three years for any third
party and charge at most the cost of physical source distribution. An upstream
link alone does not fulfill that offer. Account separately for the source and
license requirements of the Debian packages and Carryseed itself.
