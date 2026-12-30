// SPDX-License-Identifier: GPL-3.0-or-later
// A Mac-side App Store browser. The optional ipatool-rs executable handles Store accounts and
// downloads; Carryseed receives only a verified, locally prepared IPA for its existing installer.
import AppKit
import SwiftUI

struct StoreApp: Decodable, Identifiable {
    let id: Int64
    let bundleID: String
    let name: String
    let version: String
    let price: Double
    let artworkURL: String?
}

struct StoreMeter {
    private var samples: [(time: TimeInterval, bytes: UInt64)] = []

    mutating func update(_ bytes: UInt64, total: UInt64?, now: TimeInterval) -> String {
        if let last = samples.last, bytes < last.bytes { samples.removeAll() }
        samples.append((now, bytes))
        while samples.count > 2 && now - samples[1].time > 4 { samples.removeFirst() }
        guard let first = samples.first, now - first.time >= 0.5, bytes > first.bytes else { return "" }
        let rate = Double(bytes - first.bytes) / (now - first.time)
        let speed = ByteCountFormatter.string(fromByteCount: Int64(clamping: UInt64(min(rate, 1e18))), countStyle: .file) + "/s"
        guard let total, total > bytes else { return speed }
        let seconds = ceil(Double(total - bytes) / rate)
        guard seconds < 86400 else { return speed }
        let remaining = seconds < 60 ? "\(Int(seconds)) sec" : "\(Int(ceil(seconds / 60))) min"
        return "\(speed)  ·  About \(remaining) left"
    }
}

extension StoreApp {
    func action(installed: String?) -> String {
        guard let installed else { return "Get and Install" }
        let numeric = { (v: String) in
            !v.isEmpty && v.components(separatedBy: ".").allSatisfy { UInt64($0) != nil }
        }
        if numeric(installed), numeric(version), installed.compare(version, options: .numeric) == .orderedAscending {
            return "Update"
        }
        return "Reinstall"
    }
}

private struct StoreResults: Decodable { let apps: [StoreApp] }
private struct StoreAccount: Decodable { let name: String; let email: String; let country: String? }
private struct StoreIntegration: Decodable { let protocolVersion: Int; let version: String
    private enum CodingKeys: String, CodingKey { case protocolVersion = "protocol", version }
}
private struct StoreDownload: Decodable { let output: String; let decryptedOutput: String?; let report: String? }
private struct StoreEvent: Decodable { let event: String; let stage: String; let completed: UInt64; let total: UInt64? }

enum StoreTransferPhase: Int, CaseIterable, Identifiable {
    case account, download, prepare, install

    var id: Int { rawValue }
    var title: String {
        switch self {
        case .account: "Account"
        case .download: "Download"
        case .prepare: "Prepare"
        case .install: "Install"
        }
    }
    var symbol: String {
        switch self {
        case .account: "person.crop.circle"
        case .download: "arrow.down.circle"
        case .prepare: "checkmark.shield"
        case .install: "iphone.gen3"
        }
    }
}

private enum StoreProblem: LocalizedError {
    case missingTool
    case incompatibleTool
    case command(String)
    case badResponse

    // Never expose subprocess stderr, which can contain account names or signed URLs.
    static func guidance(_ raw: String) -> String {
        let text = raw.lowercased()
        if ["no space", "disk full", "os error 28", "not enough space"].contains(where: text.contains) {
            return "Free up storage on this Mac, then try again."
        }
        if ["not signed", "sign in", "login", "unauthorized", "session", "authentication", "401"].contains(where: text.contains) {
            return "Sign in again with IPATOOL-RS, then click Refresh."
        }
        if ["network", "timed out", "connect", "dns", "request", "offline"].contains(where: text.contains) {
            return "Check your internet connection and try again."
        }
        if text.contains("not found") { return "This app may be unavailable in the selected region." }
        return "Check your account and Mac authorization in IPATOOL-RS, then try again."
    }

    var errorDescription: String? {
        switch self {
        case .missingTool: "Install IPATOOL-RS to search and download App Store apps."
        case .incompatibleTool: "Update IPATOOL-RS to version 0.7.0 or later for Carryseed integration."
        case .command(let detail): detail
        case .badResponse: "IPATOOL-RS returned a response Carryseed could not read. Update both apps."
        }
    }
}

// One process at a time: account state and package paths stay in ipatool-rs's own directory.
@MainActor
private final class StoreCommand {
    private(set) var process: Process?

    static func executable() -> URL? {
        if let override = ProcessInfo.processInfo.environment["CARRYSEED_IPATOOL"], !override.isEmpty {
            guard override.hasPrefix("/"), FileManager.default.isExecutableFile(atPath: override) else { return nil }
            return URL(fileURLWithPath: override)
        }
        let path = ProcessInfo.processInfo.environment["PATH"] ?? ""
        let candidates = ["/opt/homebrew/bin/ipatool-rs", "/usr/local/bin/ipatool-rs"]
            + path.split(separator: ":").filter { $0.hasPrefix("/") }.map { String($0) + "/ipatool-rs" }
        return candidates.first(where: { FileManager.default.isExecutableFile(atPath: $0) }).map(URL.init(fileURLWithPath:))
    }

    func cancel() { if process?.isRunning == true { process?.terminate() } }

    func run(_ arguments: [String], onEvent: @escaping @MainActor (StoreEvent) -> Void = { _ in }) async throws -> Data {
        try Task.checkCancellation()
        guard let executable = Self.executable() else { throw StoreProblem.missingTool }
        let child = Process()
        child.executableURL = executable
        child.arguments = arguments
        child.standardInput = FileHandle.nullDevice
        let out = Pipe(), err = Pipe()
        child.standardOutput = out
        child.standardError = err
        try child.run()
        process = child

        let result: (Data, String, Int32) = await withCheckedContinuation { continuation in
            let group = DispatchGroup()
            let message = StoreErrorBuffer()
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                var pending = Data()
                // Read each pipe write promptly, even when the event stream is smaller than 4 KB.
                while true {
                    let chunk = err.fileHandleForReading.availableData
                    if chunk.isEmpty { break }
                    pending.append(chunk)
                    while let newline = pending.firstIndex(of: 10) {
                        let line = Data(pending[..<newline])
                        pending.removeSubrange(...newline)
                        if let event = try? JSONDecoder().decode(StoreEvent.self, from: line), event.event == "progress" {
                            DispatchQueue.main.async { onEvent(event) }
                        } else { message.add(line) }
                    }
                    if pending.count > 16_384 { pending.removeFirst(pending.count - 16_384) }
                }
                if !pending.isEmpty { message.add(pending) }
                group.leave()
            }
            DispatchQueue.global(qos: .userInitiated).async {
                let data = out.fileHandleForReading.readDataToEndOfFile()
                child.waitUntilExit()
                group.wait()
                continuation.resume(returning: (data, message.text, child.terminationStatus))
            }
        }
        process = nil
        guard result.2 == 0 else {
            let detail = result.1.trimmingCharacters(in: .whitespacesAndNewlines)
            throw StoreProblem.command(StoreProblem.guidance(detail))
        }
        return result.0
    }
}

private final class StoreErrorBuffer: @unchecked Sendable {
    private let lock = NSLock()
    private var value = ""
    func add(_ data: Data) {
        lock.lock(); defer { lock.unlock() }
        value += String(decoding: data, as: UTF8.self) + "\n"
        if value.count > 2048 { value = String(value.suffix(2048)) }
    }
    var text: String { lock.lock(); defer { lock.unlock() }; return value }
}

@MainActor
final class StoreModel: ObservableObject {
    @Published var query = ""
    @Published var country = Locale.current.region?.identifier ?? "US"
    @Published var results: [StoreApp] = []
    @Published var selected: StoreApp?
    @Published var account = ""
    @Published var accountName = ""
    @Published var accountCountry = ""
    @Published var status = "Search iPhone apps to get started."
    @Published var detail = ""
    @Published var busy = false
    @Published var progress: Double?
    @Published var transferPhase: StoreTransferPhase?
    @Published var transferAppID: Int64?
    @Published var transferAmount = ""
    @Published var toolReady = false
    @Published var toolInstalled = false
    @Published var desktopInstalled = false
    @Published var installed = false
    var canRetryInstall: Bool { downloadedIPA != nil }

    let deviceName: String
    let platform: String
    var appFamily: String { platform == "ipad" ? "iPad" : "iPhone" }
    private let versions: () async -> StoreInventory?
    private let launch: (String) async -> Bool
    @Published private var inventory = StoreInventory()
    var installedVersions: [String: String] { inventory.versions }

    func compatibility(_ app: StoreApp) -> StoreCatalog.Result {
        let build = installedVersions[app.bundleID] == app.version ? inventory.builds[app.bundleID] : nil
        return StoreCatalog.bundled?.lookup(app, environment: inventory.environment, build: build)
            ?? .init(current: nil, history: [])
    }
    @Published var opening = false
    @Published var transferRate = ""
    private var meter = StoreMeter()
    private var retryAccount = ""
    private var retryRegion = ""
    private let install: (URL) async -> String?
    private let command = StoreCommand()
    private var task: Task<Void, Never>?
    private var workDirectory: URL?
    private var downloadedIPA: URL?
    private var downloadedAppID: Int64?
    private var appliedInitialAccountCountry = false

    var canDownloadInBrowseRegion: Bool {
        !account.isEmpty && !accountCountry.isEmpty && country.trimmingCharacters(in: .whitespacesAndNewlines)
            .uppercased() == accountCountry
    }

    var accountRegionMessage: String {
        if account.isEmpty { return "Sign in to download. Other regions can be searched." }
        if accountCountry.isEmpty { return "Account region unavailable. Update IPATOOL-RS to download." }
        if canDownloadInBrowseRegion {
            return "Your Apple Account downloads from \(accountCountry). Other regions are search-only."
        }
        return "Your Apple Account downloads from \(accountCountry) only. \(country.uppercased()) is search-only."
    }

    init(deviceName: String, platform: String,
         versions: @escaping () async -> StoreInventory?, launch: @escaping (String) async -> Bool,
         install: @escaping (URL) async -> String?) {
        self.deviceName = deviceName
        self.platform = platform
        self.versions = versions
        self.launch = launch
        self.install = install
    }

    func refresh() {
        guard !busy else { return }
        busy = true
        clearResults()
        account = ""
        accountName = ""
        accountCountry = ""
        toolInstalled = StoreCommand.executable() != nil
        desktopInstalled = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "dev.ipatool.rust") != nil
        status = "Checking IPATOOL-RS…"
        task = Task { [self] in
            defer { busy = false }
            do {
                let data = try? await command.run(["integration-info"])
                if Task.isCancelled { status = "Cancelled."; return }
                guard let data,
                      let info = try? JSONDecoder().decode(StoreIntegration.self, from: data)
                else { throw toolInstalled ? StoreProblem.incompatibleTool : StoreProblem.missingTool }
                guard info.protocolVersion == 1 else { throw StoreProblem.incompatibleTool }
                toolReady = true
                status = "Checking your account…"
                let accountData = try? await command.run(["--format", "json", "auth", "info"])
                if Task.isCancelled { status = "Cancelled."; return }
                status = "IPATOOL-RS \(info.version) is ready."
                if let accountData, let record = try? JSONDecoder().decode(StoreAccount.self, from: accountData) {
                    account = record.email
                    accountName = record.name
                    accountCountry = record.country?.uppercased() ?? ""
                    if !appliedInitialAccountCountry, !accountCountry.isEmpty {
                        country = accountCountry
                        appliedInitialAccountCountry = true
                    }
                }
            } catch {
                if Task.isCancelled { status = "Cancelled."; return }
                toolReady = false
                status = error.localizedDescription
            }
        }
    }

    func openApp(_ app: StoreApp) {
        guard !busy, installedVersions[app.bundleID] != nil else { return }
        busy = true
        opening = true
        detail = ""
        status = "Opening \(app.name)…"
        task = Task {
            defer { busy = false; opening = false }
            if await launch(app.bundleID) {
                status = "Opened \(app.name) on \(deviceName)."
            } else {
                status = "Couldn’t open \(app.name). Check the device and try Open App again."
                if let list = await versions() { inventory = list }
            }
        }
    }

    func action(_ app: StoreApp) -> String {
        if transferAppID == app.id && !installed && !canRetryInstall && !detail.isEmpty { return "Retry Download" }
        return app.action(installed: installedVersions[app.bundleID])
    }

    func search() {
        let term = query.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !term.isEmpty, !busy else { return }
        clearResults()
        let region = country.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        guard region.utf8.count == 2, region.allSatisfy({ $0.isASCII && $0.isLetter }) else {
            status = "Enter a two-letter App Store region, such as US or GB."
            return
        }
        var arguments = ["integration-search", term, "--platform", platform, "--country", region, "--limit", "30"]
        let lookup = term.contains("://")
        if lookup {
            guard let url = URL(string: term), url.scheme?.lowercased() == "https",
                  url.host?.lowercased() == "apps.apple.com", url.pathComponents.contains("app"),
                  let last = url.pathComponents.last, last.hasPrefix("id"),
                  let id = Int64(last.dropFirst(2)), id > 0 else {
                status = "Paste an https://apps.apple.com link or search by name."
                return
            }
            // Keep the selected storefront. Never forward tracking parameters or an arbitrary URL.
            query = "https://apps.apple.com/app/id\(id)"
            arguments = ["--format", "json", "lookup", "--app-id", String(id), "--platform", platform, "--country", region]
        }
        busy = true
        status = "Searching the App Store…"
        task = Task {
            defer { busy = false }
            do {
                let data = try await command.run(arguments)
                let list = await versions()
                try Task.checkCancellation()
                inventory = list ?? StoreInventory()
                let decoder = JSONDecoder()
                let found = try lookup ? StoreResults(apps: [decoder.decode(StoreApp.self, from: data)])
                                       : decoder.decode(StoreResults.self, from: data)
                results = found.apps
                selected = found.apps.first
                switch found.apps.count {
                case 0: status = "No matching apps found in \(region)."
                case 1: status = "1 app found in \(region)."
                default: status = "\(found.apps.count) apps found in \(region)."
                }
            } catch {
                if Task.isCancelled { status = "Cancelled."; return }
                status = "Search failed. " + error.localizedDescription
            }
        }
    }

    func clearResults() {
        cleanup()
        installed = false
        transferAppID = nil
        transferPhase = nil
        detail = ""
        results = []
        selected = nil
        let region = country.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        status = region.count == 2 ? "Search the \(region) App Store catalog." : "Enter a two-letter App Store region."
    }

    func downloadAndInstall(_ app: StoreApp) {
        guard !busy, selected?.id == app.id, app.price == 0, canDownloadInBrowseRegion else { return }
        cleanup()
        busy = true
        installed = false
        progress = nil
        transferPhase = .account
        meter = StoreMeter()
        transferRate = ""
        transferAppID = app.id
        transferAmount = ""
        detail = ""
        status = "Preparing \(app.name)…"
        task = Task {
            defer { busy = false }
            do {
                let folder = FileManager.default.temporaryDirectory.appendingPathComponent("carryseed-store-\(UUID().uuidString)")
                try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false,
                                                        attributes: [.posixPermissions: 0o700])
                workDirectory = folder
                let ipa = folder.appendingPathComponent("app.ipa")
                let data = try await command.run(["--format", "json", "--events-json", "download",
                                                  "--app-id", String(app.id), "--platform", platform,
                                                  "--purchase", "--fairplay-decrypt", "--output", ipa.path]) { event in
                    self.show(event)
                }
                try Task.checkCancellation()
                let result = try JSONDecoder().decode(StoreDownload.self, from: data)
                guard let path = result.decryptedOutput, path.hasSuffix(".ipa"),
                      path.hasPrefix(folder.path + "/"),
                      FileManager.default.isReadableFile(atPath: path) else {
                    throw StoreProblem.command("The download did not produce a prepared IPA. Open IPATOOL-RS to check this Mac’s authorization.")
                }
                guard let reportPath = result.report, reportPath.hasPrefix(folder.path + "/"),
                      let reportData = FileManager.default.contents(atPath: reportPath),
                      let report = try? JSONSerialization.jsonObject(with: reportData) as? [String: Any],
                      report["plaintext_verified"] as? Bool == true else {
                    throw StoreProblem.command("IPATOOL-RS could not fully verify this IPA. It has not been installed.")
                }
                downloadedIPA = URL(fileURLWithPath: path)
                downloadedAppID = app.id
                retryAccount = account
                retryRegion = accountCountry
                await installPrepared(app)
            } catch {
                if Task.isCancelled { cleanup(); status = "Cancelled."; return }
                cleanup()
                status = "Couldn’t download or prepare \(app.name)"
                detail = (error as NSError).code == NSFileWriteOutOfSpaceError
                    ? "Free up storage on this Mac and try again." : error.localizedDescription
                progress = nil
                transferPhase = nil
            }
        }
    }

    func retryInstall() {
        guard let app = selected, downloadedAppID == app.id, retryAccount == account,
              retryRegion == accountCountry, !busy, canDownloadInBrowseRegion else { return }
        busy = true
        task = Task {
            defer { busy = false }
            await installPrepared(app)
        }
    }

    private func installPrepared(_ app: StoreApp) async {
        guard let downloadedIPA else { return }
        status = "Installing on \(deviceName)…"
        transferPhase = .install
        transferAmount = ""
        transferRate = ""
        progress = nil
        detail = ""
        let problem = await install(downloadedIPA)
        if Task.isCancelled { cleanup(); status = "Cancelled."; return }
        if let problem {
            status = "Installation failed"
            detail = problem
            transferPhase = nil
            return
        }
        installed = true
        if let fresh = await versions(), fresh.versions[app.bundleID] != nil {
            inventory = fresh
        } else {
            // The installer succeeded but the refreshed list is unavailable or stale.
            inventory.environment = nil
            inventory.builds.removeValue(forKey: app.bundleID)
            inventory.versions[app.bundleID] = app.version
        }
        status = "\(app.name) is installed on \(deviceName)."
        cleanup()
    }

    func cancel() {
        task?.cancel()
        command.cancel()
        status = busy ? "Cancelling…" : "Cancelled."
        progress = nil
        transferPhase = nil
    }

    func close() {
        cancel()
        if !busy || opening { cleanup() }
    }

    private func cleanup() {
        if let workDirectory { try? FileManager.default.removeItem(at: workDirectory) }
        workDirectory = nil
        downloadedIPA = nil
        downloadedAppID = nil
        retryAccount = ""
        retryRegion = ""
    }

    private func show(_ event: StoreEvent) {
        guard busy, !installed, transferPhase != nil, transferPhase != .install else { return }
        let phase: StoreTransferPhase = switch event.stage {
        case "Preparing", "Authenticating", "Metadata", "Licensing": .account
        case "Downloading": .download
        default: .prepare
        }
        if let transferPhase, phase.rawValue < transferPhase.rawValue { return }
        transferPhase = phase
        let names = ["Preparing": "Preparing", "Authenticating": "Checking account", "Metadata": "Finding version",
                     "Licensing": "Getting free app", "Downloading": "Downloading", "Processing": "Processing IPA",
                     "Decrypting": "Preparing IPA", "Verifying": "Verifying IPA", "Publishing": "Saving IPA",
                     "Inspecting": "Checking authorization", "Collecting": "Preparing authorization",
                     "Recovering": "Preparing authorization", "RecoveringOracle": "Preparing authorization",
                     "ValidatingModel": "Verifying authorization", "BuildingModel": "Preparing authorization"]
        status = (names[event.stage] ?? event.stage) + "…"
        if let total = event.total, total > 0 { progress = min(1, Double(event.completed) / Double(total)) }
        else { progress = nil }
        transferRate = ""
        if phase == .download {
            transferRate = meter.update(event.completed, total: event.total, now: ProcessInfo.processInfo.systemUptime)
            let received = ByteCountFormatter.string(fromByteCount: Int64(clamping: event.completed), countStyle: .file)
            transferAmount = received
            if let total = event.total, total > 0 {
                transferAmount += " of " + ByteCountFormatter.string(fromByteCount: Int64(clamping: total), countStyle: .file)
            }
        } else { transferAmount = "" }
    }
}

private struct StoreRegionField: View {
    @Binding var code: String
    let isEnabled: Bool
    @State private var showingChoices = false
    @State private var filter = ""

    private struct Region: Identifiable {
        let code: String
        let name: String
        var id: String { code }
    }

    private static let regions: [Region] = {
        let english = Locale(identifier: "en_US")
        let codes = Locale.Region.isoRegions.map(\.identifier).filter {
            $0.count == 2 && $0.unicodeScalars.allSatisfy { CharacterSet.uppercaseLetters.contains($0) }
        }
        let priority = ["US", "CN", "GB", "JP", "CA", "AU", "DE", "FR", "KR", "TW", "HK", "SG", "IN", "BR"]
        let sorted = codes.filter { !priority.contains($0) }.sorted {
            (english.localizedString(forRegionCode: $0) ?? $0)
                .localizedStandardCompare(english.localizedString(forRegionCode: $1) ?? $1) == .orderedAscending
        }
        return (priority + sorted).map { Region(code: $0, name: english.localizedString(forRegionCode: $0) ?? $0) }
    }()

    private var matches: [Region] {
        let term = filter.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !term.isEmpty else { return Self.regions }
        return Self.regions.filter { $0.code.localizedCaseInsensitiveContains(term)
            || $0.name.localizedCaseInsensitiveContains(term) }
    }

    var body: some View {
        HStack(spacing: 3) {
            TextField("US", text: $code)
                .textFieldStyle(.plain)
                .frame(width: 36)
                .accessibilityLabel("Browse region code")
            Button {
                filter = ""
                showingChoices = true
            } label: {
                Image(systemName: "chevron.down").font(.caption.bold())
                    .frame(width: 22, height: 20)
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Choose browse region")
            .popover(isPresented: $showingChoices, arrowEdge: .bottom) {
                VStack(alignment: .leading, spacing: 10) {
                    Text("Browse region").font(.headline)
                    TextField("Find a country or code", text: $filter)
                        .textFieldStyle(.roundedBorder)
                    ScrollView {
                        LazyVStack(spacing: 0) {
                            ForEach(matches) { region in
                                Button {
                                    code = region.code
                                    showingChoices = false
                                } label: {
                                    HStack {
                                        Text(region.name).lineLimit(1)
                                        Spacer()
                                        Text(region.code).foregroundStyle(.secondary)
                                        if code.uppercased() == region.code {
                                            Image(systemName: "checkmark").foregroundStyle(.tint)
                                        }
                                    }
                                    .padding(.horizontal, 9).padding(.vertical, 7)
                                    .contentShape(Rectangle())
                                }
                                .buttonStyle(.plain)
                            }
                        }
                    }
                }
                .padding(12).frame(width: 280, height: 340)
            }
        }
        .padding(.horizontal, 7).padding(.vertical, 5)
        .background(.quaternary, in: RoundedRectangle(cornerRadius: 6))
        .disabled(!isEnabled)
        .help("Browse another catalog or type a two-letter code. Downloads are limited to your Apple Account's region.")
    }
}

private struct StoreTransferCard: View {
    @ObservedObject var model: StoreModel
    let appName: String

    private var phase: StoreTransferPhase { model.transferPhase ?? .account }

    private var explanation: String {
        if model.installed { return "Choose Open App or launch from the Home Screen." }
        return switch phase {
        case .account: "Checking your account and the app license. This can take a few minutes."
        case .download: "Downloading the app package to this Mac."
        case .prepare: "Preparing and verifying the app package for your device."
        case .install: "Sending the verified app to \(model.deviceName)."
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 15) {
            HStack(spacing: 10) {
                Image(systemName: model.installed ? "checkmark.circle.fill" : "shippingbox.fill")
                    .font(.title2).foregroundStyle(model.installed ? Color.green : Color.accentColor)
                VStack(alignment: .leading, spacing: 3) {
                    Text(model.installed ? "Installed on \(model.deviceName)" : "Getting \(appName)")
                        .font(.headline).lineLimit(1)
                    Text(model.status).font(.caption).foregroundStyle(.secondary).lineLimit(1)
                }
                Spacer(minLength: 0)
            }

            HStack(alignment: .top, spacing: 0) {
                ForEach(StoreTransferPhase.allCases) { step in
                    VStack(spacing: 5) {
                        ZStack {
                            Circle()
                                .fill(step.rawValue < phase.rawValue || model.installed
                                      ? Color.green.opacity(0.15)
                                      : step == phase ? Color.accentColor.opacity(0.16) : Color.secondary.opacity(0.12))
                                .frame(width: 29, height: 29)
                            if step == phase && model.busy && !model.installed {
                                ProgressView().controlSize(.mini)
                            } else {
                                Image(systemName: step.rawValue < phase.rawValue || model.installed
                                      ? "checkmark" : step.symbol)
                                    .font(.system(size: 13, weight: .semibold))
                                    .foregroundStyle(step.rawValue < phase.rawValue || model.installed
                                                     ? Color.green : step == phase ? Color.accentColor : Color.secondary)
                            }
                        }
                        Text(step.title).font(.caption2)
                            .foregroundStyle(step == phase && !model.installed ? .primary : .secondary)
                    }
                    .frame(maxWidth: .infinity)
                    if step != .install {
                        Capsule()
                            .fill(step.rawValue < phase.rawValue || model.installed
                                  ? Color.green.opacity(0.65) : Color.secondary.opacity(0.2))
                            .frame(width: 15, height: 2).padding(.top, 14)
                    }
                }
            }

            if model.busy && !model.installed && !model.opening {
                if let progress = model.progress {
                    ProgressView(value: progress).progressViewStyle(.linear)
                    HStack {
                        Text(model.transferAmount.isEmpty ? "Current step" : model.transferAmount)
                        Spacer()
                        Text("\(Int(progress * 100))%")
                            .contentTransition(.numericText())
                    }.font(.caption2).foregroundStyle(.secondary)
                } else {
                    ProgressView().progressViewStyle(.linear)
                }
            }
            if phase == .download && model.busy {
                if model.progress == nil { Text(model.transferAmount).font(.caption) }
                if !model.transferRate.isEmpty { Text(model.transferRate).font(.caption.monospacedDigit()) }
            }
            Text(explanation).font(.caption).foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(17)
        .background(.quaternary.opacity(0.55), in: RoundedRectangle(cornerRadius: 14))
        .animation(.easeInOut(duration: 0.25), value: model.transferPhase)
        .animation(.easeInOut(duration: 0.25), value: model.installed)
    }
}

private struct AppStoreView: View {
    @ObservedObject var model: StoreModel
    @State private var confirmApp: StoreApp?

    var body: some View {
        VStack(spacing: 0) {
            HStack(alignment: .center, spacing: 14) {
                Image(systemName: "square.stack.3d.up.fill")
                    .font(.system(size: 27, weight: .semibold)).foregroundStyle(.tint)
                    .frame(width: 46, height: 46).background(.tint.opacity(0.12), in: RoundedRectangle(cornerRadius: 12))
                VStack(alignment: .leading, spacing: 3) {
                    Text("Apps for \(model.deviceName)").font(.title2.bold())
                    Text("Find an \(model.appFamily) app on this Mac and install it on your device.")
                        .font(.subheadline).foregroundStyle(.secondary)
                }
                Spacer()
                if !model.account.isEmpty {
                    Label("Signed in", systemImage: "person.crop.circle.fill")
                        .font(.caption).foregroundStyle(.secondary)
                        .help("Name: \(model.accountName)\nEmail: \(model.account)\nAccount region: \(model.accountCountry.isEmpty ? "Unavailable" : model.accountCountry)\nBrowse region: \(model.country.uppercased())")
                        .accessibilityLabel("App Store account signed in")
                }
            }.padding(20)

            if !model.toolReady {
                setup
            } else {
                if model.account.isEmpty {
                    HStack(spacing: 10) {
                        Image(systemName: "person.crop.circle.badge.questionmark").foregroundStyle(.orange)
                        VStack(alignment: .leading, spacing: 3) {
                            Text("Sign in with IPATOOL-RS before downloading. You can search without an account.")
                                .font(.subheadline)
                            Text("First sign-in may take a few minutes. Keep IPATOOL-RS open until sign-in finishes, then click Check Account.")
                                .font(.caption).foregroundStyle(.secondary)
                        }
                        Spacer()
                        Button("Open IPATOOL-RS") { openTool() }
                        Button("Check Account") { model.refresh() }.disabled(model.busy)
                    }.padding(.horizontal, 20).padding(.bottom, 12)
                }
                HStack(spacing: 10) {
                    Image(systemName: "magnifyingglass").foregroundStyle(.secondary)
                    TextField("Search apps or paste an App Store link", text: $model.query)
                        .textFieldStyle(.plain).disabled(model.busy).onSubmit { model.search() }
                    Text("Browse region").font(.caption).foregroundStyle(.secondary)
                    StoreRegionField(code: $model.country, isEnabled: !model.busy)
                        .onChange(of: model.country) { _, _ in model.clearResults() }
                    Button("Search") { model.search() }.disabled(model.busy || model.query.isEmpty)
                }
                .padding(12).background(.quaternary.opacity(0.55), in: RoundedRectangle(cornerRadius: 11))
                .padding(.horizontal, 20).padding(.bottom, 7)

                Label(model.accountRegionMessage, systemImage: "info.circle")
                    .font(.caption).foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 20).padding(.bottom, 14)

                HStack(spacing: 0) {
                    ScrollView {
                        LazyVStack(spacing: 3) {
                            ForEach(model.results) { app in
                                Button { model.selected = app } label: {
                                    HStack(spacing: 11) {
                                        artwork(app, size: 38)
                                        VStack(alignment: .leading, spacing: 3) {
                                            Text(app.name).fontWeight(.medium).lineLimit(1)
                                            Text(app.bundleID).font(.caption).foregroundStyle(.secondary).lineLimit(1)
                                        }
                                        Spacer(minLength: 3)
                                    }.padding(10).frame(maxWidth: .infinity, alignment: .leading)
                                        .background(model.selected?.id == app.id ? Color.accentColor.opacity(0.13) : .clear,
                                                    in: RoundedRectangle(cornerRadius: 10))
                                }.buttonStyle(.plain)
                            }
                        }.padding(10)
                    }.disabled(model.busy).frame(minWidth: 290, maxWidth: 350)
                    Divider()
                    detail
                }.frame(maxWidth: .infinity, maxHeight: .infinity)
            }
            Divider()
            HStack(spacing: 10) {
                if model.busy && (model.transferPhase == nil || model.installed) {
                    ProgressView().controlSize(.small)
                }
                Text(model.status).font(.subheadline).lineLimit(2).help(model.status)
                Spacer()
                if model.busy {
                    if !model.opening && model.transferPhase != .install { Button("Cancel") { model.cancel() } }
                }
                else { Button("Refresh") { model.refresh() }.disabled(!model.toolReady) }
            }.padding(.horizontal, 20).padding(.vertical, 12)
        }
        .frame(minWidth: 760, minHeight: 540)
        .confirmationDialog(confirmApp.map { "\(model.action($0)) \($0.name)?" } ?? "Install app?",
                            isPresented: Binding(get: { confirmApp != nil }, set: { if !$0 { confirmApp = nil } }),
                            presenting: confirmApp) { app in
            Button(model.action(app)) { model.downloadAndInstall(app) }
            Button("Cancel", role: .cancel) {}
        } message: { app in
            Text(model.installedVersions[app.bundleID] == nil
                 ? "This may add a free app license to your Apple Account."
                 : "Carryseed will replace this app on \(model.deviceName) and keep its data.")
        }
    }

    private var setup: some View {
        VStack(alignment: .leading, spacing: 17) {
            Label(model.toolInstalled ? "Update IPATOOL-RS" : "Install IPATOOL-RS", systemImage: "shippingbox")
                .font(.title3.bold())
            Text("Carryseed uses IPATOOL-RS on your Mac to find, download and prepare apps. Your account stays with IPATOOL-RS.")
                .foregroundStyle(.secondary)
            installCommand(model.toolInstalled ? "brew upgrade everettjf/tap/ipatool-rs" : "brew install everettjf/tap/ipatool-rs")
            Text("For first-time sign-in and Mac authorization setup, also use its desktop app:")
                .font(.subheadline).foregroundStyle(.secondary)
            installCommand(model.desktopInstalled ? "brew upgrade --cask everettjf/tap/ipatool-rs-gui" : "brew install --cask everettjf/tap/ipatool-rs-gui")
            Button("Check Again") { model.refresh() }.disabled(model.busy).buttonStyle(.borderedProminent)
        }.padding(30).frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
    }

    private var detail: some View {
        Group {
            if let app = model.selected {
                ScrollView {
                    VStack(alignment: .leading, spacing: 18) {
                        HStack(alignment: .center, spacing: 15) {
                            artwork(app, size: 76)
                            VStack(alignment: .leading, spacing: 5) {
                                Text(app.name).font(.title.bold())
                                Text("Version \(app.version)  ·  \(app.bundleID)")
                                    .font(.caption).foregroundStyle(.secondary).textSelection(.enabled)
                                Text(app.price == 0 ? "Free app" : "Paid app").font(.caption.bold())
                            }
                        }
                        if model.transferAppID == app.id && model.transferPhase != nil && (model.busy || model.installed) {
                            StoreTransferCard(model: model, appName: app.name)
                        }
                        if let version = model.installedVersions[app.bundleID] {
                            HStack {
                                Button("Open App") { model.openApp(app) }
                                    .buttonStyle(.borderedProminent).controlSize(.large).disabled(model.busy)
                                Text(version.isEmpty ? "Installed" : "Installed · \(version)")
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                        }
                        if app.price == 0 {
                            Button(model.account.isEmpty ? "Sign In to Download"
                                   : !model.canDownloadInBrowseRegion ? "Search Only"
                                   : model.action(app)) {
                                if model.account.isEmpty { openTool() }
                                else if model.canDownloadInBrowseRegion { confirmApp = app }
                            }
                                .buttonStyle(.borderedProminent).controlSize(.large)
                                .disabled(model.busy || (!model.account.isEmpty && !model.canDownloadInBrowseRegion))
                                .help(!model.account.isEmpty && !model.canDownloadInBrowseRegion
                                      ? model.accountRegionMessage : "Download and install on \(model.deviceName).")
                            if !model.account.isEmpty && !model.canDownloadInBrowseRegion {
                                Text(model.accountRegionMessage).font(.caption).foregroundStyle(.secondary)
                            }
                        } else {
                            Text("Paid purchases are not available here yet.").foregroundStyle(.secondary)
                        }
                        Divider()
                        Text("IPATOOL-RS downloads and prepares the IPA on this Mac. Carryseed then installs it on \(model.deviceName).")
                            .font(.subheadline).foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                        if !model.detail.isEmpty && !model.installed && model.transferAppID == app.id {
                            Text(model.detail).font(.subheadline).foregroundStyle(.red)
                                .textSelection(.enabled)
                        }
                        if model.canRetryInstall && model.transferAppID == app.id && !model.busy {
                            Button("Retry Installation") { model.retryInstall() }
                                .disabled(!model.canDownloadInBrowseRegion)
                                .help(model.canDownloadInBrowseRegion ? "Retry installation on \(model.deviceName)."
                                      : model.accountRegionMessage)
                        }
                        StoreCompatibilityCard(result: model.compatibility(app)).id(app.id)
                        Button("Open IPATOOL-RS for account or Mac authorization setup") {
                            openTool()
                        }.buttonStyle(.link).font(.caption)
                    }
                    .padding(25).frame(maxWidth: .infinity, alignment: .topLeading)
                }
            } else {
                VStack {
                    Spacer()
                    ContentUnavailableView("Search for an app", systemImage: "magnifyingglass",
                                           description: Text("Choose a result to see details and install it."))
                    Spacer()
                }
            }
        }.frame(maxWidth: .infinity, maxHeight: .infinity)
    }

    private func installCommand(_ command: String) -> some View {
        HStack {
            Text(command).font(.system(.body, design: .monospaced)).textSelection(.enabled)
            Spacer()
            Button {
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(command, forType: .string)
            } label: { Image(systemName: "doc.on.doc") }
                .buttonStyle(.plain).help("Copy command")
        }.padding(12).background(.quaternary, in: RoundedRectangle(cornerRadius: 9))
    }

    private func openTool() {
        if let url = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "dev.ipatool.rust") {
            NSWorkspace.shared.openApplication(at: url, configuration: NSWorkspace.OpenConfiguration())
        } else {
            model.status = "Install the IPATOOL-RS desktop app with Homebrew, then try again."
            model.detail = "brew install --cask everettjf/tap/ipatool-rs-gui"
        }
    }

    private func artwork(_ app: StoreApp, size: CGFloat) -> some View {
        Group {
            if let raw = app.artworkURL, raw.hasPrefix("https://"), let url = URL(string: raw) {
                AsyncImage(url: url) { image in image.resizable().scaledToFill() } placeholder: {
                    Image(systemName: "app.fill").foregroundStyle(.secondary)
                }
            } else { Image(systemName: "app.fill").foregroundStyle(.secondary) }
        }
        .frame(width: size, height: size)
        .background(.quaternary, in: RoundedRectangle(cornerRadius: size * 0.22))
        .clipShape(RoundedRectangle(cornerRadius: size * 0.22))
    }
}

@MainActor
final class AppStoreWindow: NSObject, NSWindowDelegate {
    private static var shown: [String: AppStoreWindow] = [:]
    static func close(deviceID: String) { shown[deviceID]?.window.close() }

    static func open(deviceID: String, deviceName: String, platform: String,
                     versions: @escaping () async -> StoreInventory?, launch: @escaping (String) async -> Bool,
                     install: @escaping (URL) async -> String?) {
        if let existing = shown[deviceID] {
            existing.window.makeKeyAndOrderFront(nil)
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        let panel = AppStoreWindow(deviceID: deviceID, deviceName: deviceName, platform: platform,
                           versions: versions, launch: launch, install: install)
        shown[deviceID] = panel
        panel.window.center()
        panel.window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        panel.model.refresh()
    }

    private let deviceID: String
    private let model: StoreModel
    private let window: NSWindow

    private init(deviceID: String, deviceName: String, platform: String,
                 versions: @escaping () async -> StoreInventory?, launch: @escaping (String) async -> Bool,
                 install: @escaping (URL) async -> String?) {
        self.deviceID = deviceID
        model = StoreModel(deviceName: deviceName, platform: platform,
                           versions: versions, launch: launch, install: install)
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 880, height: 600),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
        super.init()
        window.title = "Apps for \(deviceName)"
        window.minSize = NSSize(width: 760, height: 540)
        window.isReleasedWhenClosed = false
        window.delegate = self
        window.contentView = NSHostingView(rootView: AppStoreView(model: model))
    }

    func windowWillClose(_ notification: Notification) {
        model.close()
        Self.shown.removeValue(forKey: deviceID)
    }
}
