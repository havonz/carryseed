// SPDX-License-Identifier: GPL-3.0-or-later
import SwiftUI

struct StoreInventory {
    var versions: [String: String] = [:]
    var builds: [String: String] = [:]
    var environment: StoreEnvironment?
}

struct StoreEnvironment: Codable, Equatable {
    let model, osBuild, packages, carryseed, build: String
}

struct StoreCheck: Decodable {
    enum Stage: String, Decodable { case pass, fail, blocked, notRun = "not_run" }
    enum Rating: String { case verified = "Verified", limited = "Limited", fails = "Fails", untested = "Untested" }
    let storeID: Int64
    let bundleID, version, build, date, task, limitation, deviceName: String
    let environment: StoreEnvironment
    let install, launch, use, reboot: Stage
    let reviewed, usable: Bool
    let cleanFailures: Int

    var rating: Rating {
        guard reviewed, !version.isEmpty, !build.isEmpty, !task.isEmpty else { return .untested }
        let stages = [install, launch, use, reboot]
        if stages.allSatisfy({ $0 == .pass }), usable, limitation.isEmpty, cleanFailures == 0 { return .verified }
        guard stages.contains(.fail), !limitation.isEmpty else { return .untested }
        if usable, install == .pass, launch == .pass { return .limited }
        return !usable && cleanFailures >= 2 && [install, launch, use].contains(.fail) ? .fails : .untested
    }
}

struct StoreCatalog: Decodable {
    let schema: Int
    let checks: [StoreCheck]

    static let bundled: StoreCatalog? = {
        guard let url = Bundle.main.url(forResource: "compatibility", withExtension: "json"),
              let data = try? Data(contentsOf: url) else { return nil }
        return try? JSONDecoder().decode(StoreCatalog.self, from: data)
    }()

    struct Result {
        let current: StoreCheck?
        let history: [StoreCheck]
        var rating: StoreCheck.Rating { current?.rating ?? .untested }
    }

    // A storefront listing has a marketing version only. Never silently pick one of
    // several builds or transfer a rating to a known different installed build.
    func lookup(_ app: StoreApp, environment: StoreEnvironment?, build: String?) -> Result {
        guard schema == 1 else { return Result(current: nil, history: []) }
        let all = checks.filter { $0.bundleID == app.bundleID && $0.storeID == app.id }
            .sorted { $0.date > $1.date }
        let matches = all.filter {
            $0.environment == environment && $0.version == app.version &&
            (build == nil || build == $0.build)
        }
        guard matches.count == 1, let match = matches.first else { return Result(current: nil, history: all) }
        return Result(current: match, history: all.filter {
            $0.environment != environment || $0.version != app.version || $0.build != match.build
        })
    }
}

struct StoreCompatibilityCard: View {
    let result: StoreCatalog.Result
    @State private var expanded = false
    @Environment(\.colorScheme) private var scheme
    private var success: Color {
        scheme == .dark ? .green : Color(red: 0.02, green: 0.39, blue: 0.19)
    }

    private var style: (String, Color) {
        switch result.rating {
        case .verified: ("checkmark.seal.fill", success)
        case .limited: ("exclamationmark.triangle.fill", .orange)
        case .fails: ("xmark.circle.fill", .red)
        case .untested: ("questionmark.circle", .secondary)
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("App compatibility").font(.headline)
                Spacer()
                Label(result.rating.rawValue, systemImage: style.0)
                    .font(.caption.bold()).foregroundStyle(style.1)
                    .padding(.horizontal, 8).padding(.vertical, 4)
                    .background(style.1.opacity(0.12), in: Capsule())
            }
            if let check = result.current {
                evidence(check)
            } else {
                Text("No confirmed result for this version and device setup.")
                    .font(.callout).foregroundStyle(.secondary)
            }
            if !result.history.isEmpty {
                DisclosureGroup("Other test records (\(result.history.count))", isExpanded: $expanded) {
                    ForEach(result.history.indices, id: \.self) { i in
                        VStack(alignment: .leading, spacing: 5) {
                            Divider()
                            Text(result.history[i].rating.rawValue).font(.caption.bold())
                            evidence(result.history[i])
                        }
                    }
                }.font(.caption)
            }
        }
        .fixedSize(horizontal: false, vertical: true)
        .padding(12).background(.quaternary.opacity(0.5), in: RoundedRectangle(cornerRadius: 12))
    }

    @ViewBuilder private func evidence(_ check: StoreCheck) -> some View {
        let env = check.environment
        Text(check.task).font(.callout)
        if !check.limitation.isEmpty { Text(check.limitation).font(.callout.bold()) }
        let steps = [("Install", check.install), ("Launch", check.launch), ("Task", check.use), ("Reopen", check.reboot)]
        ViewThatFits(in: .horizontal) {
            HStack(spacing: 10) { stages(steps) }
            VStack(alignment: .leading) { stages(steps) }
        }
        Text("Tested \(check.version) (\(check.build)) · \(check.deviceName) · \(env.osBuild) · \(env.packages)")
            .font(.caption).foregroundStyle(.secondary)
        Text("Carryseed \(env.carryseed) (\(env.build)) · \(check.reviewed ? "Maintainer" : "Under review") · \(check.date)")
            .font(.caption).foregroundStyle(.secondary)
    }

    private func stages(_ steps: [(String, StoreCheck.Stage)]) -> some View {
        ForEach(steps.indices, id: \.self) { index in
            let (title, stage) = steps[index]
            let status = stage.rawValue.replacingOccurrences(of: "_", with: " ")
            Label(title, systemImage: stage == .pass ? "checkmark.circle.fill" :
                    stage == .fail ? "xmark.circle.fill" : stage == .blocked ? "pause.circle" : "minus.circle")
                .font(.caption).foregroundStyle(stage == .pass ? success : stage == .fail ? .red : .secondary)
                .help(status).accessibilityLabel("\(title), \(status)")
        }
    }
}
