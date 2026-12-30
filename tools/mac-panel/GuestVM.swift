// SPDX-License-Identifier: GPL-3.0-or-later

import AppKit

private func systemError() -> NSError {
    NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
}

// The service's TCP ports in the VM (panel, audio, web, volume, camera) reach the app as local
// TCP ports on 127.0.0.1. Each connection opens a vsock connection to the same port in the guest,
// which krun-vm offers as a Unix socket for each port. In the guest vm/vsock-relay connects it on
// to the service.
// Each direction copies on its own thread so screen traffic never holds up touches and keys.
private func blocking(_ fd: Int32) {
    let flags = fcntl(fd, F_GETFL)
    if flags >= 0 { _ = fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) }
}

private func copy(from source: Int32, to destination: Int32) {
    var buffer = [UInt8](repeating: 0, count: 1 << 16)
    outer: while true {
        let n = read(source, &buffer, buffer.count)
        if n < 0 && errno == EINTR { continue }
        if n <= 0 { break }
        var offset = 0
        while offset < n {
            let w = buffer.withUnsafeBytes { write(destination, $0.baseAddress! + offset, n - offset) }
            if w < 0 && errno == EINTR { continue }
            if w <= 0 { break outer }
            offset += w
        }
    }
    shutdown(destination, SHUT_WR)
    shutdown(source, SHUT_RD)
}

private func loopbackListener() throws -> (Int32, UInt16) {
    let listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
    guard listener >= 0 else { throw systemError() }
    var address = sockaddr_in()
    address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    address.sin_family = sa_family_t(AF_INET)
    address.sin_addr.s_addr = in_addr_t(INADDR_LOOPBACK).bigEndian
    var length = socklen_t(MemoryLayout<sockaddr_in>.size)
    let bound = withUnsafeMutablePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            bind(listener, $0, length) == 0 && listen(listener, 16) == 0 &&
                getsockname(listener, $0, &length) == 0
        }
    }
    guard bound else { let error = systemError(); close(listener); throw error }
    return (listener, UInt16(bigEndian: address.sin_port))
}

// A port of this Mac (127.0.0.1 alone) joined to a TCP port inside a running device
// (ControlService's `forward`). Each connection goes to the VM's relay for forwards
// (vm/vsock-relay, vsock port 27048: `relay` is krun-vm's socket for it), names the port, and
// is connected to it at 127.0.0.1 in the VM, where everything iOS listens on is. `relay` lies
// in the directory of one run of the device, so a forward ends with that run (`stale`).
final class PortForward: @unchecked Sendable {
    static let relayPort = 27048
    let local: UInt16
    let port: UInt16
    let device: String
    let relay: String
    private let source: DispatchSourceRead

    init(local: UInt16, port: UInt16, device: String, relay: String) throws {
        (self.local, self.port, self.device, self.relay) = (local, port, device, relay)
        let listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
        guard listener >= 0 else { throw systemError() }
        var address = sockaddr_in()
        address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        address.sin_family = sa_family_t(AF_INET)
        address.sin_port = local.bigEndian
        address.sin_addr.s_addr = in_addr_t(INADDR_LOOPBACK).bigEndian
        // A port something on this Mac answers on is taken, also one bound to every address
        // (AirPlay's *:5000), which a bind to 127.0.0.1 with SO_REUSEADDR would not notice.
        // SO_REUSEADDR itself is for a forward made again right after it was removed.
        let probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
        let answered = probe >= 0 && withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(probe, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0 }
        }
        if probe >= 0 { close(probe) }
        guard !answered else { close(listener); throw NSError(domain: NSPOSIXErrorDomain, code: Int(EADDRINUSE)) }
        var one: Int32 = 1
        _ = setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        let bound = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(listener, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0 && listen(listener, 16) == 0
            }
        }
        guard bound, fcntl(listener, F_SETFL, O_NONBLOCK) == 0 else { let error = systemError(); close(listener); throw error }
        source = DispatchSource.makeReadSource(fileDescriptor: listener, queue: .global())
        source.setEventHandler {
            while true {
                let client = accept(listener, nil, nil)
                if client < 0 { if errno == EINTR || errno == ECONNABORTED { continue }; return }
                var one: Int32 = 1
                _ = setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
                _ = setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
                Thread.detachNewThread { Self.serve(client, port: port, relay: relay) }
            }
        }
        source.setCancelHandler { close(listener) }
        source.resume()
    }

    deinit { source.cancel() }

    /// The run of the device it went to is over.
    var stale: Bool { !FileManager.default.fileExists(atPath: relay) }

    // Names the port to the relay, and joins the two once the relay says something listens there.
    private static func serve(_ client: Int32, port: UInt16, relay: String) {
        guard let guest = connectUnix(relay) else { close(client); return }
        var one: Int32 = 1
        _ = setsockopt(guest, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var limit = timeval(tv_sec: 10, tv_usec: 0)
        _ = setsockopt(guest, SOL_SOCKET, SO_RCVTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
        let line = Array("\(port)\n".utf8)
        var answer = [UInt8](repeating: 0, count: 3)
        var got = 0
        if write(guest, line, line.count) == line.count {
            while got < 3 {
                let n = read(guest, &answer[got], 3 - got)
                if n < 0 && errno == EINTR { continue }
                if n <= 0 { break }
                got += n
            }
        }
        guard got == 3, answer == Array("ok\n".utf8) else { close(client); close(guest); return }
        limit = timeval(tv_sec: 0, tv_usec: 0)
        _ = setsockopt(guest, SOL_SOCKET, SO_RCVTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size))
        PortBridge.relay(client, guest)
    }
}

// The socket gpu-host shows the screen through (gpu/host/display_out_mac.mm), while the VM runs;
// nil otherwise.
final class HostDisplaySocket: @unchecked Sendable {
    private let lock = NSLock()
    private var value: String?
    var path: String? {
        get { lock.lock(); defer { lock.unlock() }; return value }
        set { lock.lock(); value = newValue; lock.unlock() }
    }
}

func connectUnix(_ path: String) -> Int32? {
    var address = sockaddr_un()
    address.sun_family = sa_family_t(AF_UNIX)
    address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
    guard path.utf8.count < MemoryLayout.size(ofValue: address.sun_path) else { return nil }
    withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: path.utf8) }
    let fd = socket(AF_UNIX, SOCK_STREAM, 0)
    guard fd >= 0 else { return nil }
    var one: Int32 = 1
    _ = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
    // macOS lets a Unix socket's writer only 8 KiB ahead of its reader: a camera frame (1.4 MB)
    // into the VM took some 170 wakeups of libkrun's reader (spikes/mac-gpu/unix-sndbuf.c).
    var sendBuffer: Int32 = 256 << 10
    _ = setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sendBuffer, socklen_t(MemoryLayout<Int32>.size))
    let connected = withUnsafePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) == 0
        }
    }
    if !connected { close(fd); return nil }
    return fd
}

final class PortBridge: @unchecked Sendable {
    let guestPort: UInt32
    private(set) var port: UInt16 = 0
    private let listener: Int32
    private let source: DispatchSourceRead
    @MainActor var forward: String?  // the VM's socket for this port

    init(guestPort: UInt32) throws {
        self.guestPort = guestPort
        (listener, port) = try loopbackListener()
        let fd = listener
        guard fcntl(fd, F_SETFL, O_NONBLOCK) == 0 else {
            let error = systemError()
            close(fd)
            throw error
        }
        source = DispatchSource.makeReadSource(fileDescriptor: fd, queue: .main)
        source.setEventHandler { [weak self] in MainActor.assumeIsolated { self?.accepting() } }
        source.setCancelHandler { close(fd) }
        source.resume()
    }

    deinit { source.cancel() }

    @MainActor private func forwardClient(_ client: Int32) {
        guard let forward else { close(client); return }
        DispatchQueue.global().async {
            guard let guest = connectUnix(forward) else { close(client); return }
            Self.relay(client, guest)
        }
    }

    fileprivate static func relay(_ client: Int32, _ guest: Int32) {
        blocking(guest)
        blocking(client)
        var one: Int32 = 1
        _ = setsockopt(guest, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        let done = DispatchGroup()
        for (source, destination) in [(client, guest), (guest, client)] {
            done.enter()
            Thread.detachNewThread { copy(from: source, to: destination); done.leave() }
        }
        done.notify(queue: .global()) { close(client); close(guest) }
    }

    @MainActor private func accepting() {
        while true {
            let client = accept(listener, nil, nil)
            if client < 0 { if errno == EINTR || errno == ECONNABORTED { continue }; return }
            var one: Int32 = 1
            _ = setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
            _ = setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, socklen_t(MemoryLayout<Int32>.size))
            forwardClient(client)
        }
    }
}

@MainActor
final class GuestVM: NSObject {
    /// The socket of the VM's relay for forwards (PortForward), while the device runs.
    var forwardSocket: String? {
        displaySocket.path.map { (($0 as NSString).deletingLastPathComponent as NSString).appendingPathComponent("\(PortForward.relayPort).sock") }
    }

    let device: Device
    let displaySocket = HostDisplaySocket()
    var shouldStart: (() -> Bool)?
    var webPanelURL: URL? {
        guard running, ports.count == 5 else { return nil }
        return URL(string: "http://127.0.0.1:\(ports[2])")
    }
    private let files = FileManager.default
    private let resources = Bundle.main.resourceURL?.appendingPathComponent("vm")
    var disk: URL { device.disk }
    let log: URL

    init(device: Device) {
        self.device = device
        #if CARRYSEED_LAB
        log = device.disk.deletingLastPathComponent().appendingPathComponent("vm.log")
        #else
        let logs = URL.homeDirectory.appendingPathComponent("Library/Logs/\(carryseedFolder)")
        log = (device.legacy ? logs : logs.appendingPathComponent(device.id)).appendingPathComponent("vm.log")
        #endif
    }

    private let gpuBin = Bundle.main.resourceURL?.appendingPathComponent("gpu/bin")
    // Linux (vm/) and the VM with the Mac's GPU (gpu/, bundle-gpu.sh) are both in the bundle.
    private var complete: Bool {
        guard let resources, let gpuBin else { return false }
        let lib = gpuBin.deletingLastPathComponent().appendingPathComponent("lib/libkrun.dylib")
        return ["Image", "rootfs.img"].allSatisfy {
            files.fileExists(atPath: resources.appendingPathComponent($0).path)
        } && files.fileExists(atPath: lib.path) && ["gpu-host", "krun-vm", "gvproxy"].allSatisfy {
            files.isExecutableFile(atPath: gpuBin.appendingPathComponent($0).path)
        }
    }
    private var gpu: GPUBoot?
    private var bridges = [PortBridge]()
    private var diskLock: FileHandle?
    private var stopCallbacks: [(Bool) -> Void] = []
    var changed: (() -> Void)?
    private(set) var state = "Pending"
    private(set) var failure: String?
    var running: Bool {
        guard stopCallbacks.isEmpty && failure == nil else { return false }
        return gpu != nil && state == "Running"
    }
    var ports: [UInt16] { bridges.map(\.port) }
    /// Starting, running or stopping; also while a start waits for the last VM to let go of the disk.
    var active: Bool { gpu != nil || diskWaits > 0 }
    static let mib: UInt64 = 1 << 20
    static let cpuRange = 1...ProcessInfo.processInfo.activeProcessorCount
    // In GiB steps (start()); the GPU's 2 GiB come on top.
    static let memoryRange: ClosedRange<Int> = {
        let total = Int(ProcessInfo.processInfo.physicalMemory / mib)
        return 4096...max(4096, (total - 4096) / 1024 * 1024)
    }()
    static var defaultCPU: Int { min(max(2, ProcessInfo.processInfo.activeProcessorCount - 2), 8) }
    static var defaultMemory: Int { min(8192, max(4096, Int(ProcessInfo.processInfo.physicalMemory / mib / 2))) }
    private(set) var cpu = 0
    private(set) var memory = 0

    // Settings > Packages: which packages, if any. Rootless (sileoKey): Sileo and the Procursus
    // packages under /var/jb, with tweaks in SpringBoard and every app when tweaksKey is on.
    // roothide (roothideKey): roothide's Sileo and packages in a jbroot, with tweaks in the apps
    // picked in Settings (the data disk keeps that list). Never both: a kind stays until it is
    // removed. Off by default; read at every start (docker/entrypoint.sh, krun-vm's
    // CARRYSEED_PACKAGES).
    nonisolated static let sileoKey = "packagesSileo"
    nonisolated static let tweaksKey = "packagesTweaks"
    nonisolated static let roothideKey = "packagesRoothide"
    // Settings > Packages > Remove, with both off: the next start deletes the installed kind and
    // the downloads ("remove", fwprep jb -remove). Cleared once iOS reports them gone.
    nonisolated static let removeKey = "packagesRemove"
    // The kind iOS last reported installed ("rootless" or "roothide"; absent: none), so that
    // Settings holds the other back while iOS is not running to say.
    nonisolated static let installedKey = "packagesInstalled"
    // Settings > General > Develop on this device: the `carryseed` command (and so an agent)
    // may put files into this device's iOS, run programs in it as root, install tweaks and
    // read its apps' logs. Off by default; read at every start.
    nonisolated static let developKey = "develop"
    /// What the device's serial numbers, UDID and addresses are made from; none on a device made
    /// before 0.12.5, which keeps the ones it has had.
    nonisolated static let unitKey = "unit"
    var develops: Bool {
        ControlService.developForced || device.bool(forKey: Self.developKey)
    }

    var packages: String? {
        // "develop" (Settings > Agents): the device's panel then takes the development
        // requests of ControlService (files, programs, tweaks). Read when the device starts.
        let develop = develops ? "develop" : nil
        guard device.model.capabilities.packages else { return develop }
        let kind: String?
        if device.bool(forKey: Self.roothideKey) { kind = "roothide" }
        else if !device.bool(forKey: Self.sileoKey) { kind = device.bool(forKey: Self.removeKey) ? "remove" : nil }
        else { kind = device.bool(forKey: Self.tweaksKey) ? "sileo,tweaks" : "sileo" }
        return [kind, develop].compactMap { $0 }.joined(separator: ",").nilIfEmpty
    }

    // App-wide, read at each VM start. Follow the fastest screen unless explicitly set.
    static var refresh: Int {
        let chosen = UserDefaults.standard.integer(forKey: "displayRefresh")
        if chosen == 60 || chosen == 120 { return chosen }
        return NSScreen.screens.contains { $0.maximumFramesPerSecond >= 120 } ? 120 : 60
    }

    /// What iOS's panel service answers to a request; nil where it does not.
    func answers(_ path: String, post: Bool = false) async -> [String: Any]? {
        guard let base = webPanelURL else { return nil }
        var request = URLRequest(url: base.appendingPathComponent(path), cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 20)
        if post {
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = Data("{}".utf8)
        }
        guard let (data, response) = try? await URLSession.shared.data(for: request),
              (response as? HTTPURLResponse)?.statusCode == 200 else { return nil }
        return (try? JSONSerialization.jsonObject(with: data)) as? [String: Any]
    }

    private func report(_ status: String, _ error: String? = nil) {
        state = status
        failure = error
        changed?()
    }

    private func prepareDisk(reset: Bool) throws {
        let directory = disk.deletingLastPathComponent()
        guard !device.moving else {
            throw NSError(domain: "Carryseed", code: 10, userInfo: [
                NSLocalizedDescriptionKey: "Carryseed is busy with \(device.name)’s disk. Start it when that is done."])
        }
        guard device.connected else {
            throw NSError(domain: "Carryseed", code: 7, userInfo: [
                NSLocalizedDescriptionKey: "\(device.name)'s storage is not connected: \(directory.path). Connect the disk it is on and start it again."])
        }
        try files.createDirectory(at: directory, withIntermediateDirectories: true)
        diskLock = try Device.lock(directory)
        // Probe before changing the disk or logs. krun-vm takes this lock itself at launch.
        let probe = try Device.lockDisk(directory)
        defer { try? probe?.close() }
        if reset && files.fileExists(atPath: disk.path) { try files.removeItem(at: disk) }
        // From here on the disk is no longer as its snapshot has it.
        device.setSnapshot(reset ? nil : device.snapshot, changed: device.snapshot != nil && !reset)
        let fd = open(disk.path, O_CREAT | O_EXCL | O_RDWR, 0o600)
        if fd < 0 && errno == EEXIST { return }
        guard fd >= 0 else { throw systemError() }
        defer { close(fd) }
        if ftruncate(fd, 64 << 30) != 0 {
            let error = systemError()
            try? files.removeItem(at: disk)
            throw error
        }
    }

    private func rotateLog() throws {
        let directory = log.deletingLastPathComponent()
        try files.createDirectory(at: directory, withIntermediateDirectories: true)
        if files.fileExists(atPath: log.path) {
            let previous = directory.appendingPathComponent("vm.previous.log")
            if files.fileExists(atPath: previous.path) { try files.removeItem(at: previous) }
            try files.moveItem(at: log, to: previous)
        }
    }

    private func prepareBridges() throws {
        if bridges.isEmpty {
            bridges = try [27042, 27043, 8080, 27045, 27046].map { try PortBridge(guestPort: $0) }
        }
    }

    /// Seconds a start has waited for the last VM to let go of the disk; 0 when not waiting.
    private var diskWaits = 0

    func start(reset: Bool = false, waited: Bool = false) {
        // (A start while one is waiting for the disk is that start.)
        guard gpu == nil, waited || diskWaits == 0, shouldStart?() != false else { return }
        // A model this Mac's processor cannot run (Models.swift) is not started: its windows
        // say why in place of Start, and so does whatever else asks.
        if let reason = device.model.unavailable {
            report("Failed", reason)
            return
        }
        cpu = device.cpu
        memory = device.memory
        guard complete, let gpuBin, let resources else {
            report("Failed", "This copy of Carryseed is incomplete. Download it again from carryseed’s releases.")
            return
        }
        do {
            let network = try device.string(forKey: "bridgeInterface").map(NetworkBridge.connection(for:))
            try prepareDisk(reset: reset)
            try rotateLog()
            try prepareBridges()
            let boot = GPUBoot()
            gpu = boot
            report("Starting")
            Task {
                defer { try? network?.lock?.close() }
                let reason = await boot.run(bin: gpuBin, resources: resources, disk: disk,
                                            firmware: device.hasFirmwareFile ? device.firmwareFile : nil, log: log,
                                            cpu: cpu, memory: memory, model: device.model, bridges: bridges,
                                            display: displaySocket, packages: packages,
                                            bridge: network?.socket, deviceID: device.id,
                                            unit: device.string(forKey: Self.unitKey),
                                            udid: device.string(forKey: "udid")) { report("Running") }
                gpu = nil
                diskLock = nil
                let callbacks = stopCallbacks
                stopCallbacks.removeAll()
                // The system ended by itself when nobody here asked: iOS's own Power Off, which
                // is a stop, or its own restart (Settings' reset choices, an update of the system
                // apps, launchd after SpringBoard crashed several times in a minute), after which
                // a device starts again as a phone does.
                let ended = reason == nil && callbacks.isEmpty ? iOSEnded() : nil
                if let reason { report("Failed", reason) }
                else if ended == .restart, allowRestart() {
                    report("Starting")
                    DispatchQueue.main.async { [weak self] in self?.start() }
                }
                else if ended == .restart { report("Failed", "iOS restarted itself \(Self.restartLimit) times within \(Int(Self.restartWindow) / 60) minutes. Start it again, or see the Linux console log.") }
                else if ended == .shutDown { report("Stopped") }
                else if callbacks.isEmpty { report("Failed", "Linux shut down unexpectedly.") }
                else { report("Stopped") }
                callbacks.forEach { $0(true) }
            }
        } catch CocoaError.userCancelled {
            diskLock = nil
            report("Stopped")
        } catch let error as NSError where error.domain == "Carryseed" && error.code == 4 && diskWaits < 30 {
            // The last VM is still writing its disk out (the app was opened again within
            // seconds of quitting, or the device restarted): it takes a few seconds, so wait
            // for it instead of failing a start nobody would think to repeat.
            diskLock = nil
            diskWaits += 1
            report("Starting")
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self] in
                guard let self, self.diskWaits > 0, self.gpu == nil else { return }
                self.start(reset: reset, waited: true)
            }
            return
        } catch { diskLock = nil; report("Failed", error.localizedDescription) }
        diskWaits = 0
    }

    private enum SystemEnd { case restart, shutDown }

    /// How iOS ended, by the last word of ikernel's reboot() in the console log of this start
    /// (kernel/bsd_misc.cpp: "ikernel: reboot(0x…) from pid 1: restart" or "…: shut down");
    /// nil when launchd did not end the system (a crash of the VM, a kill).
    private func iOSEnded() -> SystemEnd? {
        guard let file = try? FileHandle(forReadingFrom: log) else { return nil }
        defer { try? file.close() }
        let size = (try? file.seekToEnd()) ?? 0
        try? file.seek(toOffset: size > 262_144 ? size - 262_144 : 0)
        guard let data = try? file.readToEnd() else { return nil }
        let text = String(decoding: data, as: UTF8.self)
        guard let found = text.range(of: "ikernel: reboot(", options: .backwards) else { return nil }
        // (The console's lines end in CR LF, one Character in Swift: cut at either.)
        let line = String(String.UnicodeScalarView(text[found.lowerBound...].unicodeScalars.prefix { $0 != "\n" && $0 != "\r" }))
        guard line.contains("from pid 1:") else { return nil }
        if line.hasSuffix(": restart") { return .restart }
        if line.hasSuffix(": shut down") { return .shutDown }
        return nil
    }

    // iOS that restarts itself again and again (launchd, when SpringBoard keeps crashing) is
    // not started for ever: after these many within the window, the device stays stopped.
    private static let restartLimit = 3
    private static let restartWindow = 300.0
    private var selfRestarts: [Date] = []
    private func allowRestart() -> Bool {
        let now = Date()
        selfRestarts = selfRestarts.filter { now.timeIntervalSince($0) < Self.restartWindow }
        guard selfRestarts.count < Self.restartLimit else { return false }
        selfRestarts.append(now)
        return true
    }

    func stop(_ completion: @escaping (Bool) -> Void) {
        if gpu == nil && diskWaits > 0 { diskWaits = 0; report("Stopped") }
        guard let gpu else { completion(true); return }
        stopCallbacks.append(completion)
        guard !gpu.stopRequested else { return }
        gpu.stopRequested = true
        report("Stopping")
    }

    @objc func restart() { stop { [self] stopped in if stopped { start() } } }
    @objc func showLog() {
        if !NSWorkspace.shared.open(log) {
            let alert = NSAlert()
            alert.messageText = "Could not open the Linux console log"
            alert.informativeText = log.path
            alert.runModal()
        }
    }
}

// One owner per boot. A restart may reuse the bridges and disk only once krun-vm exits.
// A device's folder of sockets goes when it has stopped, unless Carryseed quit first. Takes away
// the ones left so: ours, with sockets alone in them, that nobody listens on any more.
func removeOldSockets() {
    let files = FileManager.default
    for name in (try? files.contentsOfDirectory(atPath: "/tmp")) ?? [] where name.wholeMatch(of: #/carryseed\.[A-Za-z0-9]{8}/#) != nil {
        let folder = "/tmp/\(name)"
        guard let about = try? files.attributesOfItem(atPath: folder),
              about[.type] as? FileAttributeType == .typeDirectory, about[.ownerAccountID] as? UInt32 == getuid(),
              // (A device that starts now has its folder before its sockets.)
              let made = about[.creationDate] as? Date, made.timeIntervalSinceNow < -3600,
              let inside = try? files.contentsOfDirectory(atPath: folder), inside.allSatisfy({ $0.hasSuffix(".sock") }) else { continue }
        let used = inside.contains { socket in
            guard let fd = connectUnix("\(folder)/\(socket)") else { return errno != ECONNREFUSED }
            close(fd)
            return true
        }
        if !used { try? files.removeItem(atPath: folder) }
    }
}

@MainActor
private final class GPUBoot {
    private let vm = Process()
    private let exited = AsyncStream<String?>.makeStream()
    var stopRequested = false {
        didSet { exited.continuation.yield(nil) }
    }

    // krun-vm (spikes/mac-gpu/krun-vm.c): the guest's RAM in shared memory, gpu-host over it, and
    // libkrun's VM with every port a socket in `sockets`. gpu-host's output goes to its log.
    func run(bin: URL, resources: URL, disk: URL, firmware: URL?, log: URL, cpu: Int, memory: Int,
             model: DeviceModel, bridges: [PortBridge], display: HostDisplaySocket, packages: String?,
             bridge: String?, deviceID: String, unit: String?, udid: String?,
             ready: () -> Void) async -> String? {
        guard !stopRequested else { return nil }
        let home = disk.deletingLastPathComponent().appendingPathComponent("gpu")
        let hostLog = log.deletingLastPathComponent().appendingPathComponent("gpu-host.log")
        // Keep the sockets' paths below sockaddr_un's limit even with a long per-user TMPDIR.
        var template = Array("/tmp/carryseed.XXXXXXXX".utf8CString)
        guard mkdtemp(&template) != nil else { return systemError().localizedDescription }
        let sockets = String(cString: template)
        defer { try? FileManager.default.removeItem(atPath: sockets) }
        var failure: String?
        do {
            try FileManager.default.createDirectory(at: home, withIntermediateDirectories: true)
            var env = ProcessInfo.processInfo.environment
            env["HOME"] = home.path
            env["TMPDIR"] = home.path
            // Each VM chooses its own network even when started by the same process.
            env["CARRYSEED_GVPROXY"] = bridge == nil ? bin.appendingPathComponent("gvproxy").path : nil
            env["CARRYSEED_BRIDGE_SOCKET"] = bridge
            env["CARRYSEED_BRIDGE_ID"] = bridge == nil ? nil : deviceID
            // The screen straight from gpu-host's layer into the window (main.swift's HostDisplay).
            env["CARRYSEED_DISPLAY"] = "\(sockets)/display.sock"
            env["CARRYSEED_DEVICE"] = model.identifier
            env["CARRYSEED_BUILD"] = model.system.build
            env["CARRYSEED_UNIT"] = unit
            env["CARRYSEED_ECID"] = udid.map { String($0.suffix(16)) }
            if let firmware {
                env["CARRYSEED_FIRMWARE"] = firmware.path
                env["CARRYSEED_FIRMWARE_SIZE"] = String(model.firmware.size)
            }
            env["CARRYSEED_MODE"] = "\(Int(model.pixels.width))x\(Int(model.pixels.height))"
            if env["CARRYSEED_REFRESH"] == nil { env["CARRYSEED_REFRESH"] = String(GuestVM.refresh) }
            // (Set already: a test's choice, which leaves Settings' as they are.)
            if env["CARRYSEED_PACKAGES"] == nil { env["CARRYSEED_PACKAGES"] = packages }
            vm.environment = env
            vm.executableURL = bin.appendingPathComponent("krun-vm")
            // Two 1 GiB huge pages (the GPU region, the surface RAM) come out of the guest's RAM.
            #if CARRYSEED_LAB
            let root = disk.deletingLastPathComponent().appendingPathComponent("rootfs.img")
            guard ProcessInfo.processInfo.environment["CARRYSEED_DATA_DIR"] == disk.deletingLastPathComponent().path,
                  FileManager.default.isReadableFile(atPath: root.path) else { return "Missing lab image" }
            #else
            let root = resources.appendingPathComponent("rootfs.img")
            #endif
            vm.arguments = [
                bin.deletingLastPathComponent().appendingPathComponent("lib/libkrun.dylib").path,
                bin.appendingPathComponent("gpu-host").path,
                resources.appendingPathComponent("Image").path,
                root.path,
                disk.path, sockets, String(cpu), String(memory + 2048), log.path,
            ]
            let output = try FileHandle.createLog(hostLog)
            vm.standardOutput = output
            vm.standardError = output
            vm.standardInput = FileHandle.nullDevice
            let continuation = exited.continuation
            vm.terminationHandler = { child in
                continuation.yield(child.terminationStatus == 0 ? nil :
                    "The VM exited unexpectedly (\(child.terminationStatus)). See \(hostLog.path).")
            }
            try vm.run()
            // krun-vm makes the port sockets once gpu-host listens, just before the VM starts.
            let panel = "\(sockets)/27042.sock"
            let deadline = ContinuousClock.now + .seconds(15)
            while vm.isRunning && !stopRequested && !FileManager.default.fileExists(atPath: panel) {
                if ContinuousClock.now >= deadline {
                    throw NSError(domain: "Carryseed", code: 1, userInfo: [
                        NSLocalizedDescriptionKey: "The VM did not start within 15 seconds. See \(hostLog.path)."])
                }
                try await Task.sleep(for: .milliseconds(100))
            }
            if vm.isRunning && !stopRequested {
                for bridge in bridges { bridge.forward = "\(sockets)/\(bridge.guestPort).sock" }
                display.path = "\(sockets)/display.sock"
                ready()
            }
            // The first event wins: the VM's exit, or a stop.
            for await reason in exited.stream { failure = reason; break }
        } catch { failure = error.localizedDescription }

        bridges.forEach { $0.forward = nil }
        display.path = nil
        if vm.isRunning {
            // The guest's own shutdown (vm/init: port 27044; iOS shuts down as at its Power Off,
            // for up to 8 seconds, then Linux), then krun-vm's end.
            let shutdown = "\(sockets)/27044.sock"
            await Task.detached { if let fd = connectUnix(shutdown) { close(fd) } }.value
            await wait(seconds: 20)
            if vm.isRunning {
                vm.terminate()
                await wait(seconds: 3)
            }
            if vm.isRunning {
                kill(vm.processIdentifier, SIGKILL)
                while vm.isRunning { try? await Task.sleep(for: .milliseconds(100)) }
            }
        }
        exited.continuation.finish()
        return failure
    }

    private func wait(seconds: Int) async {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while vm.isRunning && ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(100))
        }
    }
}

private extension FileHandle {
    static func createLog(_ url: URL) throws -> FileHandle {
        let fd = open(url.path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0o600)
        guard fd >= 0 else { throw systemError() }
        return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }
}


private extension String {
    var nilIfEmpty: String? { isEmpty ? nil : self }
}
