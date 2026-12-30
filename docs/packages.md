<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Packages and tweaks (Irisin)

Since 0.4, Carryseed can run a package manager with rootless
[Procursus](https://github.com/ProcursusTeam/Procursus) packages, and load tweaks into SpringBoard
and apps with [ElleKit](https://ellekit.space/). Since 0.10 the package manager is
[Irisin](https://github.com/Lakr233/Irisin) (MIT, by OwnGoal Studio); a device whose packages were
set up before 0.10 keeps [Sileo](https://getsileo.app/) (see
[Devices set up before 0.10](#devices-set-up-before-010-sileo)). It is what a jailbroken iPhone offers, without a
jailbreak: Carryseed's kernel is its own, so there is nothing to break. Since 0.5 there are two
kinds to choose from, rootless and [RootHide](https://github.com/roothide/Bootstrap), and both are
off until you turn one on.

![Packages and tweaks: turn on packages, Carryseed downloads the Procursus bootstrap and Irisin and checks them, unpacks them into /var/jb, and with Tweaks on ElleKit loads tweaks into SpringBoard and the apps](../site/static/diagrams/packages.svg)

## Choose a kind

Open **Settings** (Command-comma) in Carryseed and choose **Packages**. The **Packages** menu has
three choices, **Off** by default:

| Choice | What it does |
| --- | --- |
| **Rootless** | Installs Irisin and the Procursus packages in `/var/jb` (apt, dpkg, a shell and the usual tools). **Tweaks** loads the tweaks you install into SpringBoard and every app. |
| **RootHide** | Installs Irisin and RootHide's Procursus packages in a hidden folder with a random name. Tweaks load only into the apps you pick with **Choose Apps…**; the others run as if no packages were there. |

Each asks before it turns on. A change applies when iOS restarts: the tab offers **Restart iOS**.

The two kinds cannot share one iOS: their package databases are separate, and a package built for
one does not work in the other. Once one is installed, the other is greyed out until you remove the
packages (choose **Off**, then **Remove Packages…**, below).

## Set up Irisin

1. In **Settings > Packages**, choose **Rootless** or **RootHide** and confirm, then choose
   **Restart iOS**.
2. On that start, Carryseed downloads the bootstrap (Procursus's, or for RootHide RootHide's),
   Irisin 5.2.2 from its GitHub release and Procursus's `launchctl`, about 26 MB in all, and
   checks each file against a fixed SHA-256. Nothing of theirs ships inside the
   app. The download happens once; if it is interrupted, the next start goes on with it.
3. Irisin appears on the Home Screen. Its welcome screens offer two recommended repositories,
   **OwnGoal Stripe** and **OwnGoal Packages** (`https://apt.owngoal.dev`), with **Add All**.
4. Add other repositories in Irisin's **Repositories** tab with the add button: type the address,
   for example `https://mtweak.dev/repo/` for Modern Tweaks, `https://ellekit.space/` for ElleKit
   on rootless, or `https://roothide.github.io/` for RootHide's.
5. To install a package, open it and choose **Install**, **Confirm**, **Open Queue**, then
   **Execute**. To remove one: **Actions > Remove**, **Confirm**, **Open Queue**, **Execute**.
   Updates show on Irisin's **Dashboard**.

Irisin keeps its own list of repositories, apart from apt's. `apt` on the command line still has
Procursus, Chariz and Havoc in its sources files (and RootHide's on RootHide).

What each of these tools is, its project and how to install and use it is in
[Tools on the device](device-tools.md). From OwnGoal Packages these were tried, on rootless and RootHide:

- **iGhostVT**, a terminal: since 0.10.3 it opens a shell (`zsh`, as `mobile`) with the
  Procursus tools in its `PATH` (`apt`, `dpkg`, the core utilities). Since 0.10.6 the terminal
  has a name as on iOS (`tty` says `/dev/ttys000`).
- **Fila**, a file manager: opens and browses (0.8.9 was tried in 0.10.14).
- **Inspector**, a process viewer: since 0.10.4 it lists every process with its memory and
  processor use (before, only its own daemon), and since 0.10.14 a process's threads and open
  files. `ps -ax` in a root shell lists them since 0.10.3.
- **Xrash**, crash reports: opens.
- **Apelin**, an IDE: see [Developing tweaks](tweak-development.md#on-the-device-apelin).

Since 0.10.5 the extensions of these apps run (iGhostVT's shows its session beside the
clock); before, each ended as it started. Apelin's widget shows on the Home Screen (looked at in 0.10.14);
the others' widgets were not looked at.

### Devices set up before 0.10 (Sileo)

A device whose packages were set up before 0.10 keeps Sileo, and the rest of this page holds
there with Sileo in Irisin's place. What differs:

- Sileo starts with the Procursus, Chariz and Havoc repositories (for RootHide, RootHide's own
  instead of Procursus's); add others in Sileo's **Sources**. The number next to a source is how
  many of its packages are installed, so 0 is normal for a source you have not used yet.
- Sileo's **Reboot Device** restarts SpringBoard and the apps, not Linux.

To get Irisin on such a device, add `https://apt.owngoal.dev` in Sileo and install **Irisin**, or
remove the packages (**Remove Packages…**, below) and turn them on again.

### Sileo on a new device

A device set up since 0.10 has Irisin; Sileo can be added beside it, as a package. In Irisin,
search for **Sileo** and install it, or in a root shell (`carryseed exec sh=…`):

```sh
apt-get install org.coolstar.sileo
```

Tried in 0.10.13 on a RootHide iPhone 14: Sileo 2.5.1 from RootHide's source installs, opens,
adds a source by hand (Sources, then +) and installs packages from it (Tumble, with ElleKit and
PreferenceLoader). Its **Add to Sileo** links from web pages answer "Invalid URL" there: add the
address by hand. On a fresh RootHide device `apt-get update` says RootHide's Procursus source "is
not signed": the keyring its bootstrap brings lacks the key that source signs with now
(`664421BE84375685`). Sileo installed from it all the same. Rootless was not tried.

## Use tweaks

With rootless:

1. Turn on **Tweaks** in **Settings > Packages** and confirm, then restart iOS.
2. Install ElleKit. The easiest way is `carryseed tweak setup` on the Mac
   ([Developing tweaks](tweak-development.md)); or add the repository `https://ellekit.space/` in
   Irisin and install **ElleKit**.
3. Install the tweaks you want, and restart SpringBoard: Irisin shows **Reload Home Screen**
   after installing; or choose **Device > Restart SpringBoard** in Carryseed (since 0.5.4).

Tweaks are loaded into SpringBoard and into apps: the built-in apps, the apps you install and those
under `/var/jb/Applications`. They are not loaded into system daemons.

With RootHide:

1. In Irisin, add RootHide's repository `https://roothide.github.io/`, search for **ElleKit** and
   install it.
   Install tweaks built for RootHide (`iphoneos-arm64e`); rootless ones do not install.
2. While iOS runs, click **Choose Apps…** in **Settings > Packages** and tick the apps tweaks may
   go into. **Home Screen** is SpringBoard. An app picks up a change the next time it opens;
   the Home Screen after **Device > Restart SpringBoard** or when iOS restarts.

An app you did not pick runs without ElleKit or any tweak. This is for stability and to keep
tweaks out of apps they were not meant for; it does not hide the packages from apps that look for
them.

### Safe mode

![Loading tweaks, and safe mode](../site/static/diagrams/tweaks.svg)

Tweaks are other people's code, and a broken one can crash SpringBoard. If SpringBoard crashes twice
with tweaks loaded, Carryseed starts it without tweaks until iOS restarts, and shows which tweak it
suspects. Remove or update that tweak in Irisin, then restart iOS to load tweaks again. ElleKit's own
safe mode works too.

## Reach a port of the device from the Mac

By default Carryseed keeps iOS TCP listeners on the device's loopback. On a
[bridged network](user-guide.md#network), a service listening on all interfaces
or on the device's LAN address accepts connections directly.
In either mode, `carryseed forward` connects a port of this Mac to the device.

```sh
carryseed forward port=2223            # this Mac's 127.0.0.1:2223 is the device's port 2223
carryseed forward port=22              # ports below 1024 get 10000 more here: 127.0.0.1:10022
carryseed forward port=8000 local=9000 # or name this Mac's port
carryseed forward list
carryseed forward remove local=9000
```

Only this Mac reaches it (127.0.0.1, never the network), and only what you forward. A forward
lasts until the device stops or Carryseed quits. While nothing listens on the port in iOS, a
connection is closed at once. It needs "Let agents control devices" in Settings > Agents, as the
other commands that act on a device do. The device's own service ports (8080, 27042 to 27048)
are not forwarded.

Since 0.10.10 the OpenSSH package's server answers on port 22 (`carryseed forward port=22`):
launchd starts it per connection, and before, that start gave it no connection. A login with a
key works, with a terminal too. The key goes in the packages' home of the user, not iOS's:
`/var/jb/var/mobile/.ssh/authorized_keys` on a rootless device. `scp` and `sftp` copy files
both ways. Before 0.10.13 a command over ssh often stayed open after its output.

## Turn it off

Choosing **Off** keeps what is installed: the packages stay where they are, and turning the same
kind on again finds them as you left them (a package you removed stays removed). With packages off
nothing of them runs: no tweak is loaded, their daemons are not started, their apps leave the Home
Screen, and the `carryseed` command's tweak, package and `/var/jb` requests are refused (since
0.10.18). Their files are still on the disk, though, in `/var/jb` (or RootHide's hidden folder),
where a program in iOS that looks can see them. To have nothing of them left, remove them.

### Remove the packages

To delete them for good (since 0.4.1; RootHide's since 0.5), choose **Off**, then click **Remove
Packages…** on the same tab and confirm. The next start of iOS:

- deletes `/var/jb` (for RootHide, its hidden folder and the second folder that holds its `/var`):
  every package and tweak, the package manager and its sources, and the dpkg database, along with
  the downloaded bootstrap and package manager;
- takes the apps the packages brought (Irisin, a terminal) off the Home Screen, with their data.

Your own apps, their data and iOS's settings stay. Settings files that tweaks wrote into iOS's
preferences (`/var/mobile/Library/Preferences`) stay too: they are not in any package's file list,
so Carryseed cannot tell them apart, and without the tweaks they do nothing. The removal cannot be
undone; turning packages on again, of either kind, starts from a fresh download. The list of apps
picked for RootHide's tweaks stays, for the next time. Until iOS restarts, **Keep Packages**
takes the choice back. If a removal is cut short (the Mac sleeps or loses power), the next start
finishes it.

To erase all of iOS's data instead, use **Reset iOS…** in Settings.

## How it works

![Packages and tweaks: the pieces, from the Mac app to iOS](../site/static/diagrams/packages-stack.svg)

- **Downloads, not bundles.** The first start with packages on runs `fwprep jb`: it downloads the
  Procursus rootless bootstrap, Irisin and Procursus's `launchctl` to the data disk, checks the
  pinned SHA-256s, and unpacks them once into `/var/jb` (`/private/var/jb` on iOS's data volume).
  Later starts only refresh the few files Carryseed manages.
- **Stand-ins that survive upgrades.** Some tools ask for things only a real iPhone has, such as
  `uicache`, `sbreload` and `ldrestart`. Carryseed puts its own versions in their
  place, which ask the iOS installer daemon (`idroid-installd`) to do the job. They are registered
  as dpkg diversions, so a package upgrade installs the package's copy beside them instead of over
  them. Since 0.10 `uicache` returns only when the installer has registered the apps (run as
  root; it gives up after two minutes): a package manager that goes on to LaunchServices itself
  the moment `uicache` returns, as Irisin does, left the Home Screen without the new app until
  SpringBoard restarted.
- **A real `launchctl` (0.10).** The packages' `launchctl` is Carryseed's for restarts only,
  which it still answers itself. Every other command goes to Procursus's launchctl 1.2.0, so a
  package's install script can load its own daemon. Before 0.10 `launchctl` did nothing.
- **Packages' daemons (0.10).** At every start of iOS the jobs in `/var/jb/Library/LaunchDaemons`
  (or the RootHide folder's) are loaded into launchd, except those marked `Disabled` and the
  bootstrap's `shshd`, which would ask a signing server for firmware blobs of a device that is
  not one.
- **Apps run in place (0.10).** A package's app runs from `/var/jb/Applications` (or the RootHide
  folder's `Applications`), as on a device. LaunchServices here registers only what it finds in
  an app container, so a copy is registered there, and once the Home Screen has taken the app in,
  a few seconds later, a link to the package's app takes its place; the copy waits beside it in `.jb-inplace` for the next rebuild.
- **Why Irisin needs these.** Its root daemon `irisind` does the installing, and admits only
  programs inside the packages' root. Devices set up before 0.10 get the three changes too, with
  Sileo.
- **RootHide's folder.** RootHide keeps everything in
  `/var/containers/Bundle/Application/.jbroot-<random>`, and its programs find their libraries
  through `.jbroot` links in their own folders. `fwprep jb -roothide` unpacks the bootstrap there,
  with its `/var` in `/var/mobile/Containers/Shared/AppGroup/` under the same name as on an
  iPhone. Packages installed later bring no `.jbroot` links of their own, so `ikernel` answers a
  missing one inside that folder as a link to it. A package's app is registered from a copy in an
  app container whose `.jbroot` points back to the folder.
- **Where tweaks find files.** Rootless tweaks ask `libroot` for the bootstrap path. Carryseed
  installs `/var/jb/usr/lib/libroot.dylib`, which answers `/var/jb` (and leaves `/var/mobile`
  alone). There is no jailbreakd to ask, and `/var/jb` is a directory, so the library is
  Carryseed's. It is a dpkg diversion, like the stand-ins above.
- **What the kernel adds.** `ikernel` runs `#!` scripts (dpkg's maintainer scripts), tells
  `installd` who is calling (`LOCAL_PEERPID`), gives `/var/jb/var/mobile` to the mobile user, puts
  `/var/jb` in the `PATH` and reports the switches as `kern.idroid.packages`.
- **How tweaks get in.** With rootless and Tweaks on, when SpringBoard or an app starts, `ikernel` adds
  ElleKit's injector to its `DYLD_INSERT_LIBRARIES`, if ElleKit and at least one tweak are
  installed. A program that sets `DYLD_INSERT_LIBRARIES` itself does not turn this on. `ikernel`
  counts SpringBoard's crashes with tweaks loaded and, after the second, starts it without them
  (safe mode), noting the suspected tweak for the Mac app. With RootHide, `ikernel` adds RootHide
  ElleKit's injector only for a program inside an app whose bundle identifier is in
  `/var/idroid/tweak-apps.txt`, the list **Choose Apps…** writes (an app extension goes with its
  app).
- **The network.** apt looks up SRV records before downloading. Carryseed's DNS helper in iOS
  passes such questions to the Mac's DNS servers, so they get real answers.

Rootless follows iDroid's design ([tiann/iDroid#2113](https://github.com/tiann/iDroid/pull/2113));
RootHide follows RootHide's [Bootstrap](https://github.com/roothide/Bootstrap) layout, without its
jailbreak parts.

## Limits

- Rootless and RootHide packages are supported, one kind at a time. Rootful packages are not.
- The default sources are open ones. Add any others yourself.
- `irisin-cli`, Irisin's command, does not find the app's catalogue: apps from packages have a
  data container of their own here, and the command looks in `/var/mobile/Documents`. Use the
  app, or `apt` and `dpkg` through `carryseed exec`.
- On RootHide, Irisin shows two warnings after it installs an app: "Unable to add … to the home
  screen: … is already installed at …, an app the App Store or another installer installed", and
  "Packages were changed, but the home screen was not updated". The app is on the Home Screen all
  the same: Carryseed's installer had registered it before Irisin tried. **Rebuild Icons** is not
  needed. Rootless has neither since 0.16.6; on a device whose packages were set up before,
  update Irisin in Irisin first.
- Carryseed's Irisin refresh trigger registers a new Irisin copy after a self-update. On test
  devices, updating from 5.2.1 to 5.2.2 left the saved repositories available on first reopening,
  and Irisin installed another package without restarting iOS. This was checked on rootless and
  RootHide, including a cold restart afterward.
- A package's app opened within a few seconds of being installed still runs from the copy. Irisin
  in that state says "You can browse, but not install": close it and open it again.
- iOS is not a phone here: tweaks that need hardware Carryseed does not have (cellular, Face ID,
  the Secure Enclave) do not work.
