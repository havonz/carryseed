#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run reviewed local revisions only. This never builds code from the upstream mirror.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ $# != 7 ]]; then
    echo "usage: $0 PREPARED MANIFEST FIRMWARE BASE CANDIDATE UPSTREAM_SHA NEW_OUTPUT" >&2
    exit 2
fi
device=$1 manifest=$2 firmware=$3 base=$4 candidate=$5 upstream=$6 out=$7
[[ $upstream =~ ^[0-9a-f]{40}$ && -f build/idroid-lab/$upstream/upstream.json ]] || {
    echo "need a previously reviewed upstream build" >&2
    exit 1
}
[[ -f "$device/samples.json" && -f "$manifest" && -f "$firmware/usr/lib/dyld" ]]
umask 077
mkdir "$out"
controls=(fchmodext fdinfo fileacl kqdup kqreadable kqrearm kqtimer ldisc munmap netopt nofollow
          nosigpipe pselect renamenofollow rlimit semaphore setattrlist sockopt thread_selfusage
          utimes xattrlist xattrset volattr)
python3 scripts/idroid-flow.py --tip "$upstream" --out "$out/scan"
scripts/build-ikernel.sh "$base"
scripts/build-ikernel.sh "$candidate"
xcrun -sdk iphoneos clang -arch arm64e -miphoneos-version-min=27.0 -O1 -g tests/guest/decmpfs.c -o build/guest/decmpfs
scripts/test-abi.sh xnu "${controls[@]}"
python3 tests/apps/offline.py renamenofollow "$firmware" "$out/replay" --engine "build/idroid-lab/$upstream/ikernel"
python3 tests/apps/patchcheck.py "$device" "$base" "$candidate" "$out/controls" decmpfs "${controls[@]}"
python3 tests/apps/matrix.py "$device" "$base" "$candidate" "$out/apps" "$manifest"
python3 scripts/idroid-verify.py --baseline "$base" --candidate "$candidate" --tip "$upstream" \
    --guest decmpfs --abi renamenofollow --controls-list "${controls[@]}" --manifest "$manifest" \
    --scan "$out/scan" --controls "$out/controls" --matrix "$out/apps" --replay "$out/replay" --out "$out/export"
