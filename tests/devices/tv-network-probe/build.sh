#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")/../../.."

src=tests/devices/tv-network-probe
out=build/tv-network-probe
app="$out/Payload/TVNetworkProbe.app"
mkdir -p "$app"
plutil -lint "$src/Info.plist"
xcrun -sdk appletvos swiftc -parse-as-library -O -target arm64-apple-tvos17.0 \
  "$src/Probe.swift" -o "$app/TVNetworkProbe"
cp "$src/Info.plist" "$app/Info.plist"
codesign -f -s - "$app"
(cd "$out" && rm -f TVNetworkProbe.ipa && zip -qr TVNetworkProbe.ipa Payload)
printf '%s\n' "$out/TVNetworkProbe.ipa"
