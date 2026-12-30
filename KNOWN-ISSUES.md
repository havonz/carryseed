# Known issues

## Carryseed on the Mac

### Third-party app compatibility checks (December 2026)

Opening an app is not a guarantee that its account, network service or hardware features
work. The following issues remain in the compatibility sample:

- **台球游戏 — 真实模拟台球对抗单机小游戏** (`com.jc.billiardsforhegemony`): an older SDK
  requested the missing private `_LSDefaults` key `securePeferencesFileURL` and terminated
  with `NSUnknownKeyException` in the 0.17.5 baseline. The final candidate still crashes
  with a clean app state; state preserved after diagnosis can instead remain loading.
  A playable game is unverified.
  A diagnostic-only missing-value stub also left it loading and is not shipped.
- **同城租房** (`com.NuanuanTC.app`): its `api.nuanuan.net` and `apis.nuanuan.net` services
  time out in both native macOS URLSession and the guest. The loading screen remains.
- **古诗词云** (`cc.gushiyun.shici`): its bundled service hostname
  `cysz.hopethink.com` returns NXDOMAIN, including through public DNS. The content list
  remains empty. This requires the vendor's service or DNS to recover.
- **简单点外卖** (`com.jdd.E-GetS.User`): the startup crash is addressed and the language
  page opens, but it can report "No network". Ordering and account flows are unverified.

These observations are specific to the sampled app versions and test date. Generic
HTTPS connectivity succeeds on the same guest. Do not interpret these vendor failures
as proof that all networking is broken, or mark a splash/loading page as a passing test.


Carryseed draws iOS with Metal on the Mac's GPU (since 0.2.1 the only way; there is no CPU
renderer any more). Since 0.3.0 iOS's Metal calls run on the Mac's Metal directly; before, they
were translated to Vulkan and back to Metal (metal2vulkan and KosmicKrisp). Since 0.3.1 that is
the only path: the Vulkan one and its libraries are gone from the app. Every app below was opened
again on 0.4.0: all 49 open, none crashes, and none takes the Home Screen down (before 0.2.9,
opening Contacts restarted iOS).

**Works** (opens to its normal first screen; what needs an account, a SIM or hardware says so):
App Store (without the optional Apple Account package, opens but says "Cannot Connect"), Books, Calculator, Calendar, Camera (photos from the Mac's camera or a movie; see below),
Clock, Compass (heading from Settings > Device), Contacts, FaceTime (asks for an Apple Account), Feedback, Files, Find My (asks to
sign in), Fitness, Freeform, Games (opens; its service needs an account), Health, Home, Magnifier (no camera), Mail (add an account),
Maps, Messages, Music, News, Notes, Passwords, Phone, Photos, Podcasts, Preview, Reminders, Remote, Safari, Settings, Shortcuts, Stocks, Tips, Translate, TV, Voice Memos, Wallet, Watch,
Weather (no forecasts; see below), iTunes Store.

**Partly**: Field Test (no SIM); Continuity and Xcode Previews (they serve a Mac or Xcode and show an
empty screen on their own).

**The Maps widget's map was black** (and every picture of a map that MapKit's snapshot service
makes: `MKMapSnapshotter` in an app gave a black picture too). Fixed in 0.9.5. The service
draws the map into a surface with the GPU and hands the surface to the process that asked,
which reads its bytes without locking it. On a device the GPU draws into the surface's own
memory; here the GPU's host brought that memory up to date only at a lock, so the reader got
zeros. A surface another process looks up is now brought up to date then. Seen on an iPhone
Duo: a snapshot asked through the service, the widget gallery's preview and a Maps widget put
on the Home Screen draw their maps.

**Search's index was built in a loop of crashes.** From 0.10.15 to 0.10.41 `searchd` crashed again
and again on an iPhone or iPad's first start, and what a program wrote to a file it also had
mapped could read back as zeros near the file's old end. Fixed in 0.10.50.

**Widgets went black on a device used for a while**, and stayed so until it was restarted. A
program that ended did not give back the memory of the pictures it had shown (1 GB is set aside
for them), and once that was full a widget's new picture was black. Several opens and closes of
Maps or Safari with little memory free were enough. Fixed in 0.10.52.

**Safari's page in Settings was blank** on an iPhone or iPad. Fixed in 0.10.40: the page is in a
small part of the firmware (the App cryptex) Carryseed did not install. A device made before gets
it, 9 MB from Apple, the next time it starts with a network.

**After some thousands of programs started in one run, new ones crashed** ("Unable to make memory
port"), until the device was restarted: iOS's log service kept 256 KB for every program that had
ended, because it was not told that the program was gone. Fixed in 0.12.1: a port that had received
a message never reported that nobody could send to it any more, and now it does.

**Journal closed as it opened** on an iPhone 18 Pro and an iPhone Duo. Fixed in 0.12.2: iOS took
the screen for one without wide color, and Journal's pictures exist in wide color alone.

**An `.ipa` dropped on an iPhone Duo's window did nothing**, and Device > Install App… was gray: the
Duo was marked as a model that takes no apps, though its iOS installs them. Fixed in 0.12.2; before
it, `carryseed install file=…` works ([docs/agents.md](docs/agents.md)).

**Apps could not be installed on an Apple Watch, Apple Vision Pro, Apple TV or HomeView**, nor
packages and tweaks on an iPhone 18 Pro, though all of it works there: nobody had tried, and the
table said no. Fixed in 0.12.3. One list of checks now runs on every model before a release
([tests/devices](tests/devices/README.md)). Tried with small apps made for it, not with others'.

**Every app closed at once on an Apple Vision Pro** after some twenty of them had been opened.
Fixed in 0.12.2: the display server asked for a drawing the Mac's Metal refuses, and ended.

**Podcasts closed as it opened on an Apple Watch, Alarms did not open and Timers often neither.**
Fixed in 0.12.4: Podcasts asks for the name of the watch's chip, which was missing, and the watch's
clock service waited for the first sync with an iPhone, which there is none of.

**An iPhone 14 made or duplicated with 0.12.5 or 0.13.0 did not start a second time** ("Disk
contains , expected iPhone14,7"). Fixed in 0.13.1, which starts such a device again with
everything on it.

**Weather shows no forecasts.** It opens and draws its sky, but the app and its widget say
"Weather Unavailable": every request to Apple's weather service is signed with FairPlay ("Mescal"),
which needs the phone's own hardware, and Carryseed does not imitate it. (Before 0.2.2, opening it
restarted the Home Screen: iOS's display server could not build its screen blend into a wide-color
two-plane surface.)

Measure and Apple Vision Pro open; Measure has no camera depth to measure with.

**Apps you install** (unencrypted `.ipa`): Aidoku, Delta, UTM Remote and ScriptWidget open and
work (checked on 0.2.4). On 0.2.9 these open to their first screen: WeChat, QQ, Weibo,
Xiaohongshu, X, Reddit, Obsidian, Goodnotes, Runestone, One Markdown, Remoboard, the game
Foxwick and World Clock. Flutter apps work (Weibo and World Clock are built with it).
In a later iPhone Duo test, App Store installs of ScriptWidget 27.2.11 and Runestone 1.6.2
completed with full plaintext verification and appeared on the Home Screen. ScriptWidget
showed "Library Unavailable" and crashed; its guest log reported an invalid persona for its
App Group container. Runestone remained on a blank first screen. The tested versions have
not passed app runtime acceptance; the older ScriptWidget result above is version-specific.
An App Store install of iVim 2.55 completed the same verification and opened its Vim buffer
on iPhone Duo after the notification prompt was dismissed. Editor input was not verified.
App extensions work: widgets from installed apps appear in the widget gallery and on the Home
Screen (Weibo's, for one), and an app shares its App Group container and keychain access group
with its extensions. They keep the entitlements of a signed `.ipa`; an unsigned one gets only
its own keychain access group, so it has no App Group. Before 0.2.9,
QQ crashed at launch (the strings iOS puts above a new process's stack were laid out unlike
XNU's), Goodnotes stopped at launch (`os_proc_available_memory()` failed), and a slow GPU
reply could freeze the web panel and every other link to iOS for minutes. OpenGL ES works since
0.2.3 (before it, an app that makes an `EAGLContext`, such as Delta, crashed at launch). Before
0.2.4, a web view could now and then stay black (seen in ScriptWidget's code editor): the process
drawing it had failed to reach the Mac's GPU.

Also known:

- Camera: preview and photos come from the Mac's camera or a movie (Settings > Device > Camera),
  one 1280 × 720 picture for the front and back cameras. Recordings are encoded by the Mac and
  play in Photos (since 0.3.1; before, the camera service often took iOS's software encoder,
  which crashed, and nothing was saved).
- Little motion: iOS sees a phone held still, tilted up a little. Compass follows the heading set
  in Settings > Device. Since 0.6.0 Device > Rotate Left / Right turns it to landscape, and apps
  with a landscape layout turn with it; the Home Screen stays upright, as on this iPhone. There is
  no shake by hand; since 0.9.2 `carryseed tilt pitch=60 roll=20` holds the phone another way
  and `carryseed shake` shakes it, for apps and tweaks that read CoreMotion.
- Since 0.6.0 apps in the background are closed when memory runs low, as on an iPhone: an app
  you go back to may start again. Before, every app opened stayed in memory, and after a few
  dozen Safari could no longer load pages.
- Until 0.15 the Files app, and any other program that watches a folder (FSEvents), did not hear of files
  that another program made or changed: they came up when it looked again.
- Wi-Fi (since 0.16) is on and joined to one network, "Carryseed", which is the Mac's own connection:
  no radio is emulated, so there are no other networks to find or join, it always has full strength,
  and its speed and kind (Wi-Fi 5) are made up. Turned off, in Settings, Control Center or by Airplane
  Mode, iOS is offline until it is turned on again, also after a restart. Control Center's button
  leaves the network and, pressed again, joins it (until 0.16.1 it did not join again; Airplane Mode
  on and off did). Auto-Join is iOS's own, with one exception: when Wi-Fi itself goes on, or the
  device starts, it joins whatever Auto-Join says. A forgotten network is joined again with a tap.
  There is no password, so Settings calls the network unsecured; what matters is how your Mac is
  connected. Until 0.16.1 iOS's Bluetooth service, which has no chip here, ended and was started
  again when Airplane Mode was switched. Before 0.16 Settings showed Wi-Fi as off, and apps that ask
  the Wi-Fi service itself (Remote) said to turn it on, though the network worked.
- Until 0.16.2 one lost DNS packet could make a name unknown to iOS for about a minute, though the
  network was fine: apps said they were offline.
- Until 0.16.3 iOS's network path said that the network had no DNS (`NWPath.supportsDNS`), and a
  program that asks for it could take the device to be offline.
- Until 0.16.3 a name looked up while the Mac's own network was away for a moment stayed unknown in
  iOS for up to a minute after it was back.
- The small map in the "Allow … to use your location?" prompt draws. Before 0.6.1 it was black
  everywhere, and until 0.10.35 on an iPhone Duo's outer screen: there iOS gave the map a display
  plane of its own, under a hole in the rest of the picture, and Carryseed shows one plane.
- Maps' Satellite view shows its imagery since 0.10.34. Before, it was dark, with only the
  labels: its tiles are HEVC pictures the Mac did not decode for iOS, sampled in a format the
  Mac's GPU host refused, and found through arrays in an argument buffer that kept only their
  first element and a residency set the host never heard of.
- Before 0.6.2, when iOS restarted its location service (it does under memory pressure), iOS
  lost the position the Mac app gives it until the next start of iOS; the location prompt's
  map then had no dot. Since 0.6.2 the position is given again to each new location service.
- Before 0.6.1 Fitness stayed black at launch: it waited on Health's store and its own
  content service, which Carryseed had turned off. Health uses the same store.
- Since 0.6.3 you can run several iPhones at once (Window > Devices). Devices made
  or duplicated since 0.12.5 have a serial number, UDID and network addresses of their own; ones
  made before keep those of their model, the same on each. Each running
  iPhone takes its own memory (its setting, 8 GB on a Mac with 16 GB or more, plus 2 GB for
  graphics), so two at the default settings need about 20 GB.
- An Apple Watch (since 0.6.4) runs on its own: it is not paired with an iPhone, so apps that
  need the phone (Messages, Phone, syncing) have nothing to talk to, and it has no heart,
  motion or wrist sensors. Its screen is composited on the CPU (its apps still draw on the
  GPU), as upstream iDroid does; with the compositor on the GPU the face never shows. Agents open
  its apps with `open` since 0.11.7. Alarms, Timers and Podcasts open since 0.12.4. Until 0.16 it had
  no network: nothing on it could look up a name.
- An Apple Vision Pro (since 0.10.20, from pull request #14) shows visionOS's Home View, and
  apps open from it as windows in front of a black room, with no cameras or eyes and hands to
  track: the Mac's pointer stands in for your eyes (hovering lights an icon) and a click for a
  pinch. Since 0.10.21 visionOS reaches the network (Safari loads pages), and agents drive it
  as they do an iPhone: `open`, `tap`, `swipe` and `type` (any text) work, and so do Paste and
  the development commands (`exec`, `push`, `pull`); before, it had none of these, as iDroid's
  helpers in iOS (the DNS stand-in and the installer) were built for iOS alone. Mindfulness's
  Get Started, which did not react without the network, starts a session. Until 0.10.31
  `makod` aborted at launch (it finds none of the headset's hardware it drives) and was
  started again about every ten seconds, each time leaving a crash report; it is now off, as
  `realitycamerad` is. Apps can be installed since
  0.12.3 (visionOS, iPhone and iPad ones); an iPhone app opened right after its install now and
  then shows no window until it is opened again. Still: it has no packages or tweaks; it is tried on an M6
  only so far; and the lights among its Environments
  (Morning Light, the Seasons) show nothing: they tint the room around you, and there is no
  picture of one here. The places (White Sands, Mount Hood and the others) open since 0.10.36, as
  does the Digital Crown: see
  [Environments on the Apple Vision Pro](docs/vision-environments.md). Until
  0.10.50 Safari there now and then drew a dark rectangle behind a button or a text (on apple.com's
  front page in about four loads of ten).
- An Apple TV 4K (since 0.10.29) runs tvOS 27.3, a newer build than the other models' 27.2.1,
  from the update Apple's servers give an Apple TV (there is no restore image to download):
  its first start downloads about 5 GB and unpacks it with the help of the Mac (macOS 27's
  decoder for the update's compression). It has no remote, so the Mac's keyboard is one
  (arrows, Return, Escape for Back), the toolbar's Home is the remote's TV button, and Device
  has Play/Pause, App Switcher and Control Center. Before 0.10.32 agents' `open` and the
  development commands (`exec`, `push`, `pull`) did nothing on it (the helpers had no tvOS builds), and Home opened the
  Apple TV app (tvOS's TV Button setting; Home Screen is now the default). Apps that need an
  Apple Account or Apple's services (Apple TV, Music, Arcade, Fitness, App Store, Computers)
  stop at their welcome or sign-in screen or say they cannot connect. It has
  no Apple Account, App Store, packages or tweaks (apps can be installed since 0.12.3), no HDMI television's
  settings (Match Frame Rate and the like do nothing), and it is tried on an M6 only so far.
  On a fresh tvOS 27.3 device with Carryseed 0.16.6, Settings showed the Carryseed Wi-Fi network
  and an IPv4 address, and a small tvOS app fetched Apple's public connectivity page over HTTPS
  with HTTP 200, including after a cold restart. The Apple TV app still said to check the Internet
  connection before sign-in; that message alone does not show that the device's network is offline.
  Until 0.10.35 Photos' and Podcasts' tiles on the Home Screen were black while they had the
  focus: tvOS draws those two live, with a part of iOS that Carryseed kept off the GPU.
  Until 0.10.39 trailers and other streamed video did not start (the Apple TV app showed their
  posters), and until 0.10.41 it had no sound.
  Before 0.10.34 the tall posters of most rows in the Apple TV app were blank: a HEIC image of
  one picture, or with an alpha, did not decode (nor did it on the other models). The app keeps
  the pictures it made, so a poster it kept blank before the update may stay so until the app
  lets go of it.
- An Apple HomeView (since 0.10.38) is the tabletop one with its software 27.3. All 17 of its
  apps open; it belongs to nobody, so FaceTime, Messages, Find My and Reminders stop at "Recognition
  Required" (it finds no profiles), Home and Intercom look for a home and go back to the clock,
  Weather shows no forecasts, Podcasts and Music say they cannot connect, and Siri answers nothing.
  Safari loads pages; Calendar, Timers, Alarms, World Clock, Settings and Soundscapes work. Until
  0.10.41 only timers and alarms were heard: Soundscapes was silent, and a video in Safari stayed
  on its first picture. It has no
  Apple Account, packages or tweaks (tvOS apps can be installed since 0.12.3), and is tried on an M6 only so far.
- An iPhone Duo (since 0.6.6) folds and unfolds since 0.8.5 (Device > Unfold, or the button at
  the top of its window): the hinge, the inner screen and its touches are there, and the
  window takes the shape of the screen in use. Since 0.8.7 the hinge also stays anywhere in
  between (Device > Hinge, or the slider under the toolbar's Hinge button), and the window
  shows the phone as far open as the hinge is: the inner screen folded about its crease, or
  the outer one with the other half beside it. Under 30 degrees is shut. Part open, iOS
  chooses the screen itself, and the window and agents follow it: opened slowly from shut it
  keeps the outer screen to about 150 degrees, opened quickly it takes the inner one sooner,
  and shut from flat it keeps the inner one down to about 30. An app that lays itself out
  for a half open phone has not been seen to (the Home Screen and the apps tried draw as
  they do flat). Until 0.10.37 some widgets of the inner Home Screen were blank after a fold and an
  unfold, until an app was opened and left. Until 0.8.11 the window went black in turns with the
  picture while the hinge was part open (iOS switches the panel it is not using on and off
  there, and each time was taken for the panel in use). Unfolding still shows black for a
  moment between the two screens: iOS fades the outer one out before it draws the inner one.
  Until 0.10.35 the outer screen's picture now and then showed sideways for a frame or two as the
  phone shut, and the inner screen was drawn at the outer one's resolution. It turns to landscape since 0.12.4, on both screens. The browser's panel shows the inner
  screen on its side. A Duo set up before 0.8.5 gets all of this the next time it starts. Its
  camera works on the outer screen (since 0.8.6: preview, photos, recordings, the back camera
  and the one above the outer screen as the front camera), and unfolded since 0.10.35 (its
  preview was black: iOS was told of hardware that compresses the camera's pictures).
  From 0.6.6 to 0.8.1 its Home Screen's icons and pages, the Lock Screen's swipe and iOS's own
  questions ("Allow … to use your location?") took no touch, while apps and widgets did: with
  no hinge to read, iOS took neither screen for the one in use and kept a window of its own
  over the outer one. Fixed in 0.8.2 by telling iOS the phone is closed, and since 0.8.5 by
  the hinge itself.
- An iPad is an iPad mini (6th generation, since 0.6.7) or an iPad Air 11-inch (M4, since 0.6.11),
  Wi-Fi only. They take packages and tweaks since 0.9.3 (tried on the iPad mini; not
  yet on the iPad Air).
- Packages (since 0.4, [guide](docs/packages.md)): since 0.10.0 a first setup installs Irisin as the
  package manager; a device set up before keeps Sileo. Sileo can be installed beside Irisin, as a
  package ([guide](docs/packages.md#sileo-on-a-new-device); tried on RootHide in 0.10.13, where its
  web links answer "Invalid URL" and a source is added by hand). Since 0.10.0 too, on every device with
  packages: their LaunchDaemons are loaded at each start of iOS (not jobs marked Disabled, nor
  the bootstrap's `shshd`), their `launchctl` is the real one except for restarts (before, it did
  nothing), and their apps run in place from the packages' `Applications`. `irisin-cli`, Irisin's
  command, does not find the app's catalogue: apps from packages have a data container of their
  own here, and the command looks in `/var/mobile/Documents`; use the app, or `apt` and `dpkg`
  through `carryseed exec`. A package's app opened within a few seconds of being installed still
  runs from a copy, and Irisin in that state says "You can browse, but not install": close it and
  open it again. Until 0.16.6 Irisin warned after it installed an app that it was "Unable to add"
  the app to the Home Screen; the app was there all the same. On RootHide it still does, until
  Irisin has [owngoal-dev/icli#35](https://github.com/owngoal-dev/icli/pull/35). A device
  whose packages were set up before 0.16.6 has an Irisin (5.1.11) that warns too: update Irisin in
  Irisin. Of the other
  OwnGoal apps, Xrash, Fila and Inspector were tried (they install and open, rootless and
  RootHide; Inspector lists every process since 0.10.4, and a process's threads and open files
  since 0.10.14, where another process's thread names end at 15 characters), Apelin builds a
  tweak since 0.10.1 and its widget shows (looked at in 0.10.14), and
  Irisin often ended at its first launch after a start of the device, until 0.10.8.
  iGhostVT, which stayed at "Connecting…", opens a shell since 0.10.3 (and `tty` in it names
  the terminal since 0.10.6). The extensions of apps from packages (widgets, Live Activities) run since 0.10.5:
  before, each ended as it started ("Invalid bundle record for current process").
- The assistant (since 0.11, [docs/assistant.md](docs/assistant.md)) is a beta. It needs a ChatGPT plan with Codex and
  gets things wrong at times. In 0.11.7 all 27 kinds of task tried were done on an iPhone 18 Pro, an
  iPad Air and an unfolded iPhone Duo, though not each at the first try: half of the simple ones
  within 8 seconds, half of the harder ones within 11 to 19; long pages are slow to search. Its
  voice goes through an interface of Codex that OpenAI calls experimental, and calls itself ChatGPT
  when asked who it is. It was tried with synthesized speech, English and Mandarin. An Apple Watch
  does not have it: about two tasks in three got done there.
- An agent (since 0.7, [docs/agents.md](docs/agents.md)): what it types in a language other than
  plain English is pasted, which replaces what was on iOS's pasteboard (since 0.8; before, such
  text could not be typed), and on Apple Watch only plain English text can be typed. Carryseed
  asks you before an agent's action that looks risky (since 0.8) by the words on the control and
  by what the agent says of it: a control without a label, or with an unusual one, is not
  recognized. Tried on an iPhone 14, an iPad Air and an iPhone Duo (0.8.1): a watch was not.
  Text on the screen is read by macOS's text recognition: Chinese, Japanese and English read
  well, also mixed in one line (since 0.7.1); a line that mixes Korean with another script, and
  single letters such as keyboard keys, are often misread.
- While iOS asks a question of its own ("Allow “Maps” to use your location?"), the Home button
  and the swipe up from the bottom edge do nothing until it is answered, on an iPhone and an iPad alike
  (not compared with a real device): tap one of its buttons. (Until 0.8.2 this was listed as an iPad taking no input while Maps is
  in front: it was Maps's location question, which the taps had missed.)
- Carryseed tells you of a newer version but does not install it: update with Homebrew or by
  replacing the app (the user guide, "Update Carryseed").
- Carryseed starts again the devices that were running when it quit (a single device too, since
  0.8.10). Until 0.8.14 it did not when it was opened within a few seconds of quitting (their
  virtual machines were still shutting down); since 0.8.15 a start waits for that, up to 30
  seconds.
- Copy on the Mac, paste in iOS (since 0.8.15, from #8): text and pictures, with Command-V or
  Paste in the device controls. The other way since 0.12.2: what you copy in iOS is on the Mac's clipboard
  after Command-C, or once you go to another window. Files go by drag and drop instead (since 0.15). Not on
  Apple Watch, Apple TV or HomeView.
- Ports (since 0.10.2): what listens in iOS is reached from the Mac only through
  `carryseed forward` ([guide](docs/packages.md#reach-a-port-of-the-device-from-the-mac)), TCP
  only, until the device stops; there is no window for it yet. The OpenSSH package's server
  answers on port 22 since 0.10.10 (launchd's start per connection gave it no connection
  before), and a login with a key, `scp` and `sftp` work. Until 0.10.13 a command given to `ssh`
  often printed its output and then the session stayed open (`pselect` did not apply its signal
  mask, so sshd never heard its child end).
- Developing tweaks (since 0.9, [guide](docs/tweak-development.md)): tried on an iPhone Duo, an
  iPhone 14 and (since 0.9.3) an iPad mini with rootless packages on a Mac with an M6. Not tried: a real Theos project (a package made
  with `dpkg-deb` was), RootHide (`tweak setup` refuses it; install
  packages in the package manager there). lldb joins a program since 0.14.1
  (`carryseed debug`; no watchpoints). Since 0.9.11 a program that dies of a fault or an abort leaves a crash
  report in iOS's own folder and format (`carryseed crash show`), written by Carryseed's kernel
  stand-in and not by iOS's crash reporter: it has no symbol names, thread names or queues, and
  a program that another one ends with a signal leaves none, nor (since 0.10.15, as on a
  phone, whose crash reporter has stopped by then) one that dies while iOS shuts down. Since
  0.10.7 a task's own Mach exception handler (`task_set_exception_ports`) is sent its faults
  and can let the thread go on, and since 0.10.9 a thread's own handlers too. Since 0.10.16 a
  fault no Mach handler takes becomes a signal (`SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGTRAP`) for the
  program's own handler, as on a phone (crash-reporting SDKs and some runtimes rely on it); a
  fault whose signal is blocked or ignored ends the program with a report, where a phone would
  take the fault again for ever. Before 0.9.11 there was no report,
  and a crash's reason came only from what SpringBoard printed. `tweak install` watches SpringBoard
  only; a tweak that crashes an app is yours to remove. Before 0.9.4, after a tweak that
  crashed SpringBoard was taken out, the device could stay in safe mode (the request to
  restart was sent while SpringBoard was still starting), and the next tweak installed was
  then called crashed too and taken out. Still so: iOS restarts itself when SpringBoard
  crashes three times in about a minute (seen once with two crashing tweaks in a row; another
  time SpringBoard only took longer to come back), and before 0.9.12 a device whose iOS restarted stopped and had to be
  started again (since 0.9.4 the tweak is not in it any more either way). Since 0.9.12 the device starts again by
  itself, as a phone does (at most three times in five minutes), and iOS's own Power Off shows it as stopped, not as failed. Before 0.9.3, installing a package
  again whose filter file had the same date and size restarted nothing, and `tweak remove`
  on a package's tweak deleted its files and left the package's record. Of what `os_log`
  writes, only `NSLog`'s lines are in `carryseed log` since 0.9.2 (0.9.0 and 0.9.1 set
  `OS_ACTIVITY_DT_MODE` to have all of it, and that hung SpringBoard with a tweak that starts
  CoreMotion in its constructor, Graviboard 0.1.4 for one). Until 0.12.4
  the raw accelerometer and gyro of an iPhone Duo gave no samples. A device with **Develop on this
  device** on logs more (SpringBoard's and apps' output goes to files in the device, cut at
  8 MB each) and anything on the Mac that can run the `carryseed` command, with agents let
  control devices, is root inside that iOS. The iPhone Duo can have packages since 0.9.
- Notifications: an alert of iOS's own that is due while the device runs appears (a timer in
  Clock, tested on an iPhone 14 in 0.8.15). Notifications that an app's server sends (push)
  need Apple's push service and were not tested; with no Apple Account, expect none.
- Fixed in 0.8.9, by report: on a Mac with an M1, M1 Pro or M1 Max, iOS started (its sounds
  played) and the window stayed black, from 0.3 to 0.8.8 (#6). iOS's GPU memory was put at
  GPU addresses that Macs with the M6 accept and those with an M1 refuse, so nothing it drew
  was carried out. Carryseed now asks the Mac's Metal as it starts and uses a range both
  accept where the first is refused. That range was checked on an M6 (forced with
  `CARRYSEED_GPU_LOW_ADDRESSES=1`) and, in 0.6 builds, by three people on M1 Macs; 0.8.9
  itself was not run on an M1 before release. The M2 to M5 were not measured: they keep the
  range they had unless their Metal refuses it too.
- Fixed in 0.8.8: the iPads had no camera from 0.6.11 to 0.8.7 (Camera opened with a black
  preview). From 0.6.7 to 0.6.10 opening Camera on the iPad mini sent it back to the Lock
  Screen: the capture service's OpenGL ES shaders reach the Mac as libraries its Metal
  compiler crashes on (macOS 27.2: their bitcode names no `air.version`), and every compile
  in flight failed with it, iOS's display server's too. 0.6.11 took the camera off the iPads
  for that; since 0.8.6 such a library is refused before the Mac's compiler sees it, and
  0.8.8 gives the iPads their camera back. The capture service still stops once while an
  iPad starts and is started again by iOS before Camera can be opened. Seen once and not again: in
  the session right after an iPad mini's first start, the preview went black after a switch to
  the front camera (photos and recordings still saved); restarting the iPad cleared it.
- The iPhone 18 Pro (since 0.6.10) and iPhone Duo are built for processors with the CSSC
  extension (an M5 or later). Up to 0.10.27 other Macs could not run them; since 0.10.28 the
  system's libraries get a branch to older instructions in place of each CSSC one (some 680,000,
  made at the first start on such a Mac), and ikernel works out any other. Contributors ran the
  Duo on an M1 Max and both on an M4 Pro; the project checked the branches on an M6. Up to 0.8.13 they asked for the PAuth_LR extension too, which
  only the M6 has, and a Mac with an M5 was turned away; since 0.8.14 Carryseed puts plain
  instructions in the place of that extension's and of CPA's (some 26 million in the system's
  libraries), which do the same where pointer signing is off, as it is here. That was checked
  on an M6, which runs the rewritten system like the original; nobody has run it on an M5
  yet, where anything else that chip lacks would show as an app or service stopping with
  "illegal instruction" in the device's log. On an M5 the system's cryptography library is
  slower than on an M6: it checks its own code, so its instructions are done one at a time. Their cameras work since 0.8.6 (this generation's iOS has
  Apple's capture plug-in inside its shared cache, which was loaded in place of Carryseed's;
  one set up before gets the camera the next time it starts). The iPhone Duo
  has packages since 0.9, the iPhone 18 Pro since 0.12.3 (Irisin opens and a tweak loads). Until 0.10.50 the search service crashed
  repeatedly during their first start.
- Since 0.8.12 New Device has a Location for the device's disk, and since 0.8.13 **Move…**
  takes a device you have to another place. Only APFS volumes are taken. A device's settings
  (name, memory, CPUs, packages) and its logs stay on this Mac. Moving to the Trash a device
  whose storage is not connected removes its entry only and leaves its disk where it is.
  Quitting Carryseed during a move's copy leaves the device where it was and a hidden,
  partial folder (`.<id>.moving`) at the place it was going to; moving there again clears it.
  Tried: a folder on the startup volume (made, started, copied, moved there and started), and
  an APFS disk image as the other volume (made, detached, attached again; a disk of 8 GB
  moved there and back with its contents and its holes checked, a move cancelled, and one
  refused for lack of room). Not tried: a physical external disk, an iOS disk moved to
  another volume and started (the Mac used had no room for the copy), the Trash for a device
  kept on another volume, and the message for a volume that is not APFS (such a folder
  remembered from before is not offered, which is the same check).
- Since 0.8.3 the iPhone 14 Plus and iPhone 18 Pro Max (both added in 0.6.10) are no longer
  offered in New Device, to keep the list to models that are tried before each release: iPhone
  14, iPhone 18 Pro, iPhone Duo, iPad mini, iPad Air and Apple Watch Series 9. A device of
  either model that you already have keeps starting, as it is: fixes are no longer tried on it
  (on the iPhone 18 Pro Max the GPS service crashes about fifteen times at each start and then
  stays down).
- Before 0.6.9 a non-English keyboard froze after a few letters (Russian at the third) until iOS
  was restarted, and a system app deleted from the Home Screen (TV, for one) came back at the next
  start. Both are fixed in 0.6.9, with other fixes taken from upstream iDroid. On its first start
  with 0.6.9 a device moves its removable system apps once, to where iOS can delete them.
- There is no GPS: iOS gets its position from the Mac app (this Mac's location, or one you
  type in Settings > Device), as a simulated location. It does not move unless the Mac does.
- Apple Account sign-in is not built in. With the separate, optional
  [`moderntweaks/iauth`](https://github.com/moderntweaks/iauth) package, sign-in and App Store
  Today/Search browsing worked on a RootHide iPhone Duo in 0.16.7. App Store downloads and
  purchases, iCloud sync, FaceTime and iMessage have not been verified; see
  [platform checks](docs/apple-auth-platforms.md).
- Encrypted App Store apps do not run through the ordinary `.ipa` installer. Since 0.2.9 Carryseed
  says so and does not install them. The optional Mac-side App Store window can prepare a free
  iPhone or iPad app with IPATOOL-RS and installs it only after plaintext verification. During 0.17.1 testing,
  iVim 2.55 installed and launched on iPhone 14, iPhone Duo and iPad mini, including after a
  reboot. Reinstalling the same version on Duo preserved a test document. This does not cover
  upgrades between different Store versions or downloads inside the guest App Store.

## How to report

[Open an issue](https://github.com/everettjf/carryseed/issues) with the Mac's chip and macOS
version, the device model, what you did, and the relevant part of
`~/Library/Logs/Carryseed/<UUID>/vm.log` and `gpu-host.log` (`vm.previous.log` is the boot before).
Look through a log before you post it: it can name your apps.
