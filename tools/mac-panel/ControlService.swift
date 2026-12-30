// SPDX-License-Identifier: GPL-3.0-or-later

// The device control service: what an agent (a program the user runs, through the `carryseed`
// command beside this app and its MCP server, tools/mac-panel/cli) sees of a running device and
// does to it. It is off until the user turns it on in Settings > Agents, seeing and acting each
// with a switch of its own.
//
// It listens on a Unix socket only this user can open. A request is one line of JSON, an object
// with "op" and the operation's values; the answer is one line of JSON with "ok", and "error"
// where it is false.
//
// A device's screen comes over a panel connection of the service's own (kernel/hostlink.h), so
// nothing changes for the window: pictures are asked for only while an agent works. Each
// distinct picture has a number, its frame. An action may name the frame it was decided on:
// where the screen around the target is no longer that frame's, the action is refused, so a
// tap does not land on a page that has since turned. After an action the service waits until
// the screen stands still and says which frame is there then.
//
// Coordinates are pixels of the picture `screen` returns: the device's screen as the window
// shows it (turned as the device is), scaled so its longer side is at most `longSide`.

import AppKit
import Vision

/// What the service needs to know of a device, read on the main thread.
struct ControlDevice {
    let id: String
    let name: String
    let model: String
    let system: String
    let version, build: String
    let family: String
    let state: String
    let panelPort: UInt16?  // while iOS runs
    let web: URL?
    let turn: Int
    let front: Bool
    /// Its user develops on it (Settings > General > Develop on this device).
    var develop = false
    /// The model takes packages and tweaks (its capabilities in devices.json).
    var packages = true
    /// The socket of its relay for forwards, while it runs (GuestVM.forwardSocket).
    var relay: String? = nil
}

@MainActor
protocol ControlHost: AnyObject {
    func controlDevices() -> [ControlDevice]
    /// Turns a device: 0 portrait, 1 a quarter left, -1 a quarter right. false: it does not turn.
    func controlTurn(_ id: String, to turn: Int) -> Bool
    func controlHinge(_ id: String, to degrees: Float) -> Bool
    /// Tilts a device (degrees; nil: as it is), or shakes it. false: it is not running.
    func controlTilt(_ id: String, pitch: Float?, roll: Float?) -> Bool
    func controlShake(_ id: String) -> Bool
    /// nil where the device is not running, false where it has no Digital Crown.
    func controlCrown(_ id: String, steps: Int) -> Bool?
    /// Opens a device's window and starts it. nil: it is starting; else why it cannot.
    func controlStart(_ id: String) -> String?
    /// Shuts a device down; its window stays. false: it was not running.
    func controlStop(_ id: String) -> Bool
    /// A device's snapshots: list, save, restore or delete.
    func controlSnapshot(_ id: String, action: String, snapshot: String?, done: @escaping (Result<[String: Any], Error>) -> Void)
    /// Shows on a device's window what an agent does there.
    func controlShow(_ id: String, _ mark: ControlMark)
    /// Agents were stopped, or may go on: the windows say so.
    func controlStoppedChanged()
    /// Turns the assistant's voice on for a while (tests), and gives what was said and done.
    func controlTalk(_ id: String, sound: String?, seconds: Double, done: @escaping ([[String: Any]]) -> Void) -> Bool
    /// Gives the app's own assistant a task (tests). false: it has one.
    func controlAssist(_ id: String, task: String, show: Bool,
                       done: @escaping (AssistantRunner.Event, AssistantRunner.Stats) -> Void) -> Bool
    /// Asks the user, on the device's window, whether an agent may do something. `answer` is
    /// called once, on the main queue. Returns what takes the question away unanswered.
    /// For tests: the record of the last task.
    func controlRecord(_ id: String) -> URL?
    func controlAsk(_ id: String, title: String, detail: String, answer: @escaping (Bool) -> Void) -> () -> Void
}

/// What an agent does on a device, for its window: a few words, and where on the screen
/// (0...1 of the picture as the window shows it, from its top left).
struct ControlMark {
    var text: String
    var from: CGPoint?
    var to: CGPoint?
}

private let frameWord: UInt32 = 0x42464449     // IDFB
private let powerWord: UInt32 = 0x57504449     // IDPW
private let touchWord: UInt32 = 0x43544449     // IDTC
private let keyWord: UInt32 = 0x594b4449       // IDKY
private let pointerWord: UInt32 = 0x54504449   // IDPT
private let picturesWord: UInt32 = 0x504E4449  // IDNP

struct ControlError: Error { let message: String }

/// The service's own panel connection to one device.
private final class ControlLink: @unchecked Sendable {
    struct Frame {
        let id: Int
        let source: UUID
        let image: CGImage
        let thumb: [UInt8]  // gray, thumbSide wide, for telling whether a part of the screen changed
        let thumbHeight: Int
    }
    static let thumbWidth = 96

    let port: UInt16
    private let source = UUID()
    private let cond = NSCondition()
    private var fd: Int32 = -1
    private var closed = false
    private var pictures = false  // the link was asked for every picture
    private var awaiting = false  // a picture asked for has not come yet
    private var frame: Frame?
    private var arrivals = 0      // pictures received, the same again included
    private var lastArrival = 0.0
    private var lastUse = 0.0
    private var powered = true
    private var counter = 0
    private var bytes: Data?      // the current frame's pixels, to tell a repeat
    private var thumbs: [Int: Frame] = [:]

    init(port: UInt16) {
        self.port = port
        Thread.detachNewThread { [self] in
            Thread.current.name = "mac-panel.control"
            run()
        }
    }

    func close() {
        cond.lock()
        closed = true
        if fd >= 0 { shutdown(fd, SHUT_RDWR) }
        cond.broadcast()
        cond.unlock()
    }

    private func now() -> Double { ProcessInfo.processInfo.systemUptime }

    private func run() {
        while true {
            cond.lock()
            let done = closed
            cond.unlock()
            if done { return }
            guard let socket = connectLoopback(port) else {
                Thread.sleep(forTimeInterval: 0.5)
                continue
            }
            cond.lock()
            fd = socket
            pictures = false
            // A new connection takes every picture until told otherwise; say so at once.
            _ = sendLocked(inputRecord(picturesWord, 1, 0, 0, 0))
            cond.broadcast()
            cond.unlock()
            read(socket)
            cond.lock()
            fd = -1
            pictures = false
            awaiting = false
            cond.broadcast()
            cond.unlock()
            Darwin.close(socket)
        }
    }

    private func read(_ socket: Int32) {
        var words = [UInt32](repeating: 0, count: 4)
        while words.withUnsafeMutableBytes({ readExactly(socket, into: $0.baseAddress!, count: 16) }) {
            switch UInt32(littleEndian: words[0]) {
            case frameWord:
                let width = Int(UInt32(littleEndian: words[1])), height = Int(UInt32(littleEndian: words[2]))
                guard (1...16_384).contains(width), (1...16_384).contains(height),
                      width * height <= 32 * 1024 * 1024 else { return }
                var data = Data(count: width * height * 4)
                guard data.withUnsafeMutableBytes({ readExactly(socket, into: $0.baseAddress!, count: $0.count) })
                else { return }
                take(data, width: width, height: height)
            case powerWord:
                cond.lock()
                powered = UInt32(littleEndian: words[1]) != 0
                cond.unlock()
            default:
                break  // every other record from the panel is its 16 bytes
            }
        }
    }

    private func take(_ data: Data, width: Int, height: Int) {
        cond.lock()
        let same = bytes == data && frame?.image.width == width
        let wanted = pictures
        cond.unlock()
        var made: Frame?
        if !same, wanted, let image = Self.image(data, width: width, height: height) {
            let (thumb, thumbHeight) = Self.thumb(image)
            cond.lock()
            counter += 1
            made = Frame(id: counter, source: source, image: image, thumb: thumb, thumbHeight: thumbHeight)
            cond.unlock()
        }
        cond.lock()
        if let made {
            frame = made
            bytes = data
            thumbs[made.id] = made
            thumbs = thumbs.filter { $0.key > made.id - 40 }
        }
        if wanted {
            arrivals += 1
            lastArrival = now()
            awaiting = false
        }
        cond.broadcast()
        cond.unlock()
    }

    private static func image(_ data: Data, width: Int, height: Int) -> CGImage? {
        guard let provider = CGDataProvider(data: data as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
        let bitmap = CGBitmapInfo.byteOrder32Big.union(CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue))
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4,
                       space: space, bitmapInfo: bitmap, provider: provider, decode: nil,
                       shouldInterpolate: true, intent: .defaultIntent)
    }

    private static func thumb(_ image: CGImage) -> ([UInt8], Int) {
        let w = thumbWidth, h = max(1, image.height * w / image.width)
        var pixels = [UInt8](repeating: 0, count: w * h)
        pixels.withUnsafeMutableBytes { buffer in
            guard let context = CGContext(data: buffer.baseAddress, width: w, height: h, bitsPerComponent: 8,
                                          bytesPerRow: w, space: CGColorSpaceCreateDeviceGray(),
                                          bitmapInfo: CGImageAlphaInfo.none.rawValue) else { return }
            context.interpolationQuality = .low
            context.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        }
        return (pixels, h)
    }

    // With the lock held.
    private func sendLocked(_ packet: Data) -> Bool {
        guard fd >= 0 else { return false }
        return packet.withUnsafeBytes { bytes in
            var offset = 0
            while offset < bytes.count {
                let sent = Darwin.send(fd, bytes.baseAddress! + offset, bytes.count - offset, 0)
                if sent < 0 && errno == EINTR { continue }
                guard sent > 0 else { return false }
                offset += sent
            }
            return true
        }
    }

    func send(_ packet: Data) -> Bool {
        cond.lock()
        defer { cond.unlock() }
        return sendLocked(packet)
    }

    // With the GPU drawing the screen, the panel reports a picture only once the screen has stood
    // still a moment (kernel/iokit.cpp, show_swaps), or when a client asks for the one there now.

    /// Pictures come while an agent works, and stop a few seconds after it last asked. This asks
    /// for the picture on the screen now, which comes even where it is the one sent last.
    private func askLocked() -> Bool {
        lastUse = now()
        let deadline = Date().addingTimeInterval(3)
        while fd < 0 && !closed { if !cond.wait(until: deadline) { return false } }
        guard fd >= 0 else { return false }
        awaiting = true
        guard sendLocked(inputRecord(picturesWord, 0, 0, 0, 0)) else { return false }
        if !pictures {
            pictures = true
            scheduleSleep()
        }
        return true
    }

    private func scheduleSleep() {
        DispatchQueue.global().asyncAfter(deadline: .now() + 2) { [self] in
            cond.lock()
            if pictures, now() - lastUse > 6 {
                pictures = false
                awaiting = false
                _ = sendLocked(inputRecord(picturesWord, 1, 0, 0, 0))
                cond.unlock()
            } else if pictures {
                cond.unlock()
                scheduleSleep()
            } else {
                cond.unlock()
            }
        }
    }

    // With the lock held: the picture asked for, once it has come.
    private func awaitLocked() -> Frame? {
        let deadline = Date().addingTimeInterval(3)
        while awaiting && fd >= 0 && !closed { if !cond.wait(until: deadline) { break } }
        return frame
    }

    /// The picture on the screen now. nil: no connection, or no picture yet.
    func current() -> Frame? {
        cond.lock()
        defer { cond.unlock() }
        guard askLocked() else { return nil }
        return awaitLocked()
    }

    /// Pictures an action's effects will be told by: call before acting.
    func watch() -> Int {
        cond.lock()
        defer { cond.unlock() }
        lastUse = now()
        return arrivals
    }

    var dark: Bool {
        cond.lock()
        defer { cond.unlock() }
        return !powered
    }

    /// After an action (`since`: watch() from before it): waits for the screen to change and
    /// stand still, then gives the picture there. A first picture is given `first` seconds to
    /// come (nothing changed otherwise), each one after it `quiet` more for another, `limit` in
    /// all. false: the screen was still changing at the limit.
    func settle(since: Int, first: Double = 1.2, quiet: Double = 0.5, limit: Double = 6) -> (Frame?, Bool) {
        cond.lock()
        defer { cond.unlock() }
        let start = now()
        var still = true
        while fd >= 0 && !closed {
            lastUse = now()
            let t = now()
            if arrivals == since {
                if t - start >= first { break }
            } else if t - lastArrival >= quiet {
                break
            }
            if t - start >= limit { still = false; break }
            _ = cond.wait(until: Date().addingTimeInterval(0.05))
        }
        // What is there now, whether or not a picture was reported: a screen that never stands
        // still (a video) reports none.
        guard askLocked() else { return (frame, false) }
        return (awaitLocked(), still)
    }

    func remembered(_ id: Int) -> Frame? {
        cond.lock()
        defer { cond.unlock() }
        return thumbs[id]
    }
}

/// How far the screen around a point (0...1 of the panel) differs between two frames: the mean
/// difference of gray levels, 0...255.
private func difference(_ a: ControlLink.Frame, _ b: ControlLink.Frame, x: Double, y: Double) -> Double {
    guard a.thumbHeight == b.thumbHeight else { return 255 }
    let w = ControlLink.thumbWidth, h = a.thumbHeight
    let reach = 7  // about 7% of the width each way
    let cx = Int(x * Double(w - 1)), cy = Int(y * Double(h - 1))
    var sum = 0, count = 0
    for py in max(0, cy - reach)...min(h - 1, cy + reach) {
        for px in max(0, cx - reach)...min(w - 1, cx + reach) {
            sum += abs(Int(a.thumb[py * w + px]) - Int(b.thumb[py * w + px]))
            count += 1
        }
    }
    return count == 0 ? 0 : Double(sum) / Double(count)
}

/// Whether two frames differ in more than a detail (a clock's second hand, a blinking cursor):
/// some cell of the screen, a sixteenth of its width across, differs by a visible amount.
private func differ(_ a: ControlLink.Frame, _ b: ControlLink.Frame) -> Bool {
    guard a.id != b.id else { return false }
    guard a.thumbHeight == b.thumbHeight else { return true }
    let w = ControlLink.thumbWidth, h = a.thumbHeight, cell = 6
    for top in stride(from: 0, to: h, by: cell) {
        for left in stride(from: 0, to: w, by: cell) {
            var sum = 0, count = 0
            for y in top..<min(h, top + cell) {
                for x in left..<min(w, left + cell) {
                    sum += abs(Int(a.thumb[y * w + x]) - Int(b.thumb[y * w + x]))
                    count += 1
                }
            }
            if sum > 10 * count { return true }
        }
    }
    return false
}

final class ControlService: @unchecked Sendable {
    /// The families whose system takes no apps and has no SpringBoard to answer for it.
    private static let notIOS = ["watch", "vision", "tv", "home"]

    static let enabledKey = "AgentAccess"   // agents may see devices' screens
    static let actionsKey = "AgentControl"  // and act on them
    static let confirmKey = "AgentConfirm"  // risky (the default) or never: when the user is asked
    static let blockedKey = "AgentBlockedApps"  // bundle identifiers agents may not see or use
    static let longSide = 1568.0
    static let shared = ControlService()

    // CARRYSEED_AGENT=see or =control turns the service on for one run (scripts and tests).
    private static let forced = ProcessInfo.processInfo.environment["CARRYSEED_AGENT"]
    static var enabled: Bool { ["see", "control", "develop"].contains(forced) || UserDefaults.standard.bool(forKey: enabledKey) }
    static var actions: Bool {
        forced == "control" || forced == "develop" || (forced == nil && enabled && UserDefaults.standard.bool(forKey: actionsKey))
    }
    /// CARRYSEED_AGENT=develop: every device is one to develop on, for one run (tests). Else
    /// it is each device's own setting (GuestVM.developKey), taken up when the device starts.
    static var developForced: Bool { forced == "develop" }

    static var confirm: String {
        let value = UserDefaults.standard.string(forKey: confirmKey) ?? "risky"
        // ("always", of 0.8.0 and 0.8.1, asked before every action: too much to live with.)
        return value == "never" ? "never" : "risky"
    }
    /// Passwords and Wallet until the user says otherwise.
    static var blocked: Set<String> {
        Set(UserDefaults.standard.stringArray(forKey: blockedKey) ?? ["com.apple.Passwords", "com.apple.Passbook"])
    }

    private weak var host: ControlHost?
    private let lock = NSLock()
    private var listener: Int32 = -1
    private var links: [String: ControlLink] = [:]
    private var frontSilent: [String: Double] = [:]  // devices that did not say their front app, and when
    private var halted = false                       // the user stopped agents
    private var userTouched: [String: Double] = [:]  // when the user last used each device themself

    /// The user stopped agents (the Stop button on a device's window, Device > Stop Agents):
    /// every action is refused until they let them go on. Not kept across launches.
    var stopped: Bool {
        lock.lock()
        defer { lock.unlock() }
        return halted
    }

    @MainActor
    func setStopped(_ value: Bool) {
        lock.lock()
        let changed = halted != value
        halted = value
        lock.unlock()
        if changed {
            log(value ? "stopped by the user" : "let go on by the user", [:], ["state": ""])
            host?.controlStoppedChanged()
        }
    }

    private var agentActed = -100.0  // when an agent (not the app's assistant) last did something
    var agentActedLately: Bool {
        lock.lock()
        defer { lock.unlock() }
        return ProcessInfo.processInfo.systemUptime - agentActed < 10
    }

    /// The user touched or typed on a device's window: an agent waits its turn.
    func userActed(_ id: String) {
        lock.lock()
        userTouched[id] = ProcessInfo.processInfo.systemUptime
        lock.unlock()
    }
    private var texts: [String: (source: UUID, frame: Int, turn: Int, items: [TextItem])] = [:]
    private var acting: [String: NSLock] = [:]  // one action at a time on a device, across agents

    /// Does `action` with the device to itself. (Each device has a lock of its own: a question to the
    /// user about one, or a start that takes minutes, holds up no other.)
    private func alone<T>(_ request: [String: Any], _ action: ([String: Any]) throws -> T) rethrows -> T {
        var request = request
        let id = (try? device(request))?.id
        if let id { request["device"] = id }
        lock.lock()
        let own = acting[id ?? ""] ?? NSLock()
        acting[id ?? ""] = own
        lock.unlock()
        own.lock()
        defer { own.unlock() }
        return try action(request)
    }
    private var failure: String?
    private var warmed = false

    struct TextItem {
        let text: String
        let box: CGRect  // 0...1 of the turned picture, origin top left
    }

    /// nil while the service is on and listening; otherwise why not.
    var status: String? {
        lock.lock()
        defer { lock.unlock() }
        return listener >= 0 ? nil : (failure ?? "Off")
    }

    @MainActor
    func attach(_ host: ControlHost) {
        self.host = host
        refresh()
    }

    /// Starts or stops listening, as the setting says.
    func refresh() {
        lock.lock()
        let listening = listener >= 0
        lock.unlock()
        if Self.enabled && !listening { start() }
        if !Self.enabled && listening { stop() }
    }

    private func start() {
        let path = controlSocketPath
        var address = sockaddr_un()
        address.sun_family = sa_family_t(AF_UNIX)
        address.sun_len = UInt8(MemoryLayout<sockaddr_un>.size)
        guard path.utf8.count < MemoryLayout.size(ofValue: address.sun_path) else {
            fail("The socket's path is too long: \(path)")
            return
        }
        try? FileManager.default.createDirectory(atPath: (path as NSString).deletingLastPathComponent,
                                                 withIntermediateDirectories: true)
        // Another copy of the app may be serving it: leave that one alone.
        if let other = connectUnix(path) {
            close(other)
            fail("Another copy of Carryseed is serving agents.")
            return
        }
        unlink(path)
        withUnsafeMutableBytes(of: &address.sun_path) { $0.copyBytes(from: path.utf8) }
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { fail("socket: \(String(cString: strerror(errno)))"); return }
        let old = umask(0o177)  // the socket is the user's alone from the moment it exists
        let bound = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) == 0
            }
        }
        umask(old)
        guard bound, listen(fd, 8) == 0 else {
            fail("Cannot listen at \(path): \(String(cString: strerror(errno)))")
            close(fd)
            return
        }
        lock.lock()
        listener = fd
        failure = nil
        lock.unlock()
        prewarm()
        Thread.detachNewThread { [self] in
            Thread.current.name = "mac-panel.control.accept"
            while true {
                let client = accept(fd, nil, nil)
                if client < 0 {
                    if errno == EINTR { continue }
                    return
                }
                // Only this user's programs (the socket's mode says so already).
                var uid: uid_t = 0, gid: gid_t = 0
                guard getpeereid(client, &uid, &gid) == 0, uid == getuid() else { close(client); continue }
                var on: Int32 = 1
                setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
                Thread.detachNewThread { [self] in serve(client) }
            }
        }
    }

    private func fail(_ message: String) {
        lock.lock()
        failure = message
        lock.unlock()
        fputs("Agents: \(message)\n", stderr)
    }

    private func stop() {
        lock.lock()
        let fd = listener
        listener = -1
        failure = nil
        let old = links
        links = [:]
        texts = [:]
        lock.unlock()
        if fd >= 0 {
            unlink(controlSocketPath)
            shutdown(fd, SHUT_RDWR)
            close(fd)
        }
        for link in old.values { link.close() }
    }

    /// At quit.
    func shutdownService() { stop() }

    // Vision loads its models at the first request, which takes tens of seconds: do that before
    // an agent waits for it.
    private func prewarm() {
        lock.lock()
        let warm = warmed
        warmed = true
        lock.unlock()
        if warm { return }
        DispatchQueue.global(qos: .utility).async {
            // With text of two scripts in the picture, so the recognizers load and not only the detector.
            let image = NSImage(size: NSSize(width: 600, height: 200), flipped: false) { rect in
                NSColor.white.setFill()
                rect.fill()
                ("Settings General 12:30\n设置 通用 日本語" as NSString).draw(
                    at: NSPoint(x: 20, y: 60), withAttributes: [.font: NSFont.systemFont(ofSize: 40), .foregroundColor: NSColor.black])
                return true
            }
            guard let picture = image.cgImage(forProposedRect: nil, context: nil, hints: nil) else { return }
            _ = Self.recognize(picture)
        }
    }

    private func serve(_ client: Int32) {
        defer { close(client) }
        var pending = Data()
        var buffer = [UInt8](repeating: 0, count: 65536)
        while true {
            let n = recv(client, &buffer, buffer.count, 0)
            if n < 0 && errno == EINTR { continue }
            guard n > 0 else { return }
            pending.append(buffer, count: n)
            guard pending.count < 1 << 20 else { return }
            while let end = pending.firstIndex(of: 10) {
                let line = pending.subdata(in: pending.startIndex..<end)
                pending.removeSubrange(pending.startIndex...end)
                var answer: [String: Any]
                if let request = (try? JSONSerialization.jsonObject(with: line)) as? [String: Any] {
                    do {
                        answer = try handle(request)
                        answer["ok"] = true
                    } catch let error as ControlError {
                        answer = ["ok": false, "error": error.message]
                    } catch {
                        answer = ["ok": false, "error": "\(error)"]
                    }
                } else {
                    answer = ["ok": false, "error": "A request is one line of JSON, an object."]
                }
                guard var out = try? JSONSerialization.data(withJSONObject: answer) else { return }
                out.append(10)
                let sent = out.withUnsafeBytes { bytes -> Bool in
                    var offset = 0
                    while offset < bytes.count {
                        let s = Darwin.send(client, bytes.baseAddress! + offset, bytes.count - offset, 0)
                        if s < 0 && errno == EINTR { continue }
                        guard s > 0 else { return false }
                        offset += s
                    }
                    return true
                }
                if !sent { return }
            }
        }
    }

    private func devices() -> [ControlDevice] {
        DispatchQueue.main.sync { MainActor.assumeIsolated { host?.controlDevices() ?? [] } }
    }

    /// The device a request means: by "device" (its id, or its name), else the one whose window
    /// is in front, else the only one running.
    private func device(_ request: [String: Any]) throws -> ControlDevice {
        let all = devices()
        if let wanted = request["device"] as? String, !wanted.isEmpty {
            let named = all.filter { $0.id == wanted }
            let matches = named.isEmpty ? all.filter { $0.name.caseInsensitiveCompare(wanted) == .orderedSame } : named
            guard let found = matches.first else { throw ControlError(message: "No device \"\(wanted)\". `devices` lists them.") }
            guard matches.count == 1 else { throw ControlError(message: "Several devices are named \"\(wanted)\": give the id.") }
            return found
        }
        let running = all.filter { $0.panelPort != nil }
        if let front = running.first(where: { $0.front }) { return front }
        guard let only = running.first else {
            throw ControlError(message: "No device is running: `start` one (`devices` lists them).")
        }
        guard running.count == 1 else {
            throw ControlError(message: "Several devices are running: say which with \"device\" (`devices` lists them).")
        }
        return only
    }

    private func link(_ device: ControlDevice) throws -> ControlLink {
        guard let port = device.panelPort else {
            throw ControlError(message: "\(device.name) is not running (\(device.state)): `start` it.")
        }
        lock.lock()
        defer { lock.unlock() }
        if let link = links[device.id], link.port == port { return link }
        links[device.id]?.close()
        // Frame numbers start again on a new panel link. An OCR result from the old link
        // must not be returned for a different picture with the same number.
        texts.removeValue(forKey: device.id)
        let link = ControlLink(port: port)
        links[device.id] = link
        return link
    }

    private func frame(_ device: ControlDevice) throws -> ControlLink.Frame {
        let link = try link(device)
        guard let frame = link.current() else {
            throw ControlError(message: "\(device.name) shows no picture yet: iOS may still be starting.")
        }
        return frame
    }

    private func handle(_ request: [String: Any]) throws -> [String: Any] {
        guard Self.enabled else { throw ControlError(message: "Agents are off in Carryseed's Settings > Agents.") }
        guard let op = request["op"] as? String else { throw ControlError(message: "No \"op\".") }
        switch op {
        case "devices":
            return ["devices": devices().map { d -> [String: Any] in
                ["id": d.id, "name": d.name, "model": d.model, "system": d.system, "family": d.family,
                 "version": d.version, "build": d.build, "state": d.state, "running": d.panelPort != nil, "front": d.front]
            }, "actions": Self.actions]
        case "screen": return try screen(request)
        case "apps": return try apps(request)
        case "wait": return try wait(request)
        case "records":  // of the app's own assistant (AssistantRecord.swift)
            let all = AssistantRecord.all().map { folder -> [String: Any] in
                let told = (try? Data(contentsOf: folder.appendingPathComponent("record.json"))).flatMap { try? JSONSerialization.jsonObject(with: $0) } as? [String: Any] ?? [:]
                var entry = told.filter { ["started", "device", "task", "result", "text", "seconds"].contains($0.key) }
                entry["page"] = folder.appendingPathComponent("record.html").path
                entry["file"] = folder.appendingPathComponent("record.json").path
                return entry
            }
            return ["records": all, "on": AssistantRecord.enabled]
        case "tap", "press", "swipe", "drag", "type", "key", "open", "rotate", "hinge", "tilt", "shake", "crown", "start", "stop", "install", "uninstall":
            guard Self.actions else {
                throw ControlError(message: "Agents may look but not act: turn on \"Let agents control devices\" in Carryseed's Settings > Agents.")
            }
            guard !stopped else { throw ControlError(message: Self.stoppedMessage) }
            lock.lock()
            agentActed = ProcessInfo.processInfo.systemUptime
            lock.unlock()
            let answer = try alone(request) { try ["start", "stop", "install", "uninstall"].contains(op) ? manage(op, $0) : act(op, $0) }
            log(op, request, answer)
            return answer
        case "talk" where Self.forced != nil:  // tests: the assistant's voice
            let device = try device(request)
            final class Box: @unchecked Sendable { var record: [[String: Any]] = [] }
            let box = Box(), done = DispatchSemaphore(value: 0)
            let began = DispatchQueue.main.sync {
                MainActor.assumeIsolated {
                    host?.controlTalk(device.id, sound: request["file"] as? String, seconds: number(request, "seconds") ?? 20) { box.record = $0; done.signal() } ?? false
                }
            }
            guard began else { throw ControlError(message: "The voice is on already, or the assistant is not ready.") }
            done.wait()
            return ["record": box.record]
        case "ask" where Self.forced != nil:  // tests: a task for the app's own assistant
            return try ask(request)
        case "snapshot":
            let action = request["action"] as? String ?? "list"
            var request = request
            // A device need not run for it: the one named, the one in front, or the only one there is.
            if (try? device(request)) == nil, (request["device"] as? String ?? "").isEmpty, devices().count == 1 { request["device"] = devices()[0].id }
            if action == "list" { return try snapshot(action, request) }
            guard Self.actions else {
                throw ControlError(message: "Agents may look but not act: turn on \"Let agents control devices\" in Carryseed's Settings > Agents.")
            }
            guard !stopped else { throw ControlError(message: Self.stoppedMessage) }
            let answer = try alone(request) { try snapshot(action, $0) }
            log(op, request, ["state": action + " done"])
            return answer
        case "files":
            let action = request["action"] as? String ?? "list"
            if action == "list" { return try files(action, request) }
            guard Self.actions else {
                throw ControlError(message: "Agents may look but not act: turn on \"Let agents control devices\" in Carryseed's Settings > Agents.")
            }
            guard !stopped else { throw ControlError(message: Self.stoppedMessage) }
            let answer = try alone(request) { try files(action, $0) }
            log(op, request, ["state": action + " done"])
            return answer
        case "forward":
            guard Self.actions else {
                throw ControlError(message: "Agents may look but not act: turn on \"Let agents control devices\" in Carryseed's Settings > Agents.")
            }
            guard !stopped else { throw ControlError(message: Self.stoppedMessage) }
            // Not one of the actions that wait for each other: a forward is often made while
            // an `exec` still runs the very server it is for.
            forwarding.lock()
            defer { forwarding.unlock() }
            let answer = try forward(request)
            log(op, request, ["state": answer["address"] ?? answer["removed"] ?? "done"])
            return answer
        case "push", "pull", "exec", "kill", "tweak", "log", "crash", "stacks", "debug", "views", "classes":
            guard Self.actions else {
                throw ControlError(message: "Agents may look but not act: turn on \"Let agents control devices\" in Carryseed's Settings > Agents.")
            }
            guard !stopped else { throw ControlError(message: Self.stoppedMessage) }
            var answer = try alone(request) { try developing(op, $0) }
            var logged = request
            logged["argv"] = (request["argv"] as? [String])?.joined(separator: " ")
            // (One who follows a log asks twice a second.)
            if op != "log" || request["since"] == nil { log(op, logged, ["state": answer["springboard"] ?? answer["result"] ?? answer["installed"] ?? answer["removed"] ?? answer["size"] ?? "done"]) }
            if ["exec", "tweak", "views", "classes"].contains(op), let output = answer["output"] as? String, output.count > 200_000 {
                answer["output"] = "…" + output.suffix(200_000)
            }
            return answer
        default:
            throw ControlError(message: "Unknown op \"\(op)\".")
        }
    }

    /// The app's own assistant (Assistant.swift), which the user starts by asking it: it needs
    /// neither of the agents' switches, and Stop Agents ends its task rather than refuse what it
    /// does. The marks, the questions and the apps kept from agents are the same.
    func assist(_ request: [String: Any]) throws -> [String: Any] {
        guard let op = request["op"] as? String else { throw ControlError(message: "No \"op\".") }
        switch op {
        case "about":
            let device = try device(request)
            return ["name": device.name, "model": device.model, "system": device.system]
        case "screen": return try screen(request)
        case "apps": return try apps(request)
        case "tap", "press", "swipe", "type", "key", "open":
            let answer = try alone(request) { try act(op, $0) }
            log("assistant " + op, request, answer)
            return answer
        default: throw ControlError(message: "The assistant has no \"\(op)\".")
        }
    }

    private func ask(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        guard let task = request["text"] as? String, !task.isEmpty else { throw ControlError(message: "`ask` needs \"text\".") }
        final class Box: @unchecked Sendable { var answer: [String: Any] = [:] }
        let box = Box(), done = DispatchSemaphore(value: 0)
        let began = DispatchQueue.main.sync {
            MainActor.assumeIsolated {
                host?.controlAssist(device.id, task: task, show: request["show"] as? Bool ?? false) { event, stats in
                    switch event {
                    case .answer(let text): box.answer["answer"] = text
                    case .problem(let text, _): box.answer["problem"] = text
                    default: box.answer["stopped"] = true
                    }
                    box.answer["seconds"] = stats.seconds
                    box.answer["looks"] = stats.looks
                    box.answer["actions"] = stats.actions
                    box.answer["first"] = stats.first
                    box.answer["model"] = stats.model
                    box.answer["lost"] = stats.lost
                    box.answer["record"] = self.host?.controlRecord(device.id)?.path
                    done.signal()
                } ?? false
            }
        }
        guard began else { throw ControlError(message: "The assistant is busy on \(device.name).") }
        done.wait()
        return box.answer
    }

    /// Text recognition takes a while to load: before the assistant's first task.
    func warmUp() { prewarm() }

    // MARK: What the user allows

    private static let stoppedMessage = "The user stopped agents in Carryseed. Do nothing more on the device, and tell the user: they let agents go on with the Resume button on the device's window."

    /// Refuses when the app in front is one the user keeps from agents.
    private func checkApp(_ device: ControlDevice, _ front: String?) throws {
        guard let front, Self.blocked.contains(front) else { return }
        throw ControlError(message: "\(front) is in front, an app the user keeps from agents: its screen is not shown and nothing is done in it. `key name=home` leaves it. To use it, ask the user (Carryseed's Settings > Agents).")
    }

    private func show(_ device: ControlDevice, _ mark: ControlMark) {
        DispatchQueue.main.async { MainActor.assumeIsolated { self.host?.controlShow(device.id, mark) } }
    }

    /// While the user is using the device themself, an agent waits.
    private func yieldToUser(_ device: ControlDevice) throws {
        let deadline = ProcessInfo.processInfo.systemUptime + 20
        while true {
            lock.lock()
            let last = userTouched[device.id]
            lock.unlock()
            guard let last, ProcessInfo.processInfo.systemUptime - last < 1.5 else { return }
            guard ProcessInfo.processInfo.systemUptime < deadline else {
                throw ControlError(message: "The user is using \(device.name) themself. Nothing was done: wait, then look again with `screen`.")
            }
            Thread.sleep(forTimeInterval: 0.2)
        }
    }

    // Words on a control that pays, sends, publishes or destroys. Wide on purpose: a question
    // too many costs a click, one too few something that cannot be undone.
    private static let risky: NSRegularExpression = {
        let latin = ["pay", "buy", "purchase", "subscribe", "send", "post", "publish", "delete", "remove", "erase",
                     "reset", "clear", "transfer", "confirm", "submit", "uninstall", "donate", "checkout",
                     "check out", "sign out", "log out", "place order", "order now"]
        let other = ["付款", "支付", "购买", "下单", "订阅", "发送", "发布", "发表", "删除", "移除", "抹掉", "还原", "重置",
                     "清除", "清空", "退出登录", "转账", "确认", "提交", "卸载", "送信", "削除", "購入", "支払"]
        let pattern = "\\b(" + latin.joined(separator: "|") + ")\\b|" + other.joined(separator: "|")
        return try! NSRegularExpression(pattern: pattern, options: [.caseInsensitive])
    }()

    /// Asks the user when the action is one to ask about (Settings > Agents: risky ones, or
    /// none), and throws when they do not allow it. An action is risky when the agent
    /// says so ("risk") or when the control it touches reads like one that pays, sends or deletes.
    private func permit(_ device: ControlDevice, _ what: String, _ request: [String: Any], label: String?) throws {
        let mode = Self.confirm
        guard mode != "never" else { return }
        var reasons: [String] = []
        if let declared = request["risk"] as? String, !declared.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            reasons.append("The agent says: \(declared.prefix(300))")
        }
        if let label, Self.risky.firstMatch(in: label, range: NSRange(label.startIndex..., in: label)) != nil {
            reasons.append("What it touches reads \u{201C}\(label.prefix(80))\u{201D}.")
        }
        guard !reasons.isEmpty else { return }
        let done = DispatchSemaphore(value: 0)
        final class Box: @unchecked Sendable { var allowed = false; var dismiss: (() -> Void)? }
        let box = Box()
        let title = "Let the agent \(what) on \(device.name)?"
        let detail = (reasons + ["Carryseed asks before an agent does what may pay, send or delete (Settings > Agents)."]).joined(separator: "\n\n")
        DispatchQueue.main.async {
            MainActor.assumeIsolated {
                guard let host = self.host else { done.signal(); return }
                box.dismiss = host.controlAsk(device.id, title: title, detail: detail) { allowed in
                    box.allowed = allowed
                    done.signal()
                }
            }
        }
        if done.wait(timeout: .now() + 120) == .timedOut {
            DispatchQueue.main.sync { box.dismiss?() }
            log("asked", ["what": what], ["state": "no answer"])
            throw ControlError(message: "The user was asked whether you may \(what) and did not answer in two minutes. Nothing was done. Do not try it another way: tell the user.")
        }
        log("asked", ["what": what], ["state": box.allowed ? "allowed" : "not allowed"])
        guard box.allowed else {
            throw ControlError(message: "The user did not allow you to \(what). Nothing was done. Do not try it another way: tell the user.")
        }
        // (The user clicked on the Mac, not on the device: the agent need not wait for them.)
    }

    // MARK: Devices and their apps

    private func snapshot(_ action: String, _ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        if action != "list" { show(device, ControlMark(text: action == "save" || action == "before" ? "Save a Snapshot" : action == "restore" ? "Go Back to a Snapshot" : "Delete a Snapshot", from: nil, to: nil)) }
        final class Box: @unchecked Sendable { var result: Result<[String: Any], Error>? }
        let box = Box(), done = DispatchSemaphore(value: 0)
        DispatchQueue.main.async {
            MainActor.assumeIsolated {
                guard let host = self.host else { done.signal(); return }
                host.controlSnapshot(device.id, action: action, snapshot: request["name"] as? String) { box.result = $0; done.signal() }
            }
        }
        done.wait()
        var answer: [String: Any]
        switch box.result {
        case .success(let said)?: answer = said
        case .failure(let error as ControlError)?: throw error
        case .failure(let error)?:
            throw ControlError(message: [error.localizedDescription, (error as NSError).localizedRecoverySuggestion].compactMap { $0 }.joined(separator: " "))
        case nil: throw ControlError(message: "Carryseed is not ready.")
        }
        answer["device"] = device.id
        // Gone back to while running: up again, as `start` waits for it.
        if action == "restore", answer["running"] as? Bool == true {
            lock.lock()
            links.removeValue(forKey: device.id)?.close()
            lock.unlock()
            _ = try manage("start", ["device": device.id, "timeout": number(request, "timeout") ?? 300])
        }
        return answer
    }

    private func manage(_ op: String, _ request: [String: Any]) throws -> [String: Any] {
        func uptime() -> Double { ProcessInfo.processInfo.systemUptime }
        func now(_ id: String) -> ControlDevice? { devices().first { $0.id == id } }
        switch op {
        case "start":
            // Which: the one named, else the only device there is.
            let all = devices()
            let device: ControlDevice
            if let wanted = request["device"] as? String, !wanted.isEmpty { device = try self.device(request) }
            else if all.count == 1 { device = all[0] }
            else { throw ControlError(message: all.isEmpty ? "There is no device: make one in Carryseed." : "`start` needs \"device\" (`devices` lists them).") }
            show(device, ControlMark(text: "Start", from: nil, to: nil))
            if device.panelPort == nil {
                let problem: String? = DispatchQueue.main.sync {
                    MainActor.assumeIsolated { host.map { $0.controlStart(device.id) } ?? "Carryseed is not ready." }
                }
                if let problem { throw ControlError(message: problem) }
            }
            // Started is: iOS shows its Home or Lock Screen (SpringBoard is up).
            let limit = min(900, max(10, number(request, "timeout") ?? 300))
            let deadline = uptime() + limit
            var seen = false
            var pictures: Double?  // since when it shows any, where that has to do
            while uptime() < deadline {
                guard let d = now(device.id) else { break }
                if d.state != "Stopped" { seen = true } else if seen || uptime() > deadline - limit + 5 {
                    throw ControlError(message: "\(device.name) stopped while starting. Its window in Carryseed says why.")
                }
                // (A HomeView never says so: there, that it shows a picture. The others that are not
                // iPhones or iPads do, and one that has shown pictures for a minute counts too.)
                func ready(_ path: String) -> Bool { (try? fetch(d, path))?["ready"] as? Bool == true }
                if d.web != nil, pictures == nil, Self.notIOS.contains(d.family), ready("api/setup") { pictures = uptime() }
                if d.web != nil, ready("api/ready") || pictures.map({ d.family == "home" || uptime() - $0 > 60 }) ?? false,
                   (try? frame(d)) != nil {
                    return ["device": d.id, "name": d.name, "state": d.state, "running": true]
                }
                Thread.sleep(forTimeInterval: 1)
            }
            throw ControlError(message: "\(device.name) is not up after \(Int(limit)) seconds (\(now(device.id)?.state ?? "gone")). It may still be starting: try `devices`, then `screen`.")
        case "stop":
            let device = try device(request)
            guard DispatchQueue.main.sync(execute: { MainActor.assumeIsolated { host?.controlStop(device.id) ?? false } }) else {
                throw ControlError(message: "\(device.name) is not running.")
            }
            lock.lock()
            links.removeValue(forKey: device.id)?.close()
            lock.unlock()
            let deadline = uptime() + 120
            while uptime() < deadline {
                if now(device.id)?.state ?? "Stopped" == "Stopped" { return ["device": device.id, "name": device.name, "state": "Stopped", "running": false] }
                Thread.sleep(forTimeInterval: 0.5)
            }
            throw ControlError(message: "\(device.name) is still shutting down.")
        case "uninstall":
            return try uninstall(request)
        default:
            return try install(request)
        }
    }

    /// Removes an app the user (or an agent) installed, with its data, as Apps > Uninstall does.
    /// The user is asked first, by the word, unless they turned the questions off.
    private func uninstall(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        guard let bundle = request["bundle"] as? String, !bundle.isEmpty else { throw ControlError(message: "`uninstall` needs \"bundle\": the app's bundle identifier (`apps` lists them).") }
        func installed() throws -> [String: Any]? {
            (try fetch(device, "api/tweak-apps")["apps"] as? [[String: Any]] ?? []).first { $0["bundle"] as? String == bundle }
        }
        guard let app = try installed(), app["kind"] as? String == "installed" else {
            throw ControlError(message: "\(bundle) is not an app installed on \(device.name) (those of the system's own stay).")
        }
        let name = app["name"] as? String ?? bundle
        try permit(device, "uninstall \(name), with its data,", request, label: "Uninstall \(name)")
        show(device, ControlMark(text: "Uninstall \(name)", from: nil, to: nil))
        _ = try fetch(device, "api/uninstall", post: ["bundle": bundle])
        let deadline = ProcessInfo.processInfo.systemUptime + 60
        while ProcessInfo.processInfo.systemUptime < deadline {
            if try installed() == nil { return ["device": device.id, "bundle": bundle, "state": "uninstalled"] }
            Thread.sleep(forTimeInterval: 0.5)
        }
        throw ControlError(message: "\(name) was not uninstalled within a minute.")
    }

    /// Installs an .ipa file of this Mac on a running device, as dropping it on the window does.
    private func install(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        guard let path = request["file"] as? String, !path.isEmpty else { throw ControlError(message: "`install` needs \"file\": the path of an .ipa file.") }
        let file = URL(fileURLWithPath: (path as NSString).expandingTildeInPath)
        guard file.pathExtension.lowercased() == "ipa" else { throw ControlError(message: "`install` takes an .ipa file.") }
        guard FileManager.default.isReadableFile(atPath: file.path) else { throw ControlError(message: "Cannot read \(file.path).") }
        guard let base = device.web else { throw ControlError(message: "\(device.name) is not running: `start` it first.") }
        try permit(device, "install \(file.lastPathComponent)", request, label: nil)
        show(device, ControlMark(text: "Install \(file.lastPathComponent)", from: nil, to: nil))
        let url = base.appendingPathComponent("api/install")
        var upload = URLRequest(url: url, timeoutInterval: 300)
        upload.httpMethod = "POST"
        upload.setValue("application/octet-stream", forHTTPHeaderField: "Content-Type")
        final class Box: @unchecked Sendable { var data: Data?; var status = 0; var error: Error? }
        var box = Box()
        func send(_ task: (Box, DispatchSemaphore) -> URLSessionTask) -> (Int, [String: Any]) {
            box = Box()
            let done = DispatchSemaphore(value: 0)
            task(box, done).resume()
            done.wait()
            return (box.status, (box.data.flatMap { try? JSONSerialization.jsonObject(with: $0) } as? [String: Any]) ?? [:])
        }
        let (status, job) = send { box, done in
            URLSession.shared.uploadTask(with: upload, fromFile: file) { data, response, error in
                box.data = data
                box.error = error
                box.status = (response as? HTTPURLResponse)?.statusCode ?? 0
                done.signal()
            }
        }
        guard status == 200, let entry = job["entry"] as? String else {
            throw ControlError(message: job["error"] as? String ?? (status == 0 ? "\(device.name) does not answer" + (box.error.map { " (\($0.localizedDescription))" } ?? "") + "." : "The device refused the file (\(status))."))
        }
        let app = job["app"] as? String ?? file.deletingPathExtension().lastPathComponent
        let deadline = ProcessInfo.processInfo.systemUptime + 120
        while ProcessInfo.processInfo.systemUptime < deadline {
            let (status, receipt) = send { box, done in
                URLSession.shared.dataTask(with: URLRequest(url: url.appendingPathComponent(entry), cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 5)) { data, response, error in
                    box.data = data
                    box.error = error
                    box.status = (response as? HTTPURLResponse)?.statusCode ?? 0
                    done.signal()
                }
            }
            // (While it installs, a busy device may not answer at once: ask again.)
            guard status == 200 else {
                Thread.sleep(forTimeInterval: 1)
                continue
            }
            let state = receipt["state"] as? String ?? "", detail = receipt["detail"] as? String ?? ""
            if receipt["done"] as? Bool == true {
                guard state == "installed" else { throw ControlError(message: "\(app): \(state)" + (detail.isEmpty ? "" : " (\(detail))")) }
                var answer: [String: Any] = ["device": device.id, "app": app, "state": state]
                if let bundle = job["bundle"] as? String { answer["bundle"] = bundle }
                return answer
            }
            Thread.sleep(forTimeInterval: 1)
        }
        throw ControlError(message: "\(app) was not installed within two minutes.")
    }

    // MARK: The user's files (DeviceFiles.swift)

    private final class FilesAnswer<Answer>: @unchecked Sendable { var result: Result<Answer, Error>? }

    /// `carryseed files`: what is in Files, in an app's Documents or in Photos; one put there, saved on
    /// the Mac or deleted. Unlike `push` and `pull` it needs no "Develop on this device".
    private func files(_ action: String, _ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        guard let base = device.web else { throw ControlError(message: "\(device.name) is not running: `start` it first.") }
        let files = DeviceFiles(base: base)
        let path = request["path"] as? String ?? ""
        let place = (request["place"] as? String).flatMap { $0.isEmpty ? nil : $0 }
        func now<Answer>(_ work: @escaping @Sendable () async throws -> Answer) throws -> Answer {
            let box = FilesAnswer<Answer>(), done = DispatchSemaphore(value: 0)
            Task.detached {
                do { box.result = .success(try await work()) } catch { box.result = .failure(error) }
                done.signal()
            }
            done.wait()
            do { return try box.result!.get() } catch { throw ControlError(message: error.localizedDescription) }
        }
        func local() throws -> URL {
            guard let file = request["file"] as? String, !file.isEmpty else { throw ControlError(message: "`files \(action)` needs \"file\": a file on this Mac.") }
            return URL(fileURLWithPath: (file as NSString).expandingTildeInPath)
        }
        func named() throws -> String {
            guard !path.isEmpty else { throw ControlError(message: "`files \(action)` needs \"path\": what to \(action), as `files list` names it.") }
            return path
        }
        switch action {
        case "list":
            guard let place else { return ["device": device.id, "places": try now { try await files.places() }.map { ["place": $0.place, "name": $0.name] }] }
            let entries = try now { try await files.list(place, path) }
            return ["device": device.id, "place": place, "path": path, "entries": entries.map { entry -> [String: Any] in
                var told: [String: Any] = ["name": entry.name, "kind": entry.kind]
                if let size = entry.size { told["size"] = size }
                if let modified = entry.modified { told["modified"] = ISO8601DateFormatter().string(from: Date(timeIntervalSince1970: modified)) }
                return told
            }]
        case "put":
            let file = try local()
            guard FileManager.default.isReadableFile(atPath: file.path) else { throw ControlError(message: "Cannot read \(file.path).") }
            // A picture goes to Photos and any other file to Files, as one dropped on the window does.
            let to = place ?? (DeviceFiles.isPicture(file) && path.isEmpty ? DeviceFiles.photos : DeviceFiles.files)
            show(device, ControlMark(text: "Add \(file.lastPathComponent)", from: nil, to: nil))
            let (added, failed) = try now { try await files.add([file], to: to, path) { _, _, _, _ in } }
            if let first = failed.first { throw ControlError(message: first + (failed.count > 1 ? " (and \(failed.count - 1) more)" : "")) }
            if added == 0, to == DeviceFiles.photos { throw ControlError(message: "Photos takes pictures and videos.") }
            return ["device": device.id, "place": to, "added": added]
        case "get":
            let path = try named(), place = place ?? DeviceFiles.files
            var file = try local(), isFolder: ObjCBool = false
            let name = (path as NSString).lastPathComponent, above = (path as NSString).deletingLastPathComponent
            guard let entry = try now({ try await files.list(place, above) }).first(where: { $0.name == name }) else { throw ControlError(message: "There is no \(path) in \(place).") }
            if FileManager.default.fileExists(atPath: file.path, isDirectory: &isFolder), isFolder.boolValue { file.appendPathComponent(name) }
            guard !FileManager.default.fileExists(atPath: file.path) else { throw ControlError(message: "\(file.path) is there already.") }
            show(device, ControlMark(text: "Save \(name)", from: nil, to: nil))
            let target = file
            try now { try await files.getAll(place, path, folder: entry.isFolder, to: target) }
            return ["device": device.id, "file": file.path]
        case "folder":
            let path = try named()
            try now { try await files.makeFolder(place ?? DeviceFiles.files, path) }
            return ["device": device.id, "path": path]
        case "delete":
            let path = try named()
            var asked = request
            if (asked["risk"] as? String ?? "").isEmpty { asked["risk"] = "It deletes \(path), which cannot be undone." }
            try permit(device, "delete \((path as NSString).lastPathComponent)", asked, label: nil)
            try now { try await files.delete(place ?? DeviceFiles.files, path) }
            return ["device": device.id, "deleted": path]
        default:
            throw ControlError(message: "`files` takes the action list, put, get, folder or delete.")
        }
    }

    // MARK: Developing (push, pull, exec, kill, tweak)
    //
    // What a tweak's developer does on a device, from the Mac: put files in iOS and take them
    // out, run a program there, end an app, and install a tweak so that what it goes into
    // starts again with it. The device's own panel does the work (docker/web-panel.py,
    // api/dev/…), and only on a device started with Develop on. All of it is as root inside
    // that iOS; nothing of it reaches the Mac beyond the files named here.

    // MARK: Ports
    //
    // A port of this Mac joined to a TCP port of a running device (PortForward): what listens
    // in iOS (sshd, a file share, a debug server) is reached at 127.0.0.1 here, and from
    // nowhere else. A forward lasts until its device stops or Carryseed quits.

    private var portForwards = [UInt16: PortForward]()  // by this Mac's port; under `forwarding`
    private let forwarding = NSLock()
    /// The device's own service (GuestVM's bridges, the shutdown port, the debug shell, the
    /// relay): reached through the commands here, with their checks, and not through a forward.
    private static let ownPorts: Set<Int> = [8080, 27042, 27043, 27044, 27045, 27046, 27047, 27048]

    private func forward(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        func number(_ key: String) throws -> Int? {
            guard let value = request[key] else { return nil }
            guard let number = value as? Double, number == number.rounded(), (1...65535).contains(Int(number)) else {
                throw ControlError(message: "\"\(key)\" is a port: 1 to 65535.")
            }
            return Int(number)
        }
        portForwards = portForwards.filter { !$0.value.stale }
        func entry(_ forward: PortForward) -> [String: Any] {
            ["local": Int(forward.local), "port": Int(forward.port), "address": "127.0.0.1:\(forward.local)"]
        }
        let action = request["action"] as? String ?? (request["port"] != nil ? "add" : "list")
        switch action {
        case "list":
            let mine = portForwards.values.filter { $0.device == device.id }.sorted { $0.local < $1.local }
            return ["device": device.id, "forwards": mine.map(entry)]
        case "add":
            guard let port = try number("port") else { throw ControlError(message: "`forward` needs \"port\": the port in iOS.") }
            guard !Self.ownPorts.contains(port) else { throw ControlError(message: "Port \(port) is Carryseed's own in the device, not iOS's.") }
            guard let relay = device.relay else { throw ControlError(message: "\(device.name) is not running.") }
            // This Mac's port: the same one, or 10000 more for the ports only root may listen on.
            let local = try number("local") ?? (port < 1024 ? port + 10000 : port)
            guard local >= 1024 else { throw ControlError(message: "\"local\" is a port of this Mac from 1024 up.") }
            if let had = portForwards[UInt16(local)] {
                guard had.device == device.id, Int(had.port) == port else {
                    let whose = devices().first { $0.id == had.device }?.name ?? "another device"
                    throw ControlError(message: "This Mac's port \(local) already goes to port \(had.port) of \(whose): `forward remove local=\(local)` there first, or give another \"local\".")
                }
                return ["device": device.id].merging(entry(had)) { a, _ in a }
            }
            let made: PortForward
            do { made = try PortForward(local: UInt16(local), port: UInt16(port), device: device.id, relay: relay) }
            catch let error as NSError where error.code == Int(EADDRINUSE) {
                throw ControlError(message: "This Mac's port \(local) is in use: give another with local=PORT.")
            } catch { throw ControlError(message: "This Mac's port \(local) cannot be listened on: \(error.localizedDescription)") }
            portForwards[UInt16(local)] = made
            show(device, ControlMark(text: "Forward port \(port)", from: nil, to: nil))
            return ["device": device.id, "note": "Until the device stops or Carryseed quits."].merging(entry(made)) { a, _ in a }
        case "remove":
            guard let local = try number("local") else { throw ControlError(message: "`forward remove` needs \"local\": this Mac's port, as `forward list` gives it.") }
            guard let had = portForwards[UInt16(local)], had.device == device.id else {
                throw ControlError(message: "This Mac's port \(local) is not forwarded to \(device.name).")
            }
            portForwards[UInt16(local)] = nil
            return ["device": device.id, "removed": local]
        default:
            throw ControlError(message: "`forward` takes add, list or remove.")
        }
    }

    private func developing(_ op: String, _ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        guard device.develop || Self.developForced else {
            throw ControlError(message: "\(device.name) is not a device to develop on: the user turns on \"Develop on this device\" in its Settings > General in Carryseed, then restarts it.")
        }
        func ask(_ what: String, _ body: [String: Any], timeout: TimeInterval = 60) throws -> [String: Any] {
            do { return try fetch(device, "api/dev/" + what, post: body, timeout: timeout) }
            catch let error as ControlError where error.message.hasPrefix("Refused (403)") {
                throw ControlError(message: "\(device.name) was started before \"Develop on this device\" was turned on: `stop` and `start` it.")
            }
        }
        func local(_ key: String) throws -> URL {
            guard let path = request[key] as? String, !path.isEmpty else { throw ControlError(message: "`\(op)` needs \"\(key)\": a file on this Mac.") }
            return URL(fileURLWithPath: (path as NSString).expandingTildeInPath)
        }
        func read(_ file: URL) throws -> Data {
            guard let data = try? Data(contentsOf: file) else { throw ControlError(message: "Cannot read \(file.path).") }
            guard data.count <= 256 << 20 else { throw ControlError(message: "\(file.lastPathComponent) is larger than 256 MB.") }
            return data
        }
        func remote() throws -> String {
            guard let path = request["path"] as? String, path.hasPrefix("/") else { throw ControlError(message: "`\(op)` needs \"path\": an absolute path in iOS.") }
            return path
        }
        var answer: [String: Any], saved: String?
        switch op {
        case "push":
            let file = try local("file")
            var body: [String: Any] = ["path": try remote(), "data": try read(file).base64EncodedString()]
            if let owner = request["owner"] as? String { body["owner"] = owner }
            if let mode = request["mode"] as? String, let bits = Int(mode, radix: 8) { body["mode"] = bits }
            else if FileManager.default.isExecutableFile(atPath: file.path) { body["mode"] = 0o755 }
            show(device, ControlMark(text: "Push \(file.lastPathComponent)", from: nil, to: nil))
            answer = try ask("push", body, timeout: 300)
        case "pull":
            let file = try local("file")
            answer = try ask("pull", ["path": try remote()], timeout: 300)
            guard let data = (answer["data"] as? String).flatMap({ Data(base64Encoded: $0) }) else { throw ControlError(message: "The device sent no file.") }
            do { try data.write(to: file, options: .atomic) } catch { throw ControlError(message: "Cannot write \(file.path).") }
            answer = ["size": data.count, "file": file.path]
        case "exec":
            // argv: the program by its full path and its arguments. sh: a line for the
            // packages' shell (/var/jb/usr/bin/sh), where packages are set up.
            var argv = request["argv"] as? [String] ?? []
            if argv.isEmpty, let line = request["sh"] as? String, !line.isEmpty { argv = ["/var/jb/usr/bin/sh", "-c", line] }
            guard !argv.isEmpty else { throw ControlError(message: "`exec` needs a program: `exec -- /path/of/program ARGUMENTS`, or sh=\"a shell line\" where packages are set up.") }
            let limit = min(max(request["timeout"] as? Double ?? 60, 1), 1800)
            var body: [String: Any] = ["argv": argv, "timeout": limit, "user": request["user"] as? String ?? "root"]
            if let cwd = request["cwd"] as? String { body["cwd"] = cwd }
            show(device, ControlMark(text: "Run \((argv[0] as NSString).lastPathComponent)", from: nil, to: nil))
            answer = try ask("exec", body, timeout: limit + 20)
            if answer["result"] is NSNull { throw ControlError(message: "iOS does not answer: it may still be starting.") }
        case "kill":
            guard let bundle = request["bundle"] as? String else { throw ControlError(message: "`kill` needs \"bundle\".") }
            answer = try ask("kill", ["bundle": bundle])
        case "log":
            // What the Home Screen (the default: SpringBoard, or PineBoard, SurfBoard) or an app
            // printed since it started.
            var body: [String: Any] = ["lines": Int(request["lines"] as? Double ?? 200)]
            if let bundle = request["bundle"] as? String, !bundle.isEmpty { body["bundle"] = bundle }
            if let match = request["match"] as? String, !match.isEmpty { body["match"] = match }
            if request["previous"] as? Bool == true { body["previous"] = true }
            if let since = number(request, "since") { body["since"] = Int(since) }
            if let run = number(request, "run") { body["run"] = Int(run) }
            answer = try ask("log", body)
            if answer["started"] as? Bool == false {
                answer["note"] = "Nothing kept for this bundle: it has not started since the device did, or is not an app."
            }
        case "stacks":
            // ikernel's dump of a running process's threads (kernel/signals.cpp): where a hang is.
            var body: [String: Any] = [:]
            if let bundle = request["bundle"] as? String, !bundle.isEmpty { body["bundle"] = bundle }
            if let name = request["name"] as? String, !name.isEmpty { body["name"] = name }
            answer = try ask("stacks", body, timeout: 60)
        case "debug":
            // An app stopped for lldb (tools/gdbserve), at a port of this Mac.
            let key = request["name"] is String ? "name" : "bundle"
            guard let what = request[key] as? String, !what.isEmpty else { throw ControlError(message: "`debug` needs \"bundle\" (an app's), or \"name\" (a program that runs).") }
            answer = try ask("debug", [key: what, "start": request["start"] as? Bool ?? false], timeout: 60)
            guard let port = answer["port"] as? Double ?? (answer["port"] as? Int).map(Double.init) else { throw ControlError(message: "The device does not say where its debugger listens.") }
            forwarding.lock()
            defer { forwarding.unlock() }
            var joined: [String: Any]?
            for more in 0..<20 where joined == nil {
                joined = try? forward(["device": device.id, "action": "add", "port": port, "local": port - Double(more) * 101])
            }
            guard let address = joined?["address"] as? String else { throw ControlError(message: "No port of this Mac is free for the debugger.") }
            answer = [key: what, "process": answer["process"] ?? 0, "address": address,
                      "note": "lldb: process connect connect://\(address). It stands until lldb leaves, a minute at most without one."]
        case "views", "classes":
            // What to hook: the views on the screen with their classes, and what a class has
            // (guest/look, by docker/web-panel.py).
            guard device.packages else { throw ControlError(message: "\(device.name) takes no tweaks, so there is nothing to look with.") }
            var body: [String: Any] = ["what": op]
            for key in ["bundle", "match", "framework", "read"] { if let value = request[key] as? String, !value.isEmpty { body[key] = value } }
            if let limit = number(request, "limit") { body["limit"] = Int(limit) }
            if op == "classes" {
                if let name = request["name"] as? String, !name.isEmpty { body["what"] = "class"; body["class"] = name }
                guard body["class"] != nil || body["match"] != nil || body["framework"] != nil else {
                    throw ControlError(message: "`classes` needs match=TEXT (part of a class's name) or name=CLASS.")
                }
            } else {
                body["all"] = request["all"] as? Bool ?? false
                if let x = number(request, "x"), let y = number(request, "y") {
                    let size = Self.shown(try frame(device), turn: device.turn)
                    guard x >= 0, y >= 0, x <= Double(size.width), y <= Double(size.height) else {
                        throw ControlError(message: "The point is outside the picture (\(size.width) x \(size.height)).")
                    }
                    body["x"] = x / Double(size.width)
                    body["y"] = y / Double(size.height)
                }
            }
            // (What is in an app the user keeps from agents is kept from them here too.)
            let whose = body["bundle"] as? String
            if op == "views" || whose != nil { try checkApp(device, whose ?? frontApp(device)) }
            answer = try ask("look", body, timeout: 120)
        case "crash":
            // iOS's crash reports (/var/mobile/Library/Logs/CrashReporter, where ikernel writes
            // one when a process dies of a fault or an abort): `list`, or `show` one.
            let action = request["action"] as? String ?? "list"
            var body: [String: Any] = [:]
            if let name = request["name"] as? String, !name.isEmpty { body["name"] = name }
            switch action {
            case "list":
                if let limit = request["limit"] as? Double { body["limit"] = Int(limit) }
                answer = try ask("crashes", body)
            case "show":
                if let report = request["report"] as? String, !report.isEmpty { body["file"] = report }
                if let frames = request["frames"] as? Double { body["frames"] = Int(frames) }
                answer = try ask("crash", body)
                // The short reading alone, unless the whole report is asked for (full=true; the
                // command's out=FILE saves it).
                if request["full"] as? Bool != true, answer["summary"] != nil { answer["text"] = nil }
            default:
                throw ControlError(message: "`crash` takes list or show.")
            }
        default:  // tweak
            guard device.packages else { throw ControlError(message: "\(device.name) takes no tweaks: there are no packages for \(device.system).") }
            let action = request["action"] as? String ?? (request["file"] != nil ? "install" : "list")
            switch action {
            case "list":
                answer = try ask("tweaks", [:])
            case "remove":
                guard let name = request["name"] as? String else { throw ControlError(message: "`tweak remove` needs \"name\".") }
                answer = try ask("tweak", ["remove": name])
            case "install":
                let file = try local("file")
                if request["snapshot"] as? Bool != false { saved = try snapshotBefore(device, file, named: request["name"] as? String, ask) }
                show(device, ControlMark(text: "Install \(file.lastPathComponent)", from: nil, to: nil))
                if file.pathExtension.lowercased() == "deb" {
                    answer = try ask("tweak", ["deb": try read(file).base64EncodedString()], timeout: 660)
                    break
                }
                guard file.pathExtension.lowercased() == "dylib" else { throw ControlError(message: "`tweak install` takes a .deb package or a tweak's .dylib (with its filter, NAME.plist, beside it or as filter=FILE).") }
                let filter = (request["filter"] as? String).map { URL(fileURLWithPath: ($0 as NSString).expandingTildeInPath) }
                    ?? file.deletingPathExtension().appendingPathExtension("plist")
                // iOS loads only signed code: a dylib without a signature gets an ad hoc one
                // (in a copy; the developer's file stays as it is).
                var dylib = try read(file)
                if !Self.signed(file) {
                    let copy = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString + ".dylib")
                    defer { try? FileManager.default.removeItem(at: copy) }
                    try dylib.write(to: copy)
                    guard Self.run("/usr/bin/codesign", ["-f", "-s", "-", copy.path]) == 0 else { throw ControlError(message: "Could not sign \(file.lastPathComponent) (codesign -s -).") }
                    dylib = try read(copy)
                }
                answer = try ask("tweak", ["name": request["name"] as? String ?? file.deletingPathExtension().lastPathComponent,
                                           "dylib": dylib.base64EncodedString(), "plist": try read(filter).base64EncodedString()], timeout: 240)
            case "setup":
                answer = try tweakSetup(device, ask)
            default:
                throw ControlError(message: "`tweak` does install, list, remove or setup.")
            }
        }
        if let saved { answer["snapshot"] = saved }
        answer["device"] = device.id
        return answer
    }

    /// The device as it is before a tweak it does not have yet, saved by itself: what to go back
    /// to if the tweak breaks something. The tweak's next versions make no other.
    private func snapshotBefore(_ device: ControlDevice, _ file: URL, named: String?,
                                _ ask: (String, [String: Any], TimeInterval) throws -> [String: Any]) throws -> String? {
        let kind = file.pathExtension.lowercased(), stem = file.deletingPathExtension().lastPathComponent
        let name: String
        switch kind {
        case "dylib":
            name = named ?? stem
            let there = try ask("tweaks", [:], 60)["tweaks"] as? [[String: Any]] ?? []
            if there.contains(where: { $0["name"] as? String == name }) { return nil }
        case "deb":
            // PACKAGE_VERSION_ARCHITECTURE.deb, as dpkg-deb and Theos name them.
            name = String(stem.prefix { $0 != "_" })
            let had = try? ask("exec", ["argv": ["/var/jb/usr/bin/dpkg-query", "-W", "-f", "${Status}", name], "user": "root", "timeout": 30], 60)
            if (had?["output"] as? String)?.contains("ok installed") == true { return nil }
        default: return nil  // (refused below)
        }
        do {
            let answer = try snapshot("before", ["device": device.id, "name": "Before \(name)"])
            return (answer["saved"] as? [String: Any])?["name"] as? String
        } catch let error as ControlError {
            throw ControlError(message: "Nothing was installed: the snapshot to go back to could not be saved. \(error.message) (snapshot=false installs without one.)")
        }
    }

    /// Readies a device for tweaks from the command line: ElleKit, which loads them, from its
    /// own package source (what the user guide has one do by hand in Sileo).
    private func tweakSetup(_ device: ControlDevice, _ ask: (String, [String: Any], TimeInterval) throws -> [String: Any]) throws -> [String: Any] {
        let state = try ask("tweaks", [:], 30)["packages"] as? [String: Any] ?? [:]
        guard state["installed"] as? Bool == true, state["tweaks"] as? Bool == true else {
            throw ControlError(message: "Turn on Packages and Tweaks for \(device.name) in Carryseed's Settings > Packages, restart it, and run `tweak setup` again.")
        }
        guard state["scheme"] as? String == "rootless" else {
            throw ControlError(message: "With RootHide, install ElleKit in the package manager (it is in RootHide's source, https://roothide.github.io/).")
        }
        // Trusted: the source's signing key is not among apt's here; Sileo does not check it either.
        let script = """
        set -e
        if ! dpkg -s ellekit >/dev/null 2>&1; then
          printf 'Types: deb\\nURIs: https://ellekit.space/\\nSuites: ./\\nComponents:\\nTrusted: yes\\n' > /var/jb/etc/apt/sources.list.d/ellekit.sources
          apt-get update -o Dir::Etc::sourcelist=/var/jb/etc/apt/sources.list.d/ellekit.sources -o Dir::Etc::sourceparts=- -o APT::Get::List-Cleanup=0 2>&1 | tail -3
          # Downloaded and installed by itself: apt-get install would first want every installed
          # package's needs met, and Procursus's `essential` asks for a package manager among
          # Sileo, Zebra, Cydia and openssh-server, which a device with Irisin has none of.
          # ElleKit needs nothing else.
          cd /var/tmp && rm -f ellekit_*.deb
          apt-get download ellekit -o Dir::Etc::sourcelist=/var/jb/etc/apt/sources.list.d/ellekit.sources -o Dir::Etc::sourceparts=- 2>&1 | tail -2
          dpkg -i ellekit_*.deb 2>&1 | tail -4
          rm -f ellekit_*.deb
        fi
        dpkg -s ellekit | grep -E '^(Package|Version|Status)'
        """
        var answer = try ask("exec", ["argv": ["/var/jb/usr/bin/sh", "-c", script], "timeout": 600, "user": "root"], 620)
        answer["ready"] = answer["code"] as? Int == 0
        return answer
    }

    private static func run(_ tool: String, _ arguments: [String]) -> Int32 {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: tool)
        process.arguments = arguments
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        do { try process.run() } catch { return -1 }
        process.waitUntilExit()
        return process.terminationStatus
    }

    private static func signed(_ file: URL) -> Bool { run("/usr/bin/codesign", ["-v", file.path]) == 0 }

    /// The bundle identifier of the app in front ("" on the Home or Lock Screen); nil where the
    /// device does not tell (an Apple Watch, iOS still starting).
    private func frontApp(_ device: ControlDevice) -> String? {
        lock.lock()
        let silent = frontSilent[device.id].map { ProcessInfo.processInfo.systemUptime - $0 < 5 } ?? false
        lock.unlock()
        guard !silent, !Self.notIOS.contains(device.family) else { return nil }
        if let bundle = (try? fetch(device, "api/front"))?["bundle"] as? String { return bundle }
        lock.lock()
        frontSilent[device.id] = ProcessInfo.processInfo.systemUptime
        lock.unlock()
        return nil
    }

    // MARK: Seeing

    private static func turned(_ image: CGImage, turn: Int, scale: Double) -> CGImage? {
        let sideways = turn % 2 != 0
        let w = Int((Double(sideways ? image.height : image.width) * scale).rounded())
        let h = Int((Double(sideways ? image.width : image.height) * scale).rounded())
        guard let context = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                                      space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        context.interpolationQuality = .high
        // Turned left, the picture's top goes to the left: counterclockwise (as the window shows it).
        context.translateBy(x: CGFloat(w) / 2, y: CGFloat(h) / 2)
        context.rotate(by: CGFloat(turn) * .pi / 2)
        let dw = CGFloat(image.width) * scale, dh = CGFloat(image.height) * scale
        context.draw(image, in: CGRect(x: -dw / 2, y: -dh / 2, width: dw, height: dh))
        return context.makeImage()
    }

    /// The size of the picture `screen` gives for a frame, which coordinates are in.
    private static func shown(_ frame: ControlLink.Frame, turn: Int) -> (width: Int, height: Int, scale: Double) {
        let scale = min(1, longSide / Double(max(frame.image.width, frame.image.height)))
        let w = Int((Double(frame.image.width) * scale).rounded()), h = Int((Double(frame.image.height) * scale).rounded())
        return turn % 2 == 0 ? (w, h, scale) : (h, w, scale)
    }

    private static func recognize(_ image: CGImage) -> [TextItem] {
        let request = VNRecognizeTextRequest()
        request.recognitionLevel = .accurate
        request.usesLanguageCorrection = false
        // Each line's language is detected; the list says which to prefer, and with Chinese
        // first a line that mixes Chinese and Latin text is read whole (measured: without the
        // list such a line's Chinese came out as symbols; English pages read the same).
        request.automaticallyDetectsLanguage = true
        request.recognitionLanguages = ["zh-Hans", "zh-Hant", "ja-JP", "ko-KR", "en-US"]
        guard (try? VNImageRequestHandler(cgImage: image).perform([request])) != nil else { return [] }
        return (request.results ?? []).compactMap { observation in
            guard let best = observation.topCandidates(1).first else { return nil }
            let b = observation.boundingBox
            return TextItem(text: proper(best.string), box: CGRect(x: b.minX, y: 1 - b.maxY, width: b.width, height: b.height))
        }.sorted { ($0.box.minY, $0.box.minX) < ($1.box.minY, $1.box.minX) }
    }

    /// Apple's names begin with an i that is often read as "\u{00A1}" ("\u{00A1}Phone Storage"), which no
    /// one who looks for the name would write.
    private static let mistaken = try! NSRegularExpression(
        pattern: "\u{00A1}(?=Phone|Cloud|Tunes|Message|Movie|(Pad|Pod|Mac|OS|Work|Photo|Book)(s|OS)?(?![a-z]))")
    /// Cyrillic letters that look like Latin ones, which a line of Latin text is at times read with.
    private static let twins = Dictionary(uniqueKeysWithValues: zip("\u{0410}\u{0412}\u{0415}\u{041A}\u{041C}\u{041D}\u{041E}\u{0420}\u{0421}\u{0422}\u{0425}\u{0423}\u{0406}\u{0405}\u{0408}\u{0430}\u{0441}\u{0435}\u{043E}\u{0440}\u{0445}\u{0443}\u{0456}\u{0455}\u{0458}\u{0501}\u{04BB}", "ABEKMHOPCTXYISJaceopxyisjdh"))
    /// For comparing two texts: the Latin letters in place of their Cyrillic twins.
    static func latin(_ text: String) -> String {
        guard text.unicodeScalars.contains(where: { (0x400...0x52F).contains($0.value) }) else { return text }
        return String(text.map { twins[$0] ?? $0 })
    }

    private static func proper(_ read: String) -> String {
        // (A word of both scripts is a misreading; one of Cyrillic alone may be Russian.)
        let text = read.unicodeScalars.contains { (0x400...0x52F).contains($0.value) }
            ? read.split(separator: " ", omittingEmptySubsequences: false).map { word in
                word.unicodeScalars.contains { $0.isASCII && ($0.properties.isAlphabetic || $0.properties.numericType != nil) } ? latin(String(word)) : String(word)
            }.joined(separator: " ") : read
        guard text.contains("\u{00A1}") else { return text }
        return mistaken.stringByReplacingMatches(in: text, range: NSRange(text.startIndex..., in: text), withTemplate: "i")
    }

    /// The keyboard that is out makes other signs of the letters it is given (pinyin, kana, hangul):
    /// its own keys say so.
    private static let composing: Set<String> = ["\u{62FC}", "\u{62FC}\u{97F3}", "\u{7B14}\u{753B}", "\u{7B46}\u{756B}", "\u{6CE8}\u{97F3}", "\u{7A7A}\u{683C}", "\u{6362}\u{884C}",
                                                 "\u{63DB}\u{884C}", "\u{7A7A}\u{767D}", "\u{6539}\u{884C}", "\u{3042}\u{3044}\u{3046}", "\u{304B}\u{306A}", "\u{AC04}\u{ACA9}", "\u{C2A4}\u{D398}\u{C774}\u{C2A4}", "\u{3142}", "\u{3141}"]
    private func composes(_ items: [TextItem]) -> Bool {
        items.contains { $0.box.midY > 0.55 && Self.composing.contains($0.text.trimmingCharacters(in: .whitespaces)) }
    }

    /// The text on a frame, read once a frame.
    private func text(_ device: ControlDevice, _ frame: ControlLink.Frame) -> [TextItem] {
        lock.lock()
        if let known = texts[device.id], known.source == frame.source,
           known.frame == frame.id, known.turn == device.turn {
            lock.unlock()
            return known.items
        }
        lock.unlock()
        let upright = Self.turned(frame.image, turn: device.turn, scale: 1) ?? frame.image
        let items = Self.recognize(upright)
        lock.lock()
        texts[device.id] = (frame.source, frame.id, device.turn, items)
        lock.unlock()
        return items
    }

    private func describe(_ items: [TextItem], _ size: (width: Int, height: Int, scale: Double)) -> [[String: Any]] {
        items.map { item in
            ["text": item.text,
             "x": Int((item.box.midX * Double(size.width)).rounded()),
             "y": Int((item.box.midY * Double(size.height)).rounded()),
             "w": Int((item.box.width * Double(size.width)).rounded()),
             "h": Int((item.box.height * Double(size.height)).rounded())]
        }
    }

    private func screen(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        let frame = try frame(device)
        let size = Self.shown(frame, turn: device.turn)
        var answer: [String: Any] = ["device": device.id, "name": device.name, "frame": frame.id,
                                     "width": size.width, "height": size.height]
        if try link(device).dark { answer["dark"] = true }
        let front = frontApp(device)
        try checkApp(device, front)
        if let front { answer["app"] = front }
        if request["text"] as? Bool ?? true { answer["texts"] = describe(text(device, frame), size) }
        if request["image"] as? Bool ?? true {
            guard let picture = Self.turned(frame.image, turn: device.turn, scale: size.scale),
                  let data = NSBitmapImageRep(cgImage: picture)
                      .representation(using: .jpeg, properties: [.compressionFactor: 0.8]) else {
                throw ControlError(message: "Cannot make the picture.")
            }
            answer["image"] = data.base64EncodedString()
            answer["mime"] = "image/jpeg"
        }
        return answer
    }

    /// Has iOS open an app, and throws what iOS says where it does not (after a second try: an app
    /// just installed may not be known yet, and a system still starting is busy).
    private func askOpen(_ device: ControlDevice, _ bundle: String) throws {
        for last in [false, true] {
            let result = try fetch(device, "api/open", post: ["bundle": bundle, "wait": true])["result"] as? String
            guard let result, result != "ok" else { return }  // (nil: iOS said nothing in time)
            if last { throw ControlError(message: "iOS did not open \(bundle): \(result)") }
            Thread.sleep(forTimeInterval: 1)
        }
    }

    private func fetch(_ device: ControlDevice, _ path: String, post: [String: Any]? = nil, timeout: TimeInterval = 15) throws -> [String: Any] {
        guard let base = device.web else { throw ControlError(message: "\(device.name) is not running.") }
        var request = URLRequest(url: base.appendingPathComponent(path))
        request.timeoutInterval = timeout
        if let post {
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try JSONSerialization.data(withJSONObject: post)
        }
        let done = DispatchSemaphore(value: 0)
        final class Box: @unchecked Sendable { var data: Data?; var status = 0; var error: Error? }
        let box = Box()
        URLSession.shared.dataTask(with: request) { data, response, error in
            box.data = data
            box.error = error
            box.status = (response as? HTTPURLResponse)?.statusCode ?? 0
            done.signal()
        }.resume()
        done.wait()
        guard (200..<300).contains(box.status) else {
            var said = box.data.flatMap { String(data: $0, encoding: .utf8) } ?? ""
            // The panel's error page: its "Message:" line is what went wrong.
            if let start = said.range(of: "<p>Message: "), let end = said.range(of: "</p>", range: start.upperBound..<said.endIndex) {
                said = String(said[start.upperBound..<end.lowerBound])
                    .replacingOccurrences(of: "&#x27;", with: "'").replacingOccurrences(of: "&quot;", with: "\"").replacingOccurrences(of: "&amp;", with: "&")
            }
            throw ControlError(message: box.status == 0 ? "\(device.name) does not answer" + (box.error.map { " (\($0.localizedDescription))" } ?? "") + "." : "Refused (\(box.status)). \(said.prefix(300))")
        }
        return (box.data.flatMap { try? JSONSerialization.jsonObject(with: $0) } as? [String: Any]) ?? [:]
    }

    private func apps(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        let listed = try fetch(device, "api/tweak-apps")["apps"] as? [[String: Any]] ?? []
        // Keep the existing order and system apps even when the installer is unavailable.
        let records = (try? fetch(device, "api/apps", timeout: 3))?["apps"] as? [[String: Any]] ?? []
        var versions = [String: [String: Any]]()
        for record in records {
            if let bundle = record["bundle"] as? String { versions[bundle] = record }
        }
        let apps = listed.compactMap { app -> [String: Any]? in
            guard let bundle = app["bundle"] as? String, bundle != "com.apple.springboard" else { return nil }
            var row = ["bundle": bundle, "name": app["name"] as? String ?? bundle, "kind": app["kind"] as? String ?? ""]
            if row["kind"] == "installed", let info = versions[bundle] {
                row["version"] = info["version"] as? String
                row["build"] = info["build"] as? String
            }
            return row
        }
        return ["device": device.id, "apps": apps]
    }

    private func matches(_ items: [TextItem], _ wanted: String) -> [TextItem] {
        func plain(_ s: String) -> String {
            Self.latin(s).folding(options: [.caseInsensitive, .diacriticInsensitive, .widthInsensitive], locale: nil)
                .trimmingCharacters(in: .whitespacesAndNewlines)
        }
        let w = plain(wanted)
        guard !w.isEmpty else { return [] }
        let exact = items.filter { plain($0.text) == w }
        return exact.isEmpty ? items.filter { plain($0.text).contains(w) } : exact
    }

    private func wait(_ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        guard let wanted = request["text"] as? String, !wanted.isEmpty else { throw ControlError(message: "`wait` needs \"text\".") }
        let gone = request["gone"] as? Bool ?? false
        let limit = min(60, max(0.5, (request["timeout"] as? NSNumber)?.doubleValue ?? 10))
        try checkApp(device, frontApp(device))
        let start = ProcessInfo.processInfo.systemUptime
        var seen = -1
        while true {
            let frame = try frame(device)
            if frame.id != seen {
                seen = frame.id
                let found = matches(text(device, frame), wanted)
                if found.isEmpty == gone {
                    let size = Self.shown(frame, turn: device.turn)
                    return ["device": device.id, "frame": frame.id, "found": !gone, "texts": describe(found, size)]
                }
            }
            if ProcessInfo.processInfo.systemUptime - start > limit {
                throw ControlError(message: gone ? "\"\(wanted)\" is still on the screen after \(Int(limit)) s."
                                                 : "\"\(wanted)\" did not appear within \(Int(limit)) s.")
            }
            Thread.sleep(forTimeInterval: 0.25)
        }
    }

    // MARK: Acting

    /// A point of the shown picture (pixels) on the panel (0...1).
    private func panelPoint(_ x: Double, _ y: Double, _ size: (width: Int, height: Int, scale: Double), turn: Int) throws -> CGPoint {
        guard x >= 0, y >= 0, x <= Double(size.width), y <= Double(size.height) else {
            throw ControlError(message: "(\(Int(x)), \(Int(y))) is outside the screen, which is \(size.width) by \(size.height).")
        }
        let p = CGPoint(x: x / Double(size.width), y: y / Double(size.height))
        switch turn {
        case 1: return CGPoint(x: 1 - p.y, y: p.x)
        case -1: return CGPoint(x: p.y, y: 1 - p.x)
        case -2: return CGPoint(x: 1 - p.x, y: 1 - p.y)
        default: return p
        }
    }

    private func number(_ request: [String: Any], _ key: String) -> Double? {
        (request[key] as? NSNumber)?.doubleValue ?? (request[key] as? String).flatMap(Double.init)
    }

    private func touch(_ link: ControlLink, _ phase: UInt32, _ p: CGPoint) throws {
        guard link.send(inputRecord(touchWord, 1, phase, Float(p.x).bitPattern, Float(p.y).bitPattern)) else {
            throw ControlError(message: "The device's panel is not connected.")
        }
    }

    // An Apple Vision Pro takes no touches: a pointer, as the window's mouse is, that looks at a
    // point (buttons 0) and pinches (button 1 held). Phase as touch's: 0 down, 1 moved, 2 up.
    private func point(_ link: ControlLink, _ phase: UInt32, _ p: CGPoint) throws {
        if phase == 0 {
            guard link.send(inputRecord(pointerWord, 0, 1, Float(p.x).bitPattern, Float(p.y).bitPattern)) else {
                throw ControlError(message: "The device's panel is not connected.")
            }
            // visionOS lights what is looked at before a pinch lands on it.
            Thread.sleep(forTimeInterval: 0.15)
        }
        guard link.send(inputRecord(pointerWord, phase == 2 ? 0 : 1, 1, Float(p.x).bitPattern, Float(p.y).bitPattern)) else {
            throw ControlError(message: "The device's panel is not connected.")
        }
    }

    private func key(_ link: ControlLink, page: UInt32, usage: UInt32, down: Bool) throws {
        guard link.send(inputRecord(keyWord, page, usage, down ? 1 : 0, 0)) else {
            throw ControlError(message: "The device's panel is not connected.")
        }
    }

    // The device's buttons (HID consumer page) and the keys of a keyboard connected to it.
    private static let keys: [String: (UInt32, UInt32)] = [
        "home": (0x0C, 0x40), "lock": (0x0C, 0x30), "volume_up": (0x0C, 0xE9), "volume_down": (0x0C, 0xEA),
        "return": (7, 0x28), "escape": (7, 0x29), "delete": (7, 0x2A), "tab": (7, 0x2B), "space": (7, 0x2C),
        "right": (7, 0x4F), "left": (7, 0x50), "down": (7, 0x51), "up": (7, 0x52),
        "next_keyboard": (7, 0x2C), "play_pause": (0x0C, 0xCD),
    ]

    // A US keyboard: the key (HID keyboard page) of each character, and whether with Shift.
    private static let characters: [Character: (UInt32, Bool)] = {
        var map: [Character: (UInt32, Bool)] = [:]
        for (i, c) in "abcdefghijklmnopqrstuvwxyz".enumerated() {
            map[c] = (UInt32(4 + i), false)
            map[Character(c.uppercased())] = (UInt32(4 + i), true)
        }
        for (i, c) in "1234567890".enumerated() { map[c] = (UInt32(0x1E + i), false) }
        for (i, c) in "!@#$%^&*()".enumerated() { map[c] = (UInt32(0x1E + i), true) }
        let plain: [(Character, Character, UInt32)] = [
            ("-", "_", 0x2D), ("=", "+", 0x2E), ("[", "{", 0x2F), ("]", "}", 0x30), ("\\", "|", 0x31),
            (";", ":", 0x33), ("'", "\"", 0x34), ("`", "~", 0x35), (",", "<", 0x36), (".", ">", 0x37), ("/", "?", 0x38),
        ]
        for (low, high, usage) in plain {
            map[low] = (usage, false)
            map[high] = (usage, true)
        }
        map[" "] = (0x2C, false)
        map["\n"] = (0x28, false)
        map["\t"] = (0x2B, false)
        return map
    }()

    private func act(_ op: String, _ request: [String: Any]) throws -> [String: Any] {
        let device = try device(request)
        let link = try link(device)
        try yieldToUser(device)
        let before = try frame(device)
        let size = Self.shown(before, turn: device.turn)
        var answer: [String: Any] = ["device": device.id]
        // An app the user keeps from agents: nothing but leaving it.
        let front = frontApp(device)
        if !(op == "key" && request["name"] as? String == "home") { try checkApp(device, front) }

        // Where an action that points at the screen points (in the picture, and on the panel),
        // and that the screen there is still what the agent decided on.
        var aimed: TextItem?
        func target() throws -> (shown: CGPoint, panel: CGPoint) {
            var x = number(request, "x"), y = number(request, "y")
            if let wanted = request["text"] as? String, !wanted.isEmpty {
                let found = matches(text(device, before), wanted)
                guard !found.isEmpty else {
                    throw ControlError(message: "No text \"\(wanted)\" on the screen (frame \(before.id)). Look again with `screen`.")
                }
                let index = Int(number(request, "index") ?? 0)
                guard found.count == 1 || request["index"] != nil else {
                    let places = describe(found, size).map { "\"\($0["text"]!)\" at (\($0["x"]!), \($0["y"]!))" }
                    throw ControlError(message: "\"\(wanted)\" is on the screen \(found.count) times: \(places.joined(separator: ", ")). Give x and y, or \"index\" from 0.")
                }
                guard found.indices.contains(index) else { throw ControlError(message: "No match \(index) for \"\(wanted)\".") }
                x = found[index].box.midX * Double(size.width)
                y = found[index].box.midY * Double(size.height)
                aimed = found[index]
                answer["x"] = Int(x!.rounded())
                answer["y"] = Int(y!.rounded())
            }
            guard let x, let y else { throw ControlError(message: "`\(op)` needs x and y, or \"text\".") }
            let p = try panelPoint(x, y, size, turn: device.turn)
            if let basis = number(request, "frame").map({ Int($0) }), basis != before.id {
                guard let old = link.remembered(basis) else {
                    throw ControlError(message: "Frame \(basis) is too old; the screen is now frame \(before.id). Look again with `screen`.")
                }
                guard difference(old, before, x: p.x, y: p.y) < 6 else {
                    throw ControlError(message: "The screen changed there since frame \(basis) (now frame \(before.id)): nothing was done. Look again with `screen`.")
                }
            }
            return (CGPoint(x: x / Double(size.width), y: y / Double(size.height)), p)
        }
        // What the control at a point reads, as far as the screen's text tells.
        func label(at p: CGPoint) -> String? {
            if let aimed { return aimed.text }
            guard Self.confirm != "never" else { return nil }
            return text(device, before).first { $0.box.insetBy(dx: -0.01, dy: -0.008).contains(p) }?.text
        }
        func quoted(_ text: String?) -> String { text.map { " \u{201C}\($0.prefix(40))\u{201D}" } ?? "" }
        // A finger on the glass, or on a Vision Pro the pointer and a pinch.
        func finger(_ phase: UInt32, _ p: CGPoint) throws {
            if device.family == "vision" { try point(link, phase, p) } else { try touch(link, phase, p) }
        }
        // From the bottom edge up, as the window's Home does it (PanelView.homeSwipe).
        func swipeHome() throws {
            try finger(0, CGPoint(x: 0.5, y: 0.99))
            for step in 1...15 {
                Thread.sleep(forTimeInterval: 0.25 / 15)
                try finger(step == 15 ? 2 : 1, CGPoint(x: 0.5, y: 0.99 - 0.59 * Double(step) / 15))
            }
        }
        func tap(_ p: CGPoint, held: Double = 0.07) throws {
            try finger(0, p)
            Thread.sleep(forTimeInterval: held)
            try finger(2, p)
        }
        func chord(_ modifier: UInt32?, page: UInt32 = 7, _ usage: UInt32, held: Double = 0.06) throws {
            if let modifier { try key(link, page: 7, usage: modifier, down: true); Thread.sleep(forTimeInterval: 0.03) }
            try key(link, page: page, usage: usage, down: true)
            Thread.sleep(forTimeInterval: held)
            try key(link, page: page, usage: usage, down: false)
            if let modifier { Thread.sleep(forTimeInterval: 0.03); try key(link, page: 7, usage: modifier, down: false) }
        }

        var watching = 0
        // Each case: work out what is asked, ask the user where that is called for, show it on
        // the device's window, and only then do it.
        switch op {
        case "tap", "press":
            let (shown, p) = try target()
            let name = label(at: shown)
            let verb = op == "tap" ? "tap" : "touch and hold"
            try permit(device, verb + (name.map { quoted($0) } ?? " the screen"), request, label: name)
            show(device, ControlMark(text: (op == "tap" ? "Tap" : "Touch and hold") + quoted(name), from: shown, to: nil))
            watching = link.watch()
            // count: a double tap (2) or a triple one, the taps as close as a finger makes them.
            let count = op == "tap" ? Int(number(request, "count") ?? 1) : 1
            guard (1...3).contains(count) else { throw ControlError(message: "`tap` takes count 1, 2 (a double tap) or 3.") }
            for i in 0..<count {
                if i > 0 { Thread.sleep(forTimeInterval: 0.09) }
                try tap(p, held: op == "tap" ? 0.07 : min(10, max(0.3, number(request, "duration") ?? 0.8)))
            }
        case "swipe", "drag":
            let (shown, from) = try target()
            guard let x1 = number(request, "x1"), let y1 = number(request, "y1") else {
                throw ControlError(message: "`\(op)` needs x1 and y1, where it ends.")
            }
            let to = try panelPoint(x1, y1, size, turn: device.turn)
            let end = CGPoint(x: x1 / Double(size.width), y: y1 / Double(size.height))
            // (A slider's knob or a "slide to" control is named by the text it starts on.)
            let name = label(at: shown)
            try permit(device, op + (name.map { " from" + quoted($0) } ?? " across the screen"), request, label: name)
            show(device, ControlMark(text: op == "swipe" ? "Swipe" : "Drag", from: shown, to: end))
            watching = link.watch()
            let duration = min(10, max(0.05, number(request, "duration") ?? (op == "drag" ? 0.8 : 0.3)))
            let steps = max(4, Int(duration * 60))
            try finger(0, from)
            // A drag picks the thing up first (a long press), and holds before letting go so it
            // is dropped, not flung.
            if op == "drag" { Thread.sleep(forTimeInterval: 0.7) }
            for step in 1...steps {
                Thread.sleep(forTimeInterval: duration / Double(steps))
                let t = Double(step) / Double(steps)
                try finger(1, CGPoint(x: from.x + (to.x - from.x) * t, y: from.y + (to.y - from.y) * t))
            }
            // (A swipe with "hold" too: the page stays where the finger left it.)
            if op == "drag" { Thread.sleep(forTimeInterval: 0.3) }
            else if let hold = number(request, "hold") { Thread.sleep(forTimeInterval: min(1, max(0, hold))) }
            try finger(2, to)
        case "key":
            guard let name = request["name"] as? String, var (page, usage) = Self.keys[name] else {
                throw ControlError(message: "`key` needs \"name\": one of \(Self.keys.keys.sorted().joined(separator: ", ")).")
            }
            // An Apple TV's Home is its remote's TV button (0x60): Menu (0x40) is its Back.
            if name == "home" && device.family == "tv" { (page, usage) = (0x0C, 0x60) }
            // A Vision Pro has no lock button: its top button (what "lock" presses) takes a
            // photo or video, and here, with no cameras, opens a viewfinder on a test pattern.
            guard name != "lock" || device.family != "vision" else {
                throw ControlError(message: "Apple Vision Pro has no lock button: its top button takes photos, which needs the headset's cameras. Nothing was pressed. Use \"home\" (the Digital Crown) to go to the Home View.")
            }
            // count: pressed twice or three times, as quickly as a hand does (an Apple TV's TV
            // button twice: the app switcher); duration: held that long, in seconds (its TV
            // button held: Control Center).
            let count = Int(number(request, "count") ?? 1)
            guard (1...3).contains(count) else { throw ControlError(message: "`key` takes count 1, 2 (pressed twice) or 3.") }
            let held = min(10, max(0.06, number(request, "duration") ?? 0.06))
            try permit(device, "press the key \(name)" + (count > 1 ? " \(count) times" : held > 0.06 ? " and hold it" : ""), request, label: nil)
            show(device, ControlMark(text: "Key \(name)" + (count > 1 ? " ×\(count)" : held > 0.06 ? " (held)" : ""), from: nil, to: nil))
            watching = link.watch()
            // next_keyboard: Control-Space, which on iOS turns a connected keyboard to the next
            // of the device's keyboard languages.
            for i in 0..<count {
                if i > 0 { Thread.sleep(forTimeInterval: 0.12) }
                // A HomeView has no such button: its apps come up with a swipe from the bottom edge.
                if name == "home" && device.family == "home" {
                    try swipeHome()
                    continue
                }
                try chord(name == "next_keyboard" ? 0xE0 : nil, page: page, usage, held: held)
            }
        case "type":
            guard let string = request["text"] as? String, !string.isEmpty else { throw ControlError(message: "`type` needs \"text\".") }
            // Text a US keyboard has is typed key by key, as a connected keyboard would. Any
            // other (Chinese, accents, emoji), or all of it with "paste", goes in whole: iOS's
            // pasteboard gets it (idroid-installd, which also lets the app in front paste it
            // unasked), and Command-V pastes it. A Return at the end is pressed after it.
            let unknown = Set(string.filter { Self.characters[$0] == nil })
            // (Letters given to a pinyin keyboard become Chinese, or lose their spaces: pasted too.
            // Digits, as for a time wheel, which takes no paste, go as keys.)
            let words = string.contains { $0.isLetter || $0 == " " || $0 == "." }
            let pasting = !unknown.isEmpty || request["paste"] as? Bool == true
                || words && !["watch", "tv", "home"].contains(device.family) && composes(text(device, before))
            guard !pasting || !["watch", "tv", "home"].contains(device.family) else {
                throw ControlError(message: "On \(device.family == "tv" ? "Apple TV" : device.family == "home" ? "Apple HomeView" : "Apple Watch") `type` sends only the keys of a US keyboard, which has no \(unknown.sorted().map { "\"\($0)\"" }.joined(separator: ", ")). Nothing was typed.")
            }
            try permit(device, "type \(string.count) characters", request, label: nil)
            show(device, ControlMark(text: "Type" + quoted(string.replacingOccurrences(of: "\n", with: "\u{23CE}")), from: nil, to: nil))
            watching = link.watch()
            if pasting {
                var body = Substring(string)
                var returns = 0
                while body.last == "\n" { body.removeLast(); returns += 1 }
                if !body.isEmpty {
                    let result = try fetch(device, "api/paste", post: ["text": String(body)])["result"] as? String ?? ""
                    guard result.hasPrefix("ok") else {
                        throw ControlError(message: "The text could not be put on the device's pasteboard (\(result)). Nothing was typed.")
                    }
                    if result != "ok" { answer["note"] = "iOS may ask whether to allow the paste: look, and tap Allow Paste." }
                    try chord(0xE3, 0x19)  // Command-V
                    answer["pasted"] = true
                }
                for _ in 0..<returns {
                    Thread.sleep(forTimeInterval: 0.25)
                    try chord(nil, 0x28)
                }
            } else {
                for character in string {
                    let (usage, shift) = Self.characters[character]!
                    if shift { try key(link, page: 7, usage: 0xE1, down: true); Thread.sleep(forTimeInterval: 0.012) }
                    try key(link, page: 7, usage: usage, down: true)
                    Thread.sleep(forTimeInterval: 0.02)
                    try key(link, page: 7, usage: usage, down: false)
                    Thread.sleep(forTimeInterval: 0.012)
                    if shift { try key(link, page: 7, usage: 0xE1, down: false); Thread.sleep(forTimeInterval: 0.012) }
                }
            }
        case "rotate":
            let turns = ["portrait": 0, "left": 1, "right": -1]
            guard let to = request["to"] as? String, let turn = turns[to] else {
                throw ControlError(message: "`rotate` needs \"to\": portrait, left or right.")
            }
            try permit(device, "turn the device", request, label: nil)
            show(device, ControlMark(text: "Rotate \(to)", from: nil, to: nil))
            watching = link.watch()
            let turned = DispatchQueue.main.sync { MainActor.assumeIsolated { host?.controlTurn(device.id, to: turn) ?? false } }
            guard turned else { throw ControlError(message: "\(device.name) does not turn.") }
        case "hinge":
            // An iPhone Duo's hinge: shut on its outer screen, flat on its inner one, or
            // anywhere between ("angle", degrees: under 30 is shut). Half open, iOS stays
            // on the screen it was on.
            let named: [String: Double] = ["shut": 0, "half": 90, "flat": 180]
            let asked = (request["to"] as? String).flatMap { named[$0] }
                ?? number(request, "angle")
            guard let degrees = asked, (0...180).contains(degrees) else {
                throw ControlError(message: "`hinge` needs \"to\": shut, half or flat, or \"angle\": 0 to 180 degrees.")
            }
            try permit(device, "move the hinge", request, label: nil)
            show(device, ControlMark(text: degrees < 30 ? "Fold" : degrees >= 150 ? "Unfold" : "Hinge \(Int(degrees))°", from: nil, to: nil))
            watching = link.watch()
            let moved = DispatchQueue.main.sync { MainActor.assumeIsolated { host?.controlHinge(device.id, to: Float(degrees)) ?? false } }
            guard moved else { throw ControlError(message: "\(device.name) has no hinge: only an iPhone Duo folds.") }
        case "tilt":
            // How the phone is held: iOS's motion sensors say so until it is tilted again.
            let pitch = number(request, "pitch"), roll = number(request, "roll")
            guard pitch != nil || roll != nil, (-180...180).contains(pitch ?? 0), (-180...180).contains(roll ?? 0) else {
                throw ControlError(message: "`tilt` needs \"pitch\" (0 flat on its back, 90 upright; it starts at 15) or \"roll\" (positive: right edge down), or both: -180 to 180 degrees.")
            }
            try permit(device, "tilt the device", request, label: nil)
            show(device, ControlMark(text: "Tilt", from: nil, to: nil))
            watching = link.watch()
            let tilted = DispatchQueue.main.sync { MainActor.assumeIsolated { host?.controlTilt(device.id, pitch: pitch.map(Float.init), roll: roll.map(Float.init)) ?? false } }
            guard tilted else { throw ControlError(message: "\(device.name) is not running.") }
        case "crown":
            // An Apple Watch's or Vision Pro's Digital Crown, in notches: positive turns it up
            // (on a headset, more of an Environment).
            guard let steps = number(request, "steps"), steps == steps.rounded(), steps != 0, abs(steps) <= 100 else {
                throw ControlError(message: "`crown` needs \"steps\": notches to turn, -100 to 100 and not 0 (positive: up).")
            }
            try permit(device, "turn the Digital Crown", request, label: nil)
            show(device, ControlMark(text: steps > 0 ? "Crown up" : "Crown down", from: nil, to: nil))
            watching = link.watch()
            let turned = DispatchQueue.main.sync { MainActor.assumeIsolated { host?.controlCrown(device.id, steps: Int(steps)) } }
            guard let turned else { throw ControlError(message: "\(device.name) is not running.") }
            guard turned else { throw ControlError(message: "`crown` turns the Digital Crown of an Apple Watch or an Apple Vision Pro; \(device.name) has none.") }
            Thread.sleep(forTimeInterval: 0.05 * abs(steps))
        case "shake":
            try permit(device, "shake the device", request, label: nil)
            show(device, ControlMark(text: "Shake", from: nil, to: nil))
            watching = link.watch()
            let shaken = DispatchQueue.main.sync { MainActor.assumeIsolated { host?.controlShake(device.id) ?? false } }
            guard shaken else { throw ControlError(message: "\(device.name) is not running.") }
            Thread.sleep(forTimeInterval: MotionSensors.shakeSeconds)
        case "open":
            guard let bundle = request["bundle"] as? String, !bundle.isEmpty else { throw ControlError(message: "`open` needs \"bundle\" (`apps` lists them).") }
            // (Wallet has a name of its own on a watch.)
            guard !Self.blocked.contains(bundle == "com.apple.NanoPassbook" ? "com.apple.Passbook" : bundle) else {
                throw ControlError(message: "\(bundle) is an app the user keeps from agents. To use it, ask the user (Carryseed's Settings > Agents).")
            }
            try permit(device, "open \(bundle)", request, label: nil)
            show(device, ControlMark(text: "Open \(bundle)", from: nil, to: nil))
            // A HomeView asked for an app while another is in front only leaves that one, for its
            // clock. A swipe leaves it first (from the clock or the apps it goes to the other of
            // the two, and an app opens from either).
            if device.family == "home" {
                try swipeHome()
                Thread.sleep(forTimeInterval: 1)
            }
            watching = link.watch()
            if device.family == "watch" {
                _ = try fetch(device, "api/open", post: ["bundle": bundle])
            } else {
                try askOpen(device, bundle)
            }
            // A watch whose screen sleeps opens the app and stays dark: the crown's button wakes it.
            // (Not pressed first: on the watch face it goes to the apps, which takes the open's place.)
            if device.family == "watch", let (page, usage) = Self.keys["home"] {
                let end = ProcessInfo.processInfo.systemUptime + 2
                while link.current()?.id == before.id, ProcessInfo.processInfo.systemUptime < end { Thread.sleep(forTimeInterval: 0.05) }
                if link.current()?.id == before.id {
                    try chord(nil, page: page, usage)
                    Thread.sleep(forTimeInterval: 1.2)
                    _ = try fetch(device, "api/open", post: ["bundle": bundle])
                }
            }
        default:
            throw ControlError(message: "Unknown op \"\(op)\".")
        }

        // "settle": false: the caller follows the screen itself (spikes/skydive), so the answer comes
        // as soon as the action is made, with the frame it was made on.
        if request["settle"] as? Bool == false {
            answer["frame"] = before.id
            return answer
        }
        var (after, still) = link.settle(since: watching, first: op == "open" || op == "hinge" ? 3 : 1.2)
        // iOS may say it opened an app that is not in front then (seen right after an app's
        // install): what is in front tells, where the device says, and it is asked once more.
        if op == "open", let bundle = request["bundle"] as? String {
            func arrived(_ seconds: Double) -> Bool? {
                let end = ProcessInfo.processInfo.systemUptime + seconds
                while true {
                    guard let now = frontApp(device) else { return nil }
                    if now == bundle { return true }
                    guard ProcessInfo.processInfo.systemUptime < end else { return false }
                    Thread.sleep(forTimeInterval: 0.25)
                }
            }
            if arrived(1.5) == false {
                watching = link.watch()
                try askOpen(device, bundle)
                (after, still) = link.settle(since: watching, first: 3)
                if arrived(3) == false {
                    answer["note"] = "\(bundle) did not come to the front, asked twice: look with `screen`, and at `crash list` if it was there for a moment."
                }
            }
        }
        // On the Home Screen the name under an icon does not take a tap; the icon above it does.
        if op == "tap", let aimed, !(after.map { differ(before, $0) } ?? false), front == "" {
            let above = (aimed.box.midY - 3.2 * aimed.box.height) * Double(size.height)
            if above > 0, let p = try? panelPoint(aimed.box.midX * Double(size.width), above, size, turn: device.turn) {
                let watching = link.watch()
                show(device, ControlMark(text: "Tap the icon above" + quoted(aimed.text),
                                         from: CGPoint(x: aimed.box.midX, y: above / Double(size.height)), to: nil))
                try tap(p)
                (after, still) = link.settle(since: watching)
                answer["y"] = Int(above.rounded())
                answer["note"] = "The text did not take the tap, so the icon above it was tapped."
            }
        }
        if op == "rotate" || op == "hinge", let after {
            // The picture has another shape now, and so have its coordinates.
            let turn = devices().first { $0.id == device.id }?.turn ?? device.turn
            let size = Self.shown(after, turn: turn)
            answer["width"] = size.width
            answer["height"] = size.height
        }
        answer["frame"] = after?.id ?? before.id
        answer["changed"] = after.map { differ(before, $0) } ?? false
        answer["settled"] = still
        return answer
    }

    // Every action an agent takes, in the profile’s agent.log (typed text as its length).
    private func log(_ op: String, _ request: [String: Any], _ answer: [String: Any]) {
        var said = request
        said["op"] = nil
        if op.hasSuffix("type"), let text = said["text"] as? String { said["text"] = "(\(text.count) characters)" }
        if let risk = said["risk"] as? String { said["risk"] = String(risk.prefix(80)) }
        let result = answer["frame"].map { "frame \($0)" } ?? "\(answer["state"] ?? "done")"
        let line = "\(ISO8601DateFormatter().string(from: Date())) \(op) \(said) -> \(result)\n"
        let file = URL.homeDirectory.appendingPathComponent("Library/Logs/\(carryseedFolder)/agent.log")
        try? FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        if let handle = try? FileHandle(forWritingTo: file) {
            _ = try? handle.seekToEnd()
            try? handle.write(contentsOf: Data(line.utf8))
            try? handle.close()
        } else {
            try? Data(line.utf8).write(to: file)
        }
    }
}
