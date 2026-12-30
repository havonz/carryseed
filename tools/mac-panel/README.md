<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Carryseed Mac panel

Carryseed.app runs its own Debian 12 VM on Apple silicon with libkrun (Hypervisor.framework), and
iOS draws with Metal on the Mac's GPU through gpu-host ([docs/mac-gpu.md](../../docs/mac-gpu.md)).
Open the app to start Linux and iOS. Quit to shut both down. The AppKit and
AVAudioEngine client reaches the guest through ephemeral loopback ports and vsock; the screen
comes straight from gpu-host's layer into the window.
See the [build guide](../../docs/vm.md) for the guest and signed app build.

**Settings > General** shows the VM's state, CPU, memory and the allocated size of the
sparse data disk. Changes take effect on next launch. **Reset iOS…** permanently
deletes the built-in system and user data after confirmation. Linux output is in
`~/Library/Logs/Carryseed/<device UUID>/vm.log` (`~/Library/Logs/Carryseed/vm.log` with `CARRYSEED_DATA_DIR`).

## Development

| Environment variable | Default | Purpose |
| --- | --- | --- |
| `CARRYSEED_KEEP_CONNECTED` | unset | `1`: keep the panel link while the window is covered by other windows |
| `CARRYSEED_AUTOSTART` | unset | `1`: start iOS at launch instead of waiting for the Start iOS button |
| `CARRYSEED_DATA_DIR` | `~/Library/Application Support/Carryseed` | the folder of the data disk (`data.img`) and the GPU caches: a test's own iOS |
| `CARRYSEED_DEVICE` | `iPhone14,7` | model identifier for `CARRYSEED_DATA_DIR` |
| `CARRYSEED_BUILD` | model default | firmware build for `CARRYSEED_DATA_DIR`, e.g. `23G90` for iOS 26.6.2 |

While waiting for the first frame, Carryseed polls `/api/setup` once a second. On first run it shows
the iPhone firmware download, preparation and first boot.

Each link retries once a second after disconnecting. The panel pauses while its window is minimized or fully hidden by other windows and reconnects when visible. Audio stays connected independently and may be unavailable while the guest's speaker service starts. Playback buffers about 70 ms of the guest speaker's signed 16-bit PCM before starting or resuming after an underrun.

## Controls

| Input | Action |
| --- | --- |
| Left click or drag | Single-finger touch |
| Hold Option when starting a drag, or turn on Device > Two-Finger Drag | Two-finger pinch mirrored around the panel center |
| Swipe on a Magic Mouse or trackpad | One-finger drag from the pointer (Maps pans, lists scroll, pages turn) |
| Option + swipe on a Magic Mouse or trackpad, or pinch on a trackpad | Two-finger pinch about the pointer (swipe up to zoom in) |
| Scroll wheel or trackpad scroll | Send scroll deltas |
| Type in the active panel window | Forward physical keys and shortcuts to iOS, including Command-A, Command-C, and Command-V |
| ⇧⌘H | Home (a swipe up from the bottom edge) |
| ⌘L | Power / Lock |
| ⌘↑ / ⌘↓ | Volume Up / Down |
| ⌘S | Save a full-resolution PNG to the Desktop |
| ⌘O | Install App… |
| ⌘0 | Actual Size (three guest pixels per Mac point, limited to the available screen) |
| ⌘+ / ⌘− | Zoom In / Out |
| ⌃⌘F | Enter or exit full screen |
| ⌘, | Open Settings |
| ⌘M | Minimize |
| ⌘H / ⌥⌘H | Hide Carryseed / Hide Others |
| ⌘Q | Quit |

The window remembers its position and size and preserves the display aspect ratio. While connecting,
it shows setup progress. Choose **View > Show Performance HUD** to see the
resolution and displayed frames per second. The HUD starts off. Screenshots capture the original
frame without overlays or rounded corners and use the name `Carryseed Screenshot <date>.png`.

Power / Lock does not lock or darken a system prepared the default way: `fwprep` sets SpringBoard's
`SBDontLockEver` (`tools/fwprep/data.go`), and the button only wakes a dark screen. A Data volume
prepared with `fwprep data -lockscreen` locks on it.

Mac menu shortcuts stay local. macOS may intercept system shortcuts such as Command-Space.
The toolbar and **Device** menu both offer Home, Lock, volume, Screenshot and Install App….
An iPhone or iPad (`DeviceChrome.swift`) has no toolbar: its controls open around the display when the pointer is at
the top, or stay with **View > Always Show Device Controls**. On the others, narrow windows may move toolbar items
into the overflow menu. **Device > Two-Finger Drag**
and the checkbox in **Settings > Device** control the same gesture mode.

**Settings > General** shows the live display connection status and host. **Settings > About**
shows the app version and the same links as **Help**, including the website, issue tracker,
Telegram, Discord and upstream iDroid.

## The assistant

`Assistant.swift` does a task on a device with OpenAI's model, through `codex app-server` (the user's
side: [docs/assistant.md](../../docs/assistant.md)). `CodexServer` runs one Codex for the app, in a home of its
own (`~/Library/Application Support/Carryseed/Codex`), so that the user's plugins, MCP servers and hooks
are out of the model's reach; `thread` turns off what tools can be turned off and refuses to go on
with an MCP server, and `CodexTurn` ends a turn that starts any tool. **Keep all three**: what a
device's screen shows can try to lead the model. `AssistantRunner` is the loop, a look and an answer
at a time, `AssistantHands` makes the actions, through `ControlService.assist` with its safeguards.
`AssistantVoice.swift` is GPT-Live over WebRTC (`thread/realtime/start`), in a web view of one page of
ours; what it hands over is a task, or a change to the one that runs. `AssistantPanel.swift` is the window.

With `CARRYSEED_AGENT` set (tests) the control service also takes `ask` (a task) and `talk` (a sound
file in place of the microphone), and `CARRYSEED_ASSISTANT_DEMO=idle|listening|working|done|consent|signin`
shows a state of the window with no Codex; `CARRYSEED_CODEX=PATH` names the Codex.
`spikes/skydive/bench.py device=NAME --app [--hard]` measures tasks and their times.

## Agents

**Settings > Agents** turns on the device control service (`ControlService.swift`), through
which a program the user runs sees a device's screen and acts on it; the user's side of it is
[docs/agents.md](../../docs/agents.md). The service listens on a Unix socket,
`~/Library/Application Support/Carryseed/control.sock` (mode 0600; `CARRYSEED_CONTROL_SOCKET`
names another path for both the app and the command), and takes one JSON object a line:
`{"op": "screen"}`, `{"op": "tap", "x": 100, "y": 200, "frame": 7}`. It has a panel connection
of its own to each device (`kernel/hostlink.h`) and asks for pictures only while an agent works.

`cli/main.swift` is the `carryseed` command in `Contents/MacOS`: `carryseed mcp` is an MCP
server on stdin and stdout that passes tool calls to the socket, and `carryseed OP KEY=VALUE…`
sends one request. `cli/test_mcp.py` checks the server against a stand-in for the app.
`carryseed skill` prints the skill for coding agents (`skills/carryseed/SKILL.md`, which
`build.sh` copies into the app's Resources) and `carryseed skill install` saves it into the
agents' skills folders. `tests/agent/run.py` measures how often an agent with the skill gets a
set of tasks done on a running device (by hand: it spends the agent's model).

What the user keeps in hand (since 0.8) is the service's too: it refuses actions while agents
are stopped (`setStopped`, from the bar on the device's window or Device > Stop Agents), waits
while the user touches the window (`userActed`), asks before an action that the agent calls
risky or whose control reads like one (`permit`, a sheet on the device's window through
`ControlHost.controlAsk`), keeps the apps of `AgentBlockedApps` from agents, and shows each
action on the window (`controlShow`: `PanelView.showAgent` and `AgentBar`).

What the service asks of iOS itself goes through the web panel to `idroid-installd`
(`guest/installer`): `/api/front` (the app in front), `/api/ready` (the Home Screen is up) and
`/api/paste` (text for the pasteboard).
`CARRYSEED_AGENT=see` or `=control` turns the service on for one run, whatever Settings says
(scripts and tests).

## Time zone

At launch, and when the Mac's time zone changes, mac-panel sends it to the web panel
(`POST /api/timezone`). The service points iOS's zone at it, iOS's clock follows at once, and
the service keeps it for the next boot. Until the app has run once, iOS uses UTC.

## Install an app

Drop one unencrypted `.ipa` onto the highlighted “Drop to install” area, choose **Device > Install App…** (⌘O), or
open the file with Carryseed (Finder's Open With, or `open -a build/mac-panel/Carryseed.app X.ipa`).
The panel uploads it to the web panel. The overlay shows installation
progress and the result, also logged to stderr. If the wait times out after 60 seconds, the app
may still install when the guest starts. Encrypted downloads cannot be installed through this file path.

On iPhone and iPad, **Device > Get App from App Store…** opens a separate Mac window for public
search, free-app acquisition, download and installation through an optional Homebrew-installed
IPATOOL-RS. Its CLI must support the `integration-info` protocol and progress events; the IPATOOL-RS
desktop app handles first-time Mac authorization preparation. Carryseed never receives an account
password or authorization export. The window installs only a prepared IPA with a complete
plaintext-verification report.
`CARRYSEED_IPATOOL=/absolute/path/to/ipatool-rs` selects a development CLI build for local
integration tests; ordinary users use the Homebrew installation.

To try it with the iOS SDK installed, run `scripts/build-hello.sh` from the repository root,
drop `build/hello/CarryseedHello.ipa` onto the panel, then open **Carryseed Hello** and tap the button.

## Battery

Open **Carryseed > Settings… > Device** to see the guest’s battery level and charging state.
Release the slider to set the level from 0–100% or toggle **Charging** to change external power.
The web panel saves both settings across restarts.
Display, keyboard input and audio work independently of the web panel.

## One listener on the speaker

The audio link serves one client: a new connection takes the place of the one before
(`kernel/hostlink.cpp`). While mac-panel runs it holds that link, so `tools/panel.py listen`
records silence; quit mac-panel to record.
