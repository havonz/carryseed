// SPDX-License-Identifier: GPL-3.0-or-later

import AppKit
import CryptoKit

// The models themselves are Models.swift's (the table, tools/fwprep/devices.json).
@MainActor
final class Device {
    let folder: URL
    let model: DeviceModel
    let legacy: Bool
    var id: String { folder.lastPathComponent }
    var automaticUDID: String {
        // Match fwprep's unitFill("unique-chip-id") so a stopped phone can show
        // its existing UDID without starting it or reading its disk.
        var ecid: UInt64 = 0x001A2B3C4D5E6F70
        if let unit = string(forKey: GuestVM.unitKey), !unit.isEmpty {
            let bytes = SHA256.hash(data: Data((unit + "/unique-chip-id").utf8))
            ecid &= 0xFFFFFF0000000000
            for (offset, byte) in bytes.prefix(5).enumerated() {
                ecid |= UInt64(byte) << (8 * offset)
            }
        }
        return String(format: "%08X-%016llX", model.chipID, ecid)
    }
    /// Where its disk and GPU caches are: its own folder, or the one made for it in the folder
    /// chosen at New Device ("storage" in device.plist: another volume, say). Its settings stay
    /// in `folder` either way, so the list knows the device while that volume is away.
    var storage: URL {
        (values["storage"] as? String).map { URL(fileURLWithPath: $0, isDirectory: true) } ?? folder
    }
    var external: Bool { values["storage"] is String }
    /// False while the volume its storage is on is not there: it cannot start, and nothing
    /// may be made at that path meanwhile (it would land on the startup disk).
    var connected: Bool { !external || FileManager.default.fileExists(atPath: storage.path) }
    var disk: URL { storage.appendingPathComponent("data.img") }
    /// The firmware file chosen at New Device, a clone made up to whole sectors (the VM gets it as
    /// a disk): there until the first start has installed from it.
    var firmwareFile: URL { storage.appendingPathComponent("firmware.img") }
    var hasFirmwareFile: Bool { FileManager.default.fileExists(atPath: firmwareFile.path) }
    func removeFirmwareFile() { try? FileManager.default.removeItem(at: firmwareFile) }
    /// What the first start does, for the texts before it.
    var firstStart: String {
        hasFirmwareFile ? "Installs from the firmware file you chose on its first start and needs about \(model.download.diskGB) GB of disk."
            : model.firstStart
    }
    /// What is being done with its disk ("Moving…", a snapshot's "Going back…"), nil for nothing:
    /// it cannot start meanwhile.
    var working: String?
    var moving: Bool { working != nil }
    var name: String { values["name"] as? String ?? model.name }
    var created: Date { values["created"] as? Date ?? .distantPast }
    fileprivate var values: [String: Any]
    private var plist: URL { folder.appendingPathComponent("device.plist") }

    init(folder: URL, model: DeviceModel = .first, values: [String: Any] = [:], legacy: Bool = false) {
        self.folder = folder
        self.model = model
        self.legacy = legacy
        self.values = values
    }

    fileprivate func save(_ updated: [String: Any]) throws {
        let data = try PropertyListSerialization.data(fromPropertyList: updated, format: .binary, options: 0)
        try data.write(to: plist, options: .atomic)
        values = updated
    }

    private func value(_ key: String) -> Any? {
        let defaults = UserDefaults.standard
        if legacy { return defaults.object(forKey: key) }
        return defaults.volatileDomain(forName: UserDefaults.argumentDomain)[key] ?? values[key]
    }

    func string(forKey key: String) -> String? { value(key) as? String }
    func array(forKey key: String) -> [Any]? { value(key) as? [Any] }
    func integer(forKey key: String) -> Int {
        (value(key) as? NSNumber)?.intValue ?? (value(key) as? NSString)?.integerValue ?? 0
    }
    func bool(forKey key: String) -> Bool {
        (value(key) as? NSNumber)?.boolValue ?? (value(key) as? NSString)?.boolValue ?? false
    }
    func set(_ value: Any?, forKey key: String) {
        guard key != "model", key != "build", key != "storage" else { return }
        if legacy { UserDefaults.standard.set(value, forKey: key); return }
        var updated = values
        updated[key] = value
        do { try save(updated) }
        catch { NSApp.presentError(error) }
    }

    func setting(_ key: String, _ fallback: Int, _ range: ClosedRange<Int>) -> Int {
        let value = integer(forKey: key)
        return min(range.upperBound, max(range.lowerBound, value == 0 ? fallback : value))
    }

    /// Set up: iOS has been prepared on its disk once (the first start makes data.img).
    var installed: Bool { FileManager.default.fileExists(atPath: disk.path) }

    var cpu: Int { setting("vmCPU", GuestVM.defaultCPU, GuestVM.cpuRange) }
    var memory: Int { (setting("vmMemory", model.defaultMemory, GuestVM.memoryRange) + 1023) / 1024 * 1024 }

    nonisolated static func lock(_ folder: URL) throws -> FileHandle {
        let fd = open(folder.appendingPathComponent("vm.lock").path,
                      O_CREAT | O_RDWR | O_EXLOCK | O_NONBLOCK | O_CLOEXEC, 0o600)
        if fd < 0 && errno == EWOULDBLOCK {
            throw NSError(domain: "Carryseed", code: 3, userInfo: [
                NSLocalizedDescriptionKey: "Another copy of Carryseed is using this disk. Quit it and try again."])
        }
        guard fd >= 0 else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }

    // After a crash, krun-vm can still hold its flock on data.img while it flushes the disk.
    nonisolated static func lockDisk(_ folder: URL) throws -> FileHandle? {
        let fd = open(folder.appendingPathComponent("data.img").path, O_RDONLY | O_EXLOCK | O_NONBLOCK | O_CLOEXEC)
        if fd < 0 && errno == ENOENT { return nil }
        if fd < 0 && errno == EWOULDBLOCK {
            throw NSError(domain: "Carryseed", code: 4, userInfo: [
                NSLocalizedDescriptionKey: "This device is still shutting down. Try again in a few seconds."])
        }
        guard fd >= 0 else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }
}

@MainActor
final class DeviceStore {
    private let files = FileManager.default
    private let directory: URL
    private(set) var devices = [Device]()

    init(root: URL = URL.applicationSupportDirectory.appendingPathComponent(carryseedFolder)) throws {
        directory = root.appendingPathComponent("Devices")
        if !files.fileExists(atPath: directory.path) {
            try files.createDirectory(at: root, withIntermediateDirectories: true)
            try migrate(root)
            try files.createDirectory(at: directory, withIntermediateDirectories: true)
        }
        try loadDevices(in: directory, previous26: false)
        // Standalone iOS 26 builds used a build-specific suffix. Open their
        // device directories in place so both versions lock the same disks.
        if root.lastPathComponent == carryseedFolder {
            let parent = root.deletingLastPathComponent()
            let siblings = (try? files.contentsOfDirectory(at: parent, includingPropertiesForKeys: nil)) ?? []
            for old in siblings.sorted(by: { $0.path < $1.path })
                where old.lastPathComponent.wholeMatch(of: #/Carryseed-[a-zA-Z0-9_-]+26/#) != nil {
                let devices = old.appendingPathComponent("Devices", isDirectory: true)
                guard (try? old.resourceValues(forKeys: [.isDirectoryKey]))?.isDirectory == true,
                      (try? devices.resourceValues(forKeys: [.isDirectoryKey]))?.isDirectory == true else { continue }
                try loadDevices(in: devices, previous26: true)
            }
        }
        devices.sort { $0.created < $1.created }
    }

    private func loadDevices(in location: URL, previous26: Bool) throws {
        for folder in try files.contentsOfDirectory(at: location, includingPropertiesForKeys: nil)
            where UUID(uuidString: folder.lastPathComponent) != nil {
            do {
                let data = try Data(contentsOf: folder.appendingPathComponent("device.plist"))
                guard let values = try PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
                      values["name"] is String, values["created"] is Date,
                      let id = values["model"] as? String,
                      values["build"] == nil || values["build"] is String,
                      !devices.contains(where: { $0.id == folder.lastPathComponent })
                else { throw CocoaError(.fileReadCorruptFile) }
                let oldBuild = id == "iPhone14,7" ? (previous26 ? "23G90" : "24B156") : nil
                let build = values["build"] as? String ?? oldBuild
                guard let model = DeviceModel.named(id, build: build) else {
                    throw CocoaError(.fileReadCorruptFile, userInfo: [
                        NSLocalizedDescriptionKey: "Unknown firmware \(build ?? "") for \(id)"])
                }
                devices.append(Device(folder: folder, model: model, values: values))
            } catch {
                fputs("Skipping device \(folder.lastPathComponent): \(error.localizedDescription)\n", stderr)
            }
        }
    }

    // Publish the whole directory with a single rename. If interrupted, resume the
    // same UUID on the next launch, even if the disk has already moved.
    private func migrate(_ root: URL) throws {
        let stage = root.appendingPathComponent(".Devices-migration")
        guard files.fileExists(atPath: root.appendingPathComponent("data.img").path)
                || files.fileExists(atPath: stage.path) else { return }
        let lock = try Device.lock(root)
        defer { try? lock.close() }
        let diskLock = try Device.lockDisk(root)
        defer { try? diskLock?.close() }
        guard !files.fileExists(atPath: directory.path) else { return }
        try files.createDirectory(at: stage, withIntermediateDirectories: true)
        let folder = try files.contentsOfDirectory(at: stage, includingPropertiesForKeys: nil)
            .first { UUID(uuidString: $0.lastPathComponent) != nil } ?? stage.appendingPathComponent(UUID().uuidString)
        try files.createDirectory(at: folder, withIntermediateDirectories: true)
        let stagedLock = try Device.lockDisk(folder)
        defer { try? stagedLock?.close() }
        var values: [String: Any] = ["name": "iPhone", "model": "iPhone14,7", "created": Date()]
        // Never save transient command-line overrides into the migrated device.
        let domain = Bundle.main.bundleIdentifier ?? ProcessInfo.processInfo.processName
        let persisted = UserDefaults.standard.persistentDomain(forName: domain)
        for key in ["vmCPU", "vmMemory", "packagesSileo", "packagesTweaks", "packagesRoothide",
                    "packagesRemove", "packagesInstalled", "CameraSource", "CameraVideoPath",
                    "Location", "LocationMode", "LocationCustom", "MotionHeading"] {
            values[key] = persisted?[key]
        }
        try Device(folder: folder).save(values)
        for name in ["gpu", "data.img"] {
            let old = root.appendingPathComponent(name)
            let new = folder.appendingPathComponent(name)
            if files.fileExists(atPath: old.path) {
                guard renamex_np(old.path, new.path, UInt32(RENAME_EXCL)) == 0 else {
                    throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
                }
            }
        }
        guard files.fileExists(atPath: folder.appendingPathComponent("data.img").path) else {
            throw CocoaError(.fileNoSuchFile)
        }
        try files.moveItem(at: stage, to: directory)
        try files.removeItem(at: root.appendingPathComponent("vm.lock"))
    }

    /// The first free name for a new device of this model: "iPhone", then "iPhone 2", "iPhone 3"…
    func freeName(for model: DeviceModel) -> String {
        var name = model.name
        var index = 1
        while devices.contains(where: { $0.name == name }) {
            index += 1
            name = "\(model.name) \(index)"
        }
        return name
    }

    /// `location`: the folder chosen for its disk, nil for Carryseed's own.
    func create(model: DeviceModel = .first, name: String? = nil, location: URL? = nil,
                firmware: URL? = nil) throws -> Device {
        if let firmware { try Self.check(firmware: firmware, for: model) }
        return try add(name: name ?? freeName(for: model), model: model, source: nil, location: location, firmware: firmware)
    }

    /// Whether the file is the model's firmware, by its size: the install checks what is in it.
    static func check(firmware: URL, for model: DeviceModel) throws {
        let size = (try firmware.resourceValues(forKeys: [.fileSizeKey]).fileSize).map(Int64.init)
        guard size == model.firmware.size else {
            throw NSError(domain: "Carryseed", code: 11, userInfo: [
                NSLocalizedDescriptionKey: "\(firmware.lastPathComponent) is not the firmware of this \(model.title).",
                NSLocalizedRecoverySuggestionErrorKey: "Carryseed needs \(model.system.name) \(model.system.version) (\(model.system.build)) as Apple publishes it, whole: \(model.firmware.name)"])
        }
    }

    // A clone takes no room of its own, and the file chosen may go meanwhile.
    private static func clone(firmware: URL, to file: URL) throws {
        if clonefile(firmware.path, file.path, 0) != 0 {
            let code = errno
            let volume = (try? file.deletingLastPathComponent().resourceValues(forKeys: [.volumeNameKey]).volumeName) ?? "this Mac"
            throw NSError(domain: "Carryseed", code: 12, userInfo: [
                NSLocalizedDescriptionKey: "Could not take \(firmware.lastPathComponent) for the device.",
                NSLocalizedRecoverySuggestionErrorKey: code == EXDEV || code == ENOTSUP
                    ? "The file must be on the disk the device goes to. Copy it to \(volume) and choose it there."
                    : NSError(domain: NSPOSIXErrorDomain, code: Int(code)).localizedDescription])
        }
        // The clone keeps the file's own permissions and locked flag.
        _ = chflags(file.path, 0)
        guard chmod(file.path, 0o600) == 0 else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        var info = stat()
        guard stat(file.path, &info) == 0, truncate(file.path, (info.st_size + 511) / 512 * 512) == 0 else {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
        }
    }

    /// A folder a device's disk can be in: on an APFS volume that can be written. The disk is
    /// a sparse file of 64 GiB that holds a few, and a copy of a device is a clone of it; other
    /// file systems would fill the whole size or have no clones.
    static func check(location: URL) throws {
        var info = statfs()
        guard statfs(location.path, &info) == 0 else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        let type = withUnsafeBytes(of: &info.f_fstypename) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        let name = location.lastPathComponent
        guard type == "apfs" else {
            throw NSError(domain: "Carryseed", code: 5, userInfo: [
                NSLocalizedDescriptionKey: "\(name) is on a volume formatted as \(type.uppercased()).",
                NSLocalizedRecoverySuggestionErrorKey: "A device's disk needs an APFS volume. Choose a folder on one, or format the volume as APFS in Disk Utility."])
        }
        guard info.f_flags & UInt32(MNT_RDONLY) == 0, access(location.path, W_OK) == 0 else {
            throw NSError(domain: "Carryseed", code: 6, userInfo: [
                NSLocalizedDescriptionKey: "Carryseed cannot write in \(name).",
                NSLocalizedRecoverySuggestionErrorKey: "Choose another folder."])
        }
    }

    /// A new device with a copy of the disk of `source`, or of its `snapshot`. The copy has no snapshots.
    func duplicate(_ source: Device, snapshot: Snapshot? = nil) throws -> Device {
        if let snapshot {
            return try add(name: "\(source.name) – \(snapshot.name)", model: source.model, source: source, location: nil, snapshot: snapshot)
        }
        let lock = try Device.lock(source.storage)
        defer { try? lock.close() }
        let diskLock = try Device.lockDisk(source.storage)
        defer { try? diskLock?.close() }
        return try add(name: source.name + " copy", model: source.model, source: source, location: nil)
    }

    private func add(name: String, model: DeviceModel, source: Device?, location: URL?, firmware: URL? = nil,
                     snapshot: Snapshot? = nil) throws -> Device {
        let folder = directory.appendingPathComponent(UUID().uuidString)
        let stage = directory.appendingPathComponent("." + folder.lastPathComponent)
        try files.createDirectory(at: stage, withIntermediateDirectories: false)
        defer { try? files.removeItem(at: stage) }
        var values = source?.values ?? ["model": model.identifier]
        values["build"] = model.system.build
        values["name"] = name
        values["created"] = Date()
        // A device of its own, a copy too: other serial numbers than any other's.
        values[GuestVM.unitKey] = folder.lastPathComponent
        values["udid"] = nil
        for key in [Device.snapshotKey, Device.snapshotChangedKey] { values[key] = nil }
        if let snapshot { for (key, value) in Device.diskSettings(snapshot.settings) { values[key] = value } }
        // A chosen folder gets "Carryseed/<id>" in it; a copy of a device kept in one goes
        // beside it (a clone cannot cross volumes).
        var storage: URL?
        if let location {
            try Self.check(location: location)
            storage = location.appendingPathComponent(carryseedFolder).appendingPathComponent(folder.lastPathComponent)
        } else if let source, source.external {
            storage = source.storage.deletingLastPathComponent().appendingPathComponent(folder.lastPathComponent)
        }
        values["storage"] = storage?.path
        try Device(folder: stage, model: model).save(values)
        var done = false
        if let storage {
            try files.createDirectory(at: storage, withIntermediateDirectories: true)
        }
        defer { if !done, let storage { try? files.removeItem(at: storage) } }
        if let source, case let disk = snapshot?.disk ?? source.disk, files.fileExists(atPath: disk.path),
           clonefile(disk.path, (storage ?? stage).appendingPathComponent("data.img").path, 0) != 0 {
            let reason = NSError(domain: NSPOSIXErrorDomain, code: Int(errno)).localizedDescription
            throw NSError(domain: "Carryseed", code: 2, userInfo: [
                NSLocalizedDescriptionKey: "Could not clone the disk for \(source.name). \(reason)"])
        }
        if let firmware { try Self.clone(firmware: firmware, to: (storage ?? stage).appendingPathComponent("firmware.img")) }
        try files.moveItem(at: stage, to: folder)
        done = true
        let device = Device(folder: folder, model: model, values: values)
        devices.append(device)
        return device
    }

    /// Takes the device's disk and GPU caches to `location` (a folder chosen, nil for
    /// Carryseed's own), the device stopped. `work` does the files off the main thread and
    /// can be cancelled; `completion` gets nil when the device is at the new place, or when
    /// it was there already. Until the new place is whole and device.plist names it, the old
    /// one is untouched: a move that fails, is cancelled or is cut off leaves the device as
    /// it was.
    func move(_ device: Device, to location: URL?, work: DiskMove, completion: @escaping (Error?) -> Void) {
        do {
            guard !device.moving, device.connected else { throw CocoaError(.fileNoSuchFile) }
            let old = device.storage
            let target = location.map {
                $0.appendingPathComponent(carryseedFolder).appendingPathComponent(device.id)
            } ?? device.folder
            guard target.standardizedFileURL.path != old.standardizedFileURL.path else { return completion(nil) }
            if let location { try Self.check(location: location) }
            let lock = try Device.lock(old)
            var held: [FileHandle?] = [lock]
            do { held.append(try Device.lockDisk(old)) } catch { try? lock.close(); throw error }
            let release = { for handle in held { try? handle?.close() } }
            // Room for what the disk really holds, where it goes to another volume.
            let parent = location ?? device.folder
            var here = stat(), there = stat()
            if stat(old.path, &here) == 0, stat(parent.path, &there) == 0, here.st_dev != there.st_dev {
                let used = ["data.img", "gpu", "firmware.img"].reduce(Int64(0)) { $0 + Self.allocated(old.appendingPathComponent($1)) }
                    + device.snapshots.reduce(Int64(0)) { $0 + $1.own }
                // The larger of the two counts: the one for important uses is 0 on some volumes
                // (a disk image's), the plain one leaves out what macOS can clear.
                let room = try? parent.resourceValues(forKeys: [.volumeAvailableCapacityForImportantUsageKey,
                                                                .volumeAvailableCapacityKey])
                let free = room.map { max($0.volumeAvailableCapacityForImportantUsage ?? 0,
                                          Int64($0.volumeAvailableCapacity ?? 0)) } ?? .max
                if used + (1 << 30) > free {
                    release()
                    let need = ByteCountFormatter.string(fromByteCount: used, countStyle: .file)
                    let have = ByteCountFormatter.string(fromByteCount: free, countStyle: .file)
                    throw NSError(domain: "Carryseed", code: 8, userInfo: [
                        NSLocalizedDescriptionKey: "There is not enough room for \(device.name) there.",
                        NSLocalizedRecoverySuggestionErrorKey: "Its disk holds \(need); \(have) is free."])
                }
            }
            device.working = "Moving…"
            let own = location == nil, wasOwn = !device.external
            let values = device.values
            DispatchQueue.global(qos: .userInitiated).async {
                var failure: Error?
                do { try work.take(from: old, to: target, intoExisting: own) } catch { failure = error }
                DispatchQueue.main.async {
                    MainActor.assumeIsolated {
                        if failure == nil {
                            var updated = values
                            updated["storage"] = own ? nil : target.path
                            do { try device.save(updated) } catch { failure = error }
                        }
                        // The old place goes only once the device names the new one.
                        if failure == nil { work.leave(old, wholeFolder: !wasOwn) }
                        device.working = nil
                        release()
                        completion(failure)
                    }
                }
            }
        } catch { completion(error) }
    }

    /// The bytes a file, or all the files in a folder, really take on disk.
    nonisolated static func allocated(_ url: URL) -> Int64 {
        let keys: [URLResourceKey] = [.totalFileAllocatedSizeKey, .isDirectoryKey]
        guard let values = try? url.resourceValues(forKeys: Set(keys)) else { return 0 }
        guard values.isDirectory == true else { return Int64(values.totalFileAllocatedSize ?? 0) }
        var total = Int64(0)
        for case let file as URL in FileManager.default.enumerator(at: url, includingPropertiesForKeys: keys) ?? .init() {
            total += Int64((try? file.resourceValues(forKeys: Set(keys)))?.totalFileAllocatedSize ?? 0)
        }
        return total
    }

    func rename(_ device: Device, to name: String) throws {
        var values = device.values
        values["name"] = name
        try device.save(values)
    }

    func setUDID(_ input: String, for device: Device) throws {
        let trimmed = input.trimmingCharacters(in: .whitespacesAndNewlines)
        let udid = trimmed.isEmpty ? device.automaticUDID : trimmed.uppercased()
        let prefix = String(format: "%08X-", device.model.chipID)
        guard device.model.family == .phone, udid.hasPrefix(prefix), udid.utf8.count == 25,
              let ecid = UInt64(udid.suffix(16), radix: 16), ecid != 0, ecid != .max,
              String(format: "%016llX", ecid) == udid.suffix(16) else {
            throw NSError(domain: "Carryseed", code: 20, userInfo: [
                NSLocalizedDescriptionKey: "Use \(prefix) followed by 16 hexadecimal digits. All zeros and all Fs are reserved."])
        }
        if let other = devices.first(where: {
            $0 !== device && $0.model.family == .phone && ($0.string(forKey: "udid") ?? $0.automaticUDID) == udid
        }) {
            throw NSError(domain: "Carryseed", code: 21, userInfo: [
                NSLocalizedDescriptionKey: "This UDID is already in use by \(other.name)."])
        }
        let lock = try Device.lock(device.storage)
        defer { try? lock.close() }
        let diskLock = try Device.lockDisk(device.storage)
        defer { try? diskLock?.close() }
        var values = device.values
        values["udid"] = udid == device.automaticUDID ? nil : udid
        try device.save(values)
    }

    func setNetwork(interface: String?, for device: Device) throws {
        let lock = try Device.lock(device.storage)
        defer { try? lock.close() }
        let diskLock = try Device.lockDisk(device.storage)
        defer { try? diskLock?.close() }
        var values = device.values
        values["bridgeInterface"] = interface
        values["bridgeTCP"] = nil
        try device.save(values)
    }

    func delete(_ device: Device) throws {
        // Storage that is away stays where it is: only what Carryseed knows of the device goes.
        if device.connected {
            let lock = try Device.lock(device.storage)
            defer { try? lock.close() }
            let diskLock = try Device.lockDisk(device.storage)
            defer { try? diskLock?.close() }
            if device.external { try files.trashItem(at: device.storage, resultingItemURL: nil) }
        }
        try files.trashItem(at: device.folder, resultingItemURL: nil)
        devices.removeAll { $0 === device }
    }
}

/// The file work of DeviceStore.move(), off the main thread: the disk and the GPU caches go to
/// a staging folder beside the new place (renamed where that is the same volume, else copied,
/// the disk as the sparse file it is), and one rename makes the new place. Cancel stops a copy.
final class DiskMove: @unchecked Sendable {
    private static let items = ["data.img", "gpu", "firmware.img", "snapshots"]
    private let lock = NSLock()
    private var stop = false
    private var copying: (from: URL, to: URL)?
    private var copied = [String]()

    var cancelled: Bool { lock.withLock { stop } }
    func cancel() { lock.withLock { stop = true } }

    /// How far the disk's copy is, 0 to 1; nil while nothing is being copied (a rename).
    var fraction: Double? {
        guard let copying = lock.withLock({ self.copying }) else { return nil }
        let whole = DeviceStore.allocated(copying.from)
        return whole > 0 ? min(1, Double(DeviceStore.allocated(copying.to)) / Double(whole)) : nil
    }

    fileprivate func take(from old: URL, to target: URL, intoExisting: Bool) throws {
        let files = FileManager.default
        let stage = intoExisting ? target.appendingPathComponent(".moving")
            : target.deletingLastPathComponent().appendingPathComponent("." + target.lastPathComponent + ".moving")
        if !intoExisting, files.fileExists(atPath: target.path) {
            // Left by a move cut off after its copy, or not ours: only an empty one is in the way.
            guard (try? files.contentsOfDirectory(atPath: target.path))?.isEmpty == true else {
                throw NSError(domain: "Carryseed", code: 9, userInfo: [
                    NSLocalizedDescriptionKey: "There is already a folder for this device there: \(target.path)",
                    NSLocalizedRecoverySuggestionErrorKey: "Move it away or choose another folder."])
            }
            try files.removeItem(at: target)
        }
        try? files.removeItem(at: stage)
        try files.createDirectory(at: stage, withIntermediateDirectories: true)
        var renamed = [String]()
        do {
            for item in Self.items where files.fileExists(atPath: old.appendingPathComponent(item).path) {
                let from = old.appendingPathComponent(item), to = stage.appendingPathComponent(item)
                if Darwin.rename(from.path, to.path) == 0 { renamed.append(item); continue }
                guard errno == EXDEV else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
                if item == "data.img" {
                    lock.withLock { copying = (from, to) }
                    try copySparse(from, to)
                    lock.withLock { copying = nil }
                } else if item == "snapshots" {
                    try copySnapshots(from, to, disk: (old.appendingPathComponent("data.img"), stage.appendingPathComponent("data.img")))
                } else {
                    try files.copyItem(at: from, to: to)
                }
                lock.withLock { copied.append(item) }
                if cancelled { throw CocoaError(.userCancelled) }
            }
            if intoExisting {
                for item in renamed + lock.withLock({ copied }) {
                    try files.moveItem(at: stage.appendingPathComponent(item), to: target.appendingPathComponent(item))
                }
                try files.removeItem(at: stage)
            } else {
                try files.moveItem(at: stage, to: target)
            }
        } catch {
            for item in renamed {
                _ = Darwin.rename(stage.appendingPathComponent(item).path, old.appendingPathComponent(item).path)
            }
            try? files.removeItem(at: stage)
            // And the "Carryseed" folder made for it, if nothing else is in it.
            let made = stage.deletingLastPathComponent()
            if !intoExisting, made.lastPathComponent == carryseedFolder,
               (try? files.contentsOfDirectory(atPath: made.path))?.isEmpty == true {
                try? files.removeItem(at: made)
            }
            lock.withLock { copied = [] }
            throw cancelled ? CocoaError(.userCancelled) : error
        }
    }

    /// Clears the place the device has left: what was copied from it, its lock, and the
    /// folder itself where that was one made for this device.
    fileprivate func leave(_ old: URL, wholeFolder: Bool) {
        let files = FileManager.default
        if wholeFolder {
            try? files.removeItem(at: old)
            // The "Carryseed" folder that held it, once nothing else is in it.
            let parent = old.deletingLastPathComponent()
            if parent.lastPathComponent == carryseedFolder,
               (try? files.contentsOfDirectory(atPath: parent.path).filter { $0 != ".DS_Store" })?.isEmpty == true {
                try? files.removeItem(at: parent)
            }
        } else {
            for item in lock.withLock({ copied }) + ["vm.lock"] {
                try? files.removeItem(at: old.appendingPathComponent(item))
            }
        }
    }

    // Copies the snapshots to another volume. There each starts as a clone of the disk copied before
    // it, and only the blocks that differ are written, so that they go on sharing the rest.
    private func copySnapshots(_ from: URL, _ to: URL, disk: (old: URL, new: URL)) throws {
        let files = FileManager.default
        try files.createDirectory(at: to, withIntermediateDirectories: true)
        var base = disk
        for snapshot in Snapshot.all(in: from).reversed() {
            let folder = to.appendingPathComponent(snapshot.id)
            try files.createDirectory(at: folder, withIntermediateDirectories: true)
            for name in ["snapshot.plist", "screen.jpg"] {
                let file = snapshot.folder.appendingPathComponent(name)
                if files.fileExists(atPath: file.path) { try files.copyItem(at: file, to: folder.appendingPathComponent(name)) }
            }
            let new = folder.appendingPathComponent("data.img")
            guard clonefile(base.new.path, new.path, 0) == 0 else { throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
            try copyChanges(of: snapshot.disk, since: base.old, to: new)
            base = (snapshot.disk, new)
        }
    }

    /// Makes `target`, which holds what `base` does, hold what `source` does.
    private func copyChanges(of source: URL, since base: URL, to target: URL) throws {
        func failure() -> Error { NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        let source = try FileHandle(forReadingFrom: source), base = try FileHandle(forReadingFrom: base)
        let target = try FileHandle(forUpdating: target)
        defer { for file in [source, base, target] { try? file.close() } }
        let new = source.fileDescriptor, old = base.fileDescriptor, out = target.fileDescriptor
        var info = stat()
        guard fstat(new, &info) == 0, ftruncate(out, info.st_size) == 0 else { throw failure() }
        // Where a file has data at or after `offset`: past its end for none.
        func data(_ fd: Int32, _ offset: off_t) throws -> off_t {
            let found = lseek(fd, offset, SEEK_DATA)
            if found >= 0 { return found }
            if errno == ENXIO { return info.st_size }
            throw failure()
        }
        let block = 1 << 20, page = 16384
        let a = UnsafeMutableRawPointer.allocate(byteCount: block, alignment: page)
        let b = UnsafeMutableRawPointer.allocate(byteCount: block, alignment: page)
        defer { a.deallocate(); b.deallocate() }
        // Past the end, or in a hole, a file reads as zeros.
        func read(_ fd: Int32, _ into: UnsafeMutableRawPointer, _ offset: off_t, _ size: Int) throws {
            var have = 0
            while have < size {
                let count = pread(fd, into + have, size - have, offset + off_t(have))
                if count < 0 { throw failure() }
                if count == 0 { memset(into + have, 0, size - have); break }
                have += count
            }
        }
        var offset = off_t(0)
        while true {
            if cancelled { throw CocoaError(.userCancelled) }
            offset = min(try data(new, offset), try data(old, offset)) / off_t(block) * off_t(block)
            guard offset < info.st_size else { break }
            let size = min(block, Int(info.st_size - offset))
            try read(new, a, offset, size)
            try read(old, b, offset, size)
            for at in stride(from: 0, to: size, by: page) {
                let length = min(page, size - at)
                if memcmp(a + at, b + at, length) == 0 { continue }
                guard pwrite(out, a + at, length, offset + off_t(at)) == length else { throw failure() }
            }
            offset += off_t(block)
        }
        guard fsync(out) == 0 else { throw failure() }
    }

    // Copies the disk as the sparse file it is: 64 GiB long, holding a part of that. Each
    // run of data (SEEK_DATA to SEEK_HOLE) is copied and the holes are left as holes.
    // (copyfile(3)'s COPYFILE_DATA_SPARSE does this too but seeks before every block: about
    // 8 MB a second on such a file, measured.) A cancel stops it between blocks.
    private func copySparse(_ from: URL, _ to: URL) throws {
        func failure() -> Error { NSError(domain: NSPOSIXErrorDomain, code: Int(errno)) }
        let source = open(from.path, O_RDONLY | O_CLOEXEC)
        guard source >= 0 else { throw failure() }
        defer { close(source) }
        let target = open(to.path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0o600)
        guard target >= 0 else { throw failure() }
        defer { close(target) }
        var info = stat()
        guard fstat(source, &info) == 0, ftruncate(target, info.st_size) == 0 else { throw failure() }
        let block = 4 << 20
        let buffer = UnsafeMutableRawPointer.allocate(byteCount: block, alignment: 16384)
        defer { buffer.deallocate() }
        var offset = off_t(0)
        while offset < info.st_size {
            let data = lseek(source, offset, SEEK_DATA)
            if data < 0 {
                if errno == ENXIO { break }   // only a hole is left
                throw failure()
            }
            var end = lseek(source, data, SEEK_HOLE)
            if end < 0 { end = info.st_size }
            offset = data
            while offset < end {
                if cancelled { throw CocoaError(.userCancelled) }
                let count = pread(source, buffer, min(block, Int(end - offset)), offset)
                guard count > 0 else { if count == 0 { break }; throw failure() }
                var written = 0
                while written < count {
                    let wrote = pwrite(target, buffer + written, count - written, offset + off_t(written))
                    guard wrote > 0 else { throw failure() }
                    written += wrote
                }
                offset += off_t(count)
            }
            offset = max(offset, end)
        }
        guard fsync(target) == 0 else { throw failure() }
    }
}
