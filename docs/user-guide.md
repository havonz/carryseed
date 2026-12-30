<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Carryseed user guide

Carryseed runs the user space of an unmodified iOS firmware (iOS 27.2.1, iPhone 14) on an
Apple Silicon Mac, in its own Linux virtual machine, with no CPU emulation. It is a fork of
[iDroid](https://github.com/tiann/iDroid). This guide covers setting it up and using it. Building
from source for development is in [building.md](building.md). For this fork's experimental
macOS 26 support and per-device system versions, see the [Mac build guide](vm.md#multiple-ios-versions).

## What you need

- The upstream release requires an Apple silicon Mac with macOS 27 or newer. Every model runs on any Apple silicon
  Mac; the iPhone 18 Pro and iPhone Duo run best on an M5 or later (see
  [Which models your Mac can run](#several-devices)).
- About 40 GB of free disk space and an internet connection for first setup.

## Set up

Open **Carryseed.app**. The app includes Linux and the helpers for networking,
sound and app installation. Docker and Xcode are only needed to build it yourself.
To build your own copy, follow the [Mac build guide](vm.md).

The first time, Carryseed asks which device to make: choose **iPhone** and click
**Create**, then **Start**. Carryseed starts Linux, downloads about 11 GB of firmware from Apple, prepares
iOS and boots the iPhone. An interrupted download can resume. The first boot
migrates the system apps and takes several minutes. The window switches to
the phone screen automatically. Later starts reuse the prepared system.

### Install from a firmware file

If you have a device's firmware on the Mac already, choose it at **Firmware** in New Device
(**Choose File…**) and the first start installs from it in place of the download. It must be the
version Carryseed uses, as Apple publishes it: the `.ipsw` of the model, or for an Apple TV the
whole `.aea` update; the window names the file it needs. The file stays where it is, and must be on
the disk the device goes to. The Mac still needs a network then, for the keys Apple hands out for
the file.

### Disk space

A device's disk grows as it is used. Since 0.10.40 it also shrinks: each start gives the Mac back
the space of what was deleted on it, the firmware of its installation above all.

## Update Carryseed

Carryseed tells you when a newer version is out (it looks once a day as it opens;
**Carryseed > Check for Updates…** looks now), but it does not install it. Quit
Carryseed, then:

- With Homebrew: `brew update`, then `brew upgrade --cask everettjf/tap/carryseed`.
- Otherwise: download the newest `Carryseed-…-macos.zip` from the
  [releases page](https://github.com/everettjf/carryseed/releases/latest) and replace
  **Carryseed.app** in Applications.

Your devices and their iOS data stay as they are (they are in
`~/Library/Application Support/Carryseed`): nothing is downloaded or prepared again.
**Carryseed > About Carryseed** shows the version.

## Several devices

With one device, Carryseed opens straight to its window, and starts it if it was
running when you last quit. With several, it opens the ones that were open then and
starts them.

The Carryseed window (**File > Devices** or **Window > Devices**, Shift-Command-2) lists your devices
on the left: each one's name and whether it is running, stopped or not set up
yet. Select one to see it on the right, with **Start** (or **Show Window** and
**Stop** while it runs), its memory and CPUs, and **Network…**, **Rename**, **Duplicate**,
**Show in Finder** and **Move to Trash**. Each device runs in a window of its
own that shows only its screen. A right-click on a device in the list offers the
same commands, and on the empty part of the list **New Device**.

**File > New Device** (Command-N), or **New Device** under the list, shows the
models you can add; each says what its first start downloads:

| Model | System | Notes |
| --- | --- | --- |
| iPhone 14 | iOS 27.2.1 | Any Apple silicon Mac. Camera, rotation, packages and tweaks. |
| iPhone 18 Pro | iOS 27.2.1 | Any Apple silicon Mac; best on an M5 or later (see below). 1206×2622. Camera, rotation, packages and tweaks (since 0.12.3). |
| iPhone Duo | iOS 27.2.1 | Any Apple silicon Mac; best on an M5 or later. Folds and unfolds (see below). Camera, rotation (since 0.12.4), packages and tweaks. |
| iPad mini | iPadOS 27.2.1 | Any Apple silicon Mac. 6th generation, Wi-Fi. |
| iPad Air | iPadOS 27.2.1 | Any Apple silicon Mac. 11-inch (M4), Wi-Fi, 1640×2360. |
| Apple Watch Series 9 | watchOS 27.2 | Any Apple silicon Mac. |
| Apple Vision Pro | visionOS 27.2.1 | Any Apple silicon Mac (tried on an M6 so far). Mouse only; see below. |
| Apple TV 4K | tvOS 27.3 | Any Apple silicon Mac (tried on an M6 so far). 3rd generation. Keyboard only; see below. |
| Apple HomeView | HomeView Software 27.3 | Any Apple silicon Mac (tried on an M6 so far). The tabletop one, 1088×1088. Touch; see below. |

**Which models your Mac can run.** Carryseed runs iOS's code directly on the
Mac's processor, so the Mac's chip must have the instructions that iOS is built
with. The iPhone 18 Pro and iPhone Duo are built for a newer chip than the
other models:

| Mac's chip | iPhone 14, iPads, Apple Watch, Apple Vision Pro, Apple TV, HomeView | iPhone 18 Pro, iPhone Duo | What the chip lacks |
| --- | --- | --- | --- |
| M1, M2, M3, M4 | Yes | Yes, since 0.10.28 | CSSC, PAuth_LR, CPA (Carryseed replaces them) |
| M5 | Yes | Yes, since 0.8.14 | PAuth_LR, CPA (Carryseed replaces them) |
| M6 | Yes | Yes | Nothing |

- **CSSC** (Armv8.9: `abs`, `cnt`, `ctz`, `smax`, `smin`, `umax`, `umin` on
  general registers) is used in some 680,000 places in this generation's
  system libraries, and no single older instruction does the same. Since
  0.10.28, on a chip without it (M1 to M4), Carryseed puts a branch in each
  place to a few older instructions that do the same and branch back. It does
  that once, at the first start of such a device on such a Mac, which takes a
  little longer; a CSSC instruction outside the system's libraries is worked
  out by Carryseed itself, which is slower. Before 0.10.28 these two models
  needed an M5 or later.
- **PAuth_LR** (Armv9.5: `pacibsppc`, `autibsppc`, `retabsppc`, which sign a
  return address together with the place that signed it) and **CPA** (Armv9.5:
  `addpt`, `subpt`, `maddpt`, `msubpt`, checked pointer arithmetic) are used
  in some 26 million places. Only the M6 has them. Since 0.8.14 Carryseed puts
  plain instructions (`nop`, `ret`, `add`, `sub`, `madd`, `msub`) in their
  place, which do the same here because pointer signing is off; that is what
  lets an M5 in. Before 0.8.14 these two models needed an M6.

Carryseed asks the Mac itself and keeps no list of chips. To ask yourself, run
`sysctl hw.optional.arm.FEAT_CSSC` in Terminal: `1` means the iPhone 18 Pro
and iPhone Duo run their system's instructions as they are. The project has
checked the M6; contributors have run the iPhone Duo on an M1 Max and both
models on an M4 Pro. If a device does not start on your Mac, please open an
issue.

**Location** in New Device says where the device's disk goes. It is Carryseed's
own folder on this Mac unless you pick **Choose…** and a folder, on an external
disk for example: the disk, which holds iOS and all the device's apps and files,
then goes in a folder named `Carryseed` inside the one you chose. The volume has
to be formatted as APFS. Carryseed offers the folder you chose last again the
next time. While that disk is not connected the device stays in the list as
"Storage not connected" and cannot start; connect it and it is as it was. macOS
may ask once to let Carryseed use files on a removable volume or in Desktop or
Documents.

To take a device you already have to another place, stop it, select it and click
**Move…**: choose where, as in New Device, and its disk goes there. On the same
volume that is immediate; to another volume the disk is copied, with a bar that
shows how far it is and a **Cancel**. The device stays as it was until the copy
is whole, so a move that is cancelled, fails or is cut off loses nothing. Carryseed
says so first when the other volume has too little room.

To get a second iPhone without downloading iOS again, select your
iPhone, stop it, then click **Duplicate**. Each device has its own apps, files,
settings and (since 0.12.5) serial number, and they run side by side. A copy is made beside the device
it is a copy of, on the same volume.

To change an iPhone's UDID, stop it and click **UDID…** beside its CPU setting.
You can also right-click the iPhone and choose **Edit UDID…**. Keep the first
eight digits and the hyphen, then enter 16 hexadecimal digits. Click **Save**
and start the phone. Clear the field and save to restore the automatic UDID.
Changing the UDID can require you to reconnect services. New iPhones and copies
get their own automatic UDIDs, even when the original has a custom one.

With one device, Carryseed opens it directly. With several, it opens again the
ones running when you quit, or else the device list. Closing a device's window
stops that device.

Each running iPhone uses its memory setting plus 2 GiB for graphics. If your
Mac runs low on memory, stop an iPhone or lower its memory for the next start.

### Network

New devices and devices with no saved network choice use **Shared (NAT)**. To get
a separate IPv4 address from your router, stop the device, click **Network…**,
choose **Bridged** for your Wi-Fi or Ethernet connection, then click **Save**.
If Carryseed asks to set up that network, click **Set Up** and approve the
macOS administrator prompt. The [bridge service](vm.md#bridged-networking)
comes with the app. Carryseed reuses a compatible bridge on the selected
network. Cancelling setup leaves the previous choice unchanged.

Start the device. Each copy inherits the network choice and gets a new MAC
address. The router decides which IP to lease.

Use bridging only on trusted networks. Apps and system services that listen on
all interfaces or the device's LAN address can accept connections directly.
Listeners on `127.0.0.1` stay local. To keep the device private, select
**Shared (NAT)**.

To remove a shared bridge, stop all devices using it. Choose
**Carryseed > Bridge Services…** or click **Bridge Services…** in a device's
**Network…** dialog. Select the network, click **Uninstall** and approve the
administrator prompt. You can remove a service even after unplugging the adapter.
If the list includes both a legacy service and a per-interface service for
the same network, remove them separately.

Uninstalling leaves each device's network choice intact. Choose **Shared (NAT)**
before the next start if you no longer want the device to request bridge setup.

### Apple Watch

Choose **Apple Watch** in New Device for an Apple Watch
Series 9 (41 mm) with watchOS 27.2. Its first start downloads about 5 GB from
Apple and needs about 18 GB of disk. It runs on its own, not paired with an
iPhone, and uses 4 GiB of memory plus 2 GiB for graphics.

| On the Mac | On the watch |
| --- | --- |
| Click, drag | Tap, swipe |
| Scroll wheel or two-finger scroll | Turn the Digital Crown |
| **Home** (toolbar) | Press the Digital Crown |
| **Side Button** (toolbar) | Press the side button |

Like a real watch, the screen goes dark when idle; press **Home** or **Side
Button** to wake it.

### Apple Vision Pro

Choose **Apple Vision Pro** in New Device for visionOS 27.2.1 (24N124), added in
0.10.20 by a contributor. Its first start downloads about 12 GB from Apple and
needs about 40 GB of disk; it uses 8 GiB of memory. Its window is a 2560×1440
view (1280×720 before 0.10.22) into a black room with the Home View floating in it.

| On the Mac | On the Vision Pro |
| --- | --- |
| Move the pointer | Look at something (it lights up) |
| Click | Pinch |
| **Home** (toolbar) | Press the Digital Crown: the Home View comes up in front of open apps |
| Hold Option and scroll | Turn the Digital Crown: more or less of an Environment |

**Environments** (since 0.10.36) are the third tab at the Home View's left. White Sands is there
at once; one with a cloud mark is downloaded from Apple when you choose it, a few hundred MB. Turn
the Digital Crown to let it surround you or to leave it, about 27 notches of a mouse wheel from
one end to the other. Apps' windows and the Home View float in it.

Apps open as windows side by side, and Safari reaches the web. Agents drive a
Vision Pro as they do an iPhone (`open`, `tap`, `type`), and its Settings has
**Develop on this device** too. Apps can be [installed](#install-an-app) on it since 0.12.3:
ones made for visionOS, and iPhone and iPad apps. It has no packages or tweaks; see [KNOWN-ISSUES.md](../KNOWN-ISSUES.md#carryseed-on-the-mac).

### Apple TV

Choose **Apple TV 4K** in New Device for an Apple TV 4K (3rd generation) with
tvOS 27.3 (24K312), added in 0.10.29. Apple publishes no restore image for it,
so its first start downloads the update Apple's servers give an Apple TV, about
5 GB, and unpacks it; it needs about 30 GB of disk. Its window is the
television, 3840×2160.

| On the Mac | On the Apple TV |
| --- | --- |
| Arrow keys | Swipe on the remote: move the focus |
| Return | Click the remote: choose |
| Escape | Back (the remote's Back or Menu button) |
| **Home** (toolbar) | The remote's TV button: the Home Screen |
| **Play/Pause** (toolbar, or Device > Play/Pause, ⌘P) | The remote's Play/Pause button |
| Device > **App Switcher** (or Home clicked twice) | The TV button pressed twice: the open apps |
| Device > **Control Center** | The TV button held: Control Center |

Agents drive it with keys (`key name=left`, `right`, `up`, `down`, `return`,
`escape`, `home`, `play_pause`; `home count=2` for the app switcher and `home duration=1`
for Control Center), `open` for apps, and `type` for text fields. It has no Apple
Account, no App Store and no packages or tweaks. Apps made for tvOS can be
[installed](#install-an-app) since 0.12.3; see [KNOWN-ISSUES.md](../KNOWN-ISSUES.md#carryseed-on-the-mac).

### Apple HomeView

Choose **Apple HomeView** in New Device for the tabletop HomeView with its software
27.3 (24V669), added in 0.10.38. Its first start downloads about 7 GB from Apple
and needs about 30 GB of disk. Its window is the square screen, 1088×1088, and
the mouse is the finger, as on an iPhone:

- **Home** (toolbar), or a swipe up from the bottom edge, opens the apps, and
  goes back to them from an app. The apps scroll up and down.
- Calendar turns its months with a swipe up or down.

It is a HomeView of nobody's: with no Apple Account, no iPhone beside it and no
Home, the apps that need one stop at the page that says so. It has no packages or
tweaks. Apps made for tvOS can be [installed](#install-an-app) since 0.12.3; see
[KNOWN-ISSUES.md](../KNOWN-ISSUES.md#carryseed-on-the-mac).

### iPhone Duo

Choose **iPhone Duo** in New Device for Apple's foldable iPhone with iOS 27.2.1
(24B91034, its own build). Its first start downloads about 12 GB from Apple and
needs about 36 GB of disk. It starts folded, on its outer screen (1398×2034).
Choose **Device > Unfold** (⌥⌘F), or click the fold button at the top of its
window, to open it flat: iOS moves to the inner screen (2853×2007) with its
wide layouts, and the window opens with it, about the crease. **Fold** shuts it
again. To hold it part of the way, click **Hinge** beside the fold button and
drag the slider from shut to flat (it holds at shut, half open and flat), or
choose **Device > Hinge**: the window shows the phone as far open as its hinge
is, and clicks land where the picture shows them. Part open, iOS chooses the
screen: shut from flat it stays on the inner one down to about 30 degrees, and
opened slowly from shut it stays on the outer one, with the phone's other half
showing beside it, to about 150. The device remembers how you left it. Its camera works folded and unfolded.

### iPad

Choose **iPad mini** (6th generation) or **iPad Air** (11-inch, M4) in New
Device for an iPad with iPadOS 27.2.1. The first start downloads about 10 GB
(mini) or 11 GB (Air) from Apple and needs about 35 to 40 GB of disk. The
window (1488×2266 or 1640×2360) turns with **Device > Rotate Left** and
**Rotate Right**, and iPadOS lays out apps for landscape. Their camera works
(see Camera below). Packages and tweaks work on them since 0.9.3.

## Use it

On an iPhone or iPad the window is only the display, and its controls come when you need them.
They are there while iOS starts, and fold away a few seconds after. Point at the window: a small
bar above the display shows where they are, and as the pointer comes near the top they open: the
device's name, **Home**, **Screenshot**, **Install App**, **Assistant**, and **More Device
Controls** (the ellipsis) with Tilt, Lock, volume, Paste and Settings. Drag the name to move the
window. The display does not move as they open and close.

To keep them, choose **View > Always Show Device Controls** (Option-Command-T), or **Always Show
Controls** in the ellipsis menu. It counts for all the devices' windows, except in full screen,
where the pointer at the top edge brings them. An iPhone Duo and the other devices have their
toolbar always.

| On the Mac | On the iPhone |
| --- | --- |
| Click, drag | Tap, swipe |
| Option-drag, or Device > Two-Finger Drag | Pinch and rotate |
| Swipe on a Magic Mouse or trackpad | Drag a finger from the pointer: pan a map, scroll a list, turn a page |
| Option-swipe on a Magic Mouse or trackpad, or pinch on a trackpad | Pinch about the pointer (up zooms in) |
| A mouse's scroll wheel | Scroll |
| Typing | The keyboard, including Command-C/X/A |
| Command-V, or **Paste** in the device controls | Paste; what you copied on the Mac comes along (see below) |
| Shift-Command-H | Home |
| Command-L | Side button: lock, and turn the screen off |
| Click on a screen that is off | Wake it, as the side button does |
| Command-Up / Command-Down | Volume (the level shows at the left edge) |
| Command-O | Install an app |
| Command-Left / Command-Right, or Device > Rotate Left / Right | Turn the phone: apps with a landscape layout turn with it |
| **Tilt** in the device controls | How the phone is held: Lean to a side, how Upright, Level, and Shake |
| Option-Command-Left / Right / Down, or Device > Tilt Left / Tilt Right / Hold Level | Lean the phone 15 degrees more to a side; hold it level again |
| Control-Command-Z, or Device > Shake | Shake the phone |
| Command-comma | Settings (battery level and charging) |

iOS starts at its Lock Screen: swipe up from the bottom to
open it (there is no passcode). The volume is iOS's own: the buttons and Control Center set the
level of the sound you hear. iOS takes the Mac's time zone from the Mac app.

**Copy on the Mac, paste in iOS.** Copy text or a picture on the Mac, click in the device's
window where it should go, and press Command-V: Carryseed puts it on iOS's clipboard and
pastes it, without anything coming to the front. Command-V pastes whatever was copied last:
if you copied inside iOS with Command-C or Command-X after copying on the Mac, it is iOS's own
that is pasted. **Paste** in the device controls always takes the Mac's. Text up to 64 KB and pictures
up to 16 MB (as PNG) go across; files and other kinds do not.

**Copy in iOS, paste on the Mac** (since 0.12.2). Copy text or a picture in iOS, with Command-C or
with Copy in a menu, and go to another window on the Mac: it is on the Mac's clipboard. If you
copied something on the Mac in the meantime, that stays. After Copy in a menu, paste inside iOS with
iOS's own Paste menu rather than Command-V if the Mac's clipboard has changed too. Neither way works
on Apple Watch, Apple TV and HomeView.

## Snapshots

Since 0.12.0 a device can be saved as it is and gone back to later: its apps, files, settings
and tweaks. You can save as many times as you like, and go back to any of them.

![The Snapshots window: four snapshots of an iPhone Duo as a tree, two branches from "Fresh install", and "Now" at the end of the second](../site/static/img/snapshots.png)

Choose **Device > Snapshots…** (Shift-Command-S) in a device's window, or select the device in the
Carryseed window and click **Snapshots…**.

- **Save Snapshot…** asks for a name and saves the device. It takes about a second, and iOS goes
  on running. Each snapshot has its name, its time and a picture of the screen.
- **Go Back…** makes the device what it was at the chosen snapshot. If you used the device since
  the last snapshot, Carryseed offers to save it as it is now first (**Save and Go Back**), so you
  can come back to that too. A running device restarts; a stopped one stays stopped.
- Go back and save again, and a second branch grows from that snapshot. The blue line shows the way
  to where the device is now.
- **New Device** makes another device from a snapshot, so that you can run both side by side.
- **Delete…** removes one snapshot. What was saved after it stays, and hangs from the one before.

A snapshot takes almost no space at first: it shares its disk with the device, and grows only by
what changes afterwards. The window shows how much is a snapshot's own. The states saved on the
way back are named "Autosave", and before a tweak's first install "Before" and its name (0.13): the last five are kept. What you saved yourself stays until you
delete it.

Snapshots lie beside the device's disk, on the same volume, and go with the device when you move
it. They are no backup: if that volume is lost, so are they, and **Move to Trash** takes them
with the device. The device's name, model, UDID, network, memory and CPUs do not go back with a snapshot.

An agent can use them too, before it tries something: `carryseed snapshot save`, `list`,
`restore` and `delete` ([Let an agent operate a device](agents.md)). An agent cannot delete the
snapshots you saved.

## Location

iOS has no GPS here; the Mac app gives it a position. Choose it in Settings > Device > Location
(or Device > Location):

- **Custom** (the default): iOS is at Waikiki, Honolulu, until you choose a place on Apple's map
  (Choose on Map…: click the map, drag the pin, or search for a place) or type a latitude and
  longitude. Carryseed reads nothing of where you are, so macOS asks nothing.
- **This Mac's Location**: macOS asks, when you choose it, whether Carryseed may use your
  location. If you decline, allow it later in System Settings > Privacy & Security > Location
  Services.
- **None**: iOS gets no position.

Each iOS app still asks for permission the first time, as on a phone.

## Compass

A Mac has no motion sensors, so iOS sees a phone held still, tilted up a little (the
device’s Tilt button, Device > Tilt Left, Tilt Right and Shake, and the `carryseed tilt`
and `shake` commands move it, see [Agents](agents.md)). Its top points
the way Settings > Device > Heading says (degrees from magnetic north). Compass and the
apps that use the heading follow the slider as you move it.

## Camera

Choose **Settings > Device > Camera** in Carryseed. Both iOS lenses share one
1280 × 720 source for preview, photos and recordings. The iPhone 14, iPhone 18 Pro,
iPhone Duo (folded) and the iPads have a camera.

- **This Mac's Camera** uses the default camera while iOS has a stream open.
  Allow access when macOS asks. You can change this later in System Settings >
  Privacy & Security > Camera.
- **Video File…** lets you choose a movie. It loops at its original speed and
  is cropped to fill the frame. Carryseed remembers the path, so keep the file in place.
- **None** sends no frames. This is the default when the Mac has no camera,
  and the Mac camera option is then disabled.

## Files and photos

Move files between the Mac and a running device (since 0.15):

- **In:** drop files or folders on the device's window. Pictures and videos go to Photos,
  everything else to the Files app (On My iPhone, or iPad, or Apple Vision Pro), and `.ipa` files
  are installed. The window says which while you hold them over it. A file of a name that is
  there already gets a number ("Report 2.pdf"); nothing is written over.
- **Out:** choose Device > Files… (Command-Shift-F). The window lists what is in Files, the
  camera's pictures in Photos, and the Documents folder of each app you installed. Drag what
  you want to the Finder, or select it and click **Save to Mac…**. A double-click opens a copy on the Mac.
- The same window takes files too: drop them on a folder, or click **Add Files…**. That is how
  a file gets into one app's Documents. **Delete…** removes at once, without a trash.

Apple Watch, Apple TV and HomeView have neither Files nor Photos to put things in: there the
window shows the Documents of the apps you installed, and a drop on the device's window takes apps only.

From a shell, or for your agent:

```sh
carryseed files put file=~/Desktop/Report.pdf           # to Files; a picture goes to Photos
carryseed files list                                    # the places: files, photos, app:BUNDLE
carryseed files list place=files path=Reports
carryseed files get path=Reports/May.pdf file=~/Desktop
```

## Wi-Fi and working offline

iOS is joined to one Wi-Fi network, "Carryseed" (since 0.16), which is your Mac's own connection.
To see what an app does without a network, turn Wi-Fi off in Settings or Control Center, or turn
Airplane Mode on: iOS and its apps are offline at once, and back when you turn it on again. The
Mac's network is not touched. There are no other networks to join, and no weak signal to try.
The network has no password, so Settings calls it unsecured; what counts is how your Mac is connected.

## Install an app

Carryseed installs unencrypted `.ipa` files: apps you build yourself or open-source apps. An
untreated App Store download is encrypted and does not run: Carryseed says so when you add one,
before installing anything.

On an iPhone or iPad window, choose **Device > Get App from App Store…** to search on your Mac and
install an app through the optional `ipatool-rs` 0.7.0 or later. Carryseed shows the Homebrew
commands to install the command-line tool and its desktop app. Sign in through IPATOOL-RS; the
first sign-in can take a few minutes. Its desktop app also prepares this Mac's existing App Store
authorization when an IPA needs it. You can close the IPATOOL-RS desktop app after signing in;
Carryseed calls its command-line tool for searches and downloads. The account and private
authorization stay on the Mac. Carryseed accepts the prepared IPA only after IPATOOL-RS reports
complete plaintext verification. With a signed-in account, search starts in that account's Store
region. The region picker also accepts a two-letter code for browsing other catalogs; downloads
are available only in the account's region. The first version offers free apps only. An installed
app can still depend on device features Carryseed does not yet provide. The window shows each
download and installation stage; hover over **Signed in** for account details.

Search by name or paste an `https://apps.apple.com/…/id…` link. Links use the selected browse
region. Choose **Get and Install** for a free app. The download shows the bytes received and,
when enough samples and a total size are available, the speed and estimated time left. If the
device installation fails, use **Retry Installation** before changing the search or closing the
window to reuse the prepared package. For a failed download, use **Retry Download**.

Choose **Open App** to bring the device forward. When the device reports an installed version,
the window also offers **Update** for a newer numeric store version or **Reinstall** otherwise.
Both replace the app without first uninstalling it. Opening an installed app does not require
another download.

**App compatibility** shows local test records for the store version. **Verified** means the
listed task passed, including after a device restart. **Limited** means a useful workflow
works with a known restriction. **Fails** requires a reproduced failure on a clean device.
**Untested** includes incomplete checks such as reaching sign-in without testing the app itself.
Hover over a step for its outcome. Check the tested build number: store listings provide a
version but may omit the build. Results for other models, package setups or versions appear
under **Other test records**. The catalog ships with Carryseed and sends no reports.

- Drop one or more `.ipa` files onto the window, or choose Device > Install App… (Command-O), or
  open the files with Carryseed from Finder. Several install one after another; the window shows
  which one is installing ("2 of 3") and lists any that failed, with the reason.
- Installing an app that is already installed updates it and keeps its data.
- Every model takes apps (Apple Watch, Apple Vision Pro, Apple TV and HomeView since 0.12.3). The
  app must be made for the device's system, or Carryseed says which one it is for:

  | Device | Apps made for |
  | --- | --- |
  | iPhone, iPad | iOS and iPadOS |
  | Apple Vision Pro | visionOS, iOS and iPadOS |
  | Apple TV, Apple HomeView | tvOS |
  | Apple Watch | watchOS (an app of its own, not one inside an iPhone app) |

The new icon appears on the Home Screen when installation finishes. The **Apps** menu lists the
apps you installed: open one, or uninstall it (the app and its data are removed). `guest/hello` is a minimal
sample app (`scripts/build-hello.sh` builds `build/hello/CarryseedHello.ipa`).

## Packages and tweaks (Irisin)

Settings > Packages chooses the kind of packages, **Off** by default: **Rootless** installs the
Irisin package manager (since 0.10; a device set up before keeps Sileo) and the rootless Procursus packages, with **Tweaks** loading the tweaks you
install into SpringBoard and every app; **RootHide** installs RootHide's, with tweaks only in the
apps you pick with **Choose Apps…**. One kind at a time: to change, remove the packages first. Each
asks before it turns on, and a change applies when iOS restarts. How to set them up and use them is in [Packages and tweaks](packages.md).

## Tell it what to do

The sparkles button at the top of a device's window (0.11; on an iPhone or iPad, move the pointer there first) opens the assistant, a beta that is off until you agree to it: talk to it or type, and
it does what you ask on the device. Click **Continue** to turn it on: it uses the sign-in of the ChatGPT app or Codex on
your Mac. **Settings > Agents** turns it off. See [Assistant](assistant.md).

## Let your own agent operate it

A program you run on the Mac, such as Claude Code, can look at a device's screen and operate
it for you. Turn it on in **Settings > Agents**, run `carryseed skill install` to teach your
agent the `carryseed` command (or connect it to `carryseed mcp`), and ask: see
[Agents](agents.md).

## Develop tweaks

A device is also a place to write tweaks (0.9): build one on the Mac, `carryseed tweak install`
it, and a few seconds later the command says whether SpringBoard came up with it, with the
change on the screen. `carryseed log` reads what SpringBoard and apps print, and a tweak that
crashes SpringBoard is taken out again. By hand, or with a coding agent doing the loop. Turn
on **Develop on this device** in the device's **Settings > General** and see
[Developing tweaks](tweak-development.md).

## Develop apps

`carryseed app run` in an app's folder builds its Xcode project, installs it on the device, opens it
and says what it printed and whether it crashed (0.14); `carryseed app debug` does it with lldb
(0.14.1). No Apple Account is needed: see
[Developing apps](app-development.md).

## Reach the device from the Mac

With the `carryseed` command (it comes with **Settings > Agents**, see [Agents](agents.md)):

- `carryseed forward port=N` joins a port of this Mac to TCP port N of the device, until the
  device stops. With the OpenSSH package installed, `carryseed forward port=22` and
  `ssh -p 10022 mobile@127.0.0.1` log in with a key (since 0.10.10): see
  [Packages](packages.md#reach-a-port-of-the-device-from-the-mac).
- `carryseed crash list` and `carryseed crash show` read iOS's crash reports (since 0.9.11): why
  a process ended and where, see [Developing tweaks](tweak-development.md#reading-a-crash-report).
  `carryseed stacks` says where a process that hangs is (since 0.10.30), see
  [Developing tweaks](tweak-development.md#where-a-hang-is).
- `carryseed exec`, `push` and `pull` run a program in iOS and copy files in and out.

The IDE, terminal, process viewer, file manager and SSH server that run inside a device, with
their projects and how to install them, are in [Tools on the device](device-tools.md).

## Stop, restart, start over

Quit Carryseed to shut down Linux. Open it again to resume using your iOS data.
Settings > General shows the CPU and memory allocation and the space used by
`~/Library/Application Support/Carryseed/Devices/<UUID>/data.img` (or, for a device given
another Location, `Carryseed/<UUID>/data.img` in the folder chosen). This sparse disk grows as
needed up to 64 GiB. Resource changes apply at the next start.

**Reset iOS… permanently deletes all apps, files and settings on the built-in
disk.** After confirmation, Carryseed stops Linux, removes the disk and starts
setup again. Back up anything you need first. The device's [snapshots](#snapshots) stay, and
you can go back to them.

To undo less than everything, go back to a [snapshot](#snapshots) instead.

## What works

iOS draws with Metal on your Mac's GPU, and the screen goes straight into the window
([details](mac-gpu.md)). Most system apps open and work, Maps included; Weather opens but shows
no forecasts. Alerts of iOS's own appear when they are due (a timer in Clock); notifications
an app's server sends (push) were not tested, so do not count on them. Apple Account sign-in is
not built in. With a separate optional package, a RootHide iPhone Duo signed in and loaded App
Store Today and Search; downloads, iCloud sync and FaceTime remain unverified
([platform checks](apple-auth-platforms.md)). The full list is in
[KNOWN-ISSUES.md](../KNOWN-ISSUES.md#carryseed-on-the-mac).

## If something goes wrong

If Linux stops unexpectedly, choose **Show Log** to inspect
`~/Library/Logs/Carryseed/<UUID>/vm.log` and **Restart** to try again. The previous
run is saved as `vm.previous.log`. Check free space and internet access if
setup stalls. If the app says it is incomplete, download it again. The GPU side writes
`~/Library/Logs/Carryseed/<UUID>/gpu-host.log`.

Report problems at <https://github.com/everettjf/carryseed/issues> with relevant
log lines after removing any private information.
