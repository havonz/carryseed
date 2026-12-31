#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs the guest tests that report success with "done" or "PASS <name>" on
# this machine, arm64 Linux (scripts/run.sh), one ikernel per test, and the host-side tests.
# Needs scripts/build.sh and scripts/build-guest.sh to have run.
#   scripts/test-guest.sh [test...]
cd "$(dirname "$0")/.." || exit 1
TESTS="${*:-foundation expressionextension installtxn spawn spawncred setid dyldinfo cloexec exec_threads ttyname machexc fork xpcreply xpcburst manyports portsets surfacetiles bigdir volattr decmpfs pwritev setattrlist clone mementry entryprot mainpanel panelpower workloops workloop_sync bootfixes fileport killed orphan exitquiet mincore sigwait sigtls tlsregister persona settid isa portchurn devid workgroup remapshare vmcopy sendonce machnotify rwlock condtarget mutexhandoff semshare surfaceport network kqclear kqaliases sigsource hidmotion timebase itimer torch quickactions csreplace once loopdgram applegf}"
failed=0
for t in $TESTS; do
  if [ "$t" = orphan ]; then
    # dyld redirects PID 1's stdout to /dev/null. Use the test's exit status.
    if out=$(scripts/run.sh --pid 1 /usr/local/bin/orphan 2>&1); then
      echo "ok      $t"
      continue
    fi
  else
    program="/usr/local/bin/$t"
    if [ "$t" = expressionextension ]; then program="/private/var/tmp/$t"; fi
    if out=$(scripts/run.sh "$program" 2>&1) &&
        printf '%s\n' "$out" | grep -Fqx -e done -e "PASS $t"; then
      echo "ok      $t"
      continue
    fi
  fi
  echo "FAILED  $t"
  # What it said last, so a failure on CI can be read from the job's log.
  printf '%s\n' "$out" | tail -n 12 | cut -c1-200 | sed 's/^/          /'
  failed=1
done
if [ -z "$*" ]; then
  if scripts/test-host.sh 2>&1 | grep -q '^done$'; then echo "ok      locktest (host)"; else echo "FAILED  locktest (host)"; failed=1; fi
fi
exit $failed
