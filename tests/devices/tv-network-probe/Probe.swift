// SPDX-License-Identifier: GPL-3.0-or-later
import Foundation
import SwiftUI

@main struct TVNetworkProbe: App {
    var body: some Scene { WindowGroup { ProbeView() } }
}

struct ProbeView: View {
    @State private var result = "Checking public HTTPS…"

    var body: some View {
        VStack(spacing: 28) {
            Text("Carryseed tvOS Network Test")
            Text(result)
        }
        .font(.largeTitle)
        .task {
            do {
                var request = URLRequest(url: URL(string: "https://www.apple.com/library/test/success.html")!)
                request.cachePolicy = .reloadIgnoringLocalCacheData
                request.timeoutInterval = 20
                let (data, response) = try await URLSession.shared.data(for: request)
                let code = (response as? HTTPURLResponse)?.statusCode ?? 0
                result = "HTTPS \(code), \(data.count) bytes"
            } catch {
                let nsError = error as NSError
                result = "HTTPS failed: \(nsError.domain) \(nsError.code)"
            }
        }
    }
}
