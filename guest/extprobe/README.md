<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# extprobe

An app with a WidgetKit extension, to check what installed apps rely on beyond the app
itself: the extension is registered and its widget offered in the widget gallery, the app
and the extension share an App Group container and a keychain access group.

`scripts/build-extprobe.sh` builds `build/extprobe/CarryseedExtProbe.ipa`, ad-hoc signed
with the entitlements a development signature would carry (`entitlements.plist`; installd
keeps the signature of a signed IPA). Open the app: it writes `app.txt` into the group
container and a keychain item, and shows what worked. Then add the "Extension Probe" widget:
it shows whether it found both, and writes `widget.txt` into the group container.

For the cold-start check, shut down the device after “group: written”, restart it,
and open the app again without reinstalling. Expect “prior write: found” and
“group: written”. A newly created empty group does not pass this check.
