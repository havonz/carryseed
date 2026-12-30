#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a committed revision without switching the developer's checkout.
set -euo pipefail
script=$(cd "$(dirname "$0")" && pwd)/build-ikernel.sh
cd "$(dirname "$script")/.."
rev=$(git rev-parse --verify --end-of-options "${1:-HEAD}^{commit}")
out="$PWD/build/ikernel"
mkdir -p "$out"
tmp=$(mktemp -d "$out/tmp.XXXXXXXX")
mkdir "$out/lock" || { rmdir "$tmp"; echo "builder busy" >&2; exit 1; }
trap 'rm -rf "$tmp"; rmdir "$out/lock"' EXIT
mkdir "$tmp/src"
git archive "$rev" CMakeLists.txt kernel | tar -x -C "$tmp/src"
image=${IKERNEL_BUILDER:-carryseed-compiler:local}
if ! docker image inspect "$image" >/dev/null 2>&1; then
    docker build --target compiler -t "$image" - < Dockerfile
fi
id=$(docker image inspect -f '{{.Id}}' "$image")
# A timestamp comparison across a VM bind mount can reuse stale objects.
# Only reuse a complete executable for the very same inputs.
key=$( { git ls-tree "$rev" CMakeLists.txt kernel; echo "$id"; cat "$script"; } | shasum -a 256 | cut -d' ' -f1)
mkdir -p "$out/artifacts" "$tmp/obj"
artifact="$out/artifacts/$key"
if [ ! -f "$artifact" ] || [ ! -f "$artifact.sha256" ] ||
   [ "$(shasum -a 256 "$artifact" | cut -d' ' -f1)" != "$(cat "$artifact.sha256")" ]; then
    docker run --rm --network none -v "$tmp/src:/source:ro" -v "$tmp/obj:/obj" "$id" sh -ec '
    test "$(uname -m)" = aarch64
    cmake -S /source -B /obj -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
    cmake --build /obj --target ikernel -j6
    strip -o /obj/static /obj/ikernel
    readelf -h /obj/static | grep AArch64
    ! readelf -l /obj/static | grep INTERP
'
    mv "$tmp/obj/static" "$artifact"
    shasum -a 256 "$artifact" | cut -d' ' -f1 > "$artifact.sha256"
fi
cp "$artifact" "$tmp/ikernel"
digest=$(shasum -a 256 "$tmp/ikernel" | cut -d' ' -f1)
printf '{"commit":"%s","sha256":"%s","compiler":"%s"}\n' "$rev" "$digest" "$id" > "$tmp/build.json"
mkdir -p "$out/$rev"
mv "$tmp/ikernel" "$tmp/build.json" "$out/$rev/"
echo "$out/$rev/ikernel"
