#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a reviewed upstream commit locally, separate from the read-only weekly scan.
set -euo pipefail
cd "$(dirname "$0")/.."
repo=${IDROID_MIRROR:-work/idroid-sync.git}
rev=$(git -C "$repo" rev-parse --verify --end-of-options "${1:?reviewed SHA required}^{commit}")
out="$PWD/build/idroid-lab/$rev"
export ANDROID_NDK=${ANDROID_NDK:-${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/29.0.14206865}
mkdir -p "$PWD/build/idroid-lab"
mkdir "$out"
git -C "$repo" archive "$rev" CMakeLists.txt kernel guest scripts/build.sh | tar -xf - -C "$out"
(cd "$out" && scripts/build.sh)
"$ANDROID_NDK"/toolchains/llvm/prebuilt/*/bin/llvm-strip -o "$out/ikernel" "$out/build/android/ikernel"
digest=$(shasum -a 256 "$out/ikernel" | cut -d' ' -f1)
printf '{"upstream":"%s","sha256":"%s"}\n' "$rev" "$digest" > "$out/upstream.json"
echo "$out/ikernel"
