#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# gpu-host for the Mac (the GPU mode): reims-vgpu's own dist (cargo xtask dist, with
# gpu/patches/reims-vgpu applied by scripts/gpu-sources.sh), and gpu-host over it with the Mac's
# display out (gpu/host/display_out_mac.mm), over the library's Metal platform (`cargo xtask
# dist --platform metal`), into reims-vgpu's target/dist-metal/bin, where
# tools/mac-panel/bundle-gpu.sh takes it from.
set -eu
repo=$(cd "$(dirname "$0")/../.." && pwd)
R="$repo/work/src/reims-vgpu"
export MACOSX_DEPLOYMENT_TARGET=26.0
if [ "${1:-}" = --prebuilt ]; then
    # The release library already targets macOS 11 and exports the same pinned ABI.
    D="$2"
else
    D="$R/target/dist-metal"
    (cd "$R" && cargo xtask dist --platform metal)
fi
mkdir -p "$repo/build"
flags="-arch arm64 -std=c++17 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter"
xcrun clang++ $flags -fobjc-arc -I "$D/include" -c "$repo/gpu/host/display_out_mac.mm" \
    -o "$repo/build/display_out_mac.o"
xcrun clang++ $flags -fobjc-arc -c "$repo/gpu/host/metal_compat.mm" -o "$repo/build/metal_compat.o"
xcrun clang++ $flags -I "$D/include" -I "$R/crates/reims-vgpu-c/include" \
    -I "$R/crates/reims-vgpu-graphics/include" -I "$R/guest/kext/src" -I "$repo/kernel" \
    "$repo/gpu/host/gpu-host.cpp" "$repo/build/display_out_mac.o" "$repo/build/metal_compat.o" -L "$D/lib" -lreims_vgpu \
    -framework QuartzCore -framework Foundation -framework CoreGraphics -framework Metal \
    -Wl,-rpath,@executable_path/../lib -o "$repo/build/gpu-host"
install -m 755 "$repo/build/gpu-host" "$D/bin/gpu-host"
echo "$D/bin/gpu-host"
