<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Carryseed kernel and app regression lab

Run from the repository root on an Apple silicon Mac. The host needs Python 3.10+,
Xcode, Docker with arm64 Linux, and Homebrew e2fsprogs. Set `E2FS` to its sbin
directory if installed elsewhere. Build the [VM prerequisites](../../docs/vm.md)
and guest tests first. Use a **stopped test device** with no private accounts,
on the same APFS volume as the output. Device isolation does not disable the
normal guest network. Never use the Mac VM launcher to run unreviewed code.

## 1 · One panel, multiple Carryseed kernels

```sh
# For the multi-version build, use the matching upstream runtime (docs/vm.md).
CARRYSEED_RUNTIME="$PWD/work/runtime/Carryseed.app" tools/mac-panel/build.sh --lab
scripts/build-guest.sh
scripts/build-ikernel.sh 2faf5034
scripts/build-ikernel.sh c4e0d03d
export DEVICE="$HOME/Library/Application Support/Carryseed/Devices/YOUR-TEST-UUID"
python3 tests/apps/lab.py "$DEVICE" 2faf5034 build/aa1 munmap renamenofollow
python3 tests/apps/lab.py "$DEVICE" 2faf5034 build/aa2 munmap renamenofollow
python3 tests/apps/lab.py "$DEVICE" c4e0d03d build/bb1 munmap renamenofollow
python3 tests/apps/lab.py "$DEVICE" c4e0d03d build/bb2 munmap renamenofollow
python3 tests/apps/compare.py build/aa1 build/aa2 build/bb1 build/bb2
```

The two old-kernel runs should exit 1 with complete, divergent ABI records.
Keep the same guest binaries and XNU records for all four runs. For other
revisions, rebuild the panel and base image if the contract changes. The
builder uses committed sources only. It caches the stripped static binary by
source tree, builder image and script. `IKERNEL_BUILDER` selects an existing
compiler image with GCC, CMake and Ninja.

The lab panel is a separate build in `build/lab-panel`. The runner passes the device's
model and firmware build to the panel and checks the reported build before booting.
Prepared snapshots retain the build. Older iPhone 14 disks follow the same standalone
iOS 26 library convention as the Mac app. When moving a legacy disk outside its original
library, save its firmware build in `device.plist` first.

The normal app always
uses its bundled image. Every run requires a new output directory. The launcher
takes nonblocking locks on vm.lock and data.img for cloning, checks selected
kernel/host headers, boot arguments, init and fwprep sources, and patches a
private APFS clone of the bundled ext4 image. It reads the written files back,
checks ext4 and makes the result read-only. A VM-side observer hashes the
executing process through Linux /proc. A missing or mismatched hash stops the run.
These are compatibility checks for reviewed Carryseed revisions, not a sandbox
for arbitrary binaries. Each worker has its own disk, preferences, VM sockets,
forwarded ports, logs and control connection. Cleanup waits for shutdown and an
exclusive disk lock. After an interruption, inspect any remaining worker before
removing its files. Keep all local artifacts private, including raw error logs.

## 2 · Two independent panels of 100 samples

```sh
python3 tests/apps/fixtures.py build/storage
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/pilot build/storage/samples.json --limit 10
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/sweep build/storage/samples.json --offset 10 --workers 2
python3 tests/apps/report.py build/storage/samples.json build/pilot build/sweep
```

The self-owned SwiftUI fixture generates 100 independently installable bundles
from a single program. Index modulo 10 selects atomic write, rename, copy, hard
link, append, truncate, JSON, property list, symbolic link, or mapped read.
Integer division by 10 selects 8, 31, 255, 4095, 4096, 4097, 16383, 16384, 16385
or 65537 bytes. Reuse the same built IPAs for comparisons. The runner checks IPA
hash, identity and version, verifies foreground and visible text, taps Save, and
checks a fresh token and the complete payload. After a batch reboot each sample
must read the same token and validate the bytes again. The 100 cases measure
storage and app lifecycle behavior. They give no third-party compatibility rate.

```sh
python3 tests/apps/fixtures.py build/real --catalog work/app-tests/tested-apps.json
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/inventory build/real/samples.json --mode installed
python3 tests/apps/report.py build/real/samples.json --inventory build/local-apps.json
```

The second command checks the actual device clone. The third is an alternative
when a previous `carryseed apps` result is available. The local catalog import
takes the first 100 rows by ascending sample number, preserving input order for
ties, and pins bundle, version and build. Keep the manifest locally for future
runs. The historical manifest used for the initial inventory has SHA-256
`b305bbd0db0ccf98873b991a9852833c4f524776dbec668b9e5c8d84d4bd225a`.
No purchase, download or login occurs. Missing packages and mismatched versions
are blocked. An inventory match alone leaves cold, task and reopen unrun.

For authorized local IPAs, place `BUNDLE.ipa` beside the manifest and provide
its `sha256`. To add a real task, change the row to `scenario: tap-v1` and give
exact OCR strings for `ready`, `tap`, `done` and `restored`. Use safe, reversible
local actions on a dedicated test account. Optional `blockers` maps reasons
such as account, region and network to exact visible strings. An unmatched
screen or no OCR text is not enough to diagnose a blank screen or a crash.
Review new crash reports separately. Use the app-specific assertion appropriate
to the task before publishing any compatibility conclusion.

Use `--mode prepare` on an uninstalled source to retain an explicitly requested
prepared disk at OUTPUT/prepared after every install has been verified. Use
that directory as DEVICE with `--mode installed` to run without reinstalling.
In installed mode the install field records identity verification only. Prepare
with one worker for a single shared baseline. Prepared disks retain all data of
the test source and must remain under local control.

### Reusable real-app suite

Use a dedicated directory of trusted, authorized, directly installable IPAs.
The staging tool scans its top level, checks the app identifier and both version
fields and copies matching packages into a new local directory. The original
catalog stays fixed. Each selected package gets a SHA-256 pin. Conflicting
packages for one version stop staging. Inspect `availability.json` for the
full denominator, missing packages and mismatched versions. Exit 1 indicates
incomplete coverage. An explicit subset can still run if nonempty. Keep its
results separate from the full catalog and the self-owned fixtures.

```sh
python3 tests/apps/real.py build/real/samples.json "$IPA_DIR" build/staged
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/preload build/staged/samples.json --mode prepare
python3 tests/apps/batch.py build/preload/prepared 2faf5034 build/check build/preload/prepared/samples.json --mode installed --workers 2
```

To reuse apps already present on a stopped test device, make a separate local
JSON array. Each row needs `bundle`, `version`, `build` and `scenario`.
Set the scenario to `launch-v1`. Capture verifies installed versions only,
so it rejects an IPA hash. For crash matching when bundleID is absent, an
optional `executable` must give the verified AppName.app/Executable pair.

```sh
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/pin build/local-pilot.json --mode capture
python3 tests/apps/batch.py build/pin/prepared 2faf5034 build/replay-pilot build/pin/prepared/samples.json --mode installed
```

Both snapshot modes require a single worker and all selected identities to
pass. Replays check membership, versions and package pins against the receipt
and recheck installed versions in the VM. Keep the prepared directory private.
Use the same scenario file for all four comparison runs.

`launch-v1` without a selector checks three seconds of foreground presence on
cold launch and again after reboot. It cannot establish UI readiness. Set
`ready` to an exact OCR string for a page assertion and optionally `restored`
to a different string expected after reboot. The summary separates
`foreground_pass`, `ready_pass` and `full_pass`. Launch checks skip the task
phase. A first-run welcome or subscription page can differ from the next launch.

### Three business tasks

Use a disposable English iPhone Duo snapshot (1078 × 1568) with a clean
iVim 2.55 (4) buffer, Runestone 1.6.2 (1) on first launch with no documents
and ScriptWidget 27.2.11 (27035) with its starter templates. Do not use a
personal device. The recipes check foreground and display size, and guard
taps with frame IDs. They target this specific layout and app versions.

```sh
python3 tests/apps/business.py build/business.json
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/business-pin build/business.json --mode capture
python3 tests/apps/batch.py build/business-pin/prepared 2faf5034 build/business-run build/business.json --mode installed
```

iVim writes orchard.txt and reads the saved text after a reboot. Runestone
dismisses the subscription sheet, creates a plain text file, verifies the
file size in Browse and reads the content back after reboot. ScriptWidget
renders its bundled empty template and repeats the preview after reboot.
No purchase, login or external widget installation is part of these checks.

### Fault diagnostics

On a failed UI phase or control error the runner attempts to collect evidence
under the private worker directory in evidence/BUNDLE/PHASE. For a new crash it
matches the bundle or the exact app/executable suffix of the reported process
path. Otherwise it checks two foreground screenshots one second apart, then
requests the app's live stacks and logs. Network errors and loading stalls
require matching visible messages. White screens require two nearly white
images with a blank center, allowing for iPad window borders. These are observed
symptoms. A network message alone cannot establish the cause of a transport
failure. Unmatched evidence remains unknown. Never publish raw screenshots,
stacks, crash reports or logs without reviewing them for private data.

```sh
python3 tests/apps/fixtures.py build/faults --faults
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/fault-run build/faults/samples.json
python3 tests/apps/diagnostics.py build/fault-run
```

The middle command should exit 1 because the four fixtures deliberately fail.
The final check requires all four expected labels, verified kernel boots,
three sets of live frames and screenshots, and crash frames. The network
fixture displays a controlled error message without making a network request.

## 3 · Repeat and locate

For a prepared snapshot with a receipt, run both kernels twice with the same
manifest. Each pair uses two isolated VMs. The launcher serializes the short
clone step in one process, keeping both source locks intact. Use
`--parallel 1` on a memory-constrained host. Avoid starting independent
launchers simultaneously against the same snapshot.

```sh
python3 tests/apps/matrix.py build/pin/prepared c4e0d03d 2faf5034 build/matrix build/pin/prepared/samples.json
```

Inspect comparison.json and the four worker directories a1, a2, b1 and b2.
Each phase compares status, reason and symptom across repeats. Launch-only
tasks are skipped. The command exits nonzero on regressions, inconsistent
repeats, persistent failures or inconclusive checks. A passing foreground
check only establishes foreground presence for the selected interval.

Use `--workers 2` for two independent devices. Start with one and check available
memory before increasing concurrency. A worker runs one case at a time. Its
results.json is checkpointed after each phase. The summary distinguishes full
passes, inventory checks, control timeouts and completed cases per hour. The
sampled process-tree RSS can count shared pages more than once.

```sh
python3 tests/apps/batch.py "$DEVICE" 2faf5034 build/retry build/storage/samples.json \
  --retry build/sweep/worker-0/results.json --retry build/sweep/worker-1/results.json
python3 tests/apps/report.py build/storage/samples.json build/pilot build/sweep build/retry
```

Supply reports in time order. Retries never overwrite the initial result. A
blocked control request or unavailable sample is inconclusive. Use compare.py
with four independent matching runs for the same shard or matching worker groups. It requires a stable
pass followed by the same failure twice for a regression. For a stable ABI
reproducer on minimal arm64 Linux use the following commands.

```sh
python3 tests/apps/offline.py munmap "$FIRMWARE" build/fix --range c4e0d03d 2faf5034 --fix
python3 tests/apps/offline.py munmap "$FIRMWARE" build/regression --range "$GOOD" "$BAD"
```

FIRMWARE contains only a locally prepared system loader at usr/lib/dyld and
arm64e cache files at System/Library/Caches/com.apple.dyld. Supply compatible
system files from your own prepared firmware. The container mounts only these,
the selected kernel and the guest test, read-only, with no network or device
disk. Use tests that need only /tmp and the loader. The first command looks
for the first passing revision, so Git prints “bad” for the fixed side. The
second finds the first failure. Both verify endpoints twice, use an isolated
Git clone with --no-checkout, and return 125 to Git on unbuildable, incomplete
or unstable intermediate results. Inspect boundary.json, range.log and bisect.log for skips
and ambiguous ranges. Keep test inputs fixed until the search finishes.

## 4 · Give the smallest test back

Follow [the weekly review](../../docs/layers.md) for imports. Review the pinned
upstream source and build scripts locally before the following manual build.
It requires the Android NDK, CMake and Ninja. The scanner never builds upstream.

```sh
up=a3cceb6e0b761d7899363f46a7b4b23e3116329b
scripts/build-idroid-lab.sh "$up"
python3 tests/apps/offline.py renamenofollow "$FIRMWARE" build/replay --engine "build/idroid-lab/$up/ikernel"
python3 scripts/idroid-export.py ae1d4051 --abi renamenofollow --tip "$up" \
  --title "abi: check both symlink parents under RENAME_NOFOLLOW_ANY" \
  --run build/aa1 --replay build/replay --out build/contribution
```

For another commit pass explicit eligible source paths after its SHA. Keep a
fix separate from a test. The tool checks against the exact upstream tree on
a temporary branch, retains source and sign-off, and writes change.patch and
PR.md locally. For ABI exports it checks the XNU run, guest binary and records
when evidence is supplied. Inspect the patch and draft for privacy, license,
accuracy, current upstream behavior and missing verification before posting.
No branch or PR is sent. Offline tests for the tools are
`python3 -m unittest discover -s tests/apps` and `python3 scripts/test-idroid-sync.py`.
