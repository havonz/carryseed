// SPDX-License-Identifier: GPL-3.0-or-later

import Foundation

let carryseedFolder = "Carryseed"

let controlSocketPath: String = {
    if let path = ProcessInfo.processInfo.environment["CARRYSEED_CONTROL_SOCKET"], !path.isEmpty { return path }
    return URL.applicationSupportDirectory.appendingPathComponent(carryseedFolder).appendingPathComponent("control.sock").path
}()
