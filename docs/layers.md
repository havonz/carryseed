<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Carryseed layers and iDroid backports

We use the boundaries in [iDroid #5175](https://github.com/tiann/iDroid/pull/5175)
to review changes while keeping source paths comparable across the two repositories.
The [upstream contracts](https://github.com/tiann/iDroid/tree/253cf7720e362febbb0568401c824f63fe15e13f/docs/contracts)
distinguish existing interfaces from proposals. Carryseed still calls Linux directly.
There is no common platform API or universal link handshake to depend on.

## What belongs where

| Layer | Carryseed today | Review a change against |
| --- | --- | --- |
| L0 substrate | libkrun, Linux arm64, `vm/`, `docker/`, trap entry and signal handling | VM boot, guest page alignment, seccomp and CPU features |
| L1 kernel core | Darwin BSD, Mach, IPC, VM, kqueue and pthread semantics in `kernel/` | XNU observations, host tests and [ABI comparisons](../tests/abi/README.md) |
| L2 device model | IOKit, identity, IOSurface, device and network services | Model-specific capabilities and firmware behavior |
| L3 host links | Panel and audio in `kernel/hostlink.h`, GPU in `kernel/gpu_link.h`, VM relays | Both peers, framing, disconnects and missing capabilities |
| L4 host backend | `tools/mac-panel/`, Metal presentation and Mac input | [Mac architecture](mac-architecture.md), boot, input, audio and display |

The table describes responsibilities. A single translation unit can cover several of them.
Keep host choices at the transport or backend boundary. For example, extend a panel record
in both peers and test old peers before relying on it. The Android buffer exchange described
in `display_link.h` does not specify how the Mac presents a frame.

GPU changes span L3 and L4 and follow the [GPU patch process](../gpu/README.md).
Firmware preparation runs before boot. Keep device registration and cache changes in
`tools/fwprep` and bump the relevant cache version when a prepared root needs repatching.

## Weekly review

The **iDroid backports** workflow runs Mondays at 02:17 UTC and on manual dispatch.
It fetches upstream main into a bare repository and uploads the **idroid-backports** artifact.
It has read-only repository access. It never executes upstream code, pushes a branch or merges.
The summary links to each candidate. The artifact contains a text index, JSON with all paths
and both revisions, and a separate mail patch for each candidate.

The ledger in `scripts/idroid-reviewed.tsv` records a full upstream SHA, decision
and rationale or review reference separated by tabs. Reviewed changes remain
visible without another mail patch. Use `take`, `adapt`, `defer` or `skip`. A
change in circumstances requires a fresh review of a deferred entry. Remove
that row temporarily to reconsider one commit, or use `--decisions /dev/null`
for a historical replay. The report's `reviewed_through` stops at the first
gap. Only a reviewed change to the cursor advances it.

The cursor in `scripts/idroid-base` starts at the common ancestor. Every run revisits the
unreviewed range against Carryseed HEAD, ignoring uncommitted edits. Each upstream mainline
commit is considered as a whole, in chronological order. The explicit L1 list in
`scripts/idroid-sync.py` is deliberately narrower than the architecture table.

| Status | Meaning |
| --- | --- |
| `ready` | An allowlisted L1 change, optionally with test sources and ABI records, applies independently to HEAD. Check dependencies, license, sign-offs and behavior before use. |
| `conflict` | The patch needs adaptation or an earlier change. Check whether Carryseed already implements it differently. |
| `reverse-applies` | The reverse patch applies. This hints at an existing backport but cannot establish equivalent behavior. |
| `review` | Everything else, including merges, mixed layers, unknown paths, binary files, deletions and mode changes. Review the full upstream diff. |

## Reproduce locally

Use Python 3.9+ and modern Git from the repository root. Run the clone once, then fetch
on subsequent runs. Each output directory must be new.

```sh
git clone --bare --single-branch --branch main --no-tags https://github.com/tiann/iDroid.git work/idroid-sync.git
git -C work/idroid-sync.git fetch --no-tags origin refs/heads/main:refs/heads/main
out=work/backports-$(date +%Y%m%d-%H%M%S)
python3 scripts/idroid-sync.py --out "$out"
grep '^ready ' "$out/report.txt"
```

Use `--repo` with an existing clone and `--tip refs/remotes/upstream/main` to select its
remote branch. For a bounded replay, pass a full exclusive `--base` SHA and an inclusive
`--tip`. A missing first-parent cursor stops the scan. Investigate history rewrites before
choosing a new base.

On a clean topic branch, inspect a single patch and its subsequent upstream fixes.
For example, [iDroid #3516](https://github.com/tiann/iDroid/commit/8f95ea97f460a1157334ebcc351872523e93fadc)
supplied Carryseed's zero-length munmap fix and ABI test. For a historical replay,
generate the report on the pre-fix tree with an empty ledger:

```sh
out=work/replay-$(date +%Y%m%d-%H%M%S)
python3 scripts/idroid-sync.py --decisions /dev/null --out "$out"
patch="$out/8f95ea97f460a1157334ebcc351872523e93fadc.patch"
less "$patch"
git am -s "$patch"
scripts/build-guest.sh
scripts/test-abi.sh xnu munmap
```

Run the matching guest comparison under ikernel and the affected host and guest tests
before merging. Preserve the author and the generated upstream commit trailer. Review each
patch against the current tree again after taking another one. Never apply the directory
as a series.

Advance `scripts/idroid-base` in a reviewed change only through a **contiguous** range of
decided commits. Record any deferred SHAs and reasons in the review before moving past them.
An artifact expiring or a scheduled job succeeding never advances the cursor.


See [the regression lab](../tests/apps/README.md) for the reverse path. Use
`scripts/idroid-export.py` to prepare a selected source-only patch and local
PR draft after checking the latest upstream tests and running a reproducer.

## Bidirectional review

Use a full Carryseed checkout and run the following after fetching the upstream mirror.

```sh
python3 scripts/idroid-flow.py --out work/patch-review
```

This runs the inbound scanner and writes flow.json alongside its report.
The weekly workflow uses the same command. The immutable fork point in
scripts/idroid-fork stays separate from the moving review cursor. Signed
single-parent L1 commits and new portable test files are considered for
export. A candidate passes a text and path check and applies to a temporary
upstream index. A mixed kernel change requires review. Inspect the source
commit for dependencies, later local fixes and duplicated upstream behavior.
File names and a clean application cannot prove novelty or correctness.

Record selected imports and contributions in scripts/idroid-links.json.
An import links the full upstream and local SHAs, its scope and any earlier
prerequisites. Keep the Upstream-commit trailer even when adapting a subset.
Use a non-squashing merge to retain recorded commit IDs. A partial import
leaves the original mixed change available for review. Later edits matching
distinctive names are hints for human review. Only explicit prerequisites
are enforced by ancestry checks.

For a tracked ABI export keep its source commit and test name pinned. Leave
pr null until an authorized submission exists. Enter the numeric iDroid PR
after submission. With --refresh, gh reads that PR's draft, open, closed or
merged state. The weekly job can refresh these links with read-only access.
No unsubmitted patch is sent. See the [0.18.4 validation](testing/0.18.4-patches.md)
for the local regression and export command.
