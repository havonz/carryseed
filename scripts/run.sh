#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs a guest program under this machine's ikernel (arm64 Linux, scripts/device.sh):
#   scripts/run.sh [--log trap,missing] /usr/local/bin/hello [args...]
# The root is work/local/root (or IDROID_LOCAL_DIR's). build/linux/ikernel and build/guest are run
# as they are, so they may come from another machine's build. Ends what an earlier run left there
# first. No panel is listened for.
set -e
cd "$(dirname "$0")/.."
. scripts/device.sh
[ -e "$D/root/sbin/launchd" ] || { echo "no firmware in $D/root (fwprep install -root $D/root)" >&2; exit 1; }
dkill
dput build/linux/ikernel "$IK"
mkdir -p "$D/root/usr/local/bin"
for f in build/guest/*; do
  case "$f" in *.dSYM) continue;; esac
  [ -f "$f" ] && cp "$f" "$D/root/usr/local/bin/"
done
scripts/prepare-data.sh >/dev/null
# Foundation checks the caller's identity. A copy under /usr/local/bin
# always has system status and cannot exercise ordinary app behavior.
if [ "$1" = /private/var/tmp/expressionextension ]; then
  mkdir -p "$D/root/private/var/tmp"
  dput build/guest/expressionextension "$D/root$1"
fi
exec "$IK" --root "$D/root" --panel-port 0 "$@"
