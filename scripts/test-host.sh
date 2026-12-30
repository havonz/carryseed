#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds and runs the unit tests of ikernel's files (tests/host) on this machine, arm64 Linux.
#   scripts/test-host.sh [build]    build: only builds (for another machine to run)
# A binary already in build/host is run as it is: it may come from another machine's build.
set -e
cd "$(dirname "$0")/.."
mkdir -p build/host
# build TEST FILE...: tests/host/TEST.cpp with the kernel's files it tests. --gc-sections: a test
# calls into those files, and drops what it does not.
build() {
  t=$1; shift
  [ -x "build/host/$t" ] && return 0
  "${CXX:-c++}" -std=gnu++20 -O2 -static -fno-exceptions -fno-rtti -fno-stack-protector -pthread \
    -ffunction-sections -fdata-sections -Wl,--gc-sections -Wl,-z,separate-code \
    "tests/host/$t.cpp" "$@" -o "build/host/$t"
}
k() { for f in "$@"; do echo "kernel/$f.cpp"; done; }
build machotest
build crashreporttest
build pathtest $(k path darwin acl proc)
build fdtest $(k bsd_fd darwin path)
build waittest $(k shm)
build socktest $(k bsd_net nosigpipe shm darwin wifi)
build stattest $(k darwin path)
build xattrtest $(k darwin path acl)
build pkgspawntest
build torchtest $(k torch hostlink shm)
build fileporttest $(k fileport ipc shm log)
build personatest
build msgtest $(k ipc shm)
build memobjtest $(k memobj shm)
build iokittest $(k iokit path darwin acl shm log wifi)
build wifitest $(k wifi shm)
build signtest
build codesigntest
build sigwaittest
build iosurfacetest $(k iosurface)
build plainformtest
build regiontest
build commpagetest $(k commpage)
# The native Linux workqueue and its guest upcall, bsdthread_create's suspended start and
# task_threads, with no firmware: all of the kernel but its main.
all="kernel/entry.S $(ls kernel/*.cpp | grep -v '^kernel/main.cpp$')"
build workqretiretest
build workqtest $all
build suspendtest $all
build taskthreadstest $all
build locktest $(k shm bsd_lock proc darwin)
# The svc trampoline's answers (kernel/entry.S), driven directly, with no guest.
[ -x build/host/fastanswertest ] || "${CC:-cc}" -O2 -static tests/host/fastanswertest.c \
  tests/host/fastanswer_call.S kernel/entry.S -o build/host/fastanswertest
[ "$1" = build ] && exit 0
for t in machotest crashreporttest pathtest fdtest waittest socktest stattest xattrtest pkgspawntest \
  torchtest fileporttest personatest msgtest memobjtest iokittest wifitest signtest codesigntest sigwaittest iosurfacetest plainformtest regiontest \
  commpagetest workqretiretest workqtest suspendtest taskthreadstest fastanswertest; do
  "build/host/$t"
done
exec build/host/locktest
