<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Positioned writes through append descriptors

The storage fixture can append a log record with a placeholder header, backpatch
four header bytes with pwrite, and verify the complete file before reporting
Saved. The runner reboots the VM and checks the original token and file bytes.

Build the extra fixture family with
`python3 tests/apps/fixtures.py build/append-ipa --append`.
It uses ten payload sizes from 8 through 65537 bytes. Run it through the existing
batch runner using a stopped, account-free device, as described in tests/apps/README.md.

## Observations

The 0.18.4 kernel failed save/readback on both tested baseline payloads (8 and 31
bytes). It reported successful writes, but Linux appended the replacement header.
On the Carryseed candidate, all ten samples passed install, cold start, save/readback
and reboot/restore, for 40 successful phases.

The independent ABI test uses scalar and vectored positioned writes and then an
ordinary write through a duplicate. XNU records an 8-byte file, ABCDlog!, an unchanged
position and O_APPEND still set. The unmodified iDroid engine at
ce8ffc887e752f30e71e89ad6fd9f71047a9a743 records a 12-byte file, ....logABCD!.
The patched upstream engine records XNU's bytes and passes comparison. It also passes
fcntlhint, flock, locktype and seekdata ABI checks and the existing pwritev and
preallocate guest tests.

Carryseed's Linux 6.12 VM uses RWF_NOAPPEND directly. The proposed iDroid fix also
handles Android hosts without it by reopening a regular file in a private helper
file table. A separate build that requests an unsupported flag passes the same
ABI comparison through that fallback.

These are self-owned synthetic samples. They do not establish a failure in a
particular third-party app. Upstream engine tests ran in networkless arm64 Linux
containers with read-only firmware mounts. No full Android device boot was tested.
AIO is outside this change. Logs, firmware and generated binaries remain local.

The three existing third-party business scenarios (iVim, Runestone and ScriptWidget)
passed all 12 phases on the Carryseed adaptation, with no new crashes. The 20
automation unit tests and all 69 native XNU ABI checks passed.

The upstream contribution is [iDroid #6064](https://github.com/tiann/iDroid/pull/6064).
It includes the kernel fix, independent ABI source and observed XNU records.
The Carryseed adaptation remains on fix/append-positioned-write for review.

## 0.18.5 release verification

The notarized 0.18.5 (161) ZIP passed signature, stapled-ticket and Gatekeeper
checks. On an isolated disk clone, its bundled kernel passed all 24 selected ABI
checks including pwriteappend, the decmpfs reproducer, and Settings and Calculator
foreground/text checks. Firmware preparation tests, the 69 native XNU ABI checks,
20 automation unit tests and the website build also passed.

At the release check, iDroid #6064 remained open with no comments or reviews.
Its build-ikernel, build-host and checks jobs passed; other jobs were still running
or queued. Carryseed publication proceeds independently of upstream review.
