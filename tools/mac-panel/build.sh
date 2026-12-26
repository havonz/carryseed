#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

. "$(dirname -- "$0")/build-profile.sh"
set --
if [ "$ios" = 26 ]; then set -- -D CARRYSEED_IOS26; fi
MACOSX_DEPLOYMENT_TARGET=$(plutil -extract LSMinimumSystemVersion raw "$source_dir/Info.plist")
export MACOSX_DEPLOYMENT_TARGET
mkdir -p "$output_dir"
module_cache=$(mktemp -d "$source_dir/.module-cache.XXXXXXXX")
trap 'rm -rf "$module_cache"' EXIT
swiftc -O "$@" "$source_dir/Profile.swift" -target "arm64-apple-macos$MACOSX_DEPLOYMENT_TARGET" -framework AVFoundation -framework WebKit -module-cache-path "$module_cache" \
    "$source_dir/DeviceChrome.swift" "$source_dir/Models.swift" "$source_dir/Devices.swift" "$source_dir/Snapshots.swift" "$source_dir/SnapshotsWindow.swift" "$source_dir/HomeWindow.swift" \
    "$source_dir/DeviceFiles.swift" "$source_dir/FilesWindow.swift" \
    "$source_dir/GuestVM.swift" "$source_dir/MapPicker.swift" "$source_dir/MotionSensors.swift" "$source_dir/SeedView.swift" \
    "$source_dir/CameraLink.swift" "$source_dir/ControlService.swift" "$source_dir/Assistant.swift" "$source_dir/AssistantRecord.swift" \
    "$source_dir/AssistantVoice.swift" "$source_dir/AssistantPanel.swift" "$source_dir/main.swift" -o "$output_dir/mac-panel"

# The same binary as an application bundle, so that macOS gives it a name, a Dock icon
# and an identity that accessibility tools can address: open build/mac-panel/Carryseed.app
app="$bundle/Contents"
mkdir -p "$app/MacOS"
cp "$output_dir/mac-panel" "$app/MacOS/mac-panel"
# The `carryseed` command, through which agents reach the app's device control service.
swiftc -O "$@" "$source_dir/Profile.swift" -target "arm64-apple-macos$MACOSX_DEPLOYMENT_TARGET" -module-cache-path "$module_cache" \
    "$source_dir/cli/main.swift" "$source_dir/cli/TweakProject.swift" "$source_dir/cli/AppProject.swift" -o "$app/MacOS/carryseed"
cp "$source_dir/Info.plist" "$app/Info.plist"
# The model table (tools/fwprep/devices.json: fwprep embeds it and the VM's image has it too),
# which the binary just built must be able to read (Models.swift).
mkdir -p "$app/Resources"
table="$repo_dir/tools/fwprep/devices.json"
if [ "$ios" = 26 ]; then
    plutil -replace CFBundleIdentifier -string dev.carryseed.panel.xxtouch26 "$app/Info.plist"
    plutil -replace CFBundleName -string 'Carryseed iOS 26' "$app/Info.plist"
    python3 - "$table" > "$app/Resources/devices.json" <<'PYTHON'
import json, sys
with open(sys.argv[1]) as f:
    table = json.load(f)
phone = next(d for d in table["devices"] if d["identifier"] == "iPhone14,7")
phone.update(phone.pop("ios26"))
json.dump(table, sys.stdout, indent=1)
PYTHON
else
    cp "$table" "$app/Resources/devices.json"
fi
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
if [ "$ios" = 26 ]; then
    "$source_dir/prepare-ios26.sh"
fi
codesign -f -s - --entitlements "$source_dir/Carryseed.entitlements" "$bundle"
