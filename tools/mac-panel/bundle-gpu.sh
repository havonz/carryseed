#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The app's GPU and VM programs, into Contents/Resources/gpu: gpu-host over reims-vgpu's Metal
# platform (spikes/mac-gpu/build-gpu-host.sh metal), which draws iOS's Metal on the Mac's own
# Metal (0.3), the VM (libkrun with our patch and krun-vm, spikes/mac-gpu/build-libkrun.sh) and
# the guest's network (gvisor-tap-vsock's gvproxy, Apache-2.0):
#   (cd work/src/gvisor-tap-vsock && go build -o ../../../build/gvproxy ./cmd/gvproxy)
# All of them link only the system's libraries.
set -eu
. "$(dirname -- "$0")/build-profile.sh"
cd "$source_dir"
gpu="$bundle/Contents/Resources/gpu"

sign_gpu() {
    # Only Developer ID signatures have the team ID required for runtime library validation.
    set -- --force --sign "${GPU_SIGN_IDENTITY:--}"
    if [ -n "${GPU_SIGN_IDENTITY:-}" ]; then set -- "$@" --options runtime --timestamp; fi
    for file in "$gpu"/lib/* "$gpu"/bin/*; do
        if [ "${file##*/}" = krun-vm ]; then
            codesign "$@" --entitlements hypervisor.entitlements "$file"
        else
            codesign "$@" "$file"
        fi
    done
}

if [ "${1:-}" = --sign-only ]; then
    sign_gpu
    exit 0
fi

dist="$repo_dir/work/src/reims-vgpu/target/dist-metal"
krun_vm="$repo_dir/build/krun-vm"
krun="$repo_dir/work/src/libkrun/target/release/libkrun.dylib"
gvproxy="$repo_dir/build/gvproxy"
rm -rf "$gpu"
for file in "$dist/bin/gpu-host" "$dist/lib/libreims_vgpu.dylib" "$krun_vm" "$krun" "$gvproxy"; do
    if [ ! -f "$file" ]; then echo "Mac GPU: missing $file" >&2; exit 1; fi
done
mkdir -p "$gpu/bin" "$gpu/lib"
install -m 755 "$dist/bin/gpu-host" "$krun_vm" "$gvproxy" "$gpu/bin/"
install -m 755 "$dist/lib/libreims_vgpu.dylib" "$krun" "$gpu/lib/"
install_name_tool -id @rpath/libreims_vgpu.dylib "$gpu/lib/libreims_vgpu.dylib"
for path in $(otool -l "$gpu/bin/gpu-host" | awk '/LC_RPATH/{getline; getline; print $2}'); do
    install_name_tool -delete_rpath "$path" "$gpu/bin/gpu-host"
done
install_name_tool -add_rpath @executable_path/../lib "$gpu/bin/gpu-host"
for file in "$gpu"/lib/* "$gpu"/bin/*; do
    if otool -L "$file" | tail -n +2 |
        grep -vE '^[[:space:]]+(/System/|/usr/lib/|@rpath/libreims_vgpu\.dylib|libkrun\.1\.dylib)' | grep -q .; then
        echo "Mac GPU: ${file##*/} links more than the system's libraries:" >&2
        otool -L "$file" >&2
        exit 1
    fi
done

{
    for project in reims-vgpu metal2vulkan libkrun gvisor-tap-vsock; do
        echo "== $project"
        cat "$repo_dir/work/src/$project/LICENSE"
        echo
    done
    for text in "$repo_dir"/work/src/reims-vgpu/LICENSES/*.txt; do
        echo "${text##*/}"
        cat "$text"
        echo
    done
} > "$gpu/LICENSES.txt"

sign_gpu
