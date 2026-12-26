// SPDX-License-Identifier: GPL-3.0-or-later

import Foundation

// Both builds offer iPhone14,7. Opening its disk with the other firmware would
// reuse a different system's installation and caches.
#if CARRYSEED_IOS26
let carryseedFolder = "Carryseed-XXTouch26"
#else
let carryseedFolder = "Carryseed"
#endif

let controlSocketPath: String = {
    if let path = ProcessInfo.processInfo.environment["CARRYSEED_CONTROL_SOCKET"], !path.isEmpty { return path }
    return URL.applicationSupportDirectory.appendingPathComponent(carryseedFolder).appendingPathComponent("control.sock").path
}()
