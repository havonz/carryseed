#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds Carryseed.app, signs it with a Developer ID, has Apple notarize it and staples the
# ticket, then zips it for a GitHub release and the Homebrew cask:
#   build/mac-panel/Carryseed-VERSION-macos.zip (and its sha256 on the last line).
# Needs, in the environment: APPLE_ID, APPLE_SPECIFIC_PASSWORD (an app-specific password) and
# APPLE_TEAM_ID. SIGN_IDENTITY overrides the identity (default: the team's Developer ID
# Application certificate in the keychain). NOTARIZE=0 skips notarization.
set -eu

. "$(dirname -- "$0")/build-profile.sh"
app="$bundle"

: "${APPLE_TEAM_ID:?set APPLE_TEAM_ID}"
identity=${SIGN_IDENTITY:-"Developer ID Application"}
if [ "$identity" = "Developer ID Application" ]; then
    identity=$(security find-identity -v -p codesigning |
        sed -n "s/.*\"\(Developer ID Application: .*($APPLE_TEAM_ID)\)\"/\1/p" | head -n 1)
    [ -n "$identity" ] || { echo "no Developer ID Application identity for $APPLE_TEAM_ID" >&2; exit 1; }
fi

GPU_SIGN_IDENTITY="$identity" "$source_dir/build.sh"
version=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$app/Contents/Info.plist")
zip="$output_dir/$bundle_name-$version-macos.zip"

# The `carryseed` command first: a program of its own inside the bundle, with no entitlements.
codesign --force --options runtime --timestamp --sign "$identity" "$app/Contents/MacOS/carryseed"
codesign --force --options runtime --entitlements "$source_dir/Carryseed.entitlements" --timestamp --sign "$identity" "$app"
codesign --verify --strict --deep "$app"

rm -f "$zip"
ditto -c -k --keepParent "$app" "$zip"
if [ "${NOTARIZE:-1}" != 0 ]; then
    : "${APPLE_ID:?set APPLE_ID}" "${APPLE_SPECIFIC_PASSWORD:?set APPLE_SPECIFIC_PASSWORD}"
    xcrun notarytool submit "$zip" --apple-id "$APPLE_ID" --password "$APPLE_SPECIFIC_PASSWORD" \
        --team-id "$APPLE_TEAM_ID" --wait
    xcrun stapler staple "$app"
    spctl --assess --type execute --verbose=2 "$app"
    rm -f "$zip"
    ditto -c -k --keepParent "$app" "$zip"
fi
echo "$zip"
shasum -a 256 "$zip" | cut -d ' ' -f 1
