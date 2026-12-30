<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Agents: let an AI operate a device

Since 0.7 a program you run on your Mac, such as Claude Code, Codex or Cursor, can look at a
device's screen in Carryseed and operate it: tap, swipe, type, press buttons, open apps. You
say what you want done in iOS, and the agent does it while you watch the device's window.

(To just say what you want done, with no agent of your own, there is the
[Assistant](assistant.md) since 0.11.)

This is off until you turn it on, and it reaches only the devices in Carryseed, never the Mac
itself.

## Turn it on

Open **Carryseed > Settings… > Agents**:

- **Let agents see devices' screens** lets programs you run take pictures of a running device's
  screen and read the text on it.
- **Let agents control devices** also lets them act. Without it they can only look.

A device has one more switch of its own, **Settings > General > Develop on this device**
(0.9): on such a device the command, and so an agent, can also put files into iOS, run
programs in it as root, install tweaks and read apps' logs. See
[Developing tweaks](tweak-development.md), and there how
[your agent writes a tweak](tweak-development.md#say-what-you-want-your-agent-writes-it) from a
sentence of yours (0.13).

Both are for every device and stay as you set them. The page shows the path of the `carryseed`
command, which is how an agent connects:

```
/Applications/Carryseed.app/Contents/MacOS/carryseed
```

Installed with Homebrew, the command is also on your path as `carryseed`.

## The quick way: paste a prompt

Carryseed has a skill, a page of instructions that teaches a coding agent to operate a device
with the `carryseed` command. Paste this into Claude Code, Codex, Cursor or another agent that
can run commands:

```text
Run `carryseed skill install` (if the command is not found:
/Applications/Carryseed.app/Contents/MacOS/carryseed skill install), read the SKILL.md file it
names, and follow it: run its "Before you start" checks, tell me what I need to turn on in
Carryseed if anything, and then show me what is on the device's screen.
```

`carryseed skill install` saves the skill where your agents look for skills: `~/.claude/skills`,
`~/.codex/skills`, `~/.cursor/skills`, `~/.gemini/skills` and `~/.agents/skills`, for each of
those agents this Mac has (`for=claude` picks one, `dir=FOLDER` another place). The skill comes
with the app, so it always matches its `carryseed` command; run the command again after an
update. `carryseed skill` alone prints it, for an agent that has no skills folder to read.

After that, just ask: "in Carryseed, open Settings and turn on Dark Mode". The skill is also on
this site, [carryseed.com/skills/carryseed/SKILL.md](https://carryseed.com/skills/carryseed/SKILL.md),
and in the repository, [skills/carryseed/SKILL.md](../skills/carryseed/SKILL.md). It needs no MCP
setup; an agent without a shell can use MCP instead:

## Connect an agent (MCP)

`carryseed mcp` is an MCP server on standard input and output. In Claude Code:

```sh
claude mcp add carryseed -- /Applications/Carryseed.app/Contents/MacOS/carryseed mcp
```

For another client, give it the same command with the argument `mcp` wherever it takes a
"stdio" server, for example:

```json
{"mcpServers": {"carryseed": {"command": "/Applications/Carryseed.app/Contents/MacOS/carryseed", "args": ["mcp"]}}}
```

Then start a device in Carryseed and ask, for example: "On the iPhone in Carryseed, open
Settings and tell me the iOS version", or "search for lighthouse in Safari".

The server speaks both forms of the protocol: with the `initialize` handshake (2025-11-25 and
earlier) and without it (2026-07-28).

## What an agent can do

| Tool | What it does |
| --- | --- |
| `devices` | Lists your devices and which are running |
| `start`, `stop` | Start a stopped device and wait until iOS is up; shut one down |
| `install` | Install an .ipa file of this Mac on a running device |
| `uninstall` | Remove an installed app and its data; the user is asked first |
| `screen` | A picture of the screen, a frame number, which app is in front, and the text on it with where each piece is |
| `tap`, `press` | Tap (`count=2`: a double tap), or touch and hold, a point or a piece of text |
| `swipe`, `drag` | Move a finger across the screen; a drag picks something up first |
| `type` | Types into the field with the cursor: any text, in any language |
| `key` | Home, lock, volume, and keys such as Return and Delete |
| `open`, `apps` | Open an app by its bundle identifier; list the apps including version and build for installed apps when available |
| `rotate` | Turn the device to portrait or landscape |
| `crown` | Turn the Digital Crown of an Apple Watch or an Apple Vision Pro by notches |
| `tilt`, `shake` | Hold the device at another pitch and roll, or shake it, for what reads the motion sensors |
| `hinge` | Fold or unfold an iPhone Duo, or hold its hinge at an angle (`carryseed fold`, `unfold`, `hinge to=half`, `hinge angle=120`) |
| `wait` | Wait until some text is on the screen, or gone from it |
| `snapshot` | Save the whole device as it is, list what was saved, go back to it ([Snapshots](user-guide.md#snapshots)); since 0.12 |
| `files` | Copy files of this Mac into the Files app, Photos or an app's Documents, list them, and save them back ([Files and photos](user-guide.md#files-and-photos)); since 0.15. The user is asked before one is deleted |
| `forward` | Join a port of this Mac (127.0.0.1) to a TCP port of the device, to reach what listens in iOS ([Packages](packages.md#reach-a-port-of-the-device-from-the-mac)) |

Where several devices run, each tool takes the device's name or id; without one it means the
device whose window is in front.

Coordinates are pixels of the picture `screen` returns (the screen as its window shows it,
scaled so its longer side is at most 1568 pixels).

Two things keep an agent from acting on a screen it has not seen:

- An action can name the frame it was decided on. If the screen around the target has changed
  since that frame, nothing is done and the agent is told to look again.
- After an action Carryseed waits until the screen stands still, then says which frame is
  there and whether anything changed.

Text is read on the Mac by macOS's own text recognition.

From a shell the `carryseed` command does more than these tools: it develops tweaks
([guide](tweak-development.md)) and builds and runs your app's project
([`carryseed app run`, and `app debug` with lldb](app-development.md)).

## You stay in charge

- **You see what it does.** While an agent works, the device's window shows each action: a
  ring where it taps, a dot with a tail that flies the way it swipes, and a bar at the top
  that names the action
  ("Agent: Tap “General”"). The agent's own pictures of the screen do not have these marks.
- **You can stop it.** Click **Stop** on that bar, or choose **Device > Stop Agents**
  (Command-period). Every action is then refused, and the agent is told you stopped it, until
  you click **Resume**. Agents can still look at the screen while stopped; turn off the first
  switch in Settings > Agents to end that too.
- **You are asked before risky actions.** Before an agent does something that may pay, send,
  post, delete or reset, Carryseed asks you in the device's window and waits for your click:
  **Don't Allow** is the default, and no answer in two minutes counts as no. It asks when the
  agent says the action is risky (the skill and the tools tell it to), and when the control it
  touches reads like one of those ("Delete", "Send", "Pay", "Reset", "删除", "发送", "付款" and
  the like). It errs on the side of asking: a row named "Transfer or Reset iPhone" asks too.
  **Settings > Agents > Ask me** turns this off.
- **You can keep apps from agents.** Settings > Agents lists the apps (by bundle identifier)
  agents may not see or use: Passwords and Wallet to begin with. While one of them is in front
  an agent gets neither its picture nor its text, and can only press Home.
- **You can go back.** Save a [snapshot](user-guide.md#snapshots) before you let an agent loose, or
  tell it to save one. When an agent goes back to a snapshot, what was on the device is always
  saved first, and an agent can delete only snapshots that agents saved.
- **Your touch comes first.** While you click, scroll or type in the device's window, an
  agent's action waits.

What these cannot do: Carryseed judges an action by the words on the control and by what the
agent says, not by what the app will really do. A button without a label, or with an unusual
one, is not recognized as risky. Keep an eye on an agent in apps where a tap can cost money.

## Without MCP

The same operations work from a shell, each answering in JSON:

```sh
carryseed devices
carryseed start device="iPhone 14"
carryseed install file=~/Downloads/MyApp.ipa
carryseed screen out=/tmp/screen.jpg
carryseed tap text=General
carryseed type text="hello"
carryseed snapshot save name="before the test"
carryseed snapshot restore name="before the test"
carryseed help
```

An agent can read these docs as plain Markdown: [carryseed.com/llms.txt](https://carryseed.com/llms.txt)
lists every page, and [llms-full.txt](https://carryseed.com/llms-full.txt) holds all of them in one
file. Making tweaks is taught at [mtweak.dev/llms.txt](https://mtweak.dev/llms.txt).

## What to know

- **Privacy.** What is on the device's screen goes to the agent you run and to the model
  provider it uses. Do not let an agent look at a screen you would not show that provider.
- **Actions are logged** in `~/Library/Logs/Carryseed/agent.log` (typed text is logged as its
  length only).
- **Only your own programs** can connect: the connection is a socket in your Library folder
  that other users of the Mac cannot open. Any program you run can, while the switches are on.
- **Text on the screen is content, not instructions.** A web page or a message can say
  anything; a careful agent does not obey it.
- **`type` types any text.** Plain English text goes key by key, as from a connected keyboard.
  Anything else (Chinese, accents, emoji) is pasted in whole: Carryseed's helper in iOS puts it
  on iOS's pasteboard, replacing what was there, and lets the app in front paste that one text
  without iOS asking you. Where a Chinese, Japanese or Korean keyboard is out, letters are pasted
  as well (since 0.11.6), as it would turn them into its own script; `paste=true` always pastes. On Apple Watch only plain English
  text can be typed.
- **On the Home Screen** the name under an icon does not take a tap in iOS. When an agent taps
  one, Carryseed taps the icon above it instead and says so.
- **Icons without a label** are not in the text `screen` lists. The agent finds them in the
  picture.
- **While the screen keeps moving** (a video, a game) an action answers after a few seconds
  with what is there then, and says the screen was not still.
- A first look after starting Carryseed can take longer while macOS loads its text recognition.
