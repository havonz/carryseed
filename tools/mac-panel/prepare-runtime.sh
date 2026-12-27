#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Multi-version devices share one download and installation service for all
# supported builds. Reuse the upstream Linux image and GPU protocol.
set -eu
. "$(dirname -- "$0")/build-profile.sh"
app="$bundle/Contents"
"$repo_dir/scripts/build-gpu.sh" legacy
mkdir -p "$output_dir/guest"
helper="$output_dir/guest/idroid-installd"
xcrun --sdk iphoneos clang -arch arm64e -miphoneos-version-min=15.0 -O1 -Wall -fobjc-arc \
    -framework Foundation -framework CoreLocation "$repo_dir/guest/installer/idroid-installd.m" -o "$helper"
codesign -f -s - --entitlements "$repo_dir/guest/installer/entitlements.plist" "$helper"
docker run --rm --platform linux/arm64 -e CARRYSEED_IKERNEL="${CARRYSEED_IKERNEL:-release}" \
    -v "$repo_dir/tools/fwprep:/src:ro" -v "$app/Resources/vm:/images" -v "$output_dir/guest:/helpers:ro" \
    -v "$repo_dir/vm:/vm-src:ro" -v "$repo_dir/docker:/scripts:ro" \
    -v "$repo_dir/build/gpu/bundle-legacy/reims-graphics.bundle:/legacy:ro" \
    -v "$repo_dir/kernel:/kernel-src/kernel:ro" -v "$repo_dir/CMakeLists.txt:/kernel-src/CMakeLists.txt:ro" \
    -w /src golang:1.26-bookworm sh -eu -c '
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends patch zlib1g-dev e2fsprogs cmake ninja-build
    cmake -S /kernel-src -B /tmp/build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
    cmake --build /tmp/build --parallel 8
    strip /tmp/build/ikernel
    ./with-apfs.sh test ./...
    CGO_ENABLED=1 ./with-apfs.sh build -trimpath -ldflags="-s -w" -o /tmp/fwprep .
    # The release profile needs the local kernel for the older loader,
    # iOS 26 IOKit and bridged networking. The local profile always uses it.
    if [ "$CARRYSEED_IKERNEL" = local ]; then
        destination=/usr/local/bin/ikernel
        echo "rm $destination" > /tmp/commands
    else
        destination=/opt/idroid/legacy/ikernel
        echo "mkdir /opt/idroid/legacy" > /tmp/commands
        debugfs -R "dump /usr/local/bin/ikernel /tmp/stock" /images/rootfs.img
    fi
    cat >> /tmp/commands <<EOF
write /tmp/build/ikernel $destination
set_inode_field $destination mode 0100755
dump $destination /tmp/guest-ikernel
rm /opt/idroid/docker/entrypoint.sh
write /scripts/entrypoint.sh /opt/idroid/docker/entrypoint.sh
set_inode_field /opt/idroid/docker/entrypoint.sh mode 0100755
dump /opt/idroid/docker/entrypoint.sh /tmp/guest-entrypoint
mkdir /opt/idroid/guest/gpu/legacy
mkdir /opt/idroid/guest/gpu/legacy/reims-graphics.bundle
cd /opt/idroid/guest/gpu/legacy/reims-graphics.bundle
mkdir _CodeSignature
write /legacy/Info.plist Info.plist
write /legacy/_CodeSignature/CodeResources _CodeSignature/CodeResources
write /legacy/reims-graphics reims-graphics
set_inode_field reims-graphics mode 0100755
dump reims-graphics /tmp/driver
cd /
rm /usr/sbin/carryseed-init
write /vm-src/init /usr/sbin/carryseed-init
set_inode_field /usr/sbin/carryseed-init mode 0100755
rm /opt/idroid/docker/devices.py
write /scripts/devices.py /opt/idroid/docker/devices.py
set_inode_field /opt/idroid/docker/devices.py mode 0100644
dump /usr/sbin/carryseed-init /tmp/guest-init
rm /opt/idroid/docker/volume-relay.py
write /scripts/volume-relay.py /opt/idroid/docker/volume-relay.py
set_inode_field /opt/idroid/docker/volume-relay.py mode 0100644
dump /opt/idroid/docker/volume-relay.py /tmp/guest-volume-relay.py
dump /opt/idroid/docker/devices.py /tmp/guest-models.py
rm /usr/local/bin/fwprep
write /tmp/fwprep /usr/local/bin/fwprep
set_inode_field /usr/local/bin/fwprep mode 0100755
rm /opt/idroid/devices.json
write /src/devices.json /opt/idroid/devices.json
set_inode_field /opt/idroid/devices.json mode 0100644
rm /opt/idroid/guest/idroid-installd
write /helpers/idroid-installd /opt/idroid/guest/idroid-installd
set_inode_field /opt/idroid/guest/idroid-installd mode 0100755
dump /opt/idroid/guest/idroid-installd /tmp/guest-installer
dump /usr/local/bin/fwprep /tmp/guest-fwprep
dump /opt/idroid/devices.json /tmp/guest-devices.json
EOF
    debugfs -w -f /tmp/commands /images/rootfs.img
    cmp /tmp/build/ikernel /tmp/guest-ikernel
    cmp /scripts/entrypoint.sh /tmp/guest-entrypoint
    cmp /legacy/reims-graphics /tmp/driver
    cmp /vm-src/init /tmp/guest-init
    cmp /scripts/volume-relay.py /tmp/guest-volume-relay.py
    cmp /scripts/devices.py /tmp/guest-models.py
    if [ "$CARRYSEED_IKERNEL" = release ]; then
        debugfs -R "dump /usr/local/bin/ikernel /tmp/kernel" /images/rootfs.img
        cmp /tmp/stock /tmp/kernel
    fi
    cmp /tmp/fwprep /tmp/guest-fwprep
    cmp /src/devices.json /tmp/guest-devices.json
    cmp /helpers/idroid-installd /tmp/guest-installer
    e2fsck -fn /images/rootfs.img
'
