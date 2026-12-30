<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Store compatibility checks

The Mac app reads the bundled `compatibility.json` offline. Only publish reviewed
observations. Keep one record per store ID, bundle ID, app version and build,
Carryseed version and build, device model, firmware build and package mode.
The host fields describe this batch. No account identifiers, device serials,
screenshots, downloaded apps or raw logs belong in the catalog.

## Repeating the 0.17.2 checks

Use an isolated device. Check the model and the active package mode, including
whether safe mode is on. A saved preference alone cannot confirm the running mode.
Use a free app already available to the test account. Verify its ID, price and
version in the Mac store window. Install and compare the version and build in
`carryseed apps` with the test record. Launch by bundle ID and verify the
foreground app and a recognizable screen. Shut down the guest completely,
restart it, open the app again and check the task result.

- iVim 2.55 (4) on stock iPhone 14, stock iPad mini and RootHide iPhone Duo.
  Dismiss optional sign-in and notifications, and choose **Disable for Now** for
  Auto Restore if offered. Tap the editor, type `icarryseed`, press Escape and
  enter `:w carryseed.txt`. Check the write confirmation. After restart dismiss
  any prompts before typing `:e carryseed.txt`. Verify the first line is
  `carryseed` and the status line shows the file was read.
- Goodnotes 7.2.4 on RootHide iPhone Duo. The first launch and the launch after
  restart reached sign-in. Notebook editing requires an account and remains untested.
- TradingView 2.146.1 on RootHide iPhone Duo. The first launch and the launch
  after restart reached sign-in. Watchlist creation remains untested.

The last two records have `use: blocked` and `reboot: pass`. Reopening only
confirms reaching the same screen. External blockers do not count as app failures.
For a failure, record the limitation and number of clean reproductions.
The UI derives the rating from the stages and review, never from a supplied badge.
For a new Carryseed build retain prior records as history until retested.

## Offline checks

From the repository root on macOS run

```sh
mkdir -p build
swiftc -parse-as-library tools/mac-panel/AppStoreWindow.swift tools/mac-panel/StoreCompatibility.swift tests/store/StoreTests.swift -o build/store-tests
build/store-tests
python3 tools/mac-panel/cli/test_mcp.py
```
