<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Build Carryseed for Apple silicon

The upstream release requires macOS 27 or later on Apple silicon. This fork also builds for
macOS 26. Carryseed starts its own arm64 Debian 12 guest
under libkrun (Hypervisor.framework), with gpu-host drawing iOS's Metal on the Mac's GPU
([mac-gpu.md](mac-gpu.md)). Docker is a build dependency only. The bundle contains no iOS
firmware.

## Multiple iOS versions

On an Apple silicon Mac with Xcode, the iOS SDK and a running arm64 Docker engine, put
the signed upstream Carryseed 0.18.3 application in `work/runtime/Carryseed.app`, or
point `CARRYSEED_RUNTIME` to its location. From the repository root run

```sh
scripts/gpu-sources.sh reims-vgpu
CARRYSEED_RUNTIME="$PWD/work/runtime/Carryseed.app" tools/mac-panel/build.sh
open build/mac-panel/Carryseed.app
```

In **New Device**, choose a model and system, then download from Apple or select the matching
IPSW. Changing versions clears a previously selected file. Create a new device to run another
system. A copy or snapshot retains the original system. The CLI's `devices` result includes
`version` and `build` for each device.

| Device | System | Last local test on macOS 26.7.4 |
| --- | --- | --- |
| iPhone 14 | 27.2.1 (24B156) | Reaches the Home Screen while 26.6.2 is running |
| iPhone 14 | 26.6.2 (23G90) | Reaches the Home Screen while 27.2.1 is running |
| iPhone 14 | 18.6.2 (22G100) | Experimental. SpringBoard runs, but Setup Assistant requires activation before the Home Screen is available. |
| iPhone 14 | 17.7 (21H16) | Experimental. Installed, but backboardd waits on container services. |
| iPhone 14 | 16.6.1 (20G81) | Experimental. SpringBoard started without a usable frame. Media and location services failed. |
| iPhone 13 | 15.6.1 (19G82) | Experimental. System extracted. The dynamic loader failed during data volume creation. |

**Show experimental systems** exposes the last four options. The older systems have a
separate Metal driver. On 22G100 and 20G81, some media routing, flashlight and Wi-Fi
services are unavailable during startup. Apple TV OTA installation requires macOS 27.

On iOS 18.6.2, Setup Assistant needs the original device management service (`dmd`) to
finish loading its controls. Existing disks get the updated service list at the next boot.
On the test VM, choosing Continue produced an activation error even though
the device could load an HTTPS page.

The release-based build checks the upstream app's signature and build number and updates
the installation tools in a copy of its Linux image. By default the original `ikernel`
runs iOS 18 and 27 on NAT. Its Darwin release remains 27.2.0. A locally compiled kernel
supplies the older loader ABI on iOS 16 and 17 and the IOKit property key lookup
that MobileGestalt uses to read chip identifiers on iOS 26. Bridged devices use
the locally compiled kernel to honor each socket's bind address on all versions.

To use this checkout's `ikernel` on **all** devices, build the local variant
in its own output directory. Use this build to test both network modes with
the same implementation of process exit events, file actions during exec, ACL inheritance
and permission checks, and IPv4/IPv6 TCP listeners. It reads the Darwin release for the selected phone
firmware (25.6.0 for 23G90, 27.2.0 for 24B156).

On existing devices, the first boot with 0.17.6 prepares a TLS helper for the shared
cache. Earlier installs lack the original thread-pointer index, so the upgrade can
identify reads in only a subset of system libraries. The local kernel also handles
the packed cache on 23G90, where some reads need the software fallback. Keep the
local variant for testing both OS versions with the same signal handling.

```sh
CARRYSEED_IKERNEL=local CARRYSEED_RUNTIME="$PWD/work/runtime/Carryseed.app" tools/mac-panel/build.sh
open build/mac-panel-local/Carryseed.app
```

Both builds share your devices. Quit the previous app before opening another build.
The apps are ad hoc signed. Installing an upstream update replaces the local changes.

System selection is per device. The Mac saves the firmware build in `device.plist` and sends
it with the hardware identifier to the VM. Both `docker/devices.py` and `fwprep` select the
corresponding entry from `tools/fwprep/devices.json`. Keep previously released builds in
the table. To extend a model, add the version's OS, IPSW members and first start sizes to
its `versions` array. Set `experimental` to a short description of outstanding limitations
until a clean install, restart and Home Screen have been verified.

For iPhone 14 devices without a saved build number, Carryseed assumes 24B156
in its main library and 23G90 in libraries from standalone iOS 26 builds.
The device list includes both. Disks stay in their original directories.
Quit the old application before starting the same device in the new one.
The previous build-time `CARRYSEED_IOS` switch is no longer needed.

## Bridged networking

The default NAT needs no setup. [Network…](user-guide.md#network) lists the
interfaces macOS allows for bridging. On save and on start, Carryseed looks
for a working `socket_vmnet` bridge on the selected interface. It checks for
a compatible legacy service first, then a per-interface service. Independently
configured bridges can also provide connectivity without being managed by Carryseed.

The build downloads the [upstream arm64 release](https://github.com/lima-vm/socket_vmnet/releases/tag/v1.2.2)
to `work/socket_vmnet/`, verifies the archive and packages the executable and its
Apache-2.0 license. The installer verifies the staged helper against the digest
of the bundled build before registering it. Setup needs no extra download.

If the interface has no working bridge, Carryseed asks for administrator
approval to restart a matching job or install a per-interface launch daemon.
For example, the daemon for `en0` uses the label `dev.carryseed.bridge.en0`.
Changing interfaces leaves running services on other interfaces alone.
The service runs as root and makes its socket available to local members of
`staff`. Use it only on a trusted Mac and network. A switch back to NAT leaves
the service available for other devices. Check `vm.log` for a DHCP lease and
verify that the LAN allows broadcasts and traffic between clients.

[Carryseed > Bridge Services…](user-guide.md#network) lists managed bridges even
when the adapter is disconnected. A VM holds a shared lock on the service
manifest while running. Removal requires administrator approval, an exclusive
lock and a check for connected clients, including older versions without locks.
Only after the selected job stops does the uninstaller remove its socket,
helper, manifest and any legacy service logs. Device settings and other
services stay in place.

## Build from the repository root

Leave `CARRYSEED_RUNTIME` unset to bundle locally built VM images and GPU libraries.
This includes this fork's changes to recursive IOKit property lookup and paired IPv4/IPv6
listeners in `ikernel`. Rebuild the VM image when changing the device table or loader.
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
connects it to that port at 127.0.0.1 in the VM. This works in both network modes.
On a [bridged device](user-guide.md#network), clients can also connect directly to
services listening on the LAN interface. Carryseed's control links stay on loopback.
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
