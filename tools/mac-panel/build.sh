#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

case "${1:-}" in
    --lab) export CARRYSEED_IKERNEL=local CARRYSEED_LAB_BUILD=1; set -- -D CARRYSEED_LAB ;;
    "") unset CARRYSEED_LAB_BUILD; set -- ;;
    *) echo "usage: $0 [--lab]" >&2; exit 2 ;;
esac
. "$(dirname -- "$0")/build-profile.sh"
MACOSX_DEPLOYMENT_TARGET=$(plutil -extract LSMinimumSystemVersion raw "$source_dir/Info.plist")
export MACOSX_DEPLOYMENT_TARGET
mkdir -p "$output_dir"
module_cache=$(mktemp -d "$source_dir/.module-cache.XXXXXXXX")
trap 'rm -rf "$module_cache"' EXIT
app="$bundle/Contents"
# Keep the first bridge setup offline. Pin the upstream archive and then the
# exact helper the installer will copy, including the release's code signature.
version=1.2.2
archive="$repo_dir/work/socket_vmnet/socket_vmnet-$version-arm64.tar.gz"
digest=c7bf62308fbcfdc29bdfb8373c9b1951f7ac2396446e4390919796a94972e6dc
mkdir -p "$(dirname "$archive")" "$app/Helpers" "$app/Resources/socket_vmnet"
source_archive="$archive"
if [ ! -f "$archive" ]; then
    source_archive="$module_cache/socket_vmnet.tar.gz"
    curl -fLsS --retry 3 -o "$source_archive" "https://github.com/lima-vm/socket_vmnet/releases/download/v$version/${archive##*/}"
fi
if [ "$(shasum -a 256 < "$source_archive" | cut -d ' ' -f 1)" != "$digest" ]; then
    echo "Unexpected socket_vmnet archive. Remove $archive and retry." >&2
    exit 1
fi
if [ "$source_archive" != "$archive" ]; then mv "$source_archive" "$archive"; fi
tar -xzf "$archive" -C "$module_cache" ./opt/socket_vmnet/bin/socket_vmnet ./opt/socket_vmnet/share/doc/socket_vmnet/LICENSE
helper="$app/Helpers/socket_vmnet"
install -m 755 "$module_cache/opt/socket_vmnet/bin/socket_vmnet" "$helper"
install -m 644 "$module_cache/opt/socket_vmnet/share/doc/socket_vmnet/LICENSE" "$app/Resources/socket_vmnet/LICENSE"
if [ -n "${GPU_SIGN_IDENTITY:-}" ]; then
    codesign --force --options runtime --timestamp --sign "$GPU_SIGN_IDENTITY" "$helper"
fi
printf 'let bridgeHelperDigest = "%s"\n' "$(shasum -a 256 < "$helper" | cut -d ' ' -f 1)" > "$module_cache/BridgeDigest.swift"
swiftc "$@" -O "$source_dir/Profile.swift" -target "arm64-apple-macos$MACOSX_DEPLOYMENT_TARGET" -framework AVFoundation -framework WebKit -module-cache-path "$module_cache" \
    "$source_dir/NetworkBridge.swift" "$module_cache/BridgeDigest.swift" \
    "$source_dir/DeviceChrome.swift" "$source_dir/Models.swift" "$source_dir/Devices.swift" "$source_dir/Snapshots.swift" "$source_dir/SnapshotsWindow.swift" "$source_dir/HomeWindow.swift" \
    "$source_dir/DeviceFiles.swift" "$source_dir/FilesWindow.swift" "$source_dir/AppStoreWindow.swift" "$source_dir/StoreCompatibility.swift" \
    "$source_dir/GuestVM.swift" "$source_dir/MapPicker.swift" "$source_dir/MotionSensors.swift" "$source_dir/SeedView.swift" \
    "$source_dir/CameraLink.swift" "$source_dir/ControlService.swift" "$source_dir/Assistant.swift" "$source_dir/AssistantRecord.swift" \
    "$source_dir/AssistantVoice.swift" "$source_dir/AssistantPanel.swift" "$source_dir/main.swift" -o "$output_dir/mac-panel"

# The same binary as an application bundle, so that macOS gives it a name, a Dock icon
# and an identity that accessibility tools can address: open build/mac-panel/Carryseed.app
mkdir -p "$app/MacOS"
cp "$output_dir/mac-panel" "$app/MacOS/mac-panel"
# The `carryseed` command, through which agents reach the app's device control service.
swiftc -O "$source_dir/Profile.swift" -target "arm64-apple-macos$MACOSX_DEPLOYMENT_TARGET" -module-cache-path "$module_cache" \
    "$source_dir/cli/main.swift" "$source_dir/cli/TweakProject.swift" "$source_dir/cli/AppProject.swift" -o "$app/MacOS/carryseed"
cp "$source_dir/Info.plist" "$app/Info.plist"
# The model table (tools/fwprep/devices.json: fwprep embeds it and the VM's image has it too),
# which the binary just built must be able to read (Models.swift).
mkdir -p "$app/Resources"
cp "$repo_dir/tools/fwprep/devices.json" "$app/Resources/devices.json"
cp "$repo_dir/compatibility/compatibility.json" "$app/Resources/"
# The skill for coding agents, which `carryseed skill` prints and installs.
mkdir -p "$app/Resources/skills/carryseed"
cp "$repo_dir/skills/carryseed/SKILL.md" "$app/Resources/skills/carryseed/SKILL.md"
"$output_dir/mac-panel" --check-models "$app/Resources/devices.json" >/dev/null
# The icon, from icon.svg.
icon="$app/Resources/Carryseed.icns"
if [ ! -s "$icon" ] || [ "$source_dir/icon.svg" -nt "$icon" ] || [ "$source_dir/render-icon.swift" -nt "$icon" ]; then
    iconset="$module_cache/Carryseed.iconset"
    mkdir -p "$iconset" "$app/Resources"
    swift -module-cache-path "$module_cache" "$source_dir/render-icon.swift" "$source_dir/icon.svg" "$iconset"
    iconutil -c icns -o "$icon" "$iconset"
fi

# Keep the guest ABI and GPU wire protocol in sync when reusing the matching release.
if [ -n "${CARRYSEED_RUNTIME:-}" ]; then
    codesign --verify --deep --strict -R='anchor apple generic and identifier "dev.carryseed.panel" and certificate leaf[subject.OU] = "YPV49M8592"' "$CARRYSEED_RUNTIME"
    base=$(cd "$CARRYSEED_RUNTIME/Contents" && pwd)
    if [ "$(plutil -extract CFBundleVersion raw "$base/Info.plist")" != "$(plutil -extract CFBundleVersion raw "$app/Info.plist")" ]; then
        echo "CARRYSEED_RUNTIME must be the official release for this source version." >&2
        exit 1
    fi
    gpu="$app/Resources/gpu"
    rm -rf "$gpu" "$app/Resources/vm"
    cp -R "$base/Resources/vm" "$base/Resources/gpu" "$app/Resources/"
    rm "$gpu/bin/krun-vm" "$gpu/bin/gpu-host"
    "$repo_dir/spikes/mac-gpu/build-gpu-host.sh" --prebuilt "$gpu"
    "$repo_dir/spikes/mac-gpu/build-libkrun.sh" --launcher-only
    install -m 755 "$repo_dir/build/krun-vm" "$gpu/bin/krun-vm"
    if [ -n "${GPU_SIGN_IDENTITY:-}" ]; then "$source_dir/bundle-gpu.sh" --sign-only; fi
else
    vm="$repo_dir/build/vm"
    resources="$app/Resources/vm"
    rm -rf "$resources"
    if [ ! -f "$vm/Image" ] || [ ! -f "$vm/rootfs.img" ]; then
        echo "Missing build/vm/Image or rootfs.img (docs/vm.md)." >&2
        exit 1
    fi
    mkdir -p "$resources"
    cp "$vm/Image" "$vm/rootfs.img" "$resources/"
    version=$(cat "$vm/kernel-version.txt")
    fragment="$vm/kernel.fragment"
    [ -f "$fragment" ] || fragment="$repo_dir/vm/kernel.config"
    cp "$fragment" "$resources/kernel.fragment"
    cp "$repo_dir"/vm/patches/*.patch "$resources/"
    if [ -f "$vm/kernel.config" ]; then cp "$vm/kernel.config" "$resources/"; fi
    if [ -f "$vm/COPYING.linux" ]; then
        cp "$vm/COPYING.linux" "$resources/"
    elif [ -f "$vm/src/linux-$version.tar.xz" ]; then
        tar -xOf "$vm/src/linux-$version.tar.xz" "linux-$version/LICENSES/preferred/GPL-2.0" > "$resources/COPYING.linux"
    fi
    cat > "$resources/SOURCES.txt" <<SOURCES
Linux $version (GPL-2.0-only), with the patches beside this file:
https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$version.tar.xz
See kernel.config for the full configuration and kernel.fragment for the overrides.
Build instructions and scripts: docs/vm.md and vm/build-kernel.sh in Carryseed.
SOURCES
    "$source_dir/bundle-gpu.sh"
fi
if [ -n "${CARRYSEED_RUNTIME:-}" ]; then
    "$source_dir/prepare-runtime.sh"
fi
codesign -f -s - --entitlements "$source_dir/Carryseed.entitlements" "$bundle"
if [ "${CARRYSEED_LAB_BUILD:-}" = 1 ]; then
    git -C "$repo_dir" rev-parse HEAD > "$output_dir/lab.commit"
fi
