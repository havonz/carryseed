<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Apple Account package platform status

This records checks of the optional Apple Account package on `main`, using the companion
`moderntweaks/iauth` fork. The package is separate from Carryseed and is not included in its
download. A real Apple Account sign-in and App Store browsing were checked on one RootHide
iPhone Duo with package `0.4.3+carryseed5`; iCloud sync and App Store downloads or transactions
have not been checked.

| Device | Package setup | Checked on device |
| --- | --- | --- |
| iPhone 14 (`iPhone14,7`, iOS 27.2.1) | Rootless | Package install, cold-boot daemon startup, anisette/Store/KBSYNC/Mescal HTTP 200, AuthKit anisette data, manual sign-in page reached, no `akd` or Settings crash. |
| iPhone Duo (`iPhone19,4`, iOS 27.2.1) | Rootless and RootHide | The same no-account checks, plus a synthetic NAC signing request on both setups. On RootHide with `0.4.3+carryseed5`, a real account signed in; App Store Today and Search loaded, including after ending and reopening the app. Rootless has not had a real sign-in check. |
| Other iPhones and iPads | Not checked | The iOS package and Carryseed auth job have no Duo-only model gate; these devices still need package installation and runtime checks. |
| Apple TV 4K (`AppleTV14,1`, tvOS 27.3) | Not supported | General network checked separately below; authentication package not installed. |

The iPhone 14 and Apple TV checks did not enter account credentials. The RootHide Duo was
signed in manually; its account data remains on that device and is not part of this repository.

## Apple TV networking

On a new Apple TV 4K test device, Settings > Network displayed the Carryseed Wi-Fi
network, address `192.168.127.2`, router `192.168.127.1`, and local DNS
`127.0.0.1`. A tvOS app made for this check fetched
`https://www.apple.com/library/test/success.html` with HTTP 200 and a 68-byte
response. This exercises a real tvOS app's DNS, TLS, and HTTP path. The Apple TV
app separately displayed “Check your Internet connection” before account sign-in.
The network probe also returned HTTP 200 after a cold restart.
That service error does not establish a general network failure; it remains to be
diagnosed on the service/account path.
The probe's source and reproduction steps are in
[`tests/devices/tv-network-probe`](../tests/devices/tv-network-probe/README.md).

![Apple TV test app showing HTTPS 200](images/tv-network-https.png)

## What tvOS authentication needs

The iOS package cannot be installed unchanged on tvOS:

1. `tools/fwprep/devices.json` sets `packages` to false for Apple TV, and
   `tools/fwprep/launchd.go` excludes `isTV` from the optional auth jobs.
   Carryseed's current bootstrap inputs in `tools/fwprep/jb.go` are the iOS
   `iphoneos-arm64` packages. tvOS needs a separately verified package runtime
   and package architecture; switching the model flag alone would install the
   wrong binaries.
2. The fork's `build.sh` builds Mach-O files for the iOS platform. The loader,
   compatibility library, and self-test compile against the tvOS SDK in a
   preliminary check. `idroid-anisetted` does not compile yet because its optional
   auto-self-test uses `fork` and `execl`, which the tvOS SDK marks unavailable.
   Its third-party dependencies and the NAC service also need tvOS builds and
   runtime checks.
3. The tvOS account and store process targets and AuthKit behavior must be checked
   on tvOS 27.3 before enabling injection. Then run no-account daemon/HTTP/AuthKit
   checks, inspect crashes, and finally perform a manual test-account sign-in.

The upstream [Procursus package pool](https://apt.procurs.us/pool/main/appletvos-arm64-rootless/)
and [Irisin Apple TV release](https://github.com/Lakr233/Irisin/releases) show that
tvOS package work exists, but neither is wired into Carryseed's current Apple TV
model. No tvOS auth support should be advertised until its own package and runtime
checks pass.
