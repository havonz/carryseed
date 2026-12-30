# Architecture & Layout

How `ikernel` runs unmodified iOS user space on Linux, how the firmware is prepared, and where
everything lives in the repository. How this runs on the Mac (the VM, the GPU, the app) is in
[mac-architecture.md](mac-architecture.md), [vm.md](vm.md) and [mac-gpu.md](mac-gpu.md).

## Core design

- **`ikernel` plays XNU.** `ikernel` (`kernel/`, static C++20 arm64 binary) maps the
  firmware's dyld shared cache, `dyld`, and the target Mach-O executable, then enters guest
  code. Every `svc #0x80` the guest executes is trapped by a `seccomp` filter keyed on the
  instruction's address and answered by `ikernel`: BSD system calls, Mach traps, Mach IPC
  (ports, rights, messages, port sets, MIG requests to kernel objects), `kqueue`/`kevent`,
  the pthread workqueue, and IOKit.
- **Each iOS process is a Linux process**, created by `fork`. The kernel state shared across
  processes (ports, messages, the process table, IOSurfaces, memory entries) lives in a
  single shared memory arena.
- **Orphaned processes.** Guest PID 1 is a Linux child subreaper. It collects
  adopted processes and releases their Mach rights even when the original
  parent died first. Direct children stay waitable. Linux pidfds wake the
  process watcher even on a fatal signal. A parent sending a fatal signal
  to a child can publish the exit directly once Linux commits the group to
  exit. A handler can still finish asynchronously. Existing observers can
  read the final status after reaping from a bounded history indexed by PID.
- **Signals to the calling thread.** `pthread_kill(pthread_self(), sig)` directs a
  supported asynchronous signal to the caller's host thread. Blocked signals stay
  pending there until unblocked or consumed by `sigwait`. Ignored signals are
  discarded at posting time. A thread-directed post does not increment a process
  `EVFILT_SIGNAL` count. Sending to another pthread remains unsupported.
- **Thread exit.** During `pthread_exit`, a thread still reports its own
  signal mask but stops accepting process signals. The fast syscall path,
  signal-trap returns and temporary masks for `pselect` and `sigsuspend`
  preserve this restriction through thread-specific destructors. The
  `threadsignal` ABI test checks delivery before and after the worker exits.
- **Replacing a process image.** `execve` and `POSIX_SPAWN_SETEXEC` stop new guest
  thread creation and wait for all guest threads except the caller to retire.
  Before this point the loader checks the image header and command table.
  SETEXEC stages file actions in order so a failed open or descriptor lookup
  leaves the old threads, working directory and descriptor table intact. A
  private host signal interrupts waiting threads. A thread in a kernel operation
  finishes its cleanup before exiting. Host event watchers survive exec and
  drop their old registrations. A forked child starts without those watchers.
  The guest regression in `tests/guest/exec_threads.c` exercises both replacement
  paths, including an exec from a worker and an unsuccessful exec.
- **Mach fileports** keep the original open file description, including its access
  mode and offset. Regular files stay queued as `SCM_RIGHTS` until the last send
  right goes away. Each `fileport_makefd` peeks a new descriptor. Discarding the
  message leaves the guest's POSIX record locks intact. The first eight queues
  are inherited across forks. Additional queues and other descriptors such as
  sockets use `pidfd_getfd` where available, or a Unix socket relay on older hosts.
  When another task drops the last right, the owner's IPC watcher releases its
  private descriptor even if the owner never uses a kqueue.
- **One-time shared cache preparation (`fwprep cache`).** Ahead of boots, the dyld shared
  cache is rebased at slide 0 with thread-pointer reads rewritten. `fwprep` records
  original `TPIDRRO_EL0` reads in UUID-bound `TSD1` indexes before changing the code,
  then emits nearby bridges in a generated numeric subcache (`.999.dyldtls`). Each
  reads `ThreadHost.tsd` through `TPIDR_EL0`, independently of the caller's scratch
  `x18`, changing only the destination register. The numeric filename also loads
  on previous kernels. Caches predating the index infer reads only in libSystem,
  the Objective-C runtime, CoreFoundation and Foundation; other register moves
  remain untouched. A journal records pending edits before the bridges are published.
  Packed layouts such as iOS 26.6.2 can leave no free page within branch range.
  In that case the subcache carries a `TSDR` table outside the mapped segments. The
  local kernel validates the cache UUID, executable ranges and original instructions,
  then installs software TLS reads in private pages. Older kernels ignore the table.
  Application and dynamically mapped executable code use equivalent nearby bridges
  with a reserved software-trap fallback when no reachable range is available.
  Signal delivery and context restoration retain the thread's registered TSD.
  `arm64e` code runs with
  pointer-authentication keys switched off, so signed pointers behave as plain pointers.
  CPUs with PAuth need Linux 5.13+ or a kernel with PAC key control backported, such as
  Android 5.10 GKI. The minimum without PAuth is Linux 4.19. Where a processor lacks
  Armv8.3 features (RCpc, JSCVT, PAuth), authenticated branches and loads
  are rewritten to plain forms (and `LDAPR` to `LDAR` when RCpc is absent), and so are the
  Armv9.5 return-address signing and pointer arithmetic (PAuth_LR, CPA) an iPhone 18 Pro's
  generation is built with, which only its own generation of processors has; remaining
  unsupported instructions trap and are handled in software by `ikernel` (`isa_compat.cpp`,
  experimental).
- **Hardware is described, not emulated.** The IOKit registry is generated from the phone's
  own device tree (`fwprep registry`). Without GPU acceleration, the display is a
  framebuffer service that Core Animation's software renderer draws into; touch, buttons,
  the ring/silent switch, the phone's accelerometer, gyroscope and magnetometer, and the
  device motion and device orientation its motion coprocessor would report are HID event
  services. Metal's commands are carried out by the Mac's Metal
  ([gpu/README.md](../gpu/README.md)). Speaker output is handled by iDroid's own driver
  inside iOS (`guest/audio`), loaded by iOS's audio server as a third-party plugin.

## Firmware preparation (`tools/fwprep`)

`tools/fwprep` (Go, with cgo for LZFSE and zlib) is the single implementation of every firmware
preparation step, compiled for the VM and as a host binary
(`build/host/fwprep`) for computer-side scripts:

1. **Firmware download / import.** The Mac panel selects a hardware identifier and OS build
   for each device. The guest reads the IPSW members for that pair from the model table via
   HTTP byte ranges or from the chosen IPSW on a read-only disk.
2. **Unpacking (`fwprep install`).** Older restore images use a UDIF block map. The reader
   exposes its APFS partition and decompresses LZFSE runs on demand. Newer firmware uses
   AEA archives. The installer unpacks the System volume and any OS
   cryptex into the root directory. The AEA reader passes authenticated plaintext buffers
   directly to its cache. It recycles an evicted buffer only after the last reader has
   finished copying from it. The APFS reader keeps parsed nodes with their validated
   blocks and inflates complete zlib chunks directly into the worker's output buffer.
   One walker creates parent directories. Workers create
   empty directories and unpack files, writing each inode once before linking or copying
   its other names. The install skips the dyld symbols, atlas and maps that cache
   preparation would delete. The standalone `fwprep extract` keeps them.
3. **Shared cache (`fwprep cache`).** During installation, each worker rebases a subcache
   at slide 0 using the v3 or v5 layout and rewrites thread-pointer accesses and ISA compatibility instructions
   (`-ldar`, `-nopauth`) as soon as it finishes writing that file. This avoids reading
   several GB back from storage. The cache step then uses the main file's UUID to select
   and apply the patches defined in `tools/fwprep/cache.go`. The standalone `fwprep cache`
   still does all of this on an extracted directory.
4. **IOKit registry (`fwprep registry`).** Compiles the device tree into
   `System/Library/Caches/idroid/registry.bin`. The app refreshes older registries at boot.
   For local IPSW installs without a retained tree, fwprep updates the battery and motion
   sensor services in the existing registry and leaves the Data volume in place.
5. **Data volume (`fwprep data`).** Creates what a restore leaves on an iPhone: Data volume
   directories, persona manifest, finished Setup Assistant state, missing-hardware daemons
   disabled, lock screen switched off (`SBDontLockEver` as a managed preference; keep it
   with `-lockscreen` / `IDROID_LOCKSCREEN=1`), and the sparse APFS disk image formatted by
   the firmware's own `newfs_apfs` (what `/dev/disk0s1` reads as for boot-time `fsck`; the
   files themselves live in the root directory).
6. **Launchd jobs (`fwprep job`).** Registers iDroid's own guest daemons into the firmware's
   `launchd` job cache (`/System/Library/xpc/launchd.plist`).

`fwprep install` reports each completed step's elapsed time on stderr. These timings appear
in the CI install log and in the app's `fwprep.log`. Download and first boot are separate.

### A second device: Apple Watch (experimental)

`fwprep install -device Watch7,1` makes a root out of watchOS 27.2 (24S118) for an Apple
Watch Series 9 the same way. What differs is the firmware's, and fwprep and ikernel take it
from the firmware, not from a switch:

- **No OS cryptex.** The shared cache is on the System volume; `ikernel` looks for it in
  the cryptex first and then there. The code patches are chosen by the cache's UUID.
- **Identity.** `fwprep registry` writes `System/Library/Caches/idroid/identity` (model,
  board, system version, panel) beside the registry for a root that is not the phone's;
  `ikernel` answers `sysctl` and sizes the framebuffer from it, and is the phone without it.
- **No personas.** A watch's `launchd` spawns nothing into a persona; a process without one
  is in the system persona there.
- **Carousel, not SpringBoard**, is kept in the job cache; setup (pairing with a phone) is
  skipped with the firmware's own `ForceNoBuddy`.

The watch's faces need Metal (without a device NanoTimeKit shows a fallback face): the watch
draws through the GPU's host as the phone does, with the
Metal bundle linked once more for watchOS (`scripts/build-gpu.sh`, `gpu/bundle/compat/watch`). It is told it runs on its battery (a watch that charges shows Nightstand
mode when left alone) unless Settings says it is on its charger.

### iPad

`fwprep install -device iPad14,1` makes a root out of iPadOS 27.2.1 (24B156) for an iPad mini
(6th generation, Wi-Fi). It is the phone's chip and the phone's build, so nearly all of it is
the phone's path: an OS cryptex, personas, SpringBoard, the phone's daemons and guest files,
and the phone's code patches (chosen by the cache's UUID; the functions are the same ones).
`identity::ios()` is what `ikernel` asks where a phone and an iPad agree. What differs:

- **Identity and registry.** The identity file names the iPad and its 1488×2266 panel at
  326 ppi; `chosen` has the phone's fuse state and `display-scale` 2.
- **A backlight driver.** The iPad's panel is an LCD. BrightnessControl and CoreBrightness
  (in `backboardd`) build the display's brightness modules, and with them libEDR's server,
  only for a service matching `backlight-control`; without it Core Animation waits on that
  server at every change of the display's state and SpringBoard's backlight watchdog ends
  SpringBoard every 100 seconds. `fwprep registry` adds an `AppleARMBacklight` under the
  tree's `backlight` node where the node has an LCD's current table, with the brightness
  range and calibration from the tree's own product values. The brightness the guest sets
  goes nowhere: the host's screen has its own.

### Apple TV

`fwprep install -device AppleTV14,1` makes a root out of tvOS 27.3 (24K312) for an Apple TV
4K (3rd generation, J255AP). What differs:

- **An update, not a restore image.** Apple publishes no IPSW for it; `devices.json` names the
  full over-the-air update Apple's servers (gdmf) give a J255AP instead, checked by its SHA-1.
  The update is an AEA archive holding an Apple Archive (`aar.go`): its payload is a series of
  `pbzm` chunks whose blocks are LZRaven, a compression only macOS 27's libcompression decodes.
  `fwprep ota` (`ota.go`) unpacks it; inside the Linux VM it sends each block over vsock port
  5556 to `krun-vm`, which decodes it with libcompression (`lzraven_linux.go`; on macOS fwprep
  calls libcompression itself). The device tree is a file in the update. As on the watch,
  there is no OS cryptex: the shared cache is on the System volume.
- **From a file.** New Device can take a firmware file on the Mac, for any model. The app clones it
  (`DeviceStore.clone`), makes the clone up to whole sectors, and `krun-vm` gives it to the VM as a
  read-only disk, `/dev/vdc`, its real size in `carryseed.firmware=`; `fwprep install -local-ipsw
  -local-size N` reads it there. The clone goes once the system boots.
- **Personas.** usermanagerd allocates the system, personal and system-proxy personas itself
  at boot, under the names its clients look them up by; ikernel puts none in the table first
  (on the phone it stands in for them), and a process without a persona is in the system one,
  as on the watch. A persona allocated again where one of the same id stands in replaces it;
  where one was allocated, the answer is EEXIST, as XNU's.
- **Display.** The tree has only the television's pipe (`dispext0`); fwprep makes a `disp0`
  with one virtual timing at the panel's size, as for the Vision Pro. tvOS 27.3's
  IOMobileFramebuffer swap state has 0x40 bytes more before the swap id than iOS 27.2.1's.
- **Jobs.** PineBoard is kept eager; `fairplayd.T2` is left out as the phone's `H2` is; iDroid's
  own daemons are not built for tvOS. PreBoard's count of boots that did not finish is removed
  at each boot (`docker/entrypoint.sh`): past a few it starts in Recovery Mode.
- **Input.** A keyboard and the remote's buttons on the consumer page: Menu (0x40) is Back
  and the TV button (0x60) is Home.

### Apple HomeView

`fwprep install -device HomeAccessory17,1` makes a root out of the tabletop HomeView's IPSW (27.3,
24V669, J490AP). The system is tvOS (its ProductName is Apple TVOS), so it takes the Apple TV's
Metal bundle, helpers, personas and swap state (`identity::tv()`), with these differences (from
tiann/iDroid#4356):

- **BreadBoard** is the system application, kept eager as PineBoard is.
- **The local user's volume.** usermanagerd has newfs_apfs make a volume named by the user's UUID at
  the first boot and drops the user when it cannot; BreadBoard then ends as it looks the user up.
  The registry has one more volume (role User, index 7) and the container the classes newfs_apfs
  looks for; `AppleAPFSContainer`'s method 0 gives the volume its name, which is kept on the
  root's directory (`user.idroid.user-volume`). It is a directory like the other volumes.
- **Input.** Its own touch screen, as a phone's; no remote.

### Apple Vision Pro

`fwprep install -device RealityDevice14,1` makes a root out of visionOS 27. Nothing tracks the
world and there is no picture of a room, so what is not a window or an Environment is black.

- **Display.** A virtual 2560×1440 `disp0`; input is a pointer and a keyboard.
- **The Digital Crown** is a built-in HID service of its own (usage page 0xFF0B, usage 1) whose
  scrolls are its turns: SurfBoard matches it by that pair. Pressed, it is Home.
- **Environments** need the floor, argument buffers and buffers over IOSurfaces that
  [vision-environments.md](vision-environments.md) describes.

## Hardware rendering

Metal's commands go through [reims-vgpu](https://github.com/steelbrain/reims-vgpu) to the Mac's own
Metal: see [gpu/README.md](../gpu/README.md) and [mac-gpu.md](mac-gpu.md).

## Guest file permissions

The local ikernel stores a Darwin filesec in `user.idroid.acl` on regular files and directories.
This preserves ordered allow and deny entries alongside guest ownership and mode bits. Extended
stat and chmod calls and `ATTR_CMN_EXTENDED_SECURITY` share this representation. New files and
directories inherit entries from their parent. A clone inherits from its destination parent
and also takes the source ACL with `CLONE_ACL`. On macOS 26 these rules apply only to the
top-level item. Existing descendants in the copied tree have no ACL. Files created later
inherit from their new parent. Renaming keeps the inode's existing ACL.

`clonefile` walks directories iteratively to keep the syscall stack independent of tree depth.
A clone is built beside its destination, then published with a non-replacing rename.
On failure the kernel removes the entries it created in reverse order. Each file first
tries a Linux reflink, then a range copy and finally buffered I/O. The last two paths
use separate storage even when APFS would share blocks. The path resolver cannot
guarantee `CLONE_RESOLVE_BENEATH` across the host lookup and returns `ENOTSUP` for that flag.

For ACL checks, `kernel/acl.cpp` resolves local user and group UUIDs using guest credentials and
the guest's passwd and group files at boot. Undecided rights fall back to guest mode bits.
Unknown UUIDs round-trip without matching local users. Symlink ACLs and directory services are
outside this implementation. These checks cover common file operations and provide no sandbox
or code-signing guarantees.

On older iOS disks, `fwprep job` restores missing directory ACLs once for shared system groups
that match the class-13 layout observed on 23G90 and 24B156. It requires a matching container
identifier and a `nobody:nobody` Library with mode 000. The group ID comes from the guest's
`systemusers` entry. It skips symlinks and data files, preserves existing ACLs and marks the
migration complete so later permission changes survive a reboot.

## Guest networking

Darwin interface ioctls, routing sysctls and IOKit expose a Wi-Fi interface `en0`
at the same index (4) as NECP. `kernel/bsd_if.cpp` selects the source address with a
UDP connect which sends no traffic. The panel writes the default network's IPv4
addresses, masks, gateways and default route presence to `network-v4` beside the root.
If the active source is absent (for example on a stacked 464XLAT link), the kernel
queries Linux for that address and its route. A directly connected default route
identifies the link itself and has no IPv4 gateway.

**Wi-Fi** (`kernel/wifi.cpp`, `--wifi`) is what `wifid` asks of its driver, over the VM's network:
the IOKit nodes launchd and `wifid` match (`kernel/iokit.cpp`), the Apple80211 ioctls (power, scan,
join, the current network) and their kernel events on a `PF_SYSTEM` socket. There is one network,
"Carryseed". Its power is shared by all processes. Off, `en0` has no address and no route, connects
end with `ENETUNREACH`, NECP paths are unsatisfied and lookups fail; the switch replaces
`network-v4` with the same contents, so that every NECP client looks again at once. The link's
event, which has the strength of the signal, goes out before the others, and the network's change
is told once more a second later: SpringBoard asks for the strength when the network changes, now
and then before `wifid` has it. `wifid` keeps the switch itself, over restarts too. en0's service in
configd's settings is made by configd (on devices from before 0.16 as an Ethernet one, which
`fwprep job` makes one of Wi-Fi), and `idroid-dns` publishes its address and DNS under that
service's id, again whenever the link changes. A watch's `wifid` leaves the network and keeps Wi-Fi's
service from being the primary one, for its iPhone's link: there a leave is not done, and
`idroid-dns` takes the next service of en0. `IDROID_WIFI=0` leaves it all out.

Guest networking (`kernel/bsd_net.cpp`, `guest/dns/idroid-dns.c`) uses the VM's
sockets and network:

- Outbound access is enabled by default for every guest app and background service,
  including daemons started before an app is opened.
- An NECP descriptor is readable while any client has an unread path result.
  The process's epoll thread watches the panel's atomic replacement of `network-v4`
  through inotify and checks the effective IPv4 route again, even while clients are
  waiting. Its timer thread also checks every three seconds while clients exist,
  as the file can outlive the panel. A change of route availability makes all
  their results unread again. Duplicates surviving a fork share the client and
  flow tables with the parent, along with the descriptor's readiness.
- The optional `idroid-dns` daemon uses the VM's resolver for IPv4 lookups. It answers
  `Network.framework` on `com.apple.dnssd.service`. For libc's `getaddrinfo`, it answers
  `mDNSResponder` on the guest's private UDP port `127.0.0.1:53`. It starts at boot so a
  libc lookup can be the first request. On that port, AAAA, SVCB and HTTPS questions get no
  records (IPv4 only); any other (SRV, TXT, MX, ...) goes as asked to the host's DNS servers
  through `net.idroid.dnsquery`, and their reply comes back unchanged (SERVFAIL where none
  answers).
- Once that socket is listening, the daemon publishes `en0`'s IPv4 and DNS service keys
  in configd's store. Its entitlement allows writes to those two keys. With a gateway,
  configd can select the primary service. On a direct route, the daemon publishes a
  supplemental resolver matching the root domain. It checks the link and both keys every
  10 seconds, including after a configd restart.
- On iPhone 14 build 23G90, `mDNSResponder` waits for CoreWiFi to return the
  interface name before accepting Bonjour registrations. The virtual device
  reports the CoreWiFi XPC service as disabled even though the firmware enables
  it. At the next boot, `fwprep job` restores `CoreWiFi/UnifiedAPI` for `wifid`
  alone. Applying this override to all processes changes unrelated app features.
- NAT confines guest TCP listeners to loopback. In [bridged mode](vm.md#bridged-networking),
  ikernel respects the socket's bind address. This includes iOS services started
  by launchd. Carryseed binds its own management links to loopback separately.
- Guest `send`, `sendto` and `sendmsg` post `SIGPIPE` on a broken connection
  unless `SO_NOSIGPIPE`, `F_SETNOSIGPIPE` or the call's `MSG_NOSIGNAL` suppresses
  it. The guest posts the signal only after the final send result. The Linux
  calls and internal links retain their own suppression. The `nosigpipe` ABI
  test covers signal masks, duplicates, shutdown and close.
- A UDP socket bound to `127.0.0.1` at a port below 1024 is a local datagram socket in the boot's shared memory directory (`udp<port>`, beside
  the root or under `--scratch`), so nothing outside the system reaches it, as nothing
  outside an iPhone reaches its `127.0.0.1`. A UDP socket that sends or connects to such a
  port becomes one too, even before the port has a server (a datagram for a port with no
  server is dropped); the guest sees `127.0.0.1` addresses on both ends. Other loopback
  addresses and ports stay the host's. Such a socket cannot reach the network outside, and
  only its socket-level options apply. `scripts/test-guest.sh loopdgram` tests it.
- WebKit Networking falls back to TCP for HTTPS: IPv4 UDP port 443 attempts via `connectx`
  return `ENETUNREACH` because QUIC path migration requires NECP flow registrations not yet
  implemented in `ikernel`.

To check DNS on a booted test system, build `tests/guest/dnslookup.c` with
`scripts/build-guest.sh`. Put `build/guest/dnslookup` into the device (`carryseed push`) and run it there:
`/usr/local/bin/dnslookup example.com. 20`. The last argument delays the test by
20 seconds for configd. With network access it should print an IPv4 address and
`done`. It calls libc first, then checks the local DNS server's empty AAAA answer
and malformed names. A standalone guest does not run the system daemons.

## Host links (panel & audio)

- **Panel link (`kernel/hostlink.h`).** A TCP socket on `127.0.0.1:27042` served by the
  guest process owning the framebuffer (`backboardd`). Frames (when the picture changes, at
  most 30 FPS on the CPU path), panel power state and the motion sensors' rates go out;
  touches, button events and sensor samples come in. Serves multiple clients simultaneously
  (the Mac app and `tools/panel.py`).
- **Audio link.** A second TCP socket on `127.0.0.1:27043`. The driver in iOS's audio server
  (`guest/audio/idroid_audio.c`: an `AudioServerPlugIn` exposing an output device named
  `Speaker`, matching the firmware's built-in speaker routing) writes each mixed cycle to
  `/dev/idroid-audio` (a synthetic device exposed by `ikernel`), which streams 16-bit stereo
  48 kHz PCM to connected clients only while audio is playing. Everything above the driver
  (sessions, routing, volume, mixing) is unmodified iOS. On an Apple TV the device is an HDMI
  output, the only kind its routes take.
- **TimeSync.** An Apple TV and a HomeView play media through an AirPlay output on the device
  itself, which starts at a time of TimeSync's clock. `ikernel` has the kernel's side of it
  (`add_time_sync` in `kernel/iokit.cpp`): `IOTimeSyncClockManager`, its translation clock, the
  gPTP manager with the system's own domain, and the service `clocksyncd` carries every
  process's calls through. All of them count mach time in nanoseconds. The selectors and answers
  were read off a Mac's own service.

## Repository layout

| Path | What |
| --- | --- |
| `kernel/` | `ikernel` (C++20, static, arm64, built with gcc) |
| `kernel/entry.S`, `signals.cpp` | entering guest code; the signal path (`x18` and `TPIDR_EL0` switching) |
| `kernel/loader.cpp`, `commpage.cpp` | shared cache, `dyld`, executable, initial stack, commpages |
| `kernel/trap.cpp`, `args.cpp`, `bsd*.cpp`, `mach.cpp` | trap dispatch; the pointers of BSD calls, looked at before each (`EFAULT`); BSD calls, `sysctl`, `proc_info`; Mach traps |
| `kernel/ipc.cpp`, `mig.cpp` | ports, rights, messages, port sets, timers; MIG routines of kernel objects |
| `kernel/fileport.cpp`, `pidfd.h` | file descriptor transfer through Mach ports and pidfd availability |
| `kernel/threads.cpp`, `kevent.cpp` | pthreads, the workqueue, semaphores; `kqueue`, `kevent`, workloops |
| `kernel/fsevents.cpp` | `/dev/fsevents`: what `fseventsd` reads of changes to files, from Linux's fanotify |
| `kernel/proc.cpp`, `shm.cpp`, `vm.cpp`, `memobj.cpp` | processes; the shared arena and its locks; the guest address space; memory entries |
| `kernel/iokit.cpp`, `iosurface.cpp`, `hostlink.cpp` | IOKit registry and user clients (framebuffer, HID, keybag); IOSurface; the panel link and the audio link |
| `kernel/isa_compat.cpp`, `codesign.cpp`, `gpu.cpp` | software fallbacks for missing Armv8.3 instructions; code-signing stubs; GPU IOKit transport |
| `kernel/gen/` | trap and MIG routine names, generated from XNU's tables (`tools/gen_*_names.py`) |
| `fw/` | `isa_census.py` (which instructions the firmware's cache uses) |
| `tools/fwprep/` | firmware preparation (Go), on device and host alike: AEA/APFS extraction, shared cache (`cache.go`), IOKit registry (`registry.go`), Data volume (`data.go`), launchd job cache (`launchd.go`); built by `scripts/build-fwprep.sh` |
| `tools/mac-panel/` | the Mac app (Swift) and the `carryseed` command (`cli/`) |
| `tools/` | `panel.py` (panel and audio link client), `gen_mig_names.py`, `gen_trap_names.py` |
| `guest/audio/` | speaker and actuator driver loaded by iOS's audio server (built with the iOS SDK, `arm64e`) |
| `guest/dns/` | IPv4 DNS bridge (`idroid-dns`) for libc and `Network.framework` (`scripts/build-dns.sh`) |
| `guest/installer/` | IPA installer daemon inside iOS (`scripts/build-installer.sh`) |
| `guest/look/` | the views of a running app and iOS's classes, for `carryseed views` and `classes` (`scripts/build-look.sh`) |
| `gpu/` | hardware rendering: `gpu-host`, patches to `reims-vgpu` and `metal2vulkan`, Metal bundle compat stubs ([gpu/README.md](../gpu/README.md)) |
| `vm/`, `docker/` | the Linux the app starts: its kernel, root image, and what boots iOS in it (`docker/entrypoint.sh`) |
| `scripts/` | build, run, test, and symbolication scripts |
| `tests/guest/` | self-checking test programs that run as iOS processes (built with the iOS SDK, `arm64e`) |
| `tests/host/` | tests of `ikernel`'s own parts, run on arm64 Linux |
| `docs/` | developer documentation |
| `site/` | the website, [carryseed.com](https://carryseed.com/), published by `.github/workflows/site.yml` |
| `tools/gdbserve/` | the debugger's server for lldb: an iOS process is a Linux process, so it uses ptrace in the VM; finds the process's threads and registers through ikernel's `DebugInfo` (`kernel/debuginfo.h`) |
| `spikes/mac-gpu/` | builds of `gpu-host` and libkrun for the Mac |
| `work/` *(ignored)* | firmware, root file system, prepared cache; under `work/src`, Apple's open sources for reference (`kernel/gen/` was made from [xnu](https://github.com/apple-oss-distributions/xnu) at `xnu-12377.1.9`) and `reims-vgpu`/`metal2vulkan` working copies |
| `build/` *(ignored)* | all build outputs |
