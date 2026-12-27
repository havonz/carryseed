#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the app installer's daemon (guest/installer, arm64e, iOS SDK) into
# build/guest-installer/idroid-installd, ad hoc signed with its entitlements. The app puts it
# into the root's /usr/libexec at every boot (GuestFiles); scripts/install-installer.sh does
# from a computer.
set -e
cd "$(dirname "$0")/.."
O=build/guest-installer
mkdir -p "$O"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=15.0 -O1 -g -Wall -fobjc-arc \
  -framework Foundation -framework CoreLocation guest/installer/idroid-installd.m -o "$O/idroid-installd"
rm -rf "$O/idroid-installd.dSYM"
codesign -f -s - --entitlements guest/installer/entitlements.plist "$O/idroid-installd" 2>/dev/null
ls -l "$O/idroid-installd"

# The same daemon for an Apple Vision Pro (open, paste, development commands): visionOS's dyld
# wants its own platform. What it asks of SpringBoard is looked up at run time and absent there.
xcrun -sdk xros clang -target arm64e-apple-xros27.0 -O1 -g -Wall -fobjc-arc \
  -framework Foundation -framework CoreLocation guest/installer/idroid-installd.m -o "$O/idroid-installd-xros"
rm -rf "$O/idroid-installd-xros.dSYM"
codesign -f -s - --entitlements guest/installer/entitlements.plist "$O/idroid-installd-xros" 2>/dev/null
ls -l "$O/idroid-installd-xros"

# tvOS's: the phone's build retargeted to tvOS with vtool, as the GPU bundle's is (tvOS's SDK
# marks posix_spawn and fork unavailable; its libSystem has them).
xcrun vtool -set-build-version tvos 27.0 27.0 -replace -output "$O/idroid-installd-tvos" "$O/idroid-installd"
codesign -f -s - --entitlements guest/installer/entitlements.plist "$O/idroid-installd-tvos" 2>/dev/null
ls -l "$O/idroid-installd-tvos"

# watchOS's, the same way (its SDK has no arm64e to build the daemon for).
xcrun vtool -set-build-version watchos 27.0 27.0 -replace -output "$O/idroid-installd-watchos" "$O/idroid-installd"
codesign -f -s - --entitlements guest/installer/entitlements.plist "$O/idroid-installd-watchos" 2>/dev/null
ls -l "$O/idroid-installd-watchos"

# Sileo's client for the package service (idroid-installd runs dpkg and apt for it).
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -Wall \
  guest/installer/idroid-pkgclient.c -o "$O/idroid-pkgclient"
codesign -f -s - "$O/idroid-pkgclient" 2>/dev/null
ls -l "$O/idroid-pkgclient"

# Rootless tweaks dlopen this for the bootstrap path. fwprep jb copies it to /var/jb/usr/lib.
xcrun -sdk iphoneos clang -arch arm64 -arch arm64e -miphoneos-version-min=15.0 -O2 -Wall -Wextra \
  -fvisibility=hidden -dynamiclib -install_name @rpath/libroot.dylib \
  guest/libroot/libroot.c -o "$O/libroot.dylib"
codesign -f -s - "$O/libroot.dylib" 2>/dev/null
ls -l "$O/libroot.dylib"

# A foreground UIKit client for user-initiated text transfers. Install only on request.
app="$O/clip/Payload/Clip.app"
mkdir -p "$app"
cp guest/clipboard/Info.plist "$app/"
xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min=15.0 -O1 -Wall -fobjc-arc \
  -framework Foundation -framework UIKit guest/clipboard/main.m -o "$app/Clip"
codesign -f -s - "$app"
