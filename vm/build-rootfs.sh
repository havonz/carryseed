#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")/.."
require_helper() {
    local dir="${3:-guest-$1}"
    if [[ ! -s build/$dir/$2 ]]; then
        echo "Missing build/$dir/$2. Run scripts/build-$1.sh first." >&2
        exit 1
    fi
}
require_helper dns idroid-dns
require_helper dns idroid-dns-xros
require_helper audio iDroidAudio.driver/iDroidAudio
require_helper audio iDroidAudio.driver/Info.plist
require_helper audio tvos/iDroidAudio
require_helper installer idroid-installd
require_helper installer idroid-installd-xros
require_helper installer idroid-installd-tvos
require_helper installer idroid-installd-watchos
require_helper dns idroid-dns-tvos
require_helper dns idroid-dns-watchos
require_helper installer idroid-pkgclient
require_helper installer libroot.dylib
require_helper look carryseed-look
require_helper look CarryseedLook.dylib
require_helper camera ISP.mediacapture camera
require_helper gpu reims-graphics.bundle/reims-graphics gpu/bundle
require_helper gpu reims-graphics.bundle/reims-graphics gpu/bundle-legacy
require_helper gpu reims-graphics.bundle/reims-graphics gpu/bundle-watch
require_helper gpu reims-graphics.bundle/reims-graphics gpu/bundle-vision
require_helper gpu reims-graphics.bundle/reims-graphics gpu/bundle-tv
# The Metal drivers for iOS, watchOS, visionOS and tvOS (scripts/build-gpu.sh bundle) and their projects' licenses.
mkdir -p build/vm
rm -rf build/vm/gpu
mkdir -p build/vm/gpu/legacy build/vm/gpu/watch build/vm/gpu/vision build/vm/gpu/tv
cp -R build/gpu/bundle-legacy/reims-graphics.bundle build/vm/gpu/legacy/
cp -R build/gpu/bundle-watch/reims-graphics.bundle build/vm/gpu/watch/
cp -R build/gpu/bundle-vision/reims-graphics.bundle build/vm/gpu/vision/
cp -R build/gpu/bundle-tv/reims-graphics.bundle build/vm/gpu/tv/
cp -R build/gpu/bundle/reims-graphics.bundle build/vm/gpu/
for p in reims-vgpu metal2vulkan; do
    echo "== $p"; cat "work/src/$p/LICENSE"; echo
done > build/vm/gpu/LICENSES.txt
export DOCKER_DEFAULT_PLATFORM=linux/arm64
docker build -t carryseed-guest .
docker build -t carryseed-vm -f vm/Dockerfile.vm .
container=$(docker create carryseed-vm)
trap 'docker rm -v "$container" >/dev/null' EXIT
# Keep exported owners, symlinks and case-sensitive paths inside Linux.
docker export "$container" | docker run --rm -i \
    -v "$PWD/build/vm:/out" -v "$PWD/build/guest-dns:/dns:ro" \
    -v "$PWD/build/guest-audio:/audio:ro" -v "$PWD/build/guest-installer:/installer:ro" \
    -v "$PWD/build/guest-look:/look:ro" -v "$PWD/build/camera:/camera:ro" -v "$PWD/build/vm/gpu:/gpu:ro" \
    debian:bookworm-slim bash -euc '
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq </dev/null
apt-get install -y --no-install-recommends e2fsprogs </dev/null
mkdir /tree
tar -xpf - --numeric-owner -C /tree
cd /tree
mkdir -p data proc sys dev run tmp var/tmp var/log root
guest=opt/idroid/guest
install -D /camera/ISP.mediacapture "$guest/ISP.mediacapture"
cp -R /gpu "$guest/gpu"
install -D /dns/idroid-dns "$guest/idroid-dns"
install -D /installer/idroid-installd "$guest/idroid-installd"
install -D /dns/idroid-dns-xros "$guest/xros/idroid-dns"
install -D /installer/idroid-installd-xros "$guest/xros/idroid-installd"
install -D /dns/idroid-dns-tvos "$guest/tvos/idroid-dns"
install -D /installer/idroid-installd-tvos "$guest/tvos/idroid-installd"
install -D /dns/idroid-dns-watchos "$guest/watchos/idroid-dns"
install -D /installer/idroid-installd-watchos "$guest/watchos/idroid-installd"
install -D /installer/idroid-pkgclient "$guest/idroid-pkgclient"
install -D -m 755 /installer/libroot.dylib "$guest/libroot.dylib"
install -D -t "$guest/look" /look/carryseed-look /look/CarryseedLook.dylib /look/CarryseedLook.plist
for file in iDroidAudio Info.plist; do
    install -D -m 644 "/audio/iDroidAudio.driver/$file" "$guest/iDroidAudio.driver/$file"
done
chmod 755 "$guest/iDroidAudio.driver/iDroidAudio"
install -D /audio/tvos/iDroidAudio "$guest/tvos/iDroidAudio.driver/iDroidAudio"
install -m 644 /audio/iDroidAudio.driver/Info.plist "$guest/tvos/iDroidAudio.driver/Info.plist"
ln -sfn /run/resolv.conf etc/resolv.conf
size=$(du -sm . | cut -f1)
echo "Guest content: $size MiB"
rm -f /out/rootfs.img.tmp
truncate -s "$((size + 128))M" /out/rootfs.img.tmp
mke2fs -t ext4 -d /tree -L carryseed-root -F /out/rootfs.img.tmp
e2fsck -fy /out/rootfs.img.tmp || test $? = 1
mv /out/rootfs.img.tmp /out/rootfs.img
ls -lh /out/rootfs.img
'
