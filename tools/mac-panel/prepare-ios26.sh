#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The new IPSW needs a different download plan, first-boot preparation and
# package metadata. Leave the VM kernel, ikernel and graphics stack in place.
set -eu
. "$(dirname -- "$0")/build-profile.sh"
[ "$ios" = 26 ] || { echo "Use CARRYSEED_IOS=26 tools/mac-panel/build.sh." >&2; exit 1; }
app="$bundle/Contents"
helper="$output_dir/idroid-installd"
xcrun --sdk iphoneos clang -arch arm64e -miphoneos-version-min=26.0 -O1 -Wall -fobjc-arc \
    -framework Foundation -framework CoreLocation "$repo_dir/guest/installer/idroid-installd.m" -o "$helper"
codesign -f -s - --entitlements "$repo_dir/guest/installer/entitlements.plist" "$helper"
docker run --rm --platform linux/arm64 \
    -v "$repo_dir/tools/fwprep:/src:ro" -v "$app/Resources/vm:/images" -v "$helper:/installer:ro" \
    -v "$app/Resources/devices.json:/table.json:ro" \
    -w /tmp/build golang:1.26-bookworm sh -eu -c '
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends patch zlib1g-dev e2fsprogs
    cp -R /src/. .
    cp /table.json devices.json
    ./with-apfs.sh test ./...
    CGO_ENABLED=1 ./with-apfs.sh build -trimpath -ldflags="-s -w" -o /tmp/fwprep .
    debugfs -R "dump /usr/local/bin/ikernel /tmp/stock" /images/rootfs.img
    debugfs -w -f - /images/rootfs.img <<EOF
rm /usr/local/bin/fwprep
write /tmp/fwprep /usr/local/bin/fwprep
set_inode_field /usr/local/bin/fwprep mode 0100755
rm /opt/idroid/devices.json
write /table.json /opt/idroid/devices.json
set_inode_field /opt/idroid/devices.json mode 0100644
rm /opt/idroid/guest/idroid-installd
write /installer /opt/idroid/guest/idroid-installd
set_inode_field /opt/idroid/guest/idroid-installd mode 0100755
dump /opt/idroid/guest/idroid-installd /tmp/guest-installer
dump /usr/local/bin/ikernel /tmp/kernel
dump /usr/local/bin/fwprep /tmp/guest-fwprep
dump /opt/idroid/devices.json /tmp/guest-devices.json
EOF
    cmp /tmp/stock /tmp/kernel
    cmp /tmp/fwprep /tmp/guest-fwprep
    cmp /table.json /tmp/guest-devices.json
    cmp /installer /tmp/guest-installer
    e2fsck -fn /images/rootfs.img
'
