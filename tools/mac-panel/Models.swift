// SPDX-License-Identifier: GPL-3.0-or-later

import AppKit

// The models Carryseed offers: tools/fwprep/devices.json, the one table fwprep (embedded) and
// the VM's scripts (docker/devices.py) read too, in the bundle's Resources (build.sh). What a
// model is called, its panel, what its first start downloads and what it can do are the
// table's; what differs between an iPhone, an iPad and a watch as such goes by `family`.
struct DeviceModel: Decodable, Hashable {
    enum Family: String, Decodable { case phone, pad, watch, vision, tv, home }
    struct System: Decodable, Hashable { let name, version, build: String }
    struct Panel: Decodable, Hashable {
        let width, height, ppi, scale: Int
        let cornerRadius: Int?
    }
    struct FirstStart: Decodable, Hashable { let downloadGB, diskGB: Int }
    /// The file Apple publishes the system in: an IPSW, or an Apple TV's whole OTA update.
    struct Firmware: Decodable, Hashable {
        let url: URL
        let size: Int64
        var name: String { url.lastPathComponent }
    }
    struct Capabilities: Decodable, Hashable { let rotation, camera, appInstall, packages, homeSwipe: Bool }

    /// What device.plist's `model` and the VM's carryseed.device= say: "iPhone14,7".
    let identifier: String
    /// The model: "iPhone 14".
    let title: String
    /// What a new device of the model is called: "iPhone".
    let name: String
    /// A word more for the New Device list ("Folds and unfolds"), where there is one.
    let detail: String?
    let family: Family
    let chipID: UInt32
    let cardSymbol: String
    struct Version: Decodable, Hashable {
        let os: System
        let ipsw: Firmware
        let firstStart: FirstStart
        let experimental: String?
    }
    private let versions: [Version]?
    private(set) var experimental: String?
    private(set) var system: System
    let generation: String
    let panel: Panel
    private(set) var download: FirstStart
    private var ipsw: Firmware?
    private let ota: Firmware?
    var firmware: Firmware { (ota ?? ipsw)! }  // the table has the one or the other
    let memoryMB: Int
    let capabilities: Capabilities
    /// No longer offered for a new device; a device of the model made before keeps starting.
    let retired: Bool?

    private enum CodingKeys: String, CodingKey {
        case identifier, title = "name", name = "deviceName", detail, family, cardSymbol = "symbol", system = "os",
             generation, panel, versions, experimental, ipsw, ota, download = "firstStart", memoryMB, capabilities, retired, chipID
    }

    // Expand only the firmware fields. Model selection, snapshots and copies
    // keep using the same hardware identifier for every system it can run.
    var releases: [DeviceModel] {
        [self] + (versions ?? []).map { version in
            var model = self
            model.experimental = version.experimental
            model.system = version.os
            model.ipsw = version.ipsw
            model.download = version.firstStart
            return model
        }
    }

    var symbol: String {
        switch family {
        case .pad: "ipad"
        case .watch: "applewatch"
        case .vision: "visionpro"
        case .tv: "appletv"
        case .home: "homekit"
        case .phone: "iphone"
        }
    }
    var os: String { system.name }
    var subtitle: String { "\(title) · \(system.name) \(system.version)" }
    /// What the first start downloads from Apple and the disk the device then needs.
    var firstStart: String {
        "Downloads about \(download.downloadGB) GB from Apple on its first start and needs about \(download.diskGB) GB of disk."
    }
    var pixels: CGSize { CGSize(width: panel.width, height: panel.height) }
    var scale: CGFloat { CGFloat(panel.scale) }
    var supportsRotation: Bool { capabilities.rotation }
    var supportsCamera: Bool { capabilities.camera }
    var supportsAppInstall: Bool { capabilities.appInstall }
    /// Whether the system has the Files app and Photos, for files dropped on the window.
    var hasFilesAndPhotos: Bool { family == .phone || family == .pad || family == .vision }
    @MainActor var defaultMemory: Int { memoryMB > 0 ? memoryMB : GuestVM.defaultMemory }

    /// The CPU features the model's generation needs of the Mac and this one has not
    /// (hw.optional.arm.* sysctls): instructions its shared cache uses throughout, which
    /// Carryseed runs as they are.
    var missingCPUFeatures: [String] {
        (Self.table.generations[generation]?.cpuFeatures ?? []).filter { !HostCPU.has($0) }
    }
    var otaRequirement: String? {
        if #unavailable(macOS 27), ota != nil {
            return "Installing this model requires macOS 27 or later."
        }
        return nil
    }
    /// Why this Mac cannot run the model, or nil where it can.
    var unavailable: String? {
        if let otaRequirement { return otaRequirement }
        guard !missingCPUFeatures.isEmpty else { return nil }
        let names = missingCPUFeatures.map { $0.replacingOccurrences(of: "FEAT_", with: "") }.joined(separator: ", ")
        return "Needs a newer Mac: this Mac’s chip lacks the \(names) instructions this \(os) is built with."
    }

    // MARK: The table

    struct Generation: Decodable { let name: String; let cpuFeatures: [String] }
    struct Table: Decodable {
        let generations: [String: Generation]
        let devices: [DeviceModel]
    }

    static func load(_ url: URL) throws -> Table {
        let table = try JSONDecoder().decode(Table.self, from: Data(contentsOf: url))
        for model in table.devices where table.generations[model.generation] == nil {
            throw CocoaError(.fileReadCorruptFile, userInfo: [
                NSLocalizedDescriptionKey: "\(model.identifier): unknown generation \(model.generation)"])
        }
        for model in table.devices {
            let builds = model.releases.map { $0.system.build }
            guard Set(builds).count == builds.count, !builds.contains(""),
                  model.ota == nil || builds.count == 1 else {
                throw CocoaError(.fileReadCorruptFile, userInfo: [
                    NSLocalizedDescriptionKey: "Invalid firmware list for \(model.identifier)"])
            }
        }
        return table
    }

    /// The bundle's table (CARRYSEED_DEVICES, a development override, names another). Empty
    /// where the bundle has none: the app then says it is incomplete (AppDelegate).
    static let table: Table = {
        let override = ProcessInfo.processInfo.environment["CARRYSEED_DEVICES"].map { URL(fileURLWithPath: $0) }
        guard let url = override ?? Bundle.main.url(forResource: "devices", withExtension: "json") else {
            return Table(generations: [:], devices: [])
        }
        do { return try load(url) } catch {
            fputs("devices.json: \(error)\n", stderr)
            return Table(generations: [:], devices: [])
        }
    }()
    /// In the table's order.
    static var all: [DeviceModel] { table.devices }
    /// An iPhone Duo: a hinge, an outer screen and an inner one.
    var hasHinge: Bool { identifier == "iPhone19,4" }

    /// The New Device list's: the models still offered.
    static var offered: [DeviceModel] { all.filter { $0.retired != true } }
    static func named(_ identifier: String, build: String? = nil) -> DeviceModel? {
        guard let model = all.first(where: { $0.identifier == identifier }) else { return nil }
        guard let build else { return model }
        return model.releases.first { $0.system.build == build }
    }
    /// The first iPhone (iPhone14,7): what a device was before devices had a model.
    static var first: DeviceModel {
        guard let model = named("iPhone14,7") ?? all.first else { fatalError("The model table is empty.") }
        return model
    }
}

// What this Mac's processor has, as macOS reports it. CARRYSEED_FAKE_MISSING_CPU=1 (a test's)
// has every feature asked for missing, to see the models that need one as a Mac without it does.
enum HostCPU {
    private static let fakeMissing = ProcessInfo.processInfo.environment["CARRYSEED_FAKE_MISSING_CPU"] == "1"

    static func has(_ feature: String) -> Bool {
        if fakeMissing { return false }
        var value: Int32 = 0
        var size = MemoryLayout<Int32>.size
        // An unknown name is a feature this macOS does not know its chips to have.
        return sysctlbyname("hw.optional.arm." + feature, &value, &size, nil, 0) == 0 && value != 0
    }
}

/// `mac-panel --check-models [devices.json]`: reads the table as the app does and prints each
/// model with whether this Mac can run it, without starting the app (build.sh, after building).
func checkModels(_ arguments: [String]) -> Int32 {
    do {
        let table: DeviceModel.Table
        if arguments.count > 2 {
            table = try DeviceModel.load(URL(fileURLWithPath: arguments[2]))
        } else {
            table = DeviceModel.table
        }
        guard !table.devices.isEmpty else { throw CocoaError(.fileNoSuchFile) }
        for model in table.devices.flatMap(\.releases) {
            let needs = table.generations[model.generation]?.cpuFeatures ?? []
            let missing = needs.filter { !HostCPU.has($0) }
            let state = model.otaRequirement.map { "unavailable (\($0))" }
                ?? (missing.isEmpty ? (model.experimental == nil ? "available" : "experimental") : "unavailable (no \(missing.joined(separator: ", ")))")
            print("\(model.identifier)\t\(model.subtitle)\t\(model.panel.width)x\(model.panel.height)@\(model.panel.scale)x\t"
                  + "\(model.generation)\t\(state)")
        }
        return 0
    } catch {
        fputs("devices.json: \(error)\n", stderr)
        return 1
    }
}
