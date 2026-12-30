// SPDX-License-Identifier: GPL-3.0-or-later

import AppKit
import AVFoundation
import Carbon.HIToolbox
import CoreLocation
import Darwin
import IOKit.hidsystem
import QuartzCore
import struct SwiftUI.UnevenRoundedRectangle
import UniformTypeIdentifiers

// Little-endian wire values from kernel/hostlink.h.
private let frameMagic: UInt32 = 0x42464449   // IDFB
private let powerMagic: UInt32 = 0x57504449   // IDPW
private let sensorMagic: UInt32 = 0x52534449  // IDSR
private let touchMagic: UInt32 = 0x43544449   // IDTC
private let pointerMagic: UInt32 = 0x54504449 // IDPT
private let wheelMagic: UInt32 = 0x52434449   // IDCR
private let keyMagic: UInt32 = 0x594b4449     // IDKY
private let audioMagic: UInt32 = 0x55414449   // IDAU
private let volumeMagic: UInt32 = 0x4C564449  // IDVL
private let picturesMagic: UInt32 = 0x504E4449  // IDNP

func connectLoopback(_ port: UInt16) -> Int32? {
    let fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)
    guard fd >= 0 else { return nil }

    var enabled: Int32 = 1
    let optionSize = socklen_t(MemoryLayout<Int32>.size)
    guard setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, optionSize) == 0 else {
        close(fd)
        return nil
    }
    _ = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, optionSize)

    var address = sockaddr_in()
    address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    address.sin_family = sa_family_t(AF_INET)
    address.sin_port = port.bigEndian
    address.sin_addr.s_addr = in_addr_t(INADDR_LOOPBACK).bigEndian
    let result = withUnsafePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
            connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
        }
    }
    guard result == 0 else {
        close(fd)
        return nil
    }
    return fd
}

func readExactly(_ fd: Int32, into bytes: UnsafeMutableRawPointer, count: Int) -> Bool {
    var offset = 0
    while offset < count {
        let received = recv(fd, bytes + offset, count - offset, 0)
        if received < 0 && errno == EINTR { continue }
        guard received > 0 else { return false }
        offset += received
    }
    return true
}

private struct Header {
    let magic: UInt32
    let first: UInt32
    let second: UInt32
    let third: UInt32

    static func read(from fd: Int32) -> Header? {
        var words: (UInt32, UInt32, UInt32, UInt32) = (0, 0, 0, 0)
        guard withUnsafeMutableBytes(of: &words, {
            readExactly(fd, into: $0.baseAddress!, count: $0.count)
        }) else { return nil }
        return Header(magic: UInt32(littleEndian: words.0), first: UInt32(littleEndian: words.1),
                      second: UInt32(littleEndian: words.2), third: UInt32(littleEndian: words.3))
    }
}

func appendLE<T: FixedWidthInteger>(_ word: T, to packet: inout Data) {
    var little = word.littleEndian
    withUnsafeBytes(of: &little) { packet.append(contentsOf: $0) }
}

func inputRecord(_ magic: UInt32, _ a: UInt32, _ b: UInt32,
                 _ c: UInt32, _ d: UInt32) -> Data {
    var packet = Data(capacity: 20)
    for word in [magic, a, b, c, d] { appendLE(word, to: &packet) }
    return packet
}

// In the GPU mode gpu-host draws the screen into a Core Animation layer of its own; the window
// shows that layer through a CALayerHost (QuartzCore's, by the context's ID), with no copy, while
// it has the guest's picture ('IDLV' 1). Otherwise the panel link's image shows. The link is
// gpu/host/display_out_mac.mm's: 16-byte packets of four little-endian words.
private final class HostDisplay: @unchecked Sendable {
    /// Called on the main thread: the context to show (0: none) and its size, and whether it is live.
    var changed: ((UInt32, CGSize, Bool) -> Void)?
    /// Called on the main thread about once a second while pictures come: how many a second.
    var rate: ((Int) -> Void)?
    private let lock = NSLock()
    private var fd: Int32 = -1
    private var showing = false

    func start(display: HostDisplaySocket) {
        Thread.detachNewThread { [weak self] in
            Thread.current.name = "mac-panel.host-display"
            while let self {
                guard let path = display.path, let socket = connectUnix(path) else {
                    Thread.sleep(forTimeInterval: 0.5)
                    continue
                }
                lock.lock()
                fd = socket
                let show = showing
                lock.unlock()
                send(socket, show)
                var context: UInt32 = 0
                var size = CGSize.zero
                var words = [UInt32](repeating: 0, count: 4)
                while read(socket, &words) {
                    switch words[0] {
                    case 0x49444358:  // 'IDCX'
                        context = words[1]
                        size = CGSize(width: Int(words[2]), height: Int(words[3]))
                        post(context, size, false)
                    case 0x49444c56:  // 'IDLV'
                        post(context, size, words[1] != 0)
                    case 0x49444652:  // 'IDFR'
                        let fps = Int((Double(words[1]) * 1000 / Double(max(words[2], 1))).rounded())
                        DispatchQueue.main.async { self.rate?(fps) }
                    default: break
                    }
                }
                lock.lock()
                fd = -1
                lock.unlock()
                close(socket)
                post(0, .zero, false)
            }
        }
    }

    /// Whether the window is on screen: gpu-host draws only then.
    func setShowing(_ value: Bool) {
        lock.lock()
        showing = value
        let socket = fd
        lock.unlock()
        if socket >= 0 { send(socket, value) }
    }

    private func send(_ socket: Int32, _ value: Bool) {
        var words: [UInt32] = [0x49445348, value ? 1 : 0, 0, 0]  // 'IDSH'
        _ = words.withUnsafeMutableBytes { Darwin.send(socket, $0.baseAddress, $0.count, 0) }
    }

    private func read(_ socket: Int32, _ words: inout [UInt32]) -> Bool {
        words.withUnsafeMutableBytes { buffer in
            var got = 0
            while got < buffer.count {
                let n = recv(socket, buffer.baseAddress! + got, buffer.count - got, 0)
                if n <= 0 { return false }
                got += n
            }
            return true
        }
    }

    private func post(_ context: UInt32, _ size: CGSize, _ live: Bool) {
        DispatchQueue.main.async { self.changed?(context, size, live) }
    }
}

private final class PanelLink {
    struct Snapshot {
        var session: UInt64?
        var image: CGImage?
        var powered = true
    }

    // Assigned once before the first setVisible(true).
    var port: UInt16 = 0
    /// Called on the main thread when there is something new to take (takeSnapshot()): once for
    /// all that came since it was last called.
    var changed: (() -> Void)?
    let motion: MotionSensors
    init(heading: Int) { motion = MotionSensors(heading: heading) }
    private let queue = DispatchQueue(label: "mac-panel.display", qos: .userInitiated)
    private let lock = NSLock()
    private var visible = false
    private var visibilityEpoch: UInt64 = 0
    private var sessionCounter: UInt64 = 0
    private var socket: Int32?
    private var snapshot = Snapshot() { didSet { announce() } }
    private var announced = false  // a call of changed is on its way to the main thread
    private let colorSpace = CGColorSpace(name: CGColorSpace.sRGB)!

    func setVisible(_ value: Bool) {
        lock.lock()
        guard visible != value else {
            lock.unlock()
            return
        }
        visible = value
        visibilityEpoch &+= 1
        let epoch = visibilityEpoch
        if !value {
            // The reader owns close(). shutdown() wakes it without risking reuse of its fd.
            if let socket { shutdown(socket, SHUT_RDWR) }
            snapshot = Snapshot()
        }
        lock.unlock()
        if value { queue.async { self.run(epoch: epoch) } }
    }

    // With the lock held.
    private func announce() {
        guard !announced else { return }
        announced = true
        DispatchQueue.main.async { self.changed?() }
    }

    func takeSnapshot() -> Snapshot {
        lock.lock()
        defer { lock.unlock() }
        let current = snapshot
        announced = true  // dropping the image is nothing new
        snapshot.image = nil
        announced = false
        return current
    }

    /// Which pictures the link sends: every one, the one on the screen now first, or none of those
    /// gpu-host's layer shows (twelve megabytes each, whenever the screen stands still a moment).
    func takePictures(_ every: Bool, session: UInt64) -> Bool {
        send(inputRecord(picturesMagic, every ? 0 : 1, 0, 0, 0), session: session)
    }

    func send(_ packet: Data, session: UInt64) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        guard snapshot.session == session, let socket else { return false }
        let complete = packet.withUnsafeBytes { bytes in
            var offset = 0
            while offset < bytes.count {
                let sent = Darwin.send(socket, bytes.baseAddress! + offset, bytes.count - offset,
                                       MSG_DONTWAIT)
                if sent < 0 && errno == EINTR { continue }
                guard sent > 0 else { return false }
                offset += sent
            }
            return true
        }
        if !complete {
            // Closing a stalled stream also releases any touches owned by this connection.
            shutdown(socket, SHUT_RDWR)
            snapshot = Snapshot()
        }
        return complete
    }

    private func run(epoch: UInt64) {
        lock.lock()
        let active = visible && visibilityEpoch == epoch
        lock.unlock()
        guard active else { return }

        if let fd = connectLoopback(port) {
            lock.lock()
            if visible && visibilityEpoch == epoch {
                sessionCounter &+= 1
                let session = sessionCounter
                socket = fd
                snapshot = Snapshot(session: session)
                lock.unlock()

                readPanel(fd, session: session)
                motion.off()

                lock.lock()
                socket = nil
                snapshot = Snapshot()
            }
            lock.unlock()
            close(fd)
        }

        queue.asyncAfter(deadline: .now() + 1) { self.run(epoch: epoch) }
    }

    private func readPanel(_ fd: Int32, session: UInt64) {
        var firstFrame = true
        while let header = Header.read(from: fd) {
            switch header.magic {
            case frameMagic:
                guard let image = readImage(fd, width: Int(header.first), height: Int(header.second))
                else { return }
                lock.lock()
                if snapshot.session == session { snapshot.image = image }
                lock.unlock()
                if firstFrame {
                    fputs("Panel 127.0.0.1:\(port) received \(image.width)x\(image.height) (frame \(header.third))\n",
                          stderr)
                    firstFrame = false
                }
            case powerMagic:
                lock.lock()
                if snapshot.session == session {
                    snapshot.powered = header.first != 0
                }
                lock.unlock()
            case sensorMagic:
                motion.rate(sensor: header.first, intervalUs: header.second) { [weak self] packet in
                    _ = self?.send(packet, session: session)
                }
            default:
                return
            }
        }
    }

    private func readImage(_ fd: Int32, width: Int, height: Int) -> CGImage? {
        guard (1...16_384).contains(width), (1...16_384).contains(height),
              width * height <= 32 * 1024 * 1024 else { return nil }
        let rowBytes = width * 4
        let byteCount = rowBytes * height
        let pixels = UnsafeMutableRawPointer.allocate(byteCount: byteCount, alignment: 16)
        guard readExactly(fd, into: pixels, count: byteCount),
              let provider = CGDataProvider(dataInfo: nil, data: pixels, size: byteCount,
                                            releaseData: { _, data, _ in
                                                UnsafeMutableRawPointer(mutating: data).deallocate()
                                            }) else {
            pixels.deallocate()
            return nil
        }
        // The panel is opaque. Skip the alpha byte while using the wire order R, G, B, A.
        let bitmap = CGBitmapInfo.byteOrder32Big.union(
            CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipLast.rawValue))
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                       bytesPerRow: rowBytes, space: colorSpace, bitmapInfo: bitmap,
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }
}

// TCP has no chunk boundaries. Assemble 10 ms of whole PCM frames per queue slot.
private final class AudioBuffer {
    let samplesPerChunk: Int
    private let channels: Int
    private let chunkFrames: Int
    private let capacity = 10
    private let startThreshold = 7
    private let slots: UnsafeMutablePointer<Int16>
    private let current: UnsafeMutablePointer<Int16>
    private let lock = NSLock()
    private var head = 0
    private var count = 0
    private var primed = false
    private var offset: Int

    init(rate: Int, channels: Int) {
        self.channels = channels
        chunkFrames = rate / 100
        offset = chunkFrames
        samplesPerChunk = chunkFrames * channels
        slots = .allocate(capacity: samplesPerChunk * capacity)
        current = .allocate(capacity: samplesPerChunk)
    }

    deinit {
        slots.deallocate()
        current.deallocate()
    }

    func enqueue(_ samples: UnsafePointer<Int16>) {
        lock.lock()
        if count == capacity {
            head = (head + 1) % capacity
            count -= 1
        }
        let tail = (head + count) % capacity
        memcpy(slots + tail * samplesPerChunk, samples, samplesPerChunk * MemoryLayout<Int16>.stride)
        count += 1
        lock.unlock()
    }

    func render(frames: Int, into buffers: UnsafeMutablePointer<AudioBufferList>) -> Bool {
        let output = UnsafeMutableAudioBufferListPointer(buffers)
        for buffer in output {
            if let data = buffer.mData { memset(data, 0, Int(buffer.mDataByteSize)) }
        }

        var written = 0
        while written < frames {
            if offset == chunkFrames {
                guard lock.try() else { break }
                if count >= startThreshold { primed = true }
                let available = primed && count > 0
                if available {
                    memcpy(current, slots + head * samplesPerChunk,
                           samplesPerChunk * MemoryLayout<Int16>.stride)
                    head = (head + 1) % capacity
                    count -= 1
                    offset = 0
                } else {
                    primed = false
                }
                lock.unlock()
                if !available { break }
            }

            let length = min(frames - written, chunkFrames - offset)
            for channel in 0..<channels {
                guard let data = output[channel].mData?.assumingMemoryBound(to: Float.self) else {
                    continue
                }
                for index in 0..<length {
                    let sample = Int16(littleEndian: current[(offset + index) * channels + channel])
                    data[written + index] = Float(sample) / 32768
                }
            }
            written += length
            offset += length
        }
        return written == 0
    }
}

private final class AudioLink: @unchecked Sendable {
    private let port: UInt16
    private let volumePort: UInt16
    private let queue = DispatchQueue(label: "mac-panel.audio", qos: .userInitiated)
    private let volumeQueue = DispatchQueue(label: "mac-panel.volume", qos: .userInitiated)
    // iOS's volume (0..1) and the engine playing now, which it sets the level of.
    private let lock = NSLock()
    private var volume: Float = 1
    private var engine: AVAudioEngine?
    // Each change of iOS's volume after the first record of a connection (which says what it is).
    var changed: (@Sendable (Float) -> Void)?

    init(port: UInt16, volumePort: UInt16) {
        self.port = port
        self.volumePort = volumePort
    }

    func start() {
        queue.async { self.run() }
        volumeQueue.async { self.followVolume() }
    }

    // ikernel's volume link: 8-byte records, u32 'IDVL' and f32 0..1, the latest one first and
    // one each time iOS's volume changes (its buttons, Control Center). iOS's speaker sends its
    // sound at full scale, as a phone's does to its amplifier; the level is applied here.
    private func followVolume() {
        if let fd = connectLoopback(volumePort) {
            var record = [UInt8](repeating: 0, count: 8)
            var first = true
            while readExactly(fd, into: &record, count: 8) {
                let magic = UInt32(record[0]) | UInt32(record[1]) << 8 | UInt32(record[2]) << 16 | UInt32(record[3]) << 24
                let bits = UInt32(record[4]) | UInt32(record[5]) << 8 | UInt32(record[6]) << 16 | UInt32(record[7]) << 24
                let level = Float(bitPattern: bits)
                guard magic == volumeMagic, level.isFinite else { break }
                let clamped = min(max(level, 0), 1)
                setVolume(clamped)
                if !first { changed?(clamped) }
                first = false
            }
            close(fd)
        }
        volumeQueue.asyncAfter(deadline: .now() + 1) { [weak self] in self?.followVolume() }
    }

    private func setVolume(_ level: Float) {
        lock.lock()
        volume = level
        let engine = self.engine
        lock.unlock()
        engine?.mainMixerNode.outputVolume = level
    }

    private func run() {
        if let fd = connectLoopback(port) {
            play(fd)
            close(fd)
        }
        queue.asyncAfter(deadline: .now() + 1) { [weak self] in self?.run() }
    }

    private func play(_ fd: Int32) {
        // The guest speaker exports signed 16-bit interleaved PCM.
        guard let header = Header.read(from: fd), header.magic == audioMagic, header.third == 16,
              (8_000...192_000).contains(header.first), (1...2).contains(header.second),
              let format = AVAudioFormat(standardFormatWithSampleRate: Double(header.first),
                                         channels: AVAudioChannelCount(header.second)) else { return }

        let buffer = AudioBuffer(rate: Int(header.first), channels: Int(header.second))
        let engine = AVAudioEngine()
        // Says once that the output device's own render thread pulled sound, not silence:
        // from there it is the Mac's mixer and speaker.
        final class Once: @unchecked Sendable { var said = false }
        let once = Once()
        let source = AVAudioSourceNode(format: format) { silence, _, frames, output in
            let quiet = buffer.render(frames: Int(frames), into: output)
            silence.pointee = ObjCBool(quiet)
            if !quiet, !once.said, UnsafeMutableAudioBufferListPointer(output).contains(where: { b in
                guard let data = b.mData else { return false }
                let bytes = UnsafeRawBufferPointer(start: data, count: Int(b.mDataByteSize))
                return bytes.contains { $0 != 0 }
            }) {
                once.said = true
                DispatchQueue.global().async {
                    fputs("Audio output: the output device is pulling sound (\(frames) frames a cycle)\n", stderr)
                }
            }
            return noErr
        }
        engine.attach(source)
        do {
            #if compiler(>=6.4)
            if #available(macOS 27.0, *) {
                try engine.connectNode(source, to: engine.mainMixerNode, format: format)
            } else {
                engine.connect(source, to: engine.mainMixerNode, format: format)
            }
            #else
            engine.connect(source, to: engine.mainMixerNode, format: format)
            #endif
        } catch {
            fputs("Audio output could not start: \(error)\n", stderr)
            return
        }
        lock.lock()
        self.engine = engine
        engine.mainMixerNode.outputVolume = volume
        lock.unlock()
        defer {
            lock.lock()
            self.engine = nil
            lock.unlock()
            engine.stop()
        }

        let samples = UnsafeMutablePointer<Int16>.allocate(capacity: buffer.samplesPerChunk)
        defer { samples.deallocate() }
        let count = buffer.samplesPerChunk * MemoryLayout<Int16>.stride
        // The Mac's output runs only while there is sound: it starts at the first chunk that is
        // not silence and pauses after two seconds of silence or of nothing at all (iOS sends
        // nothing between its StopIO and the next StartIO), so a quiet device keeps no audio
        // thread of the Mac's busy.
        let quietLimit: UInt64 = 2_000_000_000
        var running = false
        var heard = false
        var lastSound = DispatchTime.now().uptimeNanoseconds
        while true {
            if running {
                var ready = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
                let r = poll(&ready, 1, Int32(quietLimit / 1_000_000))
                if r < 0 && errno == EINTR { continue }
                if r == 0 {
                    engine.pause()
                    running = false
                    continue
                }
            }
            guard readExactly(fd, into: samples, count: count) else { break }
            let now = DispatchTime.now().uptimeNanoseconds
            if (0..<buffer.samplesPerChunk).contains(where: { samples[$0] != 0 }) {
                lastSound = now
                if !running {
                    do {
                        try engine.start()
                        running = true
                    } catch {
                        fputs("Audio output could not start: \(error)\n", stderr)
                        return
                    }
                }
                if !heard {
                    fputs("Audio 127.0.0.1:\(port) playing \(header.first) Hz, \(header.second) channels\n", stderr)
                    heard = true
                }
            }
            guard running else { continue }
            buffer.enqueue(samples)
            if now - lastSound >= quietLimit {
                engine.pause()
                running = false
            }
        }
    }
}

@MainActor
// AppKit can skip responder keyUp delivery while Command is held.
private final class PanelWindow: NSWindow {
    override func sendEvent(_ event: NSEvent) {
        if event.type == .keyUp, event.modifierFlags.contains(.command),
           let panel = firstResponder as? PanelView {
            panel.keyUp(with: event)
            return
        }
        super.sendEvent(event)
    }
}

@MainActor
private func appIcon(size: CGFloat = 96) -> NSImageView {
    let icon = NSImageView(image: NSApp.applicationIconImage)
    icon.imageScaling = .scaleProportionallyUpOrDown
    icon.setAccessibilityLabel("Carryseed")
    icon.widthAnchor.constraint(equalToConstant: size).isActive = true
    icon.heightAnchor.constraint(equalToConstant: size).isActive = true
    return icon
}

@MainActor
private func column(_ views: [NSView], spacing: CGFloat = 12) -> NSStackView {
    let stack = NSStackView(views: views)
    stack.orientation = .vertical
    stack.alignment = .centerX
    stack.spacing = spacing
    stack.translatesAutoresizingMaskIntoConstraints = false
    return stack
}

// Status overlays leave the entire display available for touch and scroll events.
// iOS's volume as its buttons or Control Center change it, beside the volume buttons. iOS's
// own indicator is drawn with effects the CPU renderer does not have, so it does not show.
private final class VolumeIndicator: NSView {
    private let fill = CALayer()
    private let track = CALayer()
    private let icon = NSImageView()
    private var hideWork: DispatchWorkItem?

    init() {
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.backgroundColor = NSColor(white: 0.08, alpha: 0.82).cgColor
        layer?.cornerRadius = 17
        layer?.cornerCurve = .continuous
        track.backgroundColor = NSColor(white: 1, alpha: 0.22).cgColor
        track.cornerRadius = 4
        fill.backgroundColor = NSColor.white.cgColor
        fill.cornerRadius = 4
        layer?.addSublayer(track)
        track.addSublayer(fill)
        icon.translatesAutoresizingMaskIntoConstraints = false
        icon.contentTintColor = .white
        addSubview(icon)
        NSLayoutConstraint.activate([
            widthAnchor.constraint(equalToConstant: 34),
            heightAnchor.constraint(equalToConstant: 150),
            icon.centerXAnchor.constraint(equalTo: centerXAnchor),
            icon.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -10),
        ])
        alphaValue = 0
        isHidden = true
    }

    required init?(coder: NSCoder) { nil }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    func show(_ level: Float) {
        let symbol = level == 0 ? "speaker.slash.fill" : level < 0.34 ? "speaker.wave.1.fill"
            : level < 0.67 ? "speaker.wave.2.fill" : "speaker.wave.3.fill"
        icon.image = NSImage(systemSymbolName: symbol, accessibilityDescription: "Volume")?
            .withSymbolConfiguration(.init(pointSize: 12, weight: .semibold))
        setAccessibilityValue("\(Int((level * 100).rounded())) %")
        CATransaction.begin()
        CATransaction.setAnimationDuration(0.12)
        let bar = CGRect(x: 13, y: 34, width: 8, height: bounds.height - 46)
        track.frame = bar
        fill.frame = CGRect(x: 0, y: 0, width: bar.width, height: bar.height * CGFloat(level))
        CATransaction.commit()
        isHidden = false
        NSAnimationContext.runAnimationGroup { $0.duration = 0.15; animator().alphaValue = 1 }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            NSAnimationContext.runAnimationGroup({ $0.duration = 0.3; self.animator().alphaValue = 0 },
                                                completionHandler: { [weak self] in
                                                    if self?.alphaValue == 0 { self?.isHidden = true }
                                                })
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.6, execute: work)
    }
}

private final class Banner: NSView {
    let label = NSTextField(wrappingLabelWithString: "")
    private var hideTask: Task<Void, Never>?

    init(_ text: String = "", fillsPanel: Bool = false) {
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.backgroundColor = NSColor(white: 0.1, alpha: 0.94).cgColor
        layer?.cornerRadius = 10
        label.textColor = .white
        label.font = .systemFont(ofSize: 13, weight: .medium)
        label.alignment = .center
        label.maximumNumberOfLines = 5
        label.stringValue = text
        label.translatesAutoresizingMaskIntoConstraints = false
        addSubview(label)
        NSLayoutConstraint.activate([
            label.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 12),
            label.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -12),
            label.centerYAnchor.constraint(equalTo: centerYAnchor),
        ])
        if !fillsPanel {
            heightAnchor.constraint(equalTo: label.heightAnchor, constant: 14).isActive = true
        }
        isHidden = true
    }

    required init?(coder: NSCoder) { nil }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    func showTemporarily(_ message: String) {
        hideTask?.cancel()
        label.stringValue = message
        isHidden = false
        hideTask = Task { [weak self] in
            try? await Task.sleep(nanoseconds: 3_000_000_000)
            if !Task.isCancelled { self?.isHidden = true }
        }
    }
}

// What an agent is doing on the device (ControlService), over the top of the screen while it
// works, with the button that stops agents; while they are stopped it stays, and lets them go on.
private final class AgentBar: NSView {
    private let label = NSTextField(labelWithString: "")
    private let button = NSButton(title: "Stop", target: nil, action: nil)
    private var hide: DispatchWorkItem?
    private var stopped = false
    var toggle: (() -> Void)?

    init() {
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.backgroundColor = NSColor(white: 0.1, alpha: 0.94).cgColor
        layer?.cornerRadius = 10
        layer?.borderColor = NSColor.white.withAlphaComponent(0.35).cgColor
        layer?.borderWidth = 1
        label.textColor = .white
        label.font = .systemFont(ofSize: 12, weight: .medium)
        label.lineBreakMode = .byTruncatingTail
        label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        button.bezelStyle = .rounded
        button.controlSize = .small
        button.target = self
        button.action = #selector(pressed)
        let row = NSStackView(views: [label, button])
        row.spacing = 8
        row.translatesAutoresizingMaskIntoConstraints = false
        addSubview(row)
        NSLayoutConstraint.activate([
            row.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 10),
            row.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -8),
            row.topAnchor.constraint(equalTo: topAnchor, constant: 5),
            row.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -5),
        ])
        setAccessibilityLabel("Agent")
        isHidden = true
    }

    required init?(coder: NSCoder) { nil }

    @objc private func pressed() { toggle?() }

    func show(_ text: String) {
        guard !stopped else { return }
        label.stringValue = "Agent: " + text
        button.title = "Stop"
        isHidden = false
        hide?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, !self.stopped else { return }
            self.isHidden = true
        }
        hide = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 6, execute: work)
    }

    func setStopped(_ value: Bool) {
        stopped = value
        hide?.cancel()
        label.stringValue = "Agents are stopped"
        button.title = "Resume"
        layer?.borderColor = (value ? NSColor.systemOrange : NSColor.white.withAlphaComponent(0.35)).cgColor
        layer?.borderWidth = value ? 1.5 : 1
        isHidden = !value
    }

    // Only the button takes clicks: the rest of the bar lets them through to the screen.
    override func hitTest(_ point: NSPoint) -> NSView? {
        guard !isHidden, let inside = superview.map({ convert(point, from: $0) }) else { return nil }
        let frame = button.convert(button.bounds, to: self)
        return frame.contains(inside) ? button : nil
    }
}

private final class SetupView: NSView {
    private struct Status: Decodable {
        let stage: String
        let firstRun: Bool?
        let done: Int64?
        let total: Int64?
    }

    private enum State: Equatable {
        case ready, starting, stopping, setup(Int), unresponsive
    }
    private var start: (() -> Void)?

    private let progress = NSProgressIndicator()
    private let amount = NSTextField(labelWithString: "")
    private var state: State?
    private var polling: Task<Void, Never>?
    private var pollingURL: URL?
    private var content: NSStackView?
    private weak var liveFade: CALayer?
    private let startingLight = CAGradientLayer()
    /// Where the ready page's top lies, from this view's top: every later page puts its seed and
    /// name there too, so they stay put as Start iOS turns the page into the progress.
    private var headerTop: CGFloat?
    /// The least room above the seed. Where the page is taller than the window centring would
    /// put the seed under the toolbar, and the progress pages after it, which keep the ready
    /// page's top, would put it there too.
    private let minimumTop: CGFloat = 20

    private let vm: GuestVM
    private let seed = SeedView(size: 128)

    var usesStartupTransition: Bool {
        let model = vm.device.model
        return !model.hasHinge && (model.family == .phone || model.family == .pad)
    }

    private var animatesStartup: Bool {
        usesStartupTransition && !NSWorkspace.shared.accessibilityDisplayShouldReduceMotion
    }

    init(vm: GuestVM) {
        self.vm = vm
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        isHidden = true
        progress.isIndeterminate = false
        progress.controlSize = .small
        progress.maxValue = 1
        progress.setAccessibilityLabel("Firmware download")
        amount.font = .monospacedDigitSystemFont(ofSize: 11, weight: .regular)
        amount.textColor = .secondaryLabelColor
        if usesStartupTransition {
            wantsLayer = true
            startingLight.type = .radial
            startingLight.colors = [NSColor(red: 0.38, green: 0.43, blue: 0.69, alpha: 0.28).cgColor,
                                    NSColor.clear.cgColor]
            startingLight.startPoint = CGPoint(x: 0.84, y: 0.31)
            startingLight.endPoint = CGPoint(x: 1.31, y: 0.88)
            startingLight.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
            startingLight.isHidden = true
            layer?.insertSublayer(startingLight, at: 0)
        }
    }

    required init?(coder: NSCoder) { nil }

    override func draw(_ dirtyRect: NSRect) {
        if usesStartupTransition && state == .starting {
            let colors = [
                NSColor(red: 0.11, green: 0.12, blue: 0.20, alpha: 1),
                NSColor(red: 0.07, green: 0.075, blue: 0.13, alpha: 1),
                NSColor(red: 0.15, green: 0.17, blue: 0.29, alpha: 1),
            ]
            NSGradient(colors: colors)?.draw(in: bounds, angle: -48)
            return
        }
        NSColor.windowBackgroundColor.setFill()
        dirtyRect.fill()
    }

    override func layout() {
        super.layout()
        guard state == .ready, let content else { return }
        headerTop = max(minimumTop, bounds.height - content.frame.maxY)
    }

    // The page before iOS is started: this device and a Start iOS button (the devices are
    // chosen in the home window). Carryseed does not start the VM by itself; pressing it turns
    // the page into the setup's progress.
    func showReady(_ start: @escaping () -> Void) {
        self.start = start
        polling?.cancel()
        polling = nil
        pollingURL = nil
        cancelLiveFade()
        isHidden = false
        render(.ready)
    }

    @objc private func pressedStart() { start?() }

    func show(_ visible: Bool, fadeAbove liveLayer: CALayer? = nil) {
        if !visible {
            guard !isHidden else {
                if liveLayer == nil { cancelLiveFade() }
                return
            }
            if let liveLayer { fadeToLive(above: liveLayer) }
            isHidden = true
            polling?.cancel()
            polling = nil
            pollingURL = nil
            startingLight.removeAllAnimations()
            content?.removeFromSuperview()
            content = nil
            state = nil
            return
        }
        cancelLiveFade()
        if isHidden || state == .ready || state == .stopping || vm.state == "Stopping" || vm.failure != nil {
            isHidden = false
            // Until Linux answers, show what is known about this start.
            render(vm.failure == nil ? .starting : .setup(-1))
        }
        let url = vm.webPanelURL?.appendingPathComponent("api/setup")
        guard url != pollingURL else { return }
        polling?.cancel()
        polling = nil
        pollingURL = url
        guard let url else { return }
        let request = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 1)
        polling = Task { [weak self] in
            let clock = ContinuousClock()
            var lastSuccess = clock.now
            while !Task.isCancelled && self != nil {
                let next = clock.now + .seconds(1)
                let result = try? await URLSession.shared.data(for: request)
                guard !Task.isCancelled else { return }
                if let (data, response) = result, (response as? HTTPURLResponse)?.statusCode == 200,
                   let status = try? JSONDecoder().decode(Status.self, from: data) {
                    lastSuccess = clock.now
                    self?.update(status)
                } else if clock.now - lastSuccess > .seconds(45) {
                    self?.render(.unresponsive)
                } else if self?.vm.failure != nil {
                    self?.render(.setup(-1))
                }
                try? await clock.sleep(until: next)
            }
        }
    }

    private func cancelLiveFade() {
        liveFade?.removeFromSuperlayer()
        liveFade = nil
    }

    private func fadeToLive(above liveLayer: CALayer) {
        guard animatesStartup, state != .ready, state != .stopping, window?.inLiveResize == false,
              let parent = liveLayer.superlayer, let superview, !bounds.isEmpty,
              let bitmap = bitmapImageRepForCachingDisplay(in: bounds) else { return }
        cacheDisplay(in: bounds, to: bitmap)
        guard let image = bitmap.cgImage else { return }
        cancelLiveFade()
        // Only this image fades. The real setup view is hidden immediately so the display
        // already takes clicks, key equivalents and accessibility focus.
        let overlay = CALayer()
        overlay.frame = convert(bounds, to: superview)
        overlay.contents = image
        overlay.cornerRadius = layer?.cornerRadius ?? 0
        overlay.cornerCurve = .continuous
        overlay.masksToBounds = true
        overlay.opacity = 0
        let fade = CABasicAnimation(keyPath: "opacity")
        fade.fromValue = 1
        fade.toValue = 0
        fade.duration = 0.27
        fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
        CATransaction.begin()
        CATransaction.setCompletionBlock { [weak overlay] in overlay?.removeFromSuperlayer() }
        parent.insertSublayer(overlay, above: liveLayer)
        overlay.add(fade, forKey: "setupFade")
        liveFade = overlay
        CATransaction.commit()
    }

    private func update(_ status: Status) {
        let step = ["download", "prepare", "boot"].firstIndex(of: status.stage) ?? 2
        // Past its install: the VM has the file open still, and reads no more of it.
        // (firstRun is missing until the VM has said anything of its setup.)
        if status.stage == "boot", status.firstRun != nil, vm.device.hasFirmwareFile { vm.device.removeFirmwareFile() }
        guard step < 2 || status.firstRun == true else {
            render(.starting)
            return
        }
        render(.setup(step))
        guard step == 0 else { return }
        if let total = status.total, total > 0, let done = status.done {
            let formatter = ByteCountFormatter()
            formatter.countStyle = .decimal
            progress.doubleValue = Double(done) / Double(total)
            amount.stringValue = "\(formatter.string(fromByteCount: done)) of \(formatter.string(fromByteCount: total))"
        } else {
            progress.doubleValue = 0
            amount.stringValue = "Checking firmware…"
        }
    }

    // Keep setup progress and errors in place. A regular boot has its own brief title page.
    private func render(_ newState: State) {
        // While Linux shuts down (quitting, or Restart iOS) the screen goes too: say so, not
        // "Starting iOS…".
        let newState = newState != .ready && vm.state == "Stopping" ? .stopping : newState
        guard state != newState else { return }
        let startingPage = usesStartupTransition && newState == .starting
        let transitionFromReady = startingPage && state == .ready && animatesStartup
        if transitionFromReady {
            let fade = CATransition()
            fade.type = .fade
            fade.duration = 0.22
            fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            layer?.add(fade, forKey: "startPage")
        } else {
            layer?.removeAnimation(forKey: "startPage")
        }
        state = newState
        if usesStartupTransition {
            needsDisplay = true
            startingLight.removeAllAnimations()
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            startingLight.frame = bounds
            startingLight.isHidden = !startingPage
            startingLight.opacity = animatesStartup ? 0 : 0.5
            CATransaction.commit()
            if startingPage && animatesStartup {
                let light = CAKeyframeAnimation(keyPath: "opacity")
                light.values = [0, 0.75, 0]
                light.keyTimes = [0, 0.45, 1]
                light.duration = 2.2
                light.calculationMode = .cubic
                startingLight.add(light, forKey: "startupLight")
            }
        }
        if newState != .ready { seed.plant() }  // Start iOS: the seed sprouts
        let focusMovesToDisplay = startingPage && (window?.firstResponder as? NSView).map {
            content.map($0.isDescendant(of:)) ?? false
        } == true
        content?.removeFromSuperview()
        if focusMovesToDisplay { window?.makeFirstResponder(superview) }
        let watch = vm.device.model.family == .watch
        let stack = column(watch || startingPage ? [] : [seed], spacing: startingPage ? 6 : watch ? 10 : 16)
        content = stack
        addSubview(stack)
        let preferred = stack.widthAnchor.constraint(equalTo: widthAnchor, constant: -40)
        // Below what keeps a window its size (windowSizeStayPut): a window made wider than
        // the column's most while this page shows (an iPhone Duo starting unfolded) is not
        // pulled back to it.
        preferred.priority = .defaultLow
        let place = !watch && !startingPage && newState != .ready && headerTop != nil
            ? stack.topAnchor.constraint(equalTo: topAnchor, constant: headerTop!)
            : stack.centerYAnchor.constraint(equalTo: centerYAnchor)
        place.priority = .defaultHigh
        NSLayoutConstraint.activate([
            stack.centerXAnchor.constraint(equalTo: centerXAnchor),
            place,
            stack.topAnchor.constraint(greaterThanOrEqualTo: topAnchor, constant: minimumTop),
            stack.widthAnchor.constraint(lessThanOrEqualToConstant: 360),
            stack.widthAnchor.constraint(lessThanOrEqualTo: widthAnchor, constant: -40),
            preferred,
        ])

        func add(_ view: NSView) {
            stack.addArrangedSubview(view)
            view.widthAnchor.constraint(equalTo: stack.widthAnchor).isActive = true
        }
        func label(_ text: String, size: CGFloat, weight: NSFont.Weight = .regular,
                   color: NSColor = .labelColor) -> NSTextField {
            let label = NSTextField(wrappingLabelWithString: text)
            label.font = .systemFont(ofSize: size, weight: weight)
            label.textColor = color
            label.alignment = .center
            return label
        }

        if startingPage {
            add(label("Starting \(vm.device.model.os)…", size: 15, weight: .medium,
                      color: NSColor(red: 0.72, green: 0.75, blue: 0.85, alpha: 1)))
            add(label(vm.device.name, size: 30, weight: .bold, color: .white))
            return
        }

        if watch {
            switch newState {
            case .ready:
                add(label(vm.device.model.subtitle, size: 14, weight: .semibold))
                if let reason = vm.device.model.unavailable {
                    add(label(reason, size: 12, color: .secondaryLabelColor))
                    return
                }
                let button = NSButton(title: "Start watchOS", target: self, action: #selector(pressedStart))
                button.keyEquivalent = "\r"
                stack.addArrangedSubview(button)
                if !vm.device.installed {
                    add(label(vm.device.firstStart, size: 12, color: .secondaryLabelColor))
                }
            case .starting, .stopping:
                stack.addArrangedSubview(spinner())
                add(label(newState == .starting ? "Starting watchOS…" : "Stopping watchOS…", size: 14))
            case .setup(let step):
                if let error = vm.failure {
                    add(label(error, size: 12))
                    stack.addArrangedSubview(NSButton(title: "Restart", target: vm, action: #selector(GuestVM.restart)))
                } else if step == 0 {
                    add(label("Downloading watchOS…", size: 14))
                    add(progress)
                    add(amount)
                } else {
                    stack.addArrangedSubview(spinner())
                    add(label(step < 0 ? "Starting Linux…" : step == 1 ? "Preparing watchOS…" : "Starting watchOS…", size: 14))
                }
            case .unresponsive:
                add(label("Waiting for Linux to respond…", size: 14))
            }
            return
        }

        let os = vm.device.model.os
        let name = label(vm.device.name, size: 30, weight: .bold)
        add(name)
        let line = label(vm.device.model.subtitle, size: 15, color: .secondaryLabelColor)
        add(line)
        stack.setCustomSpacing(18, after: seed)
        stack.setCustomSpacing(6, after: name)
        stack.setCustomSpacing(44, after: line)

        switch newState {
        case .ready:
            // A model this Mac cannot run (Models.swift): why, in place of the Start button.
            if let reason = vm.device.model.unavailable {
                let heading = NSStackView(views: [
                    symbol("exclamationmark.triangle.fill", size: 15, color: .systemOrange),
                    label("Not available on this Mac", size: 15, weight: .semibold),
                ])
                heading.spacing = 8
                stack.addArrangedSubview(heading)
                add(label(reason, size: 12, color: .secondaryLabelColor))
                return
            }
            let button = NSButton(title: "Start \(os)", target: self, action: #selector(pressedStart))
            button.bezelStyle = .push
            button.controlSize = .extraLarge
            button.bezelColor = .controlAccentColor
            button.font = .systemFont(ofSize: 15, weight: .semibold)
            button.image = NSImage(systemSymbolName: "play.fill", accessibilityDescription: nil)
            button.imagePosition = .imageLeading
            button.imageHugsTitle = true
            button.keyEquivalent = "\r"
            add(button)
            button.heightAnchor.constraint(equalToConstant: 44).isActive = true
            stack.setCustomSpacing(16, after: button)
            if !vm.device.installed {
                add(label(vm.device.firstStart + " Later starts take seconds.", size: 12,
                          color: .secondaryLabelColor))
            }
        case .starting, .stopping:
            let text = newState == .stopping ? "Stopping \(os)…" : "Starting \(os)…"
            let row = NSStackView(views: [spinner(), label(text, size: 15, weight: .semibold)])
            row.spacing = 8
            stack.addArrangedSubview(row)
        case .setup, .unresponsive:
            let step: Int
            if case .setup(let current) = newState { step = current } else { step = -1 }
            let error = newState == .unresponsive ? "Linux hasn’t answered for 45 seconds. Carryseed will keep trying."
                : vm.failure
            let heading = NSStackView(views: [
                error == nil ? spinner() : symbol("exclamationmark.triangle.fill", size: 15, color: .systemOrange),
                label(error == nil ? "Setting up \(os)…" : "Linux unavailable", size: 15, weight: .semibold),
            ])
            heading.spacing = 8
            stack.addArrangedSubview(heading)
            let steps = column([], spacing: 10)
            steps.alignment = .leading
            add(steps)
            let labels = ["Start Linux", vm.device.hasFirmwareFile ? "Read the firmware file" : "Download \(os) firmware from Apple", "Prepare \(os)", "First boot"]
            for (offset, text) in labels.enumerated() {
                let index = offset - 1
                let failed = index == -1 && error != nil
                let done = step > index
                let icon = symbol(done ? "checkmark.circle.fill" : "circle", size: 15,
                                  color: done ? .systemGreen : .tertiaryLabelColor)
                icon.setAccessibilityLabel(done ? "Completed" : "Pending")
                let mark: NSView = failed ? symbol("xmark.circle.fill", size: 15, color: .systemRed)
                    : step == index ? spinner() : icon
                if failed { mark.setAccessibilityLabel("Failed") }
                mark.widthAnchor.constraint(equalToConstant: 16).isActive = true
                let text = NSTextField(wrappingLabelWithString: text)
                text.font = .systemFont(ofSize: 13, weight: step == index ? .semibold : .regular)
                text.textColor = step < index ? .secondaryLabelColor : .labelColor
                let row = NSStackView(views: [mark, text])
                row.spacing = 8
                steps.addArrangedSubview(row)
                row.widthAnchor.constraint(lessThanOrEqualTo: steps.widthAnchor).isActive = true
                if index == 0 && step == 0 {
                    let details = column([progress, amount], spacing: 4)
                    details.alignment = .leading
                    details.edgeInsets.left = 24
                    steps.addArrangedSubview(details)
                    details.widthAnchor.constraint(equalTo: steps.widthAnchor).isActive = true
                    progress.widthAnchor.constraint(equalTo: details.widthAnchor, constant: -24).isActive = true
                }
            }
            if let error {
                add(label(error, size: 12, color: .secondaryLabelColor))
                stack.addArrangedSubview(NSStackView(views: [
                    NSButton(title: "Restart", target: vm, action: #selector(GuestVM.restart)),
                    NSButton(title: "Show Log", target: vm, action: #selector(GuestVM.showLog)),
                ]))
                return
            }
            add(label((vm.device.hasFirmwareFile ? "The first start installs from the firmware file you chose and" : "The first start downloads about \(vm.device.model.download.downloadGB) GB and") + " takes a while. Later starts take seconds.",
                      size: 12, color: .secondaryLabelColor))
        }
    }

    private func spinner() -> NSProgressIndicator {
        let indicator = NSProgressIndicator()
        indicator.style = .spinning
        indicator.controlSize = .small
        indicator.sizeToFit()
        indicator.setAccessibilityLabel("In progress")
        indicator.startAnimation(nil)
        return indicator
    }

    private func symbol(_ name: String, size: CGFloat, color: NSColor) -> NSImageView {
        let view = NSImageView()
        view.image = NSImage(systemSymbolName: name, accessibilityDescription: nil)
        view.symbolConfiguration = .init(pointSize: size, weight: .regular)
        view.contentTintColor = color
        return view
    }
}

// An iPhone Duo's hinge under the toolbar's button: a slider from shut to flat, which holds
// at its three stops, and a button for each of them. `changed` is told the angle, and whether
// to sweep there (a button) or be there (the slider, whose steps are the sweep).
/// A popover's content with room around it: the popover takes its size from this view, and
/// a stack view's own insets did not keep the controls off the popover's round edges.
private func padded(_ content: NSView) -> NSView {
    let box = NSView()
    content.translatesAutoresizingMaskIntoConstraints = false
    box.addSubview(content)
    NSLayoutConstraint.activate([
        content.leadingAnchor.constraint(equalTo: box.leadingAnchor, constant: 22),
        content.trailingAnchor.constraint(equalTo: box.trailingAnchor, constant: -22),
        content.topAnchor.constraint(equalTo: box.topAnchor, constant: 18),
        content.bottomAnchor.constraint(equalTo: box.bottomAnchor, constant: -18),
    ])
    return box
}

private final class HingeControl: NSViewController {
    var changed: ((Float, Bool) -> Void)?
    private let slider = NSSlider(value: 0, minValue: 0, maxValue: 180, target: nil, action: nil)
    private let label = NSTextField(labelWithString: "")
    private var degrees: Float
    private static let stops: [(title: String, degrees: Float)] = [("Shut", 0), ("Half Open", DeviceController.hingeHalf), ("Flat", 180)]

    init(degrees: Float) {
        self.degrees = degrees
        super.init(nibName: nil, bundle: nil)
    }

    required init?(coder: NSCoder) { nil }

    override func loadView() {
        slider.numberOfTickMarks = 3
        slider.target = self
        slider.action = #selector(slid(_:))
        slider.isContinuous = true
        slider.setAccessibilityLabel("Hinge angle")
        slider.widthAnchor.constraint(equalToConstant: 240).isActive = true
        label.font = .monospacedDigitSystemFont(ofSize: NSFont.smallSystemFontSize, weight: .regular)
        label.textColor = .secondaryLabelColor
        label.alignment = .center
        let buttons = NSStackView(views: Self.stops.enumerated().map { index, stop in
            let button = NSButton(title: stop.title, target: self, action: #selector(chose(_:)))
            button.tag = index
            button.controlSize = .small
            button.bezelStyle = .rounded
            return button
        })
        buttons.distribution = .fillEqually
        let stack = NSStackView(views: [slider, label, buttons])
        stack.orientation = .vertical
        stack.spacing = 8
        buttons.widthAnchor.constraint(equalTo: slider.widthAnchor).isActive = true
        view = padded(stack)
        show(degrees)
    }

    /// Where the hinge is, or is going.
    func show(_ degrees: Float) {
        self.degrees = degrees
        slider.floatValue = degrees
        let stop = Self.stops.first { $0.degrees == degrees }?.title
        label.stringValue = "\(Int(degrees))°" + (stop.map { " · " + $0 } ?? "")
    }

    @objc private func slid(_ sender: NSSlider) {
        // The stops hold the knob a little: an angle within 6 degrees of one is that stop.
        var to = sender.floatValue.rounded()
        if let stop = Self.stops.first(where: { abs($0.degrees - to) <= 6 }) { to = stop.degrees }
        // Nothing rests between shut and 30 degrees (DeviceController.setHinge).
        if to < 30 { to = to < 15 ? 0 : 30 }
        guard to != degrees else { return }
        show(to)
        changed?(to, false)
    }

    @objc private func chose(_ sender: NSButton) {
        let to = Self.stops[sender.tag].degrees
        show(to)
        changed?(to, true)
    }
}

private final class PanelView: NSView {
    var wake: (() -> Bool)?  // true: the click woke a screen that was off, and is spent
    private struct Gesture {
        let session: UInt64
        let pinch: Bool
        var point: CGPoint
        var second: CGPoint? = nil  // a second finger of its own, in place of the mirrored one
    }

    private let link: PanelLink
    private let vm: GuestVM
    private let screenLayer = CALayer()
    private var gesture: Gesture?
    var session: UInt64? {
        willSet { releaseKeys() }
        didSet {
            // A broken socket cannot carry the ups. Retry before accepting new input.
            if session != nil { releaseKeys() }
        }
    }
    var panelSize: CGSize = .zero
    // Quarter turns of the phone (MotionSensors.setTurn): 1 turned left, -1 turned right. The
    // picture turns with it; gestures are kept as the window has them and turned into the
    // panel's own coordinates as they are sent. -2 is upside down: an iPhone Duo's inner panel,
    // which is scanned a quarter turn round, with the phone turned right.
    var turn = 0 {
        didSet { needsLayout = true }
    }
    var displaySize: CGSize { turn % 2 == 0 ? panelSize : CGSize(width: panelSize.height, height: panelSize.width) }

    // An iPhone Duo's inner screen, drawn as the open phone is seen: two leaves about the
    // crease down its middle, each turned toward the eye by the fold. `spread` is how far it
    // is open, from 0 (each leaf turned a sixth of a turn, the two together as wide as the
    // outer screen) to 1 (flat); nil is a picture that does not fold (every other screen).
    var spread: CGFloat? {
        didSet { if spread != oldValue { needsLayout = true } }
    }
    private static let foldMost = CGFloat.pi / 3
    private static let foldEye: CGFloat = 5  // the eye's distance, in leaf widths
    private var fold: CGFloat { (1 - min(max(spread ?? 1, 0), 1)) * Self.foldMost }
    // An iPhone Duo's outer screen with the phone part open: its other half, the back to the
    // eye, swung out from behind the screen about the screen's left edge. `swing` is how
    // much of it shows, in widths of the screen: none up to a right angle (it is behind the
    // screen), and toward the whole of it as the phone opens flat.
    var swing: CGFloat = 0 {
        didSet { if swing != oldValue { needsLayout = true } }
    }
    private let backLeaf = CAGradientLayer()
    /// The picture's shape in the window: a folded one is as much narrower as its leaves turn,
    /// and an outer screen as much wider as the other half shows beside it.
    var shapeSize: CGSize {
        let size = displaySize
        return CGSize(width: size.width * (spread == nil ? 1 + swing : cos(fold)), height: size.height)
    }
    private var pictureRect: CGRect { AVMakeRect(aspectRatio: shapeSize, insideRect: bounds) }

    // A point of the picture (0...1, from its top left) where the window shows it, as a share
    // of the picture's rect, and back (nil: beside a leaf). A leaf point u from the crease
    // (in leaf widths) and v above the middle lies at depth u sin(fold) toward the eye, which
    // sees it larger by m = eye / (eye - depth); the whole is drawn smaller by the far
    // edge's m, so that edge is the rect's height.
    private func folded(_ p: CGPoint) -> CGPoint {
        let a = fold
        guard spread != nil else { return CGPoint(x: (swing + p.x) / (1 + swing), y: p.y) }
        guard a > 0.0005 else { return p }
        let eye = Self.foldEye, u = abs(p.x - 0.5) * 2
        let m = eye / (eye - u * sin(a)), least = (eye - sin(a)) / eye
        return CGPoint(x: 0.5 + (p.x < 0.5 ? -1 : 1) * u * m * least / 2, y: 0.5 + (p.y - 0.5) * m * least)
    }
    private func unfolded(_ p: CGPoint) -> CGPoint? {
        let a = fold
        guard spread != nil else {
            // Left of the screen is the other half's back.
            let x = p.x * (1 + swing) - swing
            return x < 0 ? nil : CGPoint(x: x, y: p.y)
        }
        guard a > 0.0005 else { return p }
        let eye = Self.foldEye, least = (eye - sin(a)) / eye
        // x across the rect is u cos(fold) m least, in leaf widths, of cos(fold) each way.
        let x = abs(p.x - 0.5) * 2 * cos(a) / least
        let u = x * eye / (eye * cos(a) + x * sin(a))
        let y = (p.y - 0.5) * (eye - u * sin(a)) / (eye * least)
        guard u <= 1, abs(y) <= 0.5 else { return nil }
        return CGPoint(x: 0.5 + (p.x < 0.5 ? -1 : 1) * u / 2, y: 0.5 + y)
    }

    // A point of the window's picture (0...1, from its top left) on the panel.
    private func toPanel(_ p: CGPoint) -> CGPoint {
        switch turn {
        case 1: return CGPoint(x: 1 - p.y, y: p.x)
        case -1: return CGPoint(x: p.y, y: 1 - p.x)
        case -2: return CGPoint(x: 1 - p.x, y: 1 - p.y)
        default: return p
        }
    }
    let installStatus = Banner()
    let confirmation = Banner()
    let hud = Banner()
    let volume = VolumeIndicator()
    private let dropTarget = Banner("Drop to install", fillsPanel: true)
    private var clipboardInProgress = false
    let agentBar = AgentBar()
    /// The user touched, scrolled or typed here themself (an agent then waits its turn).
    var userActed: (() -> Void)?
    private let watch: Bool
    private let vision: Bool
    private var pointerButtons: UInt32 = 0
    private var pointerTracking: NSTrackingArea?
    private let setup: SetupView
    var drop: (([URL]) -> Bool)?

    // Apps (.ipa) are installed; on a system with Files and Photos any other file, or a folder, is added
    // to those. One item that has no place here refuses the drop.
    private func droppedFiles(_ sender: NSDraggingInfo) -> [URL] {
        let urls = sender.draggingPasteboard.readObjects(forClasses: [NSURL.self],
                                                         options: [.urlReadingFileURLsOnly: true]) as? [URL] ?? []
        return vm.device.model.hasFilesAndPhotos || urls.allSatisfy(Self.isApp) ? urls : []
    }

    static func isApp(_ file: URL) -> Bool {
        file.pathExtension.lowercased() == "ipa" && (try? file.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true
    }

    // Where the files go, said while they are held over the window.
    private static func dropText(_ urls: [URL]) -> String {
        let others = urls.filter { !isApp($0) }
        guard !others.isEmpty else { return "Drop to install" }
        let pictures = others.filter(DeviceFiles.isPicture).count
        let to = pictures == 0 ? "Files" : pictures == others.count ? "Photos" : "Files and Photos"
        return others.count == urls.count ? "Drop to add to \(to)" : "Drop to install and add to \(to)"
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        let files = droppedFiles(sender)
        guard !files.isEmpty else { return [] }
        dropTarget.label.stringValue = Self.dropText(files)
        dropTarget.isHidden = false
        return .copy
    }

    override func draggingExited(_ sender: NSDraggingInfo?) { dropTarget.isHidden = true }
    override func draggingEnded(_ sender: NSDraggingInfo) { dropTarget.isHidden = true }

    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        dropTarget.isHidden = true
        let files = droppedFiles(sender)
        return !files.isEmpty && drop?(files) == true
    }

    init(link: PanelLink, vm: GuestVM) {
        watch = vm.device.model.family == .watch
        vision = vm.device.model.family == .vision
        setup = SetupView(vm: vm)
        self.vm = vm
        self.link = link
        super.init(frame: .zero)
        setAccessibilityLabel("\(vm.device.model.os) display")
        wantsLayer = true
        layer?.backgroundColor = NSColor(white: 0.055, alpha: 1).cgColor
        layer?.addSublayer(screenLayer)
        screenLayer.contentsGravity = .resizeAspect
        screenLayer.cornerCurve = .continuous
        screenLayer.masksToBounds = true
        registerForDraggedTypes([.fileURL])  // (a model that takes no apps says so: install)
        addSubview(setup)
        hud.label.font = .monospacedDigitSystemFont(ofSize: 11, weight: .medium)
        dropTarget.layer?.backgroundColor = NSColor.black.withAlphaComponent(0.74).cgColor
        dropTarget.layer?.borderColor = NSColor.controlAccentColor.cgColor
        dropTarget.layer?.borderWidth = 3
        dropTarget.layer?.cornerRadius = 22
        dropTarget.label.font = .systemFont(ofSize: 20, weight: .semibold)
        addSubview(volume)
        NSLayoutConstraint.activate([
            volume.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 14),
            // Beside the volume buttons, about a third of the way down the phone's side.
            NSLayoutConstraint(item: volume, attribute: .centerY, relatedBy: .equal, toItem: self,
                               attribute: .bottom, multiplier: 0.36, constant: 0),
        ])
        for banner in [hud, installStatus, confirmation, dropTarget, agentBar] {
            addSubview(banner)
            banner.centerXAnchor.constraint(equalTo: centerXAnchor).isActive = true
            banner.widthAnchor.constraint(lessThanOrEqualTo: widthAnchor, constant: -24).isActive = true
        }
        agentBar.topAnchor.constraint(equalTo: topAnchor, constant: 10).isActive = true
        NSLayoutConstraint.activate([
            setup.leadingAnchor.constraint(equalTo: leadingAnchor),
            setup.trailingAnchor.constraint(equalTo: trailingAnchor),
            setup.topAnchor.constraint(equalTo: topAnchor),
            setup.bottomAnchor.constraint(equalTo: bottomAnchor),
            hud.topAnchor.constraint(equalTo: topAnchor, constant: 12),
            installStatus.topAnchor.constraint(equalTo: topAnchor, constant: 48),
            installStatus.widthAnchor.constraint(lessThanOrEqualToConstant: 360),
            confirmation.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -32),
            dropTarget.widthAnchor.constraint(equalTo: widthAnchor, constant: -24),
            dropTarget.topAnchor.constraint(equalTo: topAnchor, constant: 12),
            dropTarget.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -12),
        ])
    }

    // What an agent does, drawn over the screen for the person watching (the agent's pictures
    // come from the panel link and do not have it): a ring where it touches, a line where it
    // swipes, and the bar that names the action.
    func showAgent(_ mark: ControlMark) {
        agentBar.show(mark.text)
        guard let from = mark.from, panelSize != .zero, let layer else { return }
        let rect = pictureRect
        func place(_ point: CGPoint) -> CGPoint {
            let p = folded(point)
            return CGPoint(x: rect.minX + p.x * rect.width, y: rect.maxY - p.y * rect.height)
        }
        let a = place(from)
        if let to = mark.to {
            showAgentSwipe(from: a, to: place(to), on: layer)
            return
        }
        // A tap: a ring that spreads a little and fades.
        let ring = agentRing(radius: 15, width: 3.5)
        ring.position = a
        layer.addSublayer(ring)
        let start = ring.convertTime(CACurrentMediaTime(), from: nil)
        let spread = CABasicAnimation(keyPath: "transform.scale")
        spread.fromValue = 0.6
        spread.toValue = 1.25
        spread.timingFunction = CAMediaTimingFunction(name: .easeOut)
        let fade = CAKeyframeAnimation(keyPath: "opacity")
        fade.values = [1, 1, 0]
        fade.keyTimes = [0, 0.5, 1]
        let both = CAAnimationGroup()
        both.animations = [spread, fade]
        both.beginTime = start
        both.duration = 1.1
        both.fillMode = .both
        both.isRemovedOnCompletion = false
        ring.add(both, forKey: "tap")
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { ring.removeFromSuperlayer() }
    }

    // The colors of an agent's marks, from where a swipe came from to where the finger is:
    // rose, violet, blue, green, and white at the finger. (Colors of our own choosing.)
    private static let agentColors: [NSColor] = [
        NSColor(srgbRed: 1.00, green: 0.22, blue: 0.37, alpha: 1),
        NSColor(srgbRed: 0.66, green: 0.33, blue: 0.97, alpha: 1),
        NSColor(srgbRed: 0.23, green: 0.51, blue: 0.96, alpha: 1),
        NSColor(srgbRed: 0.20, green: 0.83, blue: 0.60, alpha: 1),
    ]

    // A ring in those colors, going around; its center is the layer's position.
    private func agentRing(radius: CGFloat, width: CGFloat) -> CALayer {
        let side = (radius + width) * 2
        let ring = CAGradientLayer()
        ring.type = .conic
        ring.bounds = CGRect(x: 0, y: 0, width: side, height: side)
        ring.startPoint = CGPoint(x: 0.5, y: 0.5)
        ring.endPoint = CGPoint(x: 0.5, y: 0)
        let colors = Self.agentColors.reversed() + [Self.agentColors.last!]
        ring.colors = colors.map(\.cgColor)
        let mask = CAShapeLayer()
        mask.path = CGPath(ellipseIn: CGRect(x: width, y: width, width: radius * 2, height: radius * 2), transform: nil)
        mask.fillColor = NSColor.white.withAlphaComponent(0.18).cgColor
        mask.strokeColor = NSColor.white.cgColor
        mask.lineWidth = width
        ring.mask = mask
        // (A thin dark edge, so that the ring shows on a white page too.)
        ring.shadowColor = NSColor.black.cgColor
        ring.shadowOpacity = 0.35
        ring.shadowRadius = 1.5
        ring.shadowOffset = .zero
        return ring
    }

    // A swipe, shown as a comet that flies from where the finger went down to where it
    // lifted: a white dot with a tail that narrows behind it and changes color along its
    // length, so which way it went is seen at a glance. It lands as a ring that spreads.
    private func showAgentSwipe(from a: CGPoint, to b: CGPoint, on layer: CALayer) {
        let flight = 0.5, landing = 0.45
        let box = CALayer()
        box.frame = layer.bounds
        layer.addSublayer(box)
        let start = box.convertTime(CACurrentMediaTime(), from: nil)
        let ease = CAMediaTimingFunction(name: .easeOut)
        let distance = hypot(b.x - a.x, b.y - a.y)
        let length = min(max(distance * 0.5, 36), 240)
        let line = CGMutablePath()
        line.move(to: a)
        line.addLine(to: b)

        // Where it began: a small ring that stays until the comet has landed.
        let origin = agentRing(radius: 8, width: 2)
        origin.position = a
        origin.opacity = 0
        box.addSublayer(origin)
        let originFade = CAKeyframeAnimation(keyPath: "opacity")
        originFade.values = [0.9, 0.9, 0]
        originFade.keyTimes = [0, NSNumber(value: flight / (flight + landing)), 1]
        originFade.beginTime = start
        originFade.duration = flight + landing
        originFade.fillMode = .backwards
        origin.add(originFade, forKey: "fade")

        // The comet: `arm` is at the finger and turned the way it goes; the tail is behind it.
        let arm = CALayer()
        arm.position = b
        arm.setAffineTransform(CGAffineTransform(rotationAngle: atan2(b.y - a.y, b.x - a.x)))
        arm.opacity = 0
        box.addSublayer(arm)
        let thickness: CGFloat = 15
        let tail = CAGradientLayer()
        tail.anchorPoint = CGPoint(x: 1, y: 0.5)
        tail.bounds = CGRect(x: 0, y: 0, width: length, height: thickness)
        tail.position = .zero
        tail.startPoint = CGPoint(x: 0, y: 0.5)
        tail.endPoint = CGPoint(x: 1, y: 0.5)
        tail.colors = [Self.agentColors[0].withAlphaComponent(0).cgColor, Self.agentColors[0].cgColor,
                       Self.agentColors[1].cgColor, Self.agentColors[2].cgColor,
                       Self.agentColors[3].cgColor, NSColor.white.cgColor]
        tail.locations = [0, 0.2, 0.42, 0.66, 0.88, 1]
        let taper = CGMutablePath()
        taper.move(to: CGPoint(x: 0, y: thickness / 2))
        taper.addLine(to: CGPoint(x: length, y: 0))
        taper.addLine(to: CGPoint(x: length, y: thickness))
        taper.closeSubpath()
        let mask = CAShapeLayer()
        mask.path = taper
        tail.mask = mask
        arm.addSublayer(tail)
        let head = CAShapeLayer()
        head.path = CGPath(ellipseIn: CGRect(x: -8, y: -8, width: 16, height: 16), transform: nil)
        head.fillColor = NSColor.white.cgColor
        head.strokeColor = NSColor.black.withAlphaComponent(0.3).cgColor
        head.lineWidth = 1
        head.shadowColor = Self.agentColors[3].cgColor
        head.shadowRadius = 5
        head.shadowOpacity = 0.9
        head.shadowOffset = .zero
        arm.addSublayer(head)

        let fly = CAKeyframeAnimation(keyPath: "position")
        fly.path = line
        fly.beginTime = start
        fly.duration = flight
        fly.timingFunction = ease
        fly.fillMode = .backwards
        arm.add(fly, forKey: "fly")
        let shown = CABasicAnimation(keyPath: "opacity")
        shown.fromValue = 1
        shown.toValue = 1
        shown.beginTime = start
        shown.duration = flight
        shown.fillMode = .backwards
        arm.add(shown, forKey: "shown")
        // The tail grows out of the dot as it sets off and is drawn in as it arrives.
        let stretch = CAKeyframeAnimation(keyPath: "transform.scale.x")
        stretch.values = [0.05, 1, 1, 0.05]
        stretch.keyTimes = [0, 0.15, 0.55, 1]
        stretch.beginTime = start
        stretch.duration = flight
        stretch.fillMode = .both
        stretch.isRemovedOnCompletion = false
        tail.add(stretch, forKey: "stretch")

        // The landing.
        let ring = agentRing(radius: 9, width: 3)
        ring.position = b
        ring.opacity = 0
        box.addSublayer(ring)
        let spread = CABasicAnimation(keyPath: "transform.scale")
        spread.fromValue = 1
        spread.toValue = 2.4
        let fade = CABasicAnimation(keyPath: "opacity")
        fade.fromValue = 1
        fade.toValue = 0
        let land = CAAnimationGroup()
        land.animations = [spread, fade]
        land.beginTime = start + flight
        land.duration = landing
        land.timingFunction = ease
        ring.add(land, forKey: "land")

        DispatchQueue.main.asyncAfter(deadline: .now() + flight + landing + 0.1) { box.removeFromSuperlayer() }
    }

    func showSetup(_ visible: Bool, revealingLiveFrame: Bool = false) {
        if !visible && !setup.isHidden, let window {
            let responder = window.firstResponder as? NSView
            if !setup.usesStartupTransition || responder == nil || responder?.isDescendant(of: setup) == true {
                window.makeFirstResponder(self)
            }
        }
        setup.show(visible, fadeAbove: revealingLiveFrame && setup.usesStartupTransition ? screenLayer : nil)
    }

    // Before iOS is started: the setup page, with its Start iOS button.
    func showStart(_ start: @escaping () -> Void) { setup.showReady(start) }

    required init?(coder: NSCoder) { nil }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let shape = panelSize == .zero ? bounds : pictureRect
        // The screen: the shape's right, beside what shows of the other half.
        var rect = shape
        if spread == nil, swing > 0 {
            rect.size.width = shape.width / (1 + swing)
            rect.origin.x = shape.maxX - rect.width
        }
        layoutBack(in: CGRect(x: shape.minX, y: shape.minY, width: shape.width - rect.width, height: shape.height))
        // The panel's picture upright in its own bounds, turned about the rect's center.
        screenLayer.setAffineTransform(.identity)
        screenLayer.bounds = CGRect(origin: .zero, size: turn % 2 == 0 ? rect.size : CGSize(width: rect.height, height: rect.width))
        screenLayer.position = CGPoint(x: rect.midX, y: rect.midY)
        screenLayer.setAffineTransform(CGAffineTransform(rotationAngle: CGFloat(turn) * .pi / 2))
        if vm.device.model.hasHinge {
            // Duo display radii in points (CoreSimulator device profile). The hinge is on the left.
            if spread == nil, rect.width > 0, rect.height > 0 {
                // Of the screen as it stands, before its quarter turns (rect is after them).
                let scale = screenLayer.bounds.width * vm.device.model.scale / vm.device.model.pixels.width
                let outline = UnevenRoundedRectangle(topLeadingRadius: 8 * scale, bottomLeadingRadius: 8 * scale,
                                                     bottomTrailingRadius: 59 * scale, topTrailingRadius: 59 * scale)
                let mask = screenLayer.mask as? CAShapeLayer ?? CAShapeLayer()
                mask.frame = screenLayer.bounds
                mask.path = outline.path(in: mask.bounds).cgPath
                screenLayer.mask = mask
            } else {
                screenLayer.mask = nil
            }
        } else {
            let model = vm.device.model
            if let radius = model.panel.cornerRadius {
                // The guest already lays out its status bar for this display. Use one mask
                // for setup, the remote GPU layer and still frames, at the picture's scale.
                let scale = min(rect.width, rect.height) / min(model.pixels.width, model.pixels.height)
                layer?.cornerRadius = CGFloat(radius) * scale
            } else {
                screenLayer.cornerRadius = model.family == .tv ? 0 : min(rect.width, rect.height) * 0.12
            }
        }
        placeHostLayer()
        layoutLeaves(in: rect)
        CATransaction.commit()
    }

    // The other half's back beside an outer screen: a dark leaf, lighter as it turns to face
    // the eye, its outer corners round as the phone's are.
    private func layoutBack(in rect: CGRect) {
        guard spread == nil, rect.width > 0.5 else {
            backLeaf.isHidden = true
            return
        }
        if backLeaf.superlayer == nil {
            backLeaf.startPoint = CGPoint(x: 1, y: 0.5)
            backLeaf.endPoint = CGPoint(x: 0, y: 0.5)
            backLeaf.cornerCurve = .continuous
            backLeaf.maskedCorners = [.layerMinXMinYCorner, .layerMinXMaxYCorner]
            layer?.insertSublayer(backLeaf, below: screenLayer)
        }
        backLeaf.isHidden = false
        backLeaf.frame = rect
        backLeaf.cornerRadius = min(rect.width, min(rect.width / max(swing, 0.01), rect.height) * 0.12)
        let facing = min(max(swing, 0), 1)
        backLeaf.colors = [CGColor(gray: 0.05 + 0.07 * facing, alpha: 1), CGColor(gray: 0.12 + 0.14 * facing, alpha: 1)]
    }

    // A folded picture's two leaves, in place of the screen's one layer: each clips its half
    // of a picture of its own (the panel's image and gpu-host's layer, as the screen's has
    // them) and turns about the crease, and a shade over it deepens toward the crease as it
    // turns.
    private final class Leaf {
        let clip = CALayer()
        let picture = CALayer()
        let shade = CAGradientLayer()
        var host: CALayer?
        init(left: Bool) {
            clip.masksToBounds = true
            clip.cornerCurve = .continuous
            clip.anchorPoint = CGPoint(x: left ? 1 : 0, y: 0.5)
            clip.maskedCorners = left ? [.layerMinXMinYCorner, .layerMinXMaxYCorner] : [.layerMaxXMinYCorner, .layerMaxXMaxYCorner]
            picture.contentsGravity = .resizeAspect
            shade.startPoint = CGPoint(x: left ? 1 : 0, y: 0.5)
            shade.endPoint = CGPoint(x: left ? 0 : 1, y: 0.5)
            clip.addSublayer(picture)
            clip.addSublayer(shade)
        }
    }
    private let book = CALayer()
    private var leaves: [Leaf] = []

    private func layoutLeaves(in rect: CGRect) {
        guard spread != nil, panelSize != .zero, rect.width > 0 else {
            if !leaves.isEmpty {
                leaves = []
                book.removeFromSuperlayer()
                book.sublayers = nil
                screenLayer.isHidden = false
            }
            return
        }
        if leaves.isEmpty {
            leaves = [Leaf(left: true), Leaf(left: false)]
            for leaf in leaves {
                leaf.picture.contents = screenLayer.contents
                book.addSublayer(leaf.clip)
            }
            layer?.insertSublayer(book, above: screenLayer)
            screenLayer.isHidden = true
            hostLeaves()
        }
        let a = fold
        // The leaves as they are drawn: smaller by the far edge's gain, so that edge, which
        // the eye sees largest, is the rect's height.
        let least = (Self.foldEye - sin(a)) / Self.foldEye
        let whole = CGSize(width: rect.height * displaySize.width / displaySize.height * least, height: rect.height * least)
        book.frame = rect
        var eye = CATransform3DIdentity
        eye.m34 = -1 / (Self.foldEye * whole.width / 2)
        book.sublayerTransform = eye
        for (index, leaf) in leaves.enumerated() {
            let left = index == 0
            leaf.clip.transform = CATransform3DIdentity
            leaf.clip.bounds = CGRect(x: 0, y: 0, width: whole.width / 2, height: whole.height)
            leaf.clip.position = CGPoint(x: rect.width / 2, y: rect.height / 2)
            leaf.clip.cornerRadius = 55 * vm.device.model.scale * whole.height / displaySize.height
            leaf.clip.transform = CATransform3DMakeRotation(left ? a : -a, 0, 1, 0)
            // The whole picture, its middle on the crease.
            leaf.picture.setAffineTransform(.identity)
            leaf.picture.bounds = CGRect(origin: .zero, size: turn % 2 == 0 ? whole : CGSize(width: whole.height, height: whole.width))
            leaf.picture.position = CGPoint(x: left ? whole.width / 2 : 0, y: whole.height / 2)
            leaf.picture.setAffineTransform(CGAffineTransform(rotationAngle: CGFloat(turn) * .pi / 2))
            leaf.shade.frame = leaf.clip.bounds
            // Light from the right: the left leaf turns from it, and both are dark in the crease.
            let turned = Float(sin(a))
            leaf.shade.colors = [CGColor(gray: 0, alpha: CGFloat(turned) * 0.5),
                                 CGColor(gray: 0, alpha: CGFloat(turned) * (left ? 0.16 : 0.03))]
            leaf.shade.locations = [0, 0.6]
            placeHost(leaf.host, in: leaf.picture)
        }
    }

    // gpu-host's layer in each leaf's picture, as the screen's layer has it.
    private func hostLeaves() {
        for leaf in leaves {
            let context = hostLayer?.value(forKey: "contextId") as? UInt32
            if leaf.host == nil || (leaf.host?.value(forKey: "contextId") as? UInt32) != context {
                leaf.host?.removeFromSuperlayer()
                leaf.host = nil
                if let context, let type = NSClassFromString("CALayerHost") as? CALayer.Type {
                    let layer = type.init()
                    layer.setValue(context, forKey: "contextId")
                    layer.anchorPoint = .zero
                    leaf.picture.addSublayer(layer)
                    leaf.host = layer
                }
            }
            leaf.host?.isHidden = hostLayer?.isHidden ?? true
            placeHost(leaf.host, in: leaf.picture)
        }
    }

    // gpu-host's layer (HostDisplay), over the panel's image while it has the guest's picture.
    private var hostLayer: CALayer?
    private var hostSize = CGSize.zero

    func showHost(context: UInt32, size: CGSize, live: Bool) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if context == 0 {
            hostLayer?.removeFromSuperlayer()
            hostLayer = nil
        } else {
            if hostLayer == nil || (hostLayer?.value(forKey: "contextId") as? UInt32) != context,
               let type = NSClassFromString("CALayerHost") as? CALayer.Type {
                hostLayer?.removeFromSuperlayer()
                let layer = type.init()
                layer.setValue(context, forKey: "contextId")
                layer.anchorPoint = .zero
                screenLayer.addSublayer(layer)
                hostLayer = layer
            }
            hostSize = size
            hostLayer?.isHidden = !live
            placeHostLayer()
        }
        hostLeaves()
        CATransaction.commit()
    }

    private func placeHostLayer() { placeHost(hostLayer, in: screenLayer) }

    private func placeHost(_ host: CALayer?, in picture: CALayer) {
        guard let host, hostSize.width > 0, hostSize.height > 0 else { return }
        // The remote layer is hostSize points (a pixel a point): scaled to the picture.
        let scale = picture.bounds.width / hostSize.width
        host.bounds = CGRect(origin: .zero, size: hostSize)
        host.position = .zero
        host.transform = CATransform3DMakeScale(scale, scale, 1)
    }

    func display(_ image: CGImage?) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        screenLayer.contents = image
        for leaf in leaves { leaf.picture.contents = image }
        CATransaction.commit()
    }

    // HIToolbox Events.h virtual keys to USB HID Keyboard/Keypad page (0x07).
    private static let usages: [Int: UInt32] = [
        kVK_ANSI_A: 0x04, kVK_ANSI_B: 0x05, kVK_ANSI_C: 0x06, kVK_ANSI_D: 0x07,
        kVK_ANSI_E: 0x08, kVK_ANSI_F: 0x09, kVK_ANSI_G: 0x0a, kVK_ANSI_H: 0x0b,
        kVK_ANSI_I: 0x0c, kVK_ANSI_J: 0x0d, kVK_ANSI_K: 0x0e, kVK_ANSI_L: 0x0f,
        kVK_ANSI_M: 0x10, kVK_ANSI_N: 0x11, kVK_ANSI_O: 0x12, kVK_ANSI_P: 0x13,
        kVK_ANSI_Q: 0x14, kVK_ANSI_R: 0x15, kVK_ANSI_S: 0x16, kVK_ANSI_T: 0x17,
        kVK_ANSI_U: 0x18, kVK_ANSI_V: 0x19, kVK_ANSI_W: 0x1a, kVK_ANSI_X: 0x1b,
        kVK_ANSI_Y: 0x1c, kVK_ANSI_Z: 0x1d,
        kVK_ANSI_1: 0x1e, kVK_ANSI_2: 0x1f, kVK_ANSI_3: 0x20, kVK_ANSI_4: 0x21,
        kVK_ANSI_5: 0x22, kVK_ANSI_6: 0x23, kVK_ANSI_7: 0x24, kVK_ANSI_8: 0x25,
        kVK_ANSI_9: 0x26, kVK_ANSI_0: 0x27,
        kVK_Return: 0x28, kVK_Escape: 0x29, kVK_Delete: 0x2a, kVK_Tab: 0x2b,
        kVK_Space: 0x2c, kVK_ANSI_Minus: 0x2d, kVK_ANSI_Equal: 0x2e,
        kVK_ANSI_LeftBracket: 0x2f, kVK_ANSI_RightBracket: 0x30, kVK_ANSI_Backslash: 0x31,
        kVK_ANSI_Semicolon: 0x33, kVK_ANSI_Quote: 0x34, kVK_ANSI_Grave: 0x35,
        kVK_ANSI_Comma: 0x36, kVK_ANSI_Period: 0x37, kVK_ANSI_Slash: 0x38,
        kVK_CapsLock: 0x39,
        kVK_F1: 0x3a, kVK_F2: 0x3b, kVK_F3: 0x3c, kVK_F4: 0x3d,
        kVK_F5: 0x3e, kVK_F6: 0x3f, kVK_F7: 0x40, kVK_F8: 0x41,
        kVK_F9: 0x42, kVK_F10: 0x43, kVK_F11: 0x44, kVK_F12: 0x45,
        kVK_Home: 0x4a, kVK_PageUp: 0x4b, kVK_ForwardDelete: 0x4c,
        kVK_End: 0x4d, kVK_PageDown: 0x4e, kVK_RightArrow: 0x4f,
        kVK_LeftArrow: 0x50, kVK_DownArrow: 0x51, kVK_UpArrow: 0x52,
        kVK_Control: 0xe0, kVK_Shift: 0xe1, kVK_Option: 0xe2, kVK_Command: 0xe3,
        kVK_RightControl: 0xe4, kVK_RightShift: 0xe5, kVK_RightOption: 0xe6,
        kVK_RightCommand: 0xe7
    ]

    // Device-independent flags merge the two sides of each modifier.
    private static let modifierMasks: [Int: Int32] = [
        kVK_Control: NX_DEVICELCTLKEYMASK, kVK_RightControl: NX_DEVICERCTLKEYMASK,
        kVK_Shift: NX_DEVICELSHIFTKEYMASK, kVK_RightShift: NX_DEVICERSHIFTKEYMASK,
        kVK_Option: NX_DEVICELALTKEYMASK, kVK_RightOption: NX_DEVICERALTKEYMASK,
        kVK_Command: NX_DEVICELCMDKEYMASK, kVK_RightCommand: NX_DEVICERCMDKEYMASK
    ]
    private var heldKeys = Set<Int>()
    private var pendingCommands = Set<Int>()

    override var acceptsFirstResponder: Bool { true }

    private func setKey(_ code: Int, down: Bool) {
        guard let session, let usage = Self.usages[code], heldKeys.contains(code) != down else { return }
        if link.send(inputRecord(keyMagic, 7, usage, down ? 1 : 0, 0), session: session) {
            if down { heldKeys.insert(code) } else { heldKeys.remove(code) }
        }
    }

    func releaseKeys() {
        pendingCommands.removeAll()
        for code in heldKeys { setKey(code, down: false) }
    }

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        guard event.modifierFlags.contains(.command) else { return false }
        if Int(event.keyCode) == kVK_ANSI_V, pasteMacClipboard(always: false) { return true }
        if NSApp.mainMenu?.performKeyEquivalent(with: event) == true { return true }
        guard setup.isHidden, Self.usages[Int(event.keyCode)] != nil else { return false }
        keyDown(with: event)
        return true
    }

    override func keyDown(with event: NSEvent) {
        userActed?()
        guard !event.isARepeat else { return }
        if event.modifierFlags.contains(.command) {
            // What iOS copies or cuts is newer than what the Mac's pasteboard holds, and goes there.
            if [kVK_ANSI_C, kVK_ANSI_X].contains(Int(event.keyCode)) { iosCopied() }
            for code in [kVK_Command, kVK_RightCommand] {
                if modifierDown(code, event) { setKey(code, down: true) }
            }
            pendingCommands.removeAll()
        }
        setKey(Int(event.keyCode), down: true)
    }

    // MARK: The Mac's pasteboard
    //
    // Command-V pastes what was copied last. iOS keeps its own pasteboard, so what the Mac's
    // user copied on the Mac since (its pasteboard's change count has moved) is first put on
    // iOS's: text, or a picture as a PNG. idroid-installd does that in the background (the
    // web panel's api/paste, as for an agent's `type`) and lets the app in front paste it
    // unasked; then Command-V is pressed on the device's keyboard. Where nothing new was
    // copied on the Mac, or iOS copied since (Command-C, Command-X), Command-V is the key
    // alone and iOS pastes its own. The toolbar's Paste always takes the Mac's.
    // (-PasteboardName NAME, a development override: another pasteboard than the general one.)
    private let macPasteboard: NSPasteboard = UserDefaults.standard.string(forKey: "PasteboardName")
        .map { NSPasteboard(name: NSPasteboard.Name($0)) } ?? .general
    private var seenMacClipboard = -1
    private struct PasteProblem: Error { let message: String }
    static let pasteTextLimit = 65536, pasteImageLimit = 16 << 20

    /// What the Mac's pasteboard holds for iOS: "text" or "image" (a PNG in base64), or why nothing.
    private func macClipboard() -> Result<[String: String], PasteProblem> {
        let board = macPasteboard
        let text = board.string(forType: .string) ?? board.string(forType: .URL) ?? ""
        var png = board.data(forType: .png)
        if png == nil, let tiff = board.data(forType: .tiff) {
            png = NSBitmapImageRep(data: tiff)?.representation(using: .png, properties: [:])
        }
        // A picture copied in a browser comes with its address as text: the picture is meant.
        // Text copied in an app that also offers a rendering of it (a spreadsheet's cells) is text.
        let address = !text.isEmpty && text.rangeOfCharacter(from: .whitespacesAndNewlines) == nil
            && URL(string: text)?.scheme != nil
        if let png, text.isEmpty || address {
            guard png.count <= Self.pasteImageLimit else {
                return .failure(PasteProblem(message: "The picture is too large to paste (16 MB at most)"))
            }
            return .success(["image": png.base64EncodedString()])
        }
        guard !text.isEmpty else {
            return .failure(PasteProblem(message: "Nothing on the Mac\u{2019}s clipboard that iOS can paste"))
        }
        guard text.utf8.count <= Self.pasteTextLimit else {
            return .failure(PasteProblem(message: "The text is too long to paste (64 KB at most)"))
        }
        return .success(["text": text])
    }

    /// Command-V (always false) or the toolbar's Paste. False where the key is iOS's alone:
    /// nothing new on the Mac's pasteboard, a watch (its installd pastes nothing), iOS not up.
    @discardableResult
    func pasteMacClipboard(always: Bool) -> Bool {
        let count = macPasteboard.changeCount
        guard !watch, setup.isHidden, vm.active, let base = vm.webPanelURL else {
            if always {
                confirmation.showTemporarily(watch ? "Apple Watch takes no paste from the Mac" : "Start the device before pasting")
            }
            return false
        }
        guard always || count != seenMacClipboard else { return false }
        guard !clipboardInProgress else { return true }
        let payload: [String: String]
        switch macClipboard() {
        case .success(let found): payload = found
        case .failure(let problem):
            // Nothing iOS can take: Command-V is then iOS's own paste, and stays so.
            seenMacClipboard = count
            if always { confirmation.showTemporarily(problem.message) }
            return always
        }
        userActed?()
        clipboardInProgress = true
        Task {
            defer { clipboardInProgress = false }
            var request = URLRequest(url: base.appendingPathComponent("api/paste"), timeoutInterval: 15)
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try? JSONSerialization.data(withJSONObject: payload)
            let result: String
            do {
                let (data, response) = try await URLSession.shared.data(for: request)
                guard (response as? HTTPURLResponse)?.statusCode == 200,
                      let answer = (try JSONSerialization.jsonObject(with: data) as? [String: Any])?["result"] as? String else {
                    throw URLError(.badServerResponse)
                }
                result = answer
            } catch {
                confirmation.showTemporarily("Could not paste: \(error.localizedDescription)")
                return
            }
            guard result.hasPrefix("ok") else {
                confirmation.showTemporarily("Could not paste: \(result)")
                return
            }
            seenMacClipboard = count
            pressCommandV()
        }
        return true
    }

    // The other way: what was copied in iOS goes to the Mac's pasteboard, after Command-C or
    // Command-X, and when the window is left for another (a copy made by touch, with iOS's own
    // menu). iOS's change count tells whether anything was; what the Mac itself put there (a
    // paste, an agent's typing) does not come back.
    private var iosClipboard: (panel: URL, count: Int)?
    private var takesFromIOS: Bool {
        ![.watch, .tv, .home].contains(vm.device.model.family) && setup.isHidden && vm.active
    }

    func iosCopied() {
        seenMacClipboard = macPasteboard.changeCount
        takeIOSClipboard(tries: 6)
    }

    /// The window is in front: from here on, a copy in iOS is a new one.
    func noteIOSClipboard() {
        guard takesFromIOS, let base = vm.webPanelURL, iosClipboard?.panel != base else { return }
        Task {
            guard let count = await askCopied(base, since: nil)?["count"] as? Int, iosClipboard?.panel != base else { return }
            iosClipboard = (base, count)
        }
    }

    /// Takes what iOS copied since it was last looked at, asking up to `tries` times, 0.25 s apart
    /// (an app takes a moment to copy).
    func takeIOSClipboard(tries: Int = 1) {
        guard takesFromIOS, let base = vm.webPanelURL else { return }
        let known = iosClipboard?.panel == base ? iosClipboard?.count : nil
        guard known != nil || tries > 1 else { return }  // left before it was looked at: not known to be new
        let macCount = macPasteboard.changeCount
        Task {
            for _ in 0..<tries {
                if tries > 1 { try? await Task.sleep(nanoseconds: 250_000_000) }
                guard let answer = await askCopied(base, since: known ?? -1), let count = answer["count"] as? Int else { return }
                guard count != known else { continue }
                iosClipboard = (base, count)
                // Copied on the Mac meanwhile: that is the newer one.
                guard macPasteboard.changeCount == macCount else { return }
                if let text = answer["text"] as? String {
                    macPasteboard.clearContents()
                    macPasteboard.setString(text, forType: .string)
                } else if let image = answer["image"] as? String, let png = Data(base64Encoded: image) {
                    macPasteboard.clearContents()
                    macPasteboard.setData(png, forType: .png)
                } else {
                    if tries > 1, let problem = answer["problem"] as? String {
                        confirmation.showTemporarily("Not copied to the Mac: \(problem)")
                    }
                    return
                }
                seenMacClipboard = macPasteboard.changeCount
                return
            }
        }
    }

    private func askCopied(_ base: URL, since: Int?) async -> [String: Any]? {
        var request = URLRequest(url: base.appendingPathComponent("api/copied"), timeoutInterval: 10)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = try? JSONSerialization.data(withJSONObject: since.map { ["since": $0] } ?? [:])
        guard let (data, response) = try? await URLSession.shared.data(for: request),
              (response as? HTTPURLResponse)?.statusCode == 200 else { return nil }
        return try? JSONSerialization.jsonObject(with: data) as? [String: Any]
    }

    /// Command-V on the device's keyboard, whatever keys the Mac's user holds.
    private func pressCommandV() {
        guard let session else { return }
        releaseKeys()
        for (usage, down) in [(UInt32(0xE3), true), (0x19, true), (0x19, false), (0xE3, false)] {
            _ = link.send(inputRecord(keyMagic, 7, usage, down ? 1 : 0, 0), session: session)
            usleep(12_000)
        }
    }

    override func keyUp(with event: NSEvent) {
        setKey(Int(event.keyCode), down: false)
    }

    @objc func menuAction(_ notification: Notification) {
        pendingCommands.removeAll()
    }

    private func modifierDown(_ code: Int, _ event: NSEvent) -> Bool {
        guard let mask = Self.modifierMasks[code] else { return false }
        return event.modifierFlags.rawValue & UInt(mask) != 0
    }

    override func flagsChanged(with event: NSEvent) {
        let code = Int(event.keyCode)
        if code == kVK_CapsLock {
            // macOS reports each toggle, while the guest expects a complete press.
            setKey(code, down: true)
            setKey(code, down: false)
            return
        }
        guard session != nil, Self.modifierMasks[code] != nil else { return }
        let down = modifierDown(code, event)
        if code == kVK_Command || code == kVK_RightCommand {
            // Defer Command until a guest key follows so menu actions stay local.
            if down {
                pendingCommands.insert(code)
                return
            }
            // A standalone Command tap was consumed by neither a menu nor a guest chord.
            if pendingCommands.remove(code) != nil { setKey(code, down: true) }
        }
        setKey(code, down: down)
    }

    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let pointerTracking { removeTrackingArea(pointerTracking); self.pointerTracking = nil }
        guard vision else { return }
        let area = NSTrackingArea(rect: .zero, options: [.mouseMoved, .activeInKeyWindow, .inVisibleRect],
                                  owner: self, userInfo: nil)
        addTrackingArea(area)
        pointerTracking = area
    }

    private func sendPointer(_ point: CGPoint, buttons: UInt32, session: UInt64) -> Bool {
        let p = toPanel(point)
        return link.send(inputRecord(pointerMagic, buttons, 1, Float(p.x).bitPattern, Float(p.y).bitPattern),
                         session: session)
    }

    override func mouseMoved(with event: NSEvent) {
        guard vision, let session, let point = position(event, clamp: false) else { return }
        _ = sendPointer(point, buttons: pointerButtons, session: session)
    }

    // Device > Two-Finger Drag: every drag is a pinch, as one that starts with Option held.
    var pinchDrags = false

    override func mouseDown(with event: NSEvent) {
        userActed?()
        // A click on a screen that is off wakes it, as the side button does.
        if wake?() == true { return }
        guard swipe == nil, let session, let point = position(event, clamp: false) else { return }
        if vision {
            pointerButtons |= 1
            _ = sendPointer(point, buttons: pointerButtons, session: session)
            return
        }
        // Option as the event has it, or as this window's own key events left it.
        let pinch = pinchDrags || event.modifierFlags.contains(.option)
            || heldKeys.contains(kVK_Option) || heldKeys.contains(kVK_RightOption)
        let gesture = Gesture(session: session, pinch: pinch, point: point)
        if sendTouch(gesture, phase: 0) { self.gesture = gesture }
    }

    override func mouseDragged(with event: NSEvent) {
        userActed?()
        if vision {
            guard let session, let point = position(event, clamp: true) else { return }
            _ = sendPointer(point, buttons: pointerButtons, session: session)
            return
        }
        guard var gesture, let point = position(event, clamp: true) else { return }
        gesture.point = point
        self.gesture = sendTouch(gesture, phase: 1) ? gesture : nil
    }

    override func mouseUp(with event: NSEvent) {
        if vision {
            pointerButtons &= ~1
            if let session, let point = position(event, clamp: true) {
                _ = sendPointer(point, buttons: pointerButtons, session: session)
            }
            return
        }
        guard var gesture else { return }
        self.gesture = nil
        gesture.point = position(event, clamp: true) ?? gesture.point
        _ = sendTouch(gesture, phase: 2)
    }

    override func rightMouseDown(with event: NSEvent) {
        guard vision else { super.rightMouseDown(with: event); return }
        userActed?()
        guard let session, let point = position(event, clamp: false) else { return }
        pointerButtons |= 2
        _ = sendPointer(point, buttons: pointerButtons, session: session)
    }

    override func rightMouseDragged(with event: NSEvent) {
        guard vision else { super.rightMouseDragged(with: event); return }
        userActed?()
        guard let session, let point = position(event, clamp: true) else { return }
        _ = sendPointer(point, buttons: pointerButtons, session: session)
    }

    override func rightMouseUp(with event: NSEvent) {
        guard vision else { super.rightMouseUp(with: event); return }
        pointerButtons &= ~2
        if let session, let point = position(event, clamp: true) {
            _ = sendPointer(point, buttons: pointerButtons, session: session)
        }
    }

    func cancelTouch() {
        if vision && pointerButtons != 0 {
            pointerButtons = 0
            if let session {
                _ = link.send(inputRecord(pointerMagic, 0, 0, 0, 0), session: session)
            }
        }
        if let swipe {
            self.swipe = nil
            _ = sendTouch(swipe, phase: 3)
        }
        guard let gesture else { return }
        self.gesture = nil
        _ = sendTouch(gesture, phase: 3)
    }

    // Home on a phone without a Home button: a quarter-second swipe up from the bottom edge,
    // as docker/web-panel.py's "Home Swipe". Not while the mouse holds a touch of its own.
    func homeSwipe() {
        guard gesture == nil, let session else { return }
        let steps = 15
        var gesture = Gesture(session: session, pinch: false, point: CGPoint(x: 0.5, y: 0.99))
        guard sendTouch(gesture, phase: 0) else { return }
        for step in 1...steps {
            let y = 0.99 - 0.59 * CGFloat(step) / CGFloat(steps)
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(250 * step / steps)) {
                guard self.session == session else { return }
                gesture.point.y = y
                _ = self.sendTouch(gesture, phase: step == steps ? 2 : 1)
            }
        }
    }

    // A swipe on a Magic Mouse or a trackpad is a finger dragged from the pointer, as on the
    // phone's glass: an iPhone app takes no scroll wheel, so Maps pans and lists scroll. The
    // fling after the lift is iOS's own, from the drag's speed, so the Mac's momentum is not
    // sent. With Option held the swipe is a pinch about the pointer instead (up spreads the
    // fingers): a Magic Mouse has no pinch of its own. A wheel's notches stay a wheel.
    private var swipe: Gesture?
    private var swipeOrigin = CGPoint.zero
    private var swipeSpread: CGFloat = 0

    /// The turns of an Apple Vision Pro's Digital Crown a wheel's notch makes: visionOS moves
    /// immersion 0.375% at each (SurfBoard's RealityDialStep), so some 27 notches go all the way. A
    /// watch scrolls by as many points.
    private static let crownTicks: CGFloat = 10
    /// What a trackpad has scrolled of the Digital Crown's next turn.
    private var crownTravel: CGFloat = 0

    /// Turns the Digital Crown by `steps` notches, up where positive, a notch every 50 ms, as a
    /// wheel's notches come.
    func turnCrown(_ steps: Int) {
        guard let session, steps != 0 else { return }
        let dy = (steps > 0 ? 1 : -1) * Float(Self.crownTicks)
        for step in 0..<abs(steps) {
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(50 * step)) {
                guard self.session == session else { return }
                _ = self.link.send(inputRecord(wheelMagic, dy.bitPattern, 0, 1, 0), session: session)
            }
        }
    }

    override func scrollWheel(with event: NSEvent) {
        userActed?()
        guard let session else { return }
        // Adapted from upstream tiann/iDroid 4d6d72d. The Crown has one axis.
        if watch {
            _ = link.send(inputRecord(wheelMagic, Float(event.scrollingDeltaY).bitPattern, 0, 0, 0), session: session)
            return
        }
        if vision, event.modifierFlags.contains(.option) {
            // With Option held, the Digital Crown: a wheel's notch, or 12 points a trackpad
            // scrolls, is crownTicks of its turns. Up turns it up whatever the scroll direction
            // setting.
            let up = event.isDirectionInvertedFromDevice ? -event.scrollingDeltaY : event.scrollingDeltaY
            if event.phase.contains(.began) { crownTravel = 0 }
            crownTravel += Self.crownTicks
                * (event.hasPreciseScrollingDeltas ? up / 12 : (up == 0 ? 0 : up > 0 ? 1 : -1))
            let turns = crownTravel.rounded(.towardZero)
            guard turns != 0 else { return }
            crownTravel -= turns
            _ = link.send(inputRecord(wheelMagic, Float(turns).bitPattern, 0, 1, 0), session: session)
            return
        }
        if vision {
            _ = link.send(inputRecord(wheelMagic, Float(event.scrollingDeltaY).bitPattern,
                                      Float(event.scrollingDeltaX).bitPattern, 0, 0), session: session)
            return
        }
        if !event.hasPreciseScrollingDeltas || (event.phase.isEmpty && event.momentumPhase.isEmpty) {
            _ = link.send(inputRecord(wheelMagic, Float(event.scrollingDeltaY).bitPattern,
                                      Float(event.scrollingDeltaX).bitPattern, 0, 0), session: session)
            return
        }
        guard event.momentumPhase.isEmpty, gesture == nil else { return }
        if event.phase.contains(.began) {
            guard swipe == nil, let point = position(event, clamp: false) else { return }
            let pinch = event.modifierFlags.contains(.option) || heldKeys.contains(kVK_Option)
                || heldKeys.contains(kVK_RightOption)
            swipeOrigin = point
            swipeSpread = 0.08
            var touch = Gesture(session: session, pinch: pinch, point: point)
            if pinch { placePinch(&touch, about: point, spread: swipeSpread) }
            guard sendTouch(touch, phase: 0) else { return }
            swipe = touch
        }
        guard var touch = swipe, touch.session == session else { return }
        let rect = pictureRect
        guard rect.width > 0, rect.height > 0 else { return }
        // The deltas follow the Mac's scroll direction setting, so the content moves as it
        // would in a Mac app.
        let dx = event.scrollingDeltaX / rect.width, dy = event.scrollingDeltaY / rect.height
        if touch.pinch {
            // The fingers' own direction, whatever the scroll direction setting: up spreads them.
            let fingersDown = event.isDirectionInvertedFromDevice ? dy : -dy
            swipeSpread = min(0.45, max(0.02, swipeSpread - fingersDown))
            placePinch(&touch, about: swipeOrigin, spread: swipeSpread)
        } else {
            touch.point = CGPoint(x: min(1, max(0, touch.point.x + dx)), y: min(1, max(0, touch.point.y + dy)))
        }
        let ended = event.phase.contains(.ended), cancelled = event.phase.contains(.cancelled)
        let phase: UInt32 = cancelled ? 3 : ended ? 2 : 1
        if sendTouch(touch, phase: phase), phase == 1 { swipe = touch } else { swipe = nil }
    }

    // A trackpad's pinch: two fingers about the pointer, apart as the pinch scales.
    override func magnify(with event: NSEvent) {
        guard let session, gesture == nil else { return }
        if event.phase.contains(.began) {
            guard swipe == nil, let point = position(event, clamp: false) else { return }
            swipeOrigin = point
            swipeSpread = 0.1
            var touch = Gesture(session: session, pinch: true, point: point)
            placePinch(&touch, about: point, spread: swipeSpread)
            guard sendTouch(touch, phase: 0) else { return }
            swipe = touch
        }
        guard var touch = swipe, touch.pinch, touch.session == session else { return }
        swipeSpread = min(0.45, max(0.02, swipeSpread * (1 + event.magnification)))
        placePinch(&touch, about: swipeOrigin, spread: swipeSpread)
        let phase: UInt32 = event.phase.contains(.cancelled) ? 3 : event.phase.contains(.ended) ? 2 : 1
        if sendTouch(touch, phase: phase), phase == 1 { swipe = touch } else { swipe = nil }
    }

    private func placePinch(_ touch: inout Gesture, about center: CGPoint, spread: CGFloat) {
        let half = spread / 2
        touch.point = CGPoint(x: min(1, max(0, center.x - half)), y: min(1, max(0, center.y - half)))
        touch.second = CGPoint(x: min(1, max(0, center.x + half)), y: min(1, max(0, center.y + half)))
    }

    private func position(_ event: NSEvent, clamp: Bool) -> CGPoint? {
        guard panelSize.width > 0, panelSize.height > 0 else { return nil }
        let rect = pictureRect
        guard rect.width > 0, rect.height > 0 else { return nil }
        let point = convert(event.locationInWindow, from: nil)
        if !clamp && !rect.contains(point) { return nil }
        let shown = CGPoint(x: min(1, max(0, (point.x - rect.minX) / rect.width)),
                            y: min(1, max(0, (rect.maxY - point.y) / rect.height)))
        // On a folded picture: the leaf's point under the pointer. Beside a leaf (above or
        // below its near edge) is off the screen, and a touch under way stays at its edge.
        guard let p = unfolded(shown) else {
            guard clamp else { return nil }
            guard spread != nil else { return CGPoint(x: 0, y: shown.y) }
            guard let near = unfolded(CGPoint(x: shown.x, y: 0.5)) else { return nil }
            return CGPoint(x: near.x, y: shown.y < 0.5 ? 0 : 1)
        }
        return p
    }

    private func sendTouch(_ gesture: Gesture, phase: UInt32) -> Bool {
        // No 'IDTM' before a touch: ikernel reads that time against its own CLOCK_MONOTONIC
        // (mach_time_of(), kernel/iokit.cpp), which is the Linux VM's, not this Mac's. Without
        // one a touch happened when it arrived, and each is sent as its event comes.
        var packet = Data(capacity: gesture.pinch ? 40 : 20)
        func appendContact(_ finger: UInt32, x: CGFloat, y: CGFloat) {
            let p = toPanel(CGPoint(x: x, y: y))
            packet.append(inputRecord(touchMagic, finger, phase, Float(p.x).bitPattern, Float(p.y).bitPattern))
        }
        appendContact(1, x: gesture.point.x, y: gesture.point.y)
        if let second = gesture.second {
            appendContact(2, x: second.x, y: second.y)
        } else if gesture.pinch {
            appendContact(2, x: 1 - gesture.point.x, y: 1 - gesture.point.y)
        }
        return link.send(packet, session: gesture.session)
    }
}

// The project's pages, in Settings and the Help menu.
private let projectLinks: [(String, String)] = [
    ("Website", "https://carryseed.com/"),
    ("Report an Issue", "https://github.com/everettjf/carryseed/issues"),
    ("Telegram", "https://t.me/carryseed"),
    ("Discord", "https://discord.gg/qBrwsf8aF3"),
    ("iDroid (upstream)", "https://github.com/tiann/iDroid"),
]

private let appVersion = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String
private let credits = "Based on iDroid. Thanks to its authors."

// GET /api/packages (docker/web-panel.py): what iOS was started with.
private struct PackagesState: Decodable {
    let sileo: Bool
    let tweaks: Bool
    // roothide's packages are on this start (nil from iOS started before 0.5).
    let roothide: Bool?
    let error: String?
    // Whether packages are installed (nil from iOS started by 0.4.0, which did not say), and
    // which kind: "rootless" or "roothide" (nil before 0.5).
    let installed: Bool?
    let scheme: String?
    let safeMode: String?
}

// Settings > Packages > Choose Apps…: the apps, under an "iOS" and an "Installed apps"
// heading, each with a checkbox, in a table.
@MainActor
private final class TweakAppPicker: NSObject, NSTableViewDataSource, NSTableViewDelegate {
    private enum Row {
        case heading(String)
        case app(TweakApps.App)
    }
    private var rows: [Row] = []
    private var chosen: Set<String>
    private var keep: NSTableView?

    init(_ apps: [TweakApps.App]) {
        chosen = Set(apps.filter(\.picked).map(\.bundle))
        super.init()
        var section = ""
        for app in apps {
            let heading = app.kind == "installed" ? "Installed apps" : "iOS"
            if heading != section {
                section = heading
                rows.append(.heading(heading))
            }
            rows.append(.app(app))
        }
    }

    // The ticked apps, in the list's order.
    var picked: [String] {
        rows.compactMap { if case .app(let app) = $0, chosen.contains(app.bundle) { app.bundle } else { nil } }
    }

    func scrollView(size: NSSize) -> NSScrollView {
        let table = NSTableView()
        let column = NSTableColumn(identifier: .init("app"))
        column.width = size.width - 20
        table.addTableColumn(column)
        table.headerView = nil
        table.rowHeight = 22
        table.intercellSpacing = NSSize(width: 0, height: 2)
        table.selectionHighlightStyle = .none
        table.style = .plain
        table.backgroundColor = .clear
        table.dataSource = self
        table.delegate = self
        keep = table
        let scroll = NSScrollView(frame: NSRect(origin: .zero, size: size))
        scroll.hasVerticalScroller = true
        scroll.borderType = .bezelBorder
        scroll.drawsBackground = false
        scroll.documentView = table
        table.reloadData()
        return scroll
    }

    // The alert sizes its views when laid out, which leaves the table scrolled partway down.
    func scrollToTop() {
        guard let table = keep, let clip = table.enclosingScrollView?.contentView else { return }
        clip.scroll(to: .zero)
        table.enclosingScrollView?.reflectScrolledClipView(clip)
    }

    func numberOfRows(in tableView: NSTableView) -> Int { rows.count }

    func tableView(_ tableView: NSTableView, isGroupRow row: Int) -> Bool {
        if case .heading = rows[row] { true } else { false }
    }

    func tableView(_ tableView: NSTableView, shouldSelectRow row: Int) -> Bool { false }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        switch rows[row] {
        case .heading(let title):
            let label = tableView.makeView(withIdentifier: .init("heading"), owner: nil) as? NSTextField
                ?? {
                    let label = NSTextField(labelWithString: "")
                    label.identifier = .init("heading")
                    label.font = .boldSystemFont(ofSize: NSFont.smallSystemFontSize)
                    return label
                }()
            label.stringValue = title
            return label
        case .app(let app):
            let box = tableView.makeView(withIdentifier: .init("app"), owner: nil) as? NSButton
                ?? {
                    let box = NSButton(checkboxWithTitle: "", target: self, action: #selector(toggle(_:)))
                    box.identifier = .init("app")
                    return box
                }()
            box.title = app.name
            box.toolTip = app.bundle
            box.state = chosen.contains(app.bundle) ? .on : .off
            box.tag = row
            return box
        }
    }

    @objc private func toggle(_ sender: NSButton) {
        guard rows.indices.contains(sender.tag), case .app(let app) = rows[sender.tag] else { return }
        if sender.state == .on { chosen.insert(app.bundle) } else { chosen.remove(app.bundle) }
    }
}

// GET /api/tweak-apps (docker/web-panel.py): the apps roothide's tweaks may go into.
private struct TweakApps: Decodable {
    struct App: Decodable {
        let bundle: String
        let name: String
        let kind: String
        let picked: Bool
    }
    let apps: [App]
}

@MainActor
private final class SettingsTabs: NSTabViewController {
    func addTab(_ title: String, symbol: String, content: NSView, height: CGFloat) {
        let controller = NSViewController()
        let size = CGSize(width: 420, height: height)
        controller.view = NSView(frame: CGRect(origin: .zero, size: size))
        controller.preferredContentSize = size
        controller.view.addSubview(content)
        content.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            content.centerXAnchor.constraint(equalTo: controller.view.centerXAnchor),
            content.topAnchor.constraint(equalTo: controller.view.topAnchor, constant: 20),
            content.leadingAnchor.constraint(greaterThanOrEqualTo: controller.view.leadingAnchor, constant: 20),
        ])
        controller.title = title
        let item = NSTabViewItem(viewController: controller)
        item.label = title
        item.image = NSImage(systemSymbolName: symbol, accessibilityDescription: title)
        addTabViewItem(item)
    }

    // Agents: programs the user runs (through the `carryseed` command and its MCP server) that
    // look at a device's screen and act on it (ControlService.swift). For every device; off
    // until turned on here.
    func addAgents() {
        // The app's own assistant (Assistant.swift) first, then other programs.
        let own = NSButton(checkboxWithTitle: "Assistant (beta): do tasks on devices with ChatGPT", target: self, action: #selector(toggleAssistant(_:)))
        own.identifier = NSUserInterfaceItemIdentifier(AssistantModel.consentKey)
        own.toolTip = "The sparkles button of a device\u{2019}s window. While a task runs, pictures of that device\u{2019}s screen and the text on them go to OpenAI"
        let fast = NSButton(checkboxWithTitle: "Answer faster (uses more of your ChatGPT plan)", target: self, action: #selector(toggleAssistant(_:)))
        fast.identifier = NSUserInterfaceItemIdentifier(CodexServer.fastKey)
        let record = NSButton(checkboxWithTitle: "Keep a record of its tasks, with pictures, on this Mac", target: self, action: #selector(toggleAssistant(_:)))
        record.identifier = NSUserInterfaceItemIdentifier(AssistantRecord.enabledKey)
        record.toolTip = "Each step and the screen before it, to look over afterwards. The newest \(AssistantRecord.kept) are kept; they go nowhere by themselves"
        let showRecords = NSButton(title: "Show in Finder", target: self, action: #selector(showAssistantRecords))
        let deleteRecords = NSButton(title: "Delete All\u{2026}", target: self, action: #selector(deleteAssistantRecords(_:)))
        for button in [showRecords, deleteRecords] { button.controlSize = .small; button.font = .systemFont(ofSize: NSFont.smallSystemFontSize) }
        let records = NSStackView(views: [showRecords, deleteRecords])
        records.spacing = 8
        let stands = NSTextField(wrappingLabelWithString: "")
        let line = NSBox()
        line.boxType = .separator
        line.widthAnchor.constraint(equalToConstant: 360).isActive = true
        let see = NSButton(checkboxWithTitle: "Let agents see devices' screens", target: self, action: #selector(toggleAgents(_:)))
        let act = NSButton(checkboxWithTitle: "Let agents control devices", target: self, action: #selector(toggleAgents(_:)))
        see.identifier = NSUserInterfaceItemIdentifier(ControlService.enabledKey)
        act.identifier = NSUserInterfaceItemIdentifier(ControlService.actionsKey)
        see.toolTip = "Programs you run on this Mac can take pictures of a running device's screen and read its text"
        act.toolTip = "They can also tap, swipe, type, press buttons and open apps"
        let command = Bundle.main.executableURL?.deletingLastPathComponent().appendingPathComponent("carryseed").path ?? "carryseed"
        let how = NSTextField(wrappingLabelWithString: "An agent connects through this command (its MCP server: add \"mcp\"):")
        let path = NSTextField(wrappingLabelWithString: command)
        path.isSelectable = true
        path.font = .monospacedSystemFont(ofSize: NSFont.smallSystemFontSize, weight: .regular)
        let note = NSTextField(wrappingLabelWithString: "What is on the screen goes to the agent you run, and to the model it uses. Actions are logged in ~/Library/Logs/\(carryseedFolder)/agent.log.")
        let status = NSTextField(wrappingLabelWithString: "")
        status.identifier = NSUserInterfaceItemIdentifier("AgentStatus")
        for label in [stands, how, note, status] {
            label.textColor = .secondaryLabelColor
            label.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        }
        // When Carryseed asks before an agent acts, and the apps agents are kept from.
        let ask = NSPopUpButton()
        for (title, value) in [("Before what may pay, send or delete", "risky"), ("Never", "never")] {
            ask.addItem(withTitle: title)
            ask.lastItem?.representedObject = value
        }
        ask.selectItem(at: ["risky", "never"].firstIndex(of: ControlService.confirm) ?? 0)
        ask.target = self
        ask.action = #selector(changeAgentConfirm(_:))
        let askRow = NSStackView(views: [NSTextField(labelWithString: "Ask me:"), ask])
        askRow.spacing = 8
        let keepLabel = NSTextField(wrappingLabelWithString: "Apps agents may not see or use (bundle identifiers, separated by spaces):")
        let keep = NSTextField(string: ControlService.blocked.sorted().joined(separator: " "))
        keep.placeholderString = "com.apple.Passwords com.apple.Passbook"
        keep.font = .monospacedSystemFont(ofSize: NSFont.smallSystemFontSize, weight: .regular)
        keep.target = self
        keep.action = #selector(changeAgentBlocked(_:))
        keep.setAccessibilityLabel("Apps agents may not see or use")
        let stop = NSTextField(wrappingLabelWithString: "While an agent works, the device's window shows what it does. Stop agents with the Stop button there, or Device > Stop Agents (Command-period).")
        for label in [keepLabel, stop] {
            label.textColor = .secondaryLabelColor
            label.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        }
        for view in [stands, how, path, note, status, keepLabel, keep, stop] { view.widthAnchor.constraint(equalToConstant: 360).isActive = true }
        let content = column([own, stands, fast, record, records, line, see, act, askRow, keepLabel, keep, stop, how, path, note, status], spacing: 8)
        content.alignment = .leading
        addTab("Agents", symbol: "wand.and.sparkles", content: content, height: 560)
        assistantControls = (own, fast, stands, record, deleteRecords)
        agentControls = (see, act, status)
        refreshAgents()
    }

    private var agentControls: (see: NSButton, act: NSButton, status: NSTextField)?

    private var assistantControls: (own: NSButton, fast: NSButton, stands: NSTextField, record: NSButton, delete: NSButton)?

    @objc private func showAssistantRecords() {
        try? FileManager.default.createDirectory(at: AssistantRecord.folder, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        NSWorkspace.shared.open(AssistantRecord.folder)
    }

    @objc private func deleteAssistantRecords(_ sender: NSButton) {
        guard let window = sender.window else { return }
        let alert = NSAlert()
        alert.messageText = "Delete all \(AssistantRecord.all().count) records?"
        alert.informativeText = "The assistant\u{2019}s records on this Mac are deleted. This cannot be undone."
        alert.addButton(withTitle: "Cancel")
        alert.addButton(withTitle: "Delete").hasDestructiveAction = true
        alert.beginSheetModal(for: window) { response in
            guard response == .alertSecondButtonReturn else { return }
            AssistantRecord.deleteAll()
            self.refreshAgents()
        }
    }

    @objc private func toggleAssistant(_ sender: NSButton) {
        guard let key = sender.identifier?.rawValue else { return }
        UserDefaults.standard.set(sender.state == .on, forKey: key)
        if key == AssistantModel.consentKey, sender.state == .on { UserDefaults.standard.set(true, forKey: CodexServer.shareKey) }
        if key == AssistantModel.consentKey { NotificationCenter.default.post(name: AssistantModel.consentChanged, object: nil) }
        if key == AssistantModel.consentKey, sender.state == .off { DispatchQueue.global().async { CodexServer.shared.unlink() } }
        refreshAgents()
    }

    func refreshAgents() {
        if let assistantControls {
            assistantControls.own.state = AssistantModel.consented ? .on : .off
            assistantControls.fast.state = UserDefaults.standard.bool(forKey: CodexServer.fastKey) ? .on : .off
            assistantControls.fast.isEnabled = AssistantModel.consented
            assistantControls.record.state = AssistantRecord.enabled ? .on : .off
            assistantControls.record.isEnabled = AssistantModel.consented
            assistantControls.delete.isEnabled = !AssistantRecord.all().isEmpty
            assistantControls.stands.stringValue = !AssistantModel.consented
                ? "Off. Turned on, it uses this Mac\u{2019}s ChatGPT sign-in, and pictures of a device\u{2019}s screen go to OpenAI while a task runs there. Open it with the sparkles button of a device\u{2019}s window."
                : CodexServer.signIn == .own ? "On, with a ChatGPT sign-in of its own."
                : CodexServer.macHasSignIn ? "On, with the ChatGPT sign-in that Codex and the ChatGPT app have on this Mac."
                : "On, but nobody is signed in: sign in to the ChatGPT app or Codex on this Mac."
        }
        guard let agentControls else { return }
        let defaults = UserDefaults.standard
        let on = defaults.bool(forKey: ControlService.enabledKey)
        agentControls.see.state = on ? .on : .off
        agentControls.act.state = on && defaults.bool(forKey: ControlService.actionsKey) ? .on : .off
        agentControls.act.isEnabled = on
        agentControls.status.stringValue = on ? (ControlService.shared.status.map { "Not serving agents: \($0)" } ?? "") : ""
    }

    @objc private func changeAgentConfirm(_ sender: NSPopUpButton) {
        UserDefaults.standard.set(sender.selectedItem?.representedObject as? String ?? "risky", forKey: ControlService.confirmKey)
    }

    @objc private func changeAgentBlocked(_ sender: NSTextField) {
        let bundles = sender.stringValue.split(whereSeparator: { " ,;\n\t".contains($0) }).map(String.init)
        UserDefaults.standard.set(Array(Set(bundles)).sorted(), forKey: ControlService.blockedKey)
        sender.stringValue = ControlService.blocked.sorted().joined(separator: " ")
    }

    @objc private func toggleAgents(_ sender: NSButton) {
        guard let key = sender.identifier?.rawValue else { return }
        UserDefaults.standard.set(sender.state == .on, forKey: key)
        ControlService.shared.refresh()
        refreshAgents()
    }

    func addAbout() {
        let name = NSTextField(labelWithString: "Carryseed")
        name.font = .systemFont(ofSize: 22, weight: .bold)
        let version = NSTextField(labelWithString: appVersion.map { "Version \($0)" } ?? "")
        version.textColor = .secondaryLabelColor
        let links = projectLinks.map { title, url in
            let button = NSButton(title: title, target: self, action: #selector(openLink(_:)))
            button.isBordered = false
            button.attributedTitle = NSAttributedString(string: title, attributes: [
                .foregroundColor: NSColor.linkColor, .font: NSFont.systemFont(ofSize: 13),
            ])
            button.toolTip = url
            button.setAccessibilityLabel(title)
            return button
        }
        let about = column([appIcon(), name, version, NSTextField(labelWithString: credits),
                            NSStackView(views: Array(links.prefix(2))),
                            NSStackView(views: Array(links.dropFirst(2)))], spacing: 8)
        addTab("About", symbol: "info.circle", content: about, height: 290)
    }

    @objc private func openLink(_ sender: NSButton) {
        if let url = URL(string: sender.toolTip ?? "") { NSWorkspace.shared.open(url) }
    }

    override func tabView(_ tabView: NSTabView, didSelect tabViewItem: NSTabViewItem?) {
        super.tabView(tabView, didSelect: tabViewItem)
        refreshAgents()
        guard let size = tabViewItem?.viewController?.preferredContentSize else { return }
        preferredContentSize = size
        if isViewLoaded { view.window?.setContentSize(size) }
    }
}

@MainActor
private final class Settings: NSObject {
    private struct Reading: Decodable {
        let percent: Int
        let charging: Bool
        let connected: Bool
    }

    private let tabs = SettingsTabs()
    lazy var window = NSWindow(contentViewController: tabs)
    let connection = NSTextField(labelWithString: "")
    let pinch = NSButton(checkboxWithTitle: "Two-Finger Drag", target: nil, action: nil)
    private let slider = NSSlider(value: 0, minValue: 0, maxValue: 100, target: nil, action: nil)
    private let level = NSTextField(labelWithString: "—")
    private let charging = NSButton(checkboxWithTitle: "Charging", target: nil, action: nil)
    private let status = NSTextField(wrappingLabelWithString: "")
    private var busy = false

    private let motion: MotionSensors
    private let heading = NSSlider(value: 0, minValue: 0, maxValue: 359, target: nil, action: nil)
    private let degrees = NSTextField(labelWithString: "")
    private let location: LocationSync
    private let camera = NSPopUpButton(frame: .zero, pullsDown: false)
    private let place = NSPopUpButton(frame: .zero, pullsDown: false)
    private let latitude = NSTextField(string: "")
    private let longitude = NSTextField(string: "")
    private let placeStatus = NSTextField(wrappingLabelWithString: "")
    private let customRow: NSStackView
    private let mapButton = NSButton(title: "Choose on Map…", target: nil, action: nil)

    private let vm: GuestVM
    private let cameraLink: CameraLink
    private var resources = [String: NSTextField]()
    private let vmStatus = NSTextField(labelWithString: "")
    private let host = NSTextField(labelWithString: "")
    private let diskSize = NSTextField(labelWithString: "")
    private let reset = NSButton(title: "Reset iOS…", target: nil, action: nil)
    private let develop = NSButton(checkboxWithTitle: "Develop on this device", target: nil, action: nil)

    // Off, rootless, roothide (the menu's items, in this order).
    private let packagesKind = NSPopUpButton(frame: .zero, pullsDown: false)
    private let tweaks = NSButton(checkboxWithTitle: "Tweaks in SpringBoard and every app", target: nil, action: nil)
    private let chooseApps = NSButton(title: "Choose Apps…", target: nil, action: nil)
    private let packagesNote = NSTextField(wrappingLabelWithString: "")
    private let packagesStatus = NSTextField(wrappingLabelWithString: "")
    private let restartForPackages = NSButton(title: "Restart iOS", target: nil, action: nil)
    private let removePackages = NSButton(title: "Remove Packages…", target: nil, action: nil)

    init(vm: GuestVM, cameraLink: CameraLink, location: LocationSync, motion: MotionSensors) {
        self.vm = vm
        self.cameraLink = cameraLink
        self.motion = motion
        self.location = location
        customRow = NSStackView(views: [latitude, longitude])
        super.init()
        tabs.tabStyle = .toolbar
        tabs.transitionOptions = .crossfade
        let path = NSTextField(wrappingLabelWithString: (vm.disk.path as NSString).abbreviatingWithTildeInPath)
        path.isSelectable = true
        path.widthAnchor.constraint(equalToConstant: 295).isActive = true
        reset.title = "Reset \(vm.device.model.os)…"
        if vm.device.model.family == .watch {
            charging.title = "On Charger"
        }
        reset.target = self
        reset.action = #selector(resetIOS)
        let reveal = NSButton(title: "Show in Finder", target: self, action: #selector(showDisk))
        let rows: [[NSView]] = [
            [NSTextField(labelWithString: "Status:"), connection],
            [NSTextField(labelWithString: "Panel host:"), host],
            [NSTextField(labelWithString: "Linux:"), vmStatus],
            [NSTextField(labelWithString: "CPUs:"), resource("vmCPU", GuestVM.defaultCPU, GuestVM.cpuRange)],
            [NSTextField(labelWithString: "Memory (MiB):"), resource("vmMemory", vm.device.model.defaultMemory, GuestVM.memoryRange)],
            [NSGridCell.emptyContentView, NSTextField(labelWithString: "Changes apply on the next start.")],
            [NSTextField(labelWithString: "Data disk:"), path],
            [NSGridCell.emptyContentView, diskSize],
            [NSGridCell.emptyContentView, NSStackView(views: [reveal, reset])],
        ]
        var general = rows
        // A device to develop on: the `carryseed` command, and an agent through it, may
        // then reach inside this iOS (docs/tweak-development.md).
        develop.state = vm.device.bool(forKey: GuestVM.developKey) ? .on : .off
        develop.target = self
        develop.action = #selector(changeDevelop)
        develop.toolTip = "The carryseed command, and agents you let control devices, can put files into this \(vm.device.model.os), run programs in it as root, install tweaks and read its apps\u{2019} logs"
        let note = NSTextField(wrappingLabelWithString: "For developing tweaks and apps (carryseed tweak, exec, push, log). Everything inside this device is then open to the command; the Mac is not. Applies on the next start.")
        note.textColor = .secondaryLabelColor
        note.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        note.widthAnchor.constraint(equalToConstant: 295).isActive = true
        general += [[NSTextField(labelWithString: "Developer:"), develop], [NSGridCell.emptyContentView, note]]
        tabs.addTab("General", symbol: "gearshape", content: grid(general), height: general.count > rows.count ? 446 : 360)

        slider.isContinuous = false
        slider.target = self
        slider.action = #selector(changeLevel)
        slider.toolTip = "Set the \(vm.device.model.os) battery level"
        slider.setAccessibilityLabel("Battery level")
        slider.widthAnchor.constraint(equalToConstant: 210).isActive = true
        charging.target = self
        charging.action = #selector(changeCharging)
        charging.toolTip = "Connect \(vm.device.model.os) to external power"
        pinch.toolTip = "Mirror every drag around the center of the screen"
        level.alignment = .right
        level.font = .monospacedDigitSystemFont(ofSize: 13, weight: .regular)
        level.widthAnchor.constraint(equalToConstant: 48).isActive = true
        status.textColor = .secondaryLabelColor
        status.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        status.widthAnchor.constraint(equalToConstant: 270).isActive = true
        let row = NSStackView(views: [slider, level])
        row.alignment = .centerY
        heading.integerValue = vm.device.integer(forKey: MotionSensors.headingKey)
        heading.isContinuous = true
        heading.target = self
        heading.action = #selector(changeHeading)
        heading.setAccessibilityLabel("Magnetic heading")
        heading.widthAnchor.constraint(equalToConstant: 210).isActive = true
        degrees.stringValue = "\(heading.integerValue)°"
        degrees.alignment = .right
        degrees.font = level.font
        degrees.widthAnchor.constraint(equalToConstant: 48).isActive = true
        let headingRow = NSStackView(views: [heading, degrees])
        headingRow.alignment = .centerY
        camera.autoenablesItems = false
        camera.addItems(withTitles: ["This Mac's Camera", "Video File…", "None"])
        camera.target = self
        camera.action = #selector(changeCamera)
        let device = grid([
            [NSTextField(labelWithString: "Battery:"), row],
            [NSGridCell.emptyContentView, charging],
            [NSGridCell.emptyContentView, status],
            [NSTextField(labelWithString: "Input:"), pinch],
            [NSTextField(labelWithString: "Heading:"), headingRow],
            [NSTextField(labelWithString: "Camera:"), camera],
            [NSTextField(labelWithString: "Location:"), place],
            [NSGridCell.emptyContentView, customRow],
            [NSGridCell.emptyContentView, mapButton],
            [NSGridCell.emptyContentView, placeStatus],
        ])
        if !vm.device.model.supportsCamera { device.cell(for: camera)?.row?.isHidden = true }
        tabs.addTab("Device", symbol: vm.device.model.symbol, content: device, height: 446)
        mapButton.target = self
        mapButton.action = #selector(openMap)
        mapButton.image = NSImage(systemSymbolName: "map", accessibilityDescription: nil)
        mapButton.imagePosition = .imageLeading
        mapButton.toolTip = "Pick the place on Apple's map"

        place.addItems(withTitles: ["None", "This Mac's Location", "Custom"])
        place.target = self
        place.action = #selector(changePlace)
        place.toolTip = "Where \(vm.device.model.os)'s apps find themselves"
        for (field, name) in [(latitude, "Latitude"), (longitude, "Longitude")] {
            field.placeholderString = name
            field.setAccessibilityLabel(name)
            field.widthAnchor.constraint(equalToConstant: 120).isActive = true
            field.target = self
            field.action = #selector(changeCustom)
            (field.cell as? NSTextFieldCell)?.sendsActionOnEndEditing = true
        }
        placeStatus.textColor = .secondaryLabelColor
        placeStatus.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        placeStatus.widthAnchor.constraint(equalToConstant: 270).isActive = true
        refreshLocation()

        if vm.device.model.capabilities.packages { addPackagesTab() }
        tabs.addAgents()
        tabs.addAbout()
        tabs.selectedTabViewItemIndex = 0
        tabs.preferredContentSize = tabs.tabViewItems[0].viewController?.preferredContentSize ?? .zero
        window.styleMask = [.titled, .closable]
        window.setContentSize(tabs.preferredContentSize)
        window.title = "Settings for " + vm.device.name
        window.isReleasedWhenClosed = false
        window.center()
    }

    private func addPackagesTab() {
        packagesKind.addItems(withTitles: ["Off", "Rootless", "RootHide"])
        packagesKind.autoenablesItems = false
        packagesKind.target = self
        packagesKind.action = #selector(changeKind)
        packagesKind.toolTip = "A package manager and its packages: rootless's in /var/jb, or RootHide's in a hidden folder with tweaks only in the apps you choose"
        tweaks.target = self
        tweaks.action = #selector(changeTweaks)
        tweaks.toolTip = "Load the installed tweaks into SpringBoard and apps"
        chooseApps.target = self
        chooseApps.action = #selector(pickTweakApps)
        restartForPackages.target = self
        restartForPackages.action = #selector(restartPackages)
        removePackages.target = self
        removePackages.action = #selector(changeRemoval)
        removePackages.toolTip = "Delete the installed packages: every package and tweak, the package manager, and the apps they brought"
        let notes = [
            "Tweaks are other people's code. If SpringBoard keeps crashing with them, iOS starts without them until the next restart.",
            "Rootless and RootHide cannot share one iOS: to change, choose Off and remove the packages first. Turning packages off keeps them. Changes apply when iOS restarts.",
        ].map { text -> NSTextField in
            let note = NSTextField(wrappingLabelWithString: text)
            note.textColor = .secondaryLabelColor
            note.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
            note.widthAnchor.constraint(equalToConstant: 300).isActive = true
            return note
        }
        packagesNote.textColor = .secondaryLabelColor
        packagesNote.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        packagesNote.widthAnchor.constraint(equalToConstant: 300).isActive = true
        packagesStatus.font = .systemFont(ofSize: NSFont.smallSystemFontSize)
        packagesStatus.widthAnchor.constraint(equalToConstant: 300).isActive = true
        let injection = NSStackView(views: [tweaks, chooseApps])
        injection.orientation = .vertical
        injection.alignment = .leading
        tabs.addTab("Packages", symbol: "shippingbox", content: grid([
            [NSTextField(labelWithString: "Packages:"), packagesKind],
            [NSGridCell.emptyContentView, packagesNote],
            [NSTextField(labelWithString: "Tweaks:"), injection],
            [NSGridCell.emptyContentView, notes[0]],
            [NSGridCell.emptyContentView, notes[1]],
            [NSGridCell.emptyContentView, packagesStatus],
            [NSGridCell.emptyContentView, removePackages],
            [NSGridCell.emptyContentView, restartForPackages],
        ]), height: 450)
        refreshPackages()
    }

    private func grid(_ rows: [[NSView]]) -> NSGridView {
        let grid = NSGridView(views: rows)
        grid.rowSpacing = 12
        grid.columnSpacing = 10
        grid.column(at: 0).xPlacement = .trailing
        grid.column(at: 1).xPlacement = .leading
        grid.yPlacement = .center
        return grid
    }

    private func resource(_ key: String, _ fallback: Int, _ range: ClosedRange<Int>) -> NSTextField {
        let field = NSTextField(string: String(vm.device.setting(key, fallback, range)))
        resources[key] = field
        field.identifier = .init(key)
        field.widthAnchor.constraint(equalToConstant: 90).isActive = true
        field.target = self
        field.action = #selector(changeResource)
        (field.cell as? NSTextFieldCell)?.sendsActionOnEndEditing = true
        return field
    }

    @objc private func changeResource(_ sender: NSTextField) {
        guard let key = sender.identifier?.rawValue else { return }
        let cpu = key == "vmCPU"
        vm.device.set(sender.integerValue, forKey: key)
        let value = vm.device.setting(key, cpu ? GuestVM.defaultCPU : vm.device.model.defaultMemory,
                                    cpu ? GuestVM.cpuRange : GuestVM.memoryRange)
        sender.integerValue = value
    }

    @objc private func showDisk() {
        NSWorkspace.shared.activateFileViewerSelecting([vm.disk])
    }

    @objc private func changeDevelop() {
        vm.device.set(develop.state == .on, forKey: GuestVM.developKey)
    }

    @objc private func resetIOS() {
        let alert = NSAlert()
        alert.alertStyle = .critical
        alert.messageText = "Permanently delete all \(vm.device.model.os) data?"
        alert.informativeText = "Carryseed will stop Linux, delete data.img including all apps, files and settings, then restart and download \(vm.device.model.os) again. "
            + (vm.device.snapshots.isEmpty ? "This cannot be undone." : "Its snapshots stay, and you can go back to them.")
        alert.addButton(withTitle: "Cancel")
        alert.addButton(withTitle: "Delete All \(vm.device.model.os) Data").hasDestructiveAction = true
        guard alert.runModal() == .alertSecondButtonReturn else { return }
        vm.stop { [vm] stopped in if stopped { vm.start(reset: true) } }
    }

    private func refreshCamera() {
        camera.item(at: 0)?.isEnabled = CameraLink.available
        let source = CameraLink.source(vm.device)
        camera.selectItem(at: CameraLink.Source.allCases.firstIndex(of: source)!)
        camera.toolTip = source == .video ? vm.device.string(forKey: "CameraVideoPath") : nil
    }

    @objc private func changeCamera() {
        defer { refreshCamera() }
        let source = CameraLink.Source.allCases[camera.indexOfSelectedItem]
        var movie: URL?
        if source == .video {
            let panel = NSOpenPanel()
            panel.allowedContentTypes = [.movie]
            panel.prompt = "Choose"
            guard panel.runModal() == .OK, let url = panel.url else { return }
            movie = url
        }
        cameraLink.choose(source, movie: movie)
    }

    func refreshLocation() {
        let modes: [LocationSync.Mode] = [.none, .mac, .custom]
        place.selectItem(at: modes.firstIndex(of: location.mode) ?? 1)
        let custom = location.mode == .custom
        customRow.isHidden = !custom
        if let c = location.custom, latitude.currentEditor() == nil, longitude.currentEditor() == nil {
            latitude.stringValue = String(format: "%.6f", c.latitude)
            longitude.stringValue = String(format: "%.6f", c.longitude)
        }
        placeStatus.stringValue = location.summary
    }

    @objc private func changePlace(_ sender: NSPopUpButton) {
        let modes: [LocationSync.Mode] = [.none, .mac, .custom]
        let mode = modes[max(0, min(2, sender.indexOfSelectedItem))]
        if mode == .custom, location.custom == nil {
            // No place yet: pick one on the map (the choice stays as it was until then).
            refreshLocation()
            MapPicker.open(location)
            return
        }
        location.use(mode)
    }

    @objc private func openMap() {
        MapPicker.open(location)
    }

    @objc private func changeCustom(_ sender: NSTextField) {
        guard let lat = Double(latitude.stringValue.trimmingCharacters(in: .whitespaces)),
              let lon = Double(longitude.stringValue.trimmingCharacters(in: .whitespaces)) else { return }
        let coordinate = CLLocationCoordinate2D(latitude: lat, longitude: lon)
        guard CLLocationCoordinate2DIsValid(coordinate) else {
            placeStatus.stringValue = "Latitude is -90 to 90, longitude -180 to 180."
            return
        }
        location.use(.custom, coordinate: coordinate)
    }

    func refreshVM() {
        host.stringValue = vm.ports.first.map { "127.0.0.1:\($0)" } ?? "—"
        vmStatus.stringValue = "\(vm.state) · \(vm.cpu) CPUs · \(vm.memory) MiB"
        var info = stat()
        let exists = stat(vm.disk.path, &info) == 0
        diskSize.stringValue = exists ? ByteCountFormatter.string(fromByteCount: info.st_blocks * 512,
                                                                   countStyle: .file) + " on disk" : "Not created"
        reset.isEnabled = exists && vm.state != "Stopping"
    }

    // The kind chosen: 0 off, 1 rootless, 2 roothide (packagesKind's items).
    private var chosenKind: Int {
        let defaults = vm.device
        return defaults.bool(forKey: GuestVM.roothideKey) ? 2 : defaults.bool(forKey: GuestVM.sileoKey) ? 1 : 0
    }

    // The kind installed, as iOS last said: the other cannot be chosen until it is removed.
    private func holdBackOtherKind() {
        let installed = vm.device.string(forKey: GuestVM.installedKey)
        for (index, kind) in [(1, "rootless"), (2, "roothide")] {
            let item = packagesKind.item(at: index)
            let other = installed != nil && installed != kind
            item?.isEnabled = !other
            item?.toolTip = other ? "Remove the \(installed ?? "") packages first: choose Off, then Remove Packages." : nil
        }
    }

    // What the switches say, and what iOS was started with (GET /api/packages).
    func refreshPackages() {
        guard vm.device.model.capabilities.packages else { return }
        let defaults = vm.device
        let kind = chosenKind
        packagesKind.selectItem(at: kind)
        holdBackOtherKind()
        tweaks.state = kind == 1 && defaults.bool(forKey: GuestVM.tweaksKey) ? .on : .off
        tweaks.isEnabled = kind == 1
        tweaks.isHidden = kind == 2
        chooseApps.isHidden = kind != 2
        chooseApps.isEnabled = vm.webPanelURL != nil
        chooseApps.toolTip = chooseApps.isEnabled ? "The apps tweaks go into" : "Start iOS to choose the apps"
        packagesNote.stringValue = [
            "Irisin, a package manager, installs packages from repositories you add. The first start with packages on downloads a bootstrap and Irisin (about 26 MB) from their projects. A device set up before 0.10 keeps Sileo.",
            "Rootless: Irisin and the Procursus packages in /var/jb, with tweaks, if on, in SpringBoard and every app.",
            "RootHide: Irisin and RootHide's packages in a hidden folder with a random name, with tweaks only in the apps you choose; the others run as if no packages were there.",
        ][kind]
        restartForPackages.isHidden = true
        let removing = kind == 0 && defaults.bool(forKey: GuestVM.removeKey)
        removePackages.title = removing ? "Keep Packages" : "Remove Packages…"
        removePackages.isHidden = !removing
        packagesStatus.textColor = .secondaryLabelColor
        packagesStatus.stringValue = removing ? "The packages are removed when iOS restarts." : ""
        if removing { offerRestart() }
        guard let base = vm.webPanelURL else { return }
        let request = URLRequest(url: base.appendingPathComponent("api/packages"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
        Task {
            guard let (data, _) = try? await URLSession.shared.data(for: request),
                  let state = try? JSONDecoder().decode(PackagesState.self, from: data) else { return }
            if let installed = state.installed {
                let scheme = installed ? (state.scheme ?? (state.roothide == true ? "roothide" : "rootless")) : nil
                vm.device.set(scheme, forKey: GuestVM.installedKey)
                holdBackOtherKind()
            }
            let wanted = (kind == 1, tweaks.state == .on, kind == 2)
            if removing, state.installed == false, state.error == nil {
                vm.device.set(false, forKey: GuestVM.removeKey)
                removePackages.isHidden = true
                restartForPackages.isHidden = true
                packagesStatus.stringValue = "The packages are removed."
                return
            }
            removePackages.isHidden = kind != 0 || (!removing && state.installed != true)
            if removing {
                if let error = state.error {
                    packagesStatus.textColor = .systemRed
                    packagesStatus.stringValue = "The packages could not all be removed: \(error)"
                }
                return
            }
            if let error = state.error {
                packagesStatus.textColor = .systemRed
                packagesStatus.stringValue = "The packages could not be set up: \(error)"
            } else if state.safeMode != nil {
                packagesStatus.textColor = .systemOrange
                packagesStatus.stringValue = "Safe mode: SpringBoard is running without tweaks."
            } else if (state.sileo, state.tweaks, state.roothide ?? false) != wanted {
                packagesStatus.stringValue = "iOS is running with the previous choice; restart iOS to apply this one."
                restartForPackages.isHidden = false
            } else if state.roothide == true {
                packagesStatus.stringValue = "RootHide is on; tweaks go into the apps you choose."
            } else if state.sileo {
                packagesStatus.stringValue = state.tweaks ? "Packages are on, with tweaks." : "Packages are on."
            }
        }
    }

    @objc private func changeKind() {
        let kind = packagesKind.indexOfSelectedItem
        guard kind != chosenKind else { return }
        if kind != 0 {
            let alert = NSAlert()
            alert.messageText = kind == 1 ? "Turn on rootless packages?" : "Turn on RootHide packages?"
            alert.informativeText = (kind == 1
                ? "The next start of iOS downloads the Procursus bootstrap and Irisin from their projects and installs them in /var/jb."
                : "The next start of iOS downloads RootHide's Procursus bootstrap and Irisin from their projects and installs them in a hidden folder. Tweaks go only into the apps you choose here.")
                + " Packages from the repositories you add are not Carryseed's and run with the rights their installers give them.\n\nTo change to the other kind later, the packages have to be removed first."
            alert.addButton(withTitle: "Turn On")
            alert.addButton(withTitle: "Cancel")
            guard alert.runModal() == .alertFirstButtonReturn else { packagesKind.selectItem(at: chosenKind); return }
        }
        let defaults = vm.device
        defaults.set(kind == 1, forKey: GuestVM.sileoKey)
        defaults.set(kind == 2, forKey: GuestVM.roothideKey)
        defaults.set(false, forKey: GuestVM.removeKey)
        if kind != 1 { defaults.set(false, forKey: GuestVM.tweaksKey) }
        refreshPackages()
        offerRestart()
    }

    // roothide: the apps tweaks go into (GET and POST /api/tweak-apps, kept on the data disk).
    // An app picks up a change when it next opens; SpringBoard when iOS restarts.
    @objc private func pickTweakApps() {
        guard let base = vm.webPanelURL else { return }
        let url = base.appendingPathComponent("api/tweak-apps")
        chooseApps.isEnabled = false
        Task { [self] in
            defer { chooseApps.isEnabled = vm.webPanelURL != nil }
            guard let (data, _) = try? await URLSession.shared.data(for: URLRequest(
                      url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 5)),
                  let list = try? JSONDecoder().decode(TweakApps.self, from: data) else {
                packagesStatus.textColor = .systemRed
                packagesStatus.stringValue = "Could not get the apps from iOS."
                return
            }
            guard window.isVisible else { return }
            // A table: only the visible rows are views, and it scrolls as AppKit's lists do.
            let picker = TweakAppPicker(list.apps)
            let scroll = picker.scrollView(size: NSSize(width: 300, height: 320))

            let alert = NSAlert()
            alert.messageText = "Tweaks go into these apps"
            alert.informativeText = "Apps not chosen run as if no packages were there. An app picks up a change when it next opens; the Home Screen after Device > Restart SpringBoard. Only tweaks made for an app load into it."
            alert.accessoryView = scroll
            alert.addButton(withTitle: "Save")
            alert.addButton(withTitle: "Cancel")
            // Keyboard focus starts on Save, not on a checkbox in the list (which would scroll to it).
            alert.window.initialFirstResponder = alert.buttons[0]
            // A sheet, not runModal: this runs in a main-actor task, and a modal loop inside it
            // would hold the main queue, which AppKit's scrolling needs.
            alert.beginSheetModal(for: window) { [weak self] response in
                guard response == .alertFirstButtonReturn else { return }
                Task { await self?.saveTweakApps(picker.picked) }
            }
            DispatchQueue.main.async { picker.scrollToTop() }
        }
    }

    private func saveTweakApps(_ bundles: [String]) async {
        guard let base = vm.webPanelURL else { return }
        var request = URLRequest(url: base.appendingPathComponent("api/tweak-apps"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 5)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = try? JSONSerialization.data(withJSONObject: ["bundles": bundles])
        let status = (try? await URLSession.shared.data(for: request))
            .flatMap { ($0.1 as? HTTPURLResponse)?.statusCode }
        packagesStatus.textColor = status == 200 ? .secondaryLabelColor : .systemRed
        let count = bundles.count
        packagesStatus.stringValue = status == 200
            ? (count == 0 ? "Tweaks go into no app." : "Tweaks go into \(count) app\(count == 1 ? "" : "s").")
            : "Could not save the apps."
    }

    @objc private func changeTweaks() {
        if tweaks.state == .on {
            let alert = NSAlert()
            alert.messageText = "Load tweaks into SpringBoard and apps?"
            alert.informativeText = "Tweaks change how iOS and its apps behave, and a broken one can crash them. If SpringBoard crashes twice in a minute, iOS goes on without tweaks until it restarts, and Carryseed says which one it suspects."
            alert.addButton(withTitle: "Load Tweaks")
            alert.addButton(withTitle: "Cancel")
            guard alert.runModal() == .alertFirstButtonReturn else { tweaks.state = .off; return }
        }
        vm.device.set(tweaks.state == .on, forKey: GuestVM.tweaksKey)
        refreshPackages()
        offerRestart()
    }

    // Remove Packages… asks first, then marks the removal for the next start; Keep Packages
    // takes the mark back.
    @objc private func changeRemoval() {
        let defaults = vm.device
        if defaults.bool(forKey: GuestVM.removeKey) {
            defaults.set(false, forKey: GuestVM.removeKey)
        } else {
            let alert = NSAlert()
            alert.alertStyle = .warning
            let roothide = defaults.string(forKey: GuestVM.installedKey) == "roothide"
            alert.messageText = roothide ? "Remove the RootHide packages?" : "Remove the packages?"
            alert.informativeText = "The next start of iOS deletes " + (roothide ? "RootHide's folder" : "/var/jb") + ": every package and tweak, the package manager and its sources, and the downloaded bootstrap. The apps they brought (the package manager, a terminal) leave the Home Screen with their data.\n\nYour own apps, their data and iOS's settings stay. Settings files that tweaks wrote into iOS's preferences stay too; without the tweaks they do nothing.\n\nThis cannot be undone. Turning packages on again, of either kind, starts from a fresh download."
            alert.addButton(withTitle: "Remove")
            alert.addButton(withTitle: "Cancel")
            alert.buttons[0].hasDestructiveAction = true
            guard alert.runModal() == .alertFirstButtonReturn else { return }
            defaults.set(true, forKey: GuestVM.removeKey)
        }
        refreshPackages()
    }

    private func offerRestart() {
        if vm.active { restartForPackages.isHidden = false }
    }

    @objc private func restartPackages() {
        restartForPackages.isHidden = true
        vm.restart()
    }

    func refresh() {
        resources["vmCPU"]?.integerValue = vm.device.cpu
        resources["vmMemory"]?.integerValue = vm.device.setting("vmMemory", vm.device.model.defaultMemory, GuestVM.memoryRange)
        if vm.device.model.supportsCamera { refreshCamera() }
        refreshVM()
        refreshPackages()
        request()
    }

    @objc private func changeHeading() {
        let value = Int(heading.doubleValue.rounded())
        degrees.stringValue = "\(value)°"
        vm.device.set(value, forKey: MotionSensors.headingKey)
        motion.setAttitude(heading: value)
    }

    @objc private func changeLevel() {
        let percent = Int(slider.doubleValue.rounded())
        level.stringValue = "\(percent)%"
        request(["percent": percent])
    }

    @objc private func changeCharging() {
        request(["charging": charging.state == .on])
    }

    private func request(_ changes: [String: Any]? = nil) {
        guard !busy else { return }
        slider.isEnabled = false
        charging.isEnabled = false
        guard let base = vm.webPanelURL else {
            status.stringValue = "Battery controls are available once Linux starts."
            return
        }
        let host = base.absoluteString
        var request = URLRequest(url: base.appendingPathComponent("api/battery"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
        if let changes {
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try? JSONSerialization.data(withJSONObject: changes)
        }
        busy = true
        status.stringValue = changes == nil ? "Connecting to \(host)…" : "Saving…"
        Task {
            defer { busy = false }
            do {
                let (data, response) = try await URLSession.shared.data(for: request)
                guard (response as? HTTPURLResponse)?.statusCode == 200,
                      let reading = try? JSONDecoder().decode(Reading.self, from: data) else {
                    status.stringValue = "Web panel at \(host) could not process the battery request."
                    return
                }
                slider.integerValue = reading.percent
                level.stringValue = "\(reading.percent)%"
                charging.state = reading.charging ? .on : .off
                slider.isEnabled = true
                charging.isEnabled = true
                status.stringValue = reading.connected ? "Connected to \(host)"
                    : "Connected to \(host) — waiting for the guest battery link."
            } catch {
                status.stringValue = "Web panel not reachable. Battery control needs the web panel at \(host)."
            }
        }
    }
}

// Tells the container the Mac's time zone (POST /api/timezone), so iOS's clock is the Mac's:
// at launch, again when the Mac's zone changes, and every 10 s until the web panel answers
// (the container may start after the app). The container keeps it for the next boot.
// Looks for a newer release on GitHub: at launch (at most once a day, quietly) and from the
// app menu's Check for Updates… (always, with an answer either way). A newer version offers its
// release page; Homebrew users update with `brew upgrade --cask carryseed`.
@MainActor
private final class UpdateChecker {
    private struct Release: Decodable {
        let tagName: String
        let htmlURL: String
        let draft: Bool
        let prerelease: Bool
        enum CodingKeys: String, CodingKey {
            case tagName = "tag_name", htmlURL = "html_url", draft, prerelease
        }
    }

    private let latestURL = URL(string: "https://api.github.com/repos/everettjf/carryseed/releases/latest")!
    private let lastCheckKey = "UpdateLastCheck"
    private let skippedKey = "UpdateSkippedVersion"
    private var checking = false

    static var currentVersion: String {
        Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "0"
    }

    /// Numeric comparison of dotted versions, ignoring a leading "v": 0.10.0 > 0.9.1.
    static func isNewer(_ candidate: String, than current: String) -> Bool {
        func parts(_ v: String) -> [Int] {
            let trimmed = v.hasPrefix("v") ? String(v.dropFirst()) : v
            return trimmed.split(separator: ".").map { Int($0.prefix { $0.isNumber }) ?? 0 }
        }
        let a = parts(candidate), b = parts(current)
        for i in 0..<max(a.count, b.count) {
            let x = i < a.count ? a[i] : 0, y = i < b.count ? b[i] : 0
            if x != y { return x > y }
        }
        return false
    }

    func checkAtLaunch() {
        let defaults = UserDefaults.standard
        if let last = defaults.object(forKey: lastCheckKey) as? Date, Date().timeIntervalSince(last) < 86_400 {
            return
        }
        check(userInitiated: false)
    }

    func check(userInitiated: Bool) {
        guard !checking else { return }
        checking = true
        var request = URLRequest(url: latestURL, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 15)
        request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
        request.setValue("Carryseed/\(Self.currentVersion)", forHTTPHeaderField: "User-Agent")
        URLSession.shared.dataTask(with: request) { data, response, _ in
            let release = (response as? HTTPURLResponse)?.statusCode == 200
                ? data.flatMap { try? JSONDecoder().decode(Release.self, from: $0) } : nil
            DispatchQueue.main.async { self.finish(release, userInitiated: userInitiated) }
        }.resume()
    }

    private func finish(_ release: Release?, userInitiated: Bool) {
        checking = false
        let defaults = UserDefaults.standard
        guard let release, !release.draft, !release.prerelease else {
            if userInitiated { inform("Couldn’t check for updates",
                                      "GitHub could not be reached. Try again later.") }
            return
        }
        defaults.set(Date(), forKey: lastCheckKey)
        let version = release.tagName.hasPrefix("v") ? String(release.tagName.dropFirst()) : release.tagName
        let current = Self.currentVersion
        guard Self.isNewer(version, than: current) else {
            if userInitiated { inform("Carryseed is up to date",
                                      "Version \(current) is the newest version available.") }
            return
        }
        if !userInitiated, defaults.string(forKey: skippedKey) == version { return }

        let alert = NSAlert()
        alert.messageText = "Carryseed \(version) is available"
        alert.informativeText = "You have version \(current). Download the new version from its release page, "
            + "or if you installed with Homebrew, run:\n\nbrew upgrade --cask carryseed"
        alert.icon = NSApp.applicationIconImage
        alert.addButton(withTitle: "Download")
        alert.addButton(withTitle: "Later")
        if !userInitiated { alert.addButton(withTitle: "Skip This Version") }
        switch alert.runModal() {
        case .alertFirstButtonReturn:
            if let url = URL(string: release.htmlURL) { NSWorkspace.shared.open(url) }
        case .alertThirdButtonReturn:
            defaults.set(version, forKey: skippedKey)
        default:
            break
        }
    }

    private func inform(_ title: String, _ text: String) {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = text
        alert.icon = NSApp.applicationIconImage
        alert.runModal()
    }
}

@MainActor
private final class TimeZoneSync {
    private let vm: GuestVM
    init(vm: GuestVM) { self.vm = vm }
    private var sent: String?
    private var retry: Timer?

    func send() {
        retry?.invalidate()
        retry = nil
        NSTimeZone.resetSystemTimeZone()
        let zone = TimeZone.current.identifier
        guard zone != sent, let base = vm.webPanelURL else { return }
        var request = URLRequest(url: base.appendingPathComponent("api/timezone"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = try? JSONSerialization.data(withJSONObject: ["zone": zone])
        Task { [self] in
            let status = (try? await URLSession.shared.data(for: request))
                .flatMap { ($0.1 as? HTTPURLResponse)?.statusCode }
            if status == 200 {
                sent = zone
            } else if status == 400 {
                FileHandle.standardError.write(Data("time zone \(zone): not in iOS's zone data\n".utf8))
                sent = zone
            } else {
                retry = Timer.scheduledTimer(withTimeInterval: 10, repeats: false) { [weak self] _ in
                    MainActor.assumeIsolated { self?.send() }
                }
            }
        }
    }
}

// Gives iOS a position (POST /api/location): a fixed one (Waikiki, Honolulu, until the user picks
// a place), this Mac's from Core Location (macOS asks the user once, only when this is chosen),
// or none. iOS has no GPS here; the container hands
// the position to locationd as a simulated location and gives it again after each boot.
// Sent when it moves 20 m or more, when the choice changes, and every 10 s until the web panel
// answers (the container may start after the app).
@MainActor
final class LocationSync: NSObject, CLLocationManagerDelegate {
    enum Mode: String { case mac, custom, none }

    private let vm: GuestVM
    private var defaults: Device { vm.device }
    private let manager = CLLocationManager()
    private var sent: [String: Any]?
    private var latest: CLLocation?
    private var retry: Timer?
    private var started = false
    var changed: (() -> Void)?

    // Where iOS is until the user chooses: no position of theirs is read, so macOS asks nothing.
    static let defaultPlace = CLLocationCoordinate2D(latitude: 21.2766, longitude: -157.8275)

    private(set) var mode: Mode {
        get { Mode(rawValue: defaults.string(forKey: "LocationMode") ?? "") ?? .custom }
        set { defaults.set(newValue.rawValue, forKey: "LocationMode") }
    }

    // The place the user picked, if any.
    private var picked: CLLocationCoordinate2D? {
        let pair = (defaults.array(forKey: "LocationCustom") ?? []).compactMap {
            ($0 as? NSNumber)?.doubleValue ?? ($0 as? String).flatMap(Double.init)
        }
        guard pair.count == 2 else { return nil }
        let coordinate = CLLocationCoordinate2D(latitude: pair[0], longitude: pair[1])
        return CLLocationCoordinate2DIsValid(coordinate) ? coordinate : nil
    }

    var custom: CLLocationCoordinate2D? { picked ?? Self.defaultPlace }

    var macCoordinate: CLLocationCoordinate2D? { latest?.coordinate }

    var denied: Bool {
        let status = manager.authorizationStatus
        return status == .denied || status == .restricted
    }

    init(vm: GuestVM) {
        self.vm = vm
        super.init()
        manager.delegate = self
        manager.desiredAccuracy = kCLLocationAccuracyHundredMeters
        manager.distanceFilter = 20
    }

    func stop() {
        started = false
        retry?.invalidate()
        manager.stopUpdatingLocation()
        MapPicker.close(self)
    }

    func start() {
        started = true
        apply()
    }

    func resend() {
        sent = nil
        send()
    }

    func use(_ newMode: Mode, coordinate: CLLocationCoordinate2D? = nil) {
        if let coordinate { defaults.set([coordinate.latitude, coordinate.longitude], forKey: "LocationCustom") }
        mode = newMode
        apply()
    }

    private func apply() {
        guard started else { changed?(); return }
        if mode == .mac {
            manager.requestWhenInUseAuthorization()
            manager.startUpdatingLocation()
        } else {
            manager.stopUpdatingLocation()
        }
        send()
        changed?()
    }

    private var body: [String: Any]? {
        switch mode {
        case .none:
            return ["off": true]
        case .custom:
            guard let c = custom else { return ["off": true] }
            return ["latitude": c.latitude, "longitude": c.longitude, "accuracy": 5.0]
        case .mac:
            guard let l = latest, l.horizontalAccuracy > 0 else { return nil }
            return ["latitude": l.coordinate.latitude, "longitude": l.coordinate.longitude,
                    "accuracy": min(l.horizontalAccuracy, 99_999)]
        }
    }

    private func same(_ a: [String: Any]?, _ b: [String: Any]) -> Bool {
        guard let a else { return false }
        if (a["off"] as? Bool) == true || (b["off"] as? Bool) == true {
            return (a["off"] as? Bool) == (b["off"] as? Bool)
        }
        let la = CLLocation(latitude: a["latitude"] as? Double ?? 0, longitude: a["longitude"] as? Double ?? 0)
        let lb = CLLocation(latitude: b["latitude"] as? Double ?? 0, longitude: b["longitude"] as? Double ?? 0)
        return la.distance(from: lb) < 20
    }

    private func send() {
        retry?.invalidate()
        retry = nil
        guard let body, !same(sent, body), let base = vm.webPanelURL else { return }
        var request = URLRequest(url: base.appendingPathComponent("api/location"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = try? JSONSerialization.data(withJSONObject: body)
        Task { [self] in
            let status = (try? await URLSession.shared.data(for: request))
                .flatMap { ($0.1 as? HTTPURLResponse)?.statusCode }
            if status == 200 || status == 400 {
                sent = body
            } else {
                retry = Timer.scheduledTimer(withTimeInterval: 10, repeats: false) { [weak self] _ in
                    MainActor.assumeIsolated { self?.send() }
                }
            }
        }
    }

    // One line for Settings: what iOS is given now.
    var summary: String {
        switch mode {
        case .none:
            return "\(vm.device.model.os) gets no position."
        case .custom:
            guard let c = picked else {
                return "\(vm.device.model.os) is at Waikiki, Honolulu. Choose This Mac's Location to use where you are."
            }
            return String(format: "\(vm.device.model.os) is at %.5f, %.5f.", c.latitude, c.longitude)
        case .mac:
            if denied { return "Not allowed: turn on Carryseed in System Settings > Privacy & Security > Location Services." }
            if !CLLocationManager.locationServicesEnabled() { return "Location Services are off on this Mac." }
            guard let l = latest else { return "Waiting for this Mac's location…" }
            return String(format: "\(vm.device.model.os) is at %.5f, %.5f (±%.0f m), this Mac's location.",
                          l.coordinate.latitude, l.coordinate.longitude, l.horizontalAccuracy)
        }
    }

    nonisolated func locationManager(_ manager: CLLocationManager, didUpdateLocations locations: [CLLocation]) {
        guard let last = locations.last else { return }
        MainActor.assumeIsolated {
            latest = last
            if mode == .mac { send() }
            changed?()
        }
    }

    nonisolated func locationManager(_ manager: CLLocationManager, didFailWithError error: Error) {}

    nonisolated func locationManagerDidChangeAuthorization(_ manager: CLLocationManager) {
        MainActor.assumeIsolated {
            if mode == .mac, started { manager.startUpdatingLocation() }
            changed?()
        }
    }
}

@MainActor
private final class DeviceController: NSObject, NSWindowDelegate, NSToolbarDelegate, NSMenuDelegate, NSMenuItemValidation {
    /// A device window's title: "Carryseed - iPhone 18 Pro".
    static func title(_ name: String) -> String { "Carryseed - " + name }

    unowned let app: AppDelegate
    private(set) var closing = false
    private lazy var location = LocationSync(vm: vm)
    private lazy var cameraLink = CameraLink(device: vm.device)
    private let panel: PanelLink
    let vm: GuestVM
    private var audio: AudioLink?
    private let view: PanelView
    private var chrome: DeviceChrome?
    let window: NSWindow
    private var timer: Timer?
    private var latestImage: CGImage?
    private var hostLive = false  // gpu-host's layer has iOS's picture
    private var hostFPS = (value: 0, at: 0.0)
    private var everyPicture = true  // what the panel link was last asked for (takePictures)
    private var screenshotDue = false  // somebody waits for the picture on the screen now:
    private var whenDue: [(CGImage) -> Void] = []  // Screenshot, or a snapshot
    private var visible = false
    private var wasDark = false
    private var presented = 0
    private var fps = 0
    private var fpsStart = ProcessInfo.processInfo.systemUptime
    private var buttonsDown: [Int: UInt64] = [:]
    private var queuedPresses: [Int: Int] = [:]
    private var installing = false
    private var installQueue: [URL] = []
    private var installBatch = 0  // how many the current run of installs has taken, for "2 of 3"
    private var installFailures: [String] = []
    let appsMenu = NSMenu(title: "Apps")
    private var installedApps: [InstalledApp] = []
    private var hideStatus: Task<Void, Never>?
    private var connection = "Paused"
    private var showHUD = false
    weak var settings: Settings?
    private var installTask: Task<Void, Never>?
    private var storeInstallTask: Task<String?, Never>?
    private var removalWatch: Task<Void, Never>?
    private var safeModeWatch: Task<Void, Never>?
    private let hostDisplay = HostDisplay()
    private var started = false
    // `1`: start iOS at launch, as before 0.2.6, for scripts that drive the app.
    private let autoStart = ProcessInfo.processInfo.environment["CARRYSEED_AUTOSTART"] == "1"
    private var pasteHook: NSObjectProtocol?
    private let keepConnected = ["CARRYSEED_KEEP_CONNECTED", "PIPSILL_KEEP_CONNECTED"]  // the latter: the name before 0.2
        .contains { ProcessInfo.processInfo.environment[$0] == "1" }

    init(device: Device, app: AppDelegate) {
        self.app = app
        vm = GuestVM(device: device)
        let panel = PanelLink(heading: device.integer(forKey: MotionSensors.headingKey))
        self.panel = panel
        // An iPhone Duo has a hinge: as it was left, shut at first.
        if device.model.hasHinge {
            // As far open as it was left ("Unfolded": how 0.8.5 kept it, shut or flat).
            hingeTarget = device.string(forKey: Self.hingeKey).flatMap(Float.init)
                ?? (device.bool(forKey: Self.unfoldedKey) ? 180 : 0)
            hingeAngle = hingeTarget
            panel.motion.setHinge(hingeAngle)
        }
        view = PanelView(link: panel, vm: vm)
        let pixels = device.model.pixels
        let initialSize: CGSize = switch device.model.family {
        case .watch: pixels
        case .vision, .tv: CGSize(width: 960, height: 960 * pixels.height / pixels.width)
        case .home: CGSize(width: 544, height: 544)
        case .phone, .pad: CGSize(width: 320, height: 320 * pixels.height / pixels.width)
        }
        window = PanelWindow(contentRect: CGRect(origin: .zero, size: initialSize),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
        super.init()
        hostDisplay.changed = { [weak self] context, size, live in
            guard let self else { return }
            hostSized = context != 0 && vm.device.model.hasHinge
            if hostSized { panelSized(size) }
            view.showHost(context: context, size: size, live: live)
            hostLive = context != 0 && live
            present()
        }
        hostDisplay.rate = { [weak self] fps in
            self?.hostFPS = (fps, ProcessInfo.processInfo.systemUptime)
            self?.present()
        }
        hostDisplay.start(display: vm.displaySocket)
        panel.changed = { [weak self] in self?.present() }
        let id = vm.device.id
        view.userActed = { ControlService.shared.userActed(id) }
        view.agentBar.toggle = { [weak self] in self?.toggleAgentsStopped(nil) }
        view.agentBar.setStopped(ControlService.shared.stopped)
        view.drop = { [weak self] files in
            self?.take(files)
            return self != nil
        }
        window.contentView = view
        window.delegate = self
        window.isReleasedWhenClosed = false
        window.title = Self.title(device.name)
        window.collectionBehavior.insert(.fullScreenPrimary)
        let toolbar = NSToolbar(identifier: "Device")
        if [.phone, .pad].contains(device.model.family), !device.model.hasHinge {
            let menu = NSMenu()
            var primary: [NSToolbarItem] = []
            for id in toolbarDefaultItemIdentifiers(toolbar) {
                guard let item = self.toolbar(toolbar, itemForItemIdentifier: id, willBeInsertedIntoToolbar: false) else { continue }
                if Self.headerItems.contains(id) {
                    primary.append(item)
                    continue
                }
                if id == Self.lock.id || id == Self.pasteItem || id == Self.settingsItem { menu.addItem(.separator()) }
                // Toolbar overflow representations can depend on the original toolbar
                // item. Bind each command directly to the same target as its button.
                let button = item.view as? NSButton
                let entry = NSMenuItem(title: item.label, action: button?.action ?? item.action, keyEquivalent: "")
                entry.target = button?.target ?? item.target
                entry.tag = item.tag
                entry.image = button?.image ?? item.image
                menu.addItem(entry)
            }
            menu.addItem(.separator())
            menu.addItem(withTitle: "Always Show Controls", action: #selector(toggleControls(_:)), keyEquivalent: "")
                .target = self
            chrome = DeviceChrome(window: window, panel: view, name: device.name, shape: initialSize,
                                  primary: primary, menu: menu)
        } else {
            window.titleVisibility = .visible
            window.toolbarStyle = device.model.family == .phone || device.model.family == .watch ? .expanded : .unifiedCompact
            toolbar.delegate = self
            toolbar.displayMode = .iconOnly
            toolbar.sizeMode = .small
            window.toolbar = toolbar
        }
        setPanelShape(initialSize)
        let frame = device.legacy ? "CarryseedMain" : "CarryseedDevice-" + device.id
        // The upright minimum would cut a frame saved turned: it is read without, and has it after.
        if chrome != nil { window.contentMinSize = .zero }
        let restored = window.setFrameUsingName(frame)
        if chrome != nil { setPanelShape(initialSize) }
        if !restored {
            let startWidth: CGFloat = switch device.model.family {
            case .watch: pixels.width
            case .vision, .tv: 960
            case .phone, .pad, .home: pixels.width / device.model.scale
            }
            resizeWindow(width: startWidth)
            window.center()
            if let other = NSApp.windows.first(where: { $0 is PanelWindow && $0.isVisible }) {
                let point = NSPoint(x: other.frame.minX + 26, y: other.frame.maxY - 26)
                window.cascadeTopLeft(from: point)
            }
        } else {
            // A saved frame keeps neither the shape nor the minimum (one saved turned to
            // landscape, or by an older build), and the setup page does not fit a short one:
            // keep its width and top, take the device's shape. One saved turned to landscape
            // keeps the picture's scale: its height is the upright width.
            var content = window.contentRect(forFrameRect: window.frame).size
            content.width -= padding.width
            content.height -= padding.height
            if chrome != nil, content.width > content.height { content.width = content.height }
            let height = content.width * initialSize.height / initialSize.width
            if abs(content.height - height) > 1 || content.width < window.contentMinSize.width - padding.width {
                let top = window.frame.maxY
                resizeWindow(width: content.width)
                window.setFrameTopLeftPoint(NSPoint(x: window.frame.minX, y: top))
                window.setFrame(window.constrainFrameRect(window.frame, to: window.screen ?? NSScreen.main),
                                display: false)
            }
        }
        // Naming the frame reads the saved one again: without this, one saved turned to landscape
        // comes back over the shape just given.
        window.saveFrame(usingName: frame)
        window.setFrameAutosaveName(frame)
        // An iPhone Duo's window was saved in the shape of the screen it was on, at a scale
        // of its panels and about a middle: its screens come back at that scale and about
        // that middle, whichever of them the saved frame was of.
        if device.model.hasHinge, restored,
           let scale = device.string(forKey: Self.foldScaleKey).flatMap(Double.init), scale > 0.02 {
            foldScale = CGFloat(scale)
            foldMiddle = window.frame.midX
        }
        appsMenu.delegate = self
        NotificationCenter.default.addObserver(view, selector: #selector(PanelView.menuAction(_:)),
                                               name: NSMenu.willSendActionNotification, object: nil)
        location.changed = { [weak self] in self?.settings?.refreshLocation() }
        vm.shouldStart = { [weak self] in
            guard let self, !self.closing else { return false }
            return self.app.allowStart(self.vm) && !self.closing
        }
        view.wake = { [weak self] in
            guard let self, self.wasDark, self.view.session != nil else { return false }
            self.press(0x30)
            return true
        }
        updateVisibility()
        // What comes from iOS is shown as it comes (panel.changed, hostDisplay.changed); this is for
        // what only time changes, the status and its frame rate.
        let timer = Timer(timeInterval: 0.5, target: self, selector: #selector(present), userInfo: nil, repeats: true)
        timer.tolerance = 0.25
        self.timer = timer
        RunLoop.main.add(timer, forMode: .common)
        vm.changed = { [weak self] in self?.vmChanged() }
        view.showStart { [weak self] in self?.startVM() }
    }

    func nameChanged() {
        window.title = Self.title(vm.device.name)
        chrome?.name = vm.device.name
    }

    /// What the control service knows of this device (ControlService.swift).
    var controlDevice: ControlDevice {
        let model = vm.device.model
        let on = vm.running && vm.ports.count == 5 && !closing
        return ControlDevice(id: vm.device.id, name: vm.device.name, model: model.name, system: model.os,
                             version: model.system.version, build: model.system.build, family: model.family.rawValue, state: vm.active ? vm.state : "Stopped",
                             panelPort: on ? vm.ports[0] : nil, web: on ? vm.webPanelURL : nil,
                             turn: view.turn, front: window.isMainWindow, develop: vm.develops,
                             packages: model.capabilities.packages,
                             relay: on ? vm.forwardSocket : nil)
    }

    // An agent's side of the window (ControlService): what it does, whether agents are stopped,
    // and the question whether it may do something.
    func showAgent(_ mark: ControlMark) {
        guard !closing else { return }
        view.showAgent(mark)
    }

    func agentsStopped(_ stopped: Bool) { view.agentBar.setStopped(stopped) }

    /// Stop: the assistant's task here, if one runs, and agents where any has just acted; else
    /// agents, or, where they are stopped, lets them go on.
    @objc func toggleAgentsStopped(_ sender: Any?) {
        if let assistant, assistant.model.running {
            assistant.model.stop()
            if !ControlService.shared.agentActedLately { return }
            ControlService.shared.setStopped(true)
        } else {
            ControlService.shared.setStopped(!ControlService.shared.stopped)
        }
    }

    // The assistant (AssistantPanel.swift): made when it is first asked for.
    fileprivate(set) var assistant: AssistantPanel?
    private var assistantPanel: AssistantPanel {
        if let assistant { return assistant }
        let model = vm.device.model
        let made = AssistantPanel(model: AssistantModel(device: vm.device.id, name: vm.device.name, family: model.family.rawValue,
                                                        system: model.os), parent: window)
        made.model.deviceChanged(up: controlDevice.panelPort != nil)
        assistant = made
        return made
    }

    @objc func showAssistant(_ sender: Any?) { assistantPanel.toggle() }

    /// For tests (ControlService's `talk`): the voice with a sound file for a microphone.
    func talk(sound: String?, seconds: Double, done: @escaping ([[String: Any]]) -> Void) -> Bool {
        let panel = assistantPanel
        if !panel.isVisible { panel.open() }
        guard panel.model.voice == .off else { return false }
        // (A panel just opened looks for the sign-in first, and shows no microphone until then.)
        if panel.model.phase == .checking {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) {
                if !self.talk(sound: sound, seconds: seconds, done: done) { done([["kind": "state", "text": "not ready"]]) }
            }
            return true
        }
        AssistantVoice.testSound = sound
        let began = ProcessInfo.processInfo.systemUptime
        panel.model.toggleVoice()
        DispatchQueue.main.asyncAfter(deadline: .now() + seconds) {
            done(panel.model.record(since: began) + [["kind": "state", "text": "voice \(panel.model.voice), running \(panel.model.running)"]])
            panel.model.endVoice()
        }
        return true
    }

    /// For tests (ControlService's `ask`).
    func ask(_ task: String, show: Bool, done: @escaping (AssistantRunner.Event, AssistantRunner.Stats) -> Void) -> Bool {
        let panel = assistantPanel
        if show && !panel.isVisible { panel.open() }
        guard !panel.model.running else { return false }
        panel.model.run(task, done: done)
        return true
    }

    func askAgent(title: String, detail: String, answer: @escaping (Bool) -> Void) -> () -> Void {
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = title
        alert.informativeText = detail
        // Return, and a click that was meant for something else, do not allow.
        alert.addButton(withTitle: "Don\u{2019}t Allow")
        alert.addButton(withTitle: "Allow")
        var answered = false
        NSApp.activate(ignoringOtherApps: true)
        window.makeKeyAndOrderFront(nil)
        alert.beginSheetModal(for: window) { response in
            guard !answered else { return }
            answered = true
            answer(response == .alertSecondButtonReturn)
        }
        return { [weak window] in
            guard !answered else { return }
            answered = true
            window?.endSheet(alert.window)
        }
    }

    func open(start: Bool) {
        guard !closing else { return }
        window.makeKeyAndOrderFront(nil)
        updateVisibility()
        if start || autoStart { startVM() }
        if ProcessInfo.processInfo.environment["CARRYSEED_ASSISTANT_DEMO"] != nil { assistantPanel.open() }
        // (CARRYSEED_TEST_PASTE=1, for tests that cannot press keys in the window: the
        // notification <bundle identifier>.paste stands for Command-V, or with the object
        // "button" for the toolbar's Paste; "copy" for Command-C typed into iOS; "front" and
        // "leave" for the window's becoming the key window and ceasing to be it; "drop PATH" for
        // a file dropped on it; "files" for Device > Files….)
        if pasteHook == nil, ProcessInfo.processInfo.environment["CARRYSEED_TEST_PASTE"] == "1" {
            pasteHook = DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name((Bundle.main.bundleIdentifier ?? "dev.carryseed.panel") + ".paste"), object: nil, queue: .main) { [weak self] note in
                guard let self else { return }
                let what = note.object as? String
                if what == "copy" { self.view.iosCopied() }
                else if what == "front" { self.view.noteIOSClipboard() }
                else if what == "leave" { self.view.takeIOSClipboard() }
                else if what == "files" { self.app.showFiles(of: self.vm.device) }
                else if let what, what.hasPrefix("drop ") { _ = self.view.drop?([URL(fileURLWithPath: String(what.dropFirst(5)))]) }
                else { fputs("paste hook: \(self.view.pasteMacClipboard(always: what == "button"))\n", stderr) }
            }
        }
    }

    // iOS starts when asked: the Start iOS button, or an app to install.
    private func startVM() {
        // (A model this Mac cannot run stays at its page, which says why.)
        guard !closing, !vm.active, vm.device.model.unavailable == nil else { return }
        vm.start()
    }

    private func connect(panelPort: UInt16, audioPort: UInt16, volumePort: UInt16, cameraPort: UInt16) {
        if audio == nil {
            panel.port = panelPort
            audio = AudioLink(port: audioPort, volumePort: volumePort)
            audio?.changed = { [weak self] level in
                DispatchQueue.main.async { self?.view.volume.show(level) }
            }
            audio?.start()
            if vm.device.model.supportsCamera { cameraLink.start(port: cameraPort) }
            app.syncZone(vm)
            location.start()
        } else {
            app.syncZone(vm)
            location.resend()
        }
        panel.setVisible(visible)
    }

    private func vmChanged() {
        app.refreshDevices()
        guard !closing else { return }
        started = vm.state != "Stopped"
        assistant?.model.deviceChanged(up: controlDevice.panelPort != nil)
        if !started {
            view.showStart { [weak self] in self?.startVM() }
        } else if chrome == nil {
            view.showSetup(false)
        }
        if vm.running, vm.ports.count == 5 {
            connect(panelPort: vm.ports[0], audioPort: vm.ports[1], volumePort: vm.ports[3],
                    cameraPort: vm.ports[4])
        } else {
            panel.setVisible(false)
        }
        settings?.refreshVM()
        settings?.refreshPackages()
        watchSafeMode()
        finishRemoval()
        present()
    }

    // Remove Packages: once iOS, started with it, reports /var/jb gone, the mark goes, so later
    // starts do not try again.
    private func finishRemoval() {
        removalWatch?.cancel()
        guard vm.running, vm.packages == "remove", let base = vm.webPanelURL else { return }
        let request = URLRequest(url: base.appendingPathComponent("api/packages"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
        removalWatch = Task { [weak self] in
            for _ in 0..<30 {
                guard !Task.isCancelled else { return }
                if let (data, _) = try? await URLSession.shared.data(for: request),
                   let state = try? JSONDecoder().decode(PackagesState.self, from: data),
                   state.installed == false, state.error == nil, !Task.isCancelled {
                    if let vm = self?.vm, vm.packages == "remove" { vm.device.set(false, forKey: GuestVM.removeKey) }
                    self?.settings?.refreshPackages()
                    return
                }
                try? await Task.sleep(for: .seconds(10))
            }
        }
    }

    // With tweaks on, a notice when ikernel has started SpringBoard without them (safe mode,
    // /private/var/idroid/safe-mode.txt), once a start of iOS.
    private func watchSafeMode() {
        guard vm.running, vm.packages == "sileo,tweaks" || vm.packages == "roothide" else {
            safeModeWatch?.cancel()
            safeModeWatch = nil
            return
        }
        guard safeModeWatch == nil else { return }
        safeModeWatch = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(10))
                guard let base = self?.vm.webPanelURL else { continue }
                let request = URLRequest(url: base.appendingPathComponent("api/packages"),
                                         cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 3)
                guard let (data, _) = try? await URLSession.shared.data(for: request),
                      let state = try? JSONDecoder().decode(PackagesState.self, from: data),
                      let report = state.safeMode, !Task.isCancelled else { continue }
                self?.showSafeMode(report)
                return
            }
        }
    }

    private func showSafeMode(_ report: String) {
        var fields: [String: String] = [:]
        for line in report.split(separator: "\n") {
            let parts = line.split(separator: "=", maxSplits: 1)
            if parts.count == 2 { fields[String(parts[0])] = String(parts[1]) }
        }
        let culprit = fields["culprit"].flatMap { $0 == "unknown" ? nil : $0 }
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = "SpringBoard is running without tweaks"
        var text = "SpringBoard crashed \(fields["crashes"] ?? "2") times with tweaks loaded, so iOS went on without them."
        if let culprit {
            text += fields["exact"] == "1" ? " The crash was in \(culprit)." : " The likeliest cause is \(culprit)."
        }
        text += " Remove or update the tweak in the package manager, then restart iOS to load tweaks again."
        alert.informativeText = text
        alert.addButton(withTitle: "OK")
        alert.addButton(withTitle: "Restart iOS")
        // A sheet, not a modal alert: it comes while iOS runs, and a modal one would hold up the
        // main thread and with it the links to the VM until it is closed.
        alert.beginSheetModal(for: window) { [vm] response in
            if response == .alertSecondButtonReturn { vm.restart() }
        }
    }

    func windowDidChangeOcclusionState(_ notification: Notification) { updateVisibility() }
    func windowDidMiniaturize(_ notification: Notification) { updateVisibility() }
    func windowDidEndLiveResize(_ notification: Notification) {
        foldMiddle = nil
        scaleChosen()
    }

    // The user gave the window a size: an iPhone Duo's panels keep that scale from here on,
    // through its folds and to the next time it starts.
    private func scaleChosen() {
        foldScale = nil
        let height = view.displaySize.height
        guard vm.device.model.hasHinge, height > 0, view.bounds.height > 0 else { return }
        foldScale = view.bounds.height / height
        vm.device.set(String(Double(view.bounds.height / height)), forKey: Self.foldScaleKey)
    }
    func windowDidDeminiaturize(_ notification: Notification) { updateVisibility() }
    func windowDidBecomeKey(_ notification: Notification) {
        window.makeFirstResponder(view)
        app.focus(self)
        view.noteIOSClipboard()
    }
    func windowDidResignKey(_ notification: Notification) {
        app.focus(nil)
        view.releaseKeys()
        view.cancelTouch()
        view.takeIOSClipboard()
    }

    func releaseKeys() { view.releaseKeys() }

    func windowWillClose(_ notification: Notification) {
        closing = true
        AppStoreWindow.close(deviceID: vm.device.id)
        window.setFrameAutosaveName("")
        view.showSetup(false)
        removalWatch?.cancel()
        hideStatus?.cancel()
        installTask?.cancel()
        storeInstallTask?.cancel()
        installQueue.removeAll()
        safeModeWatch?.cancel()
        location.stop()
        hostDisplay.setShowing(false)
        view.cancelTouch()
        view.releaseKeys()
        panel.setVisible(false)
        timer?.invalidate()
        app.closed(self)
    }

    private func updateVisibility() {
        guard !closing else { return }
        // CARRYSEED_KEEP_CONNECTED=1: stay on the panel link while covered by other windows too
        // (for a screen recorder, or a tool that drives the window in the background).
        let value = window.isVisible && !window.isMiniaturized
            && (keepConnected || window.occlusionState.contains(.visible))
        guard value != visible else { return }
        if !value {
            view.releaseKeys()
            view.cancelTouch()
        }
        visible = value
        panel.setVisible(value && audio != nil && vm.running)
        hostDisplay.setShowing(value)
        present()
    }

    // The panel link's pictures are for when gpu-host's layer has none (a layer of the window's
    // behind it) and for the first one, which says iOS is up; and for a screenshot.
    private func choosePictures() {
        let every = !hostLive || latestImage == nil || screenshotDue
        guard every != everyPicture, let session = view.session else { return }
        if panel.takePictures(every, session: session) { everyPicture = every }
    }

    @objc private func present() {
        let snapshot = panel.takeSnapshot()
        let now = ProcessInfo.processInfo.systemUptime
        if view.session != snapshot.session {
            view.cancelTouch()
            view.session = snapshot.session
            everyPicture = true  // a new connection's way
            latestImage = nil
            presented = 0
            fps = 0
            fpsStart = now
            view.display(nil)
        }

        if let image = snapshot.image {
            let size = CGSize(width: image.width, height: image.height)
            // An iPhone Duo's panel is gpu-host's display's while there is one: a picture of
            // the link that comes after it (the first, of the outer screen, as a phone left
            // unfolded starts) must not put the window back to that screen's shape.
            if !hostSized { panelSized(size) }
            latestImage = image
            if screenshotDue {
                takeDue(image)
            }
        }
        choosePictures()

        if !snapshot.powered && !wasDark {
            view.display(nil)
        } else if snapshot.powered, let latestImage, snapshot.image != nil || wasDark {
            view.display(latestImage)
            presented += 1
        }
        wasDark = !snapshot.powered

        if now - fpsStart >= 1 {
            fps = hostLive ? (now - hostFPS.at < 1.5 ? hostFPS.value : 0)
                : Int((Double(presented) / (now - fpsStart)).rounded())
            presented = 0
            fpsStart = now
        }
        let state = !started ? "Not started" : vm.state == "Stopping" ? "Stopping \(vm.device.model.os)…"
            : !visible ? "Paused" : snapshot.session == nil ? "Waiting for the Carryseed service…"
            : latestImage == nil ? "Starting \(vm.device.model.os)…" : "Connected"
        if connection != state {
            connection = state
            settings?.connection.stringValue = state
        }
        if started {
            view.showSetup(latestImage == nil && visible,
                           revealingLiveFrame: latestImage != nil && visible && snapshot.powered && vm.running)
        }
        if showHUD, let image = latestImage {
            let text = "\(image.width) × \(image.height)   \(fps) fps"
            if view.hud.label.stringValue != text { view.hud.label.stringValue = text }
        }
        chrome?.waiting = latestImage == nil
        let hideHUD = !showHUD || latestImage == nil || wasDark
        if view.hud.isHidden != hideHUD { view.hud.isHidden = hideHUD }
    }

    private var padding: CGSize { chrome == nil ? .zero : DeviceChrome.extra }

    private func setPanelShape(_ size: CGSize) {
        if let chrome { chrome.shape = size } else { window.contentAspectRatio = size }
        let minimum = minimumSize(for: size)
        window.contentMinSize = CGSize(width: minimum.width + padding.width, height: minimum.height + padding.height)
    }

    // The rim is a fixed number of points. Keep the aspect ratio of the display inside it.
    func windowWillResize(_ sender: NSWindow, to proposed: NSSize) -> NSSize {
        guard let chrome, sender.inLiveResize, !sender.styleMask.contains(.fullScreen) else { return proposed }
        let ratio = chrome.shape.width / chrome.shape.height
        let delta = sender.frame.size
        let vertical = abs(proposed.height - delta.height) * ratio > abs(proposed.width - delta.width)
        let width = vertical ? (proposed.height - padding.height) * ratio : proposed.width - padding.width
        return CGSize(width: width + padding.width, height: width / ratio + padding.height)
    }

    private func resizeWindow(width: CGFloat) {
        guard !window.styleMask.contains(.fullScreen) else { return }
        let screen = window.screen ?? NSScreen.main
        let available = screen?.visibleFrame ?? CGRect(x: 0, y: 0, width: 800, height: 800)
        let ratio = chrome?.shape ?? window.contentAspectRatio
        let chrome = window.frameRect(forContentRect: .zero).height
        let limit = (available.height - chrome - padding.height) * ratio.width / ratio.height
        let w = max(window.contentMinSize.width - padding.width, min(width, limit, available.width - padding.width))
        let size = CGSize(width: w + padding.width, height: w * ratio.height / ratio.width + padding.height)
        window.setContentSize(size)
        window.setFrame(window.constrainFrameRect(window.frame, to: screen), display: true)
    }

    @objc func zoomDisplay(_ sender: NSMenuItem) {
        let actual = (view.panelSize == .zero ? vm.device.model.pixels : view.shapeSize).width / vm.device.model.scale
        resizeWindow(width: sender.tag == 0 ? actual : view.bounds.width * (sender.tag > 0 ? 1.1 : 1/1.1))
        scaleChosen()
    }

    @objc func toggleControls(_ sender: Any?) {
        UserDefaults.standard.set(!DeviceChrome.always, forKey: DeviceChrome.alwaysKey)
        app.controlsChanged()
    }

    func controlsChanged() { chrome?.alwaysChanged() }

    @objc func toggleHUD(_ sender: NSMenuItem) {
        showHUD.toggle()
        sender.state = showHUD ? .on : .off
    }

    private func confirm(_ message: String) {
        view.confirmation.showTemporarily(message)
    }

    private func minimumSize(for size: CGSize) -> CGSize {
        let width = vm.device.model.family == .watch ? size.width / vm.device.model.scale : 300
        return CGSize(width: width, height: width * size.height / size.width)
    }

    // The panel's size, from its picture or from gpu-host's display. Where it is another than
    // before (an iPhone Duo's other screen), the picture keeps its scale: points of the window
    // a pixel of the panel.
    private var hostSized = false
    private func panelSized(_ size: CGSize) {
        guard size.width > 0, size.height > 0, size != view.panelSize else { return }
        let before = view.shapeSize
        let scale = foldScale ?? (before.width > 0 ? view.bounds.width / before.width : 0)
        if vm.device.model.hasHinge && scale > 0 && foldScale == nil {
            foldScale = scale
            vm.device.set(String(Double(scale)), forKey: Self.foldScaleKey)
        }
        let first = view.panelSize == .zero
        view.panelSize = size
        if vm.device.model.hasHinge {
            // The inner panel is scanned on its side: iOS draws its wide layout a quarter turn
            // round in it, as the phone is held open like a book. It is drawn folded as far
            // as the hinge is: from as wide as the outer screen it came after, opening.
            let inner = size != vm.device.model.pixels
            view.turn = (inner ? -1 : 0) + held
            if first {
                foldShown = foldAim
                view.swing = inner ? 0 : swingAim
            } else if inner {
                // As wide as the outer screen and what showed of the other half beside it.
                foldShown = 1 - acos(min(1, (1 + view.swing) / 2)) / (.pi / 3)
                view.swing = 0
            } else {
                // And back: as much of the other half as the leaves were wide.
                view.swing = view.spread.map { _ in max(0, 2 * cos((1 - foldShown) * .pi / 3) - 1) } ?? view.swing
            }
            view.spread = inner ? foldShown : nil
            if held != 0 { (view.spread, view.swing) = (nil, 0) }
            runFold()
        }
        view.needsLayout = true
        let width = scale > 0 ? view.shapeSize.width * scale : view.bounds.width
        if vm.device.model.hasHinge && (!first || foldScale != nil) {
            // An iPhone Duo's window folds about its middle, whichever screen comes when.
            aboutMiddle { fitWindowToPicture(width: width) }
        } else {
            fitWindowToPicture(width: width)
        }
    }

    // The window resized about its middle, as an iPhone Duo's is by its fold. The middle is
    // kept from one such resize to the next, until the user moves or resizes the window: a
    // window's place is whole points, and a middle read back from the last one would creep.
    private var foldMiddle: CGFloat?
    private func aboutMiddle(_ resize: () -> Void) {
        let middle = foldMiddle ?? window.frame.midX
        resize()
        guard !window.styleMask.contains(.fullScreen) else { return }
        var frame = window.frame
        frame.origin.x = middle - frame.width / 2
        window.setFrame(window.constrainFrameRect(frame, to: window.screen), display: true)
        foldMiddle = middle
        // The saved frame is the resized one's, from before it was put about the middle (a
        // window saves its frame as it is resized, not as it is moved by its program): the
        // next start would take that frame's middle, half the fold's width to the side.
        if !window.frameAutosaveName.isEmpty { window.saveFrame(usingName: window.frameAutosaveName) }
        if let hingePopover, hingePopover.isShown { hingePopover.positioningRect = hingeAnchor }
    }

    func windowDidMove(_ notification: Notification) {
        // Moved by the user (or kept on the screen), not about its middle.
        if let foldMiddle, abs(window.frame.midX - foldMiddle) > 1 { self.foldMiddle = nil }
    }

    // The window's shape is the picture's, upright or turned.
    private func fitWindowToPicture(width: CGFloat) {
        let size = view.shapeSize
        guard size.width > 0, size.height > 0 else { return }
        setPanelShape(size)
        resizeWindow(width: width)
    }

    // Device > Unfold / Fold, Device > Hinge and the toolbar's button with its slider: an
    // iPhone Duo's hinge, from shut (0 degrees, its outer screen) to flat (180, its inner
    // one) and anywhere between. iOS has the inner screen from 30 degrees on (ikernel's
    // device state), and what it lays out for a half open phone below 150. The hinge moves
    // through its angles in between, as a hand's would, so iOS plays the fold; the window
    // takes the shape of the screen iOS then draws.
    static let unfoldedKey = "Unfolded"
    static let hingeKey = "HingeAngle"
    static let foldScaleKey = "FoldScale"
    static let hingeHalf: Float = 90
    private var hingeMove: Timer?
    private var hingeAngle: Float = 0  // where the hinge is
    private(set) var hingeTarget: Float = 0  // where it rests, or is on its way to
    /// On its inner screen.
    var unfolded: Bool { hingeTarget >= 30 }

    @objc func toggleFold(_ sender: Any?) {
        setHinge(unfolded ? 0 : 180)
    }

    // The Hinge menu's own item: it only opens the menu, and is there to be validated (hidden
    // on a model without a hinge).
    @objc func showHingeMenu(_ sender: Any?) {}

    @objc func chooseHinge(_ sender: NSMenuItem) {
        setHinge(Float(sender.tag))
    }

    /// false: this model has no hinge.
    @discardableResult
    func setUnfolded(_ open: Bool) -> Bool {
        open == unfolded ? vm.device.model.hasHinge : setHinge(open ? 180 : 0)
    }

    /// The hinge moved to an angle, in degrees: in a sweep, or at once (`sweep` false: a
    /// slider's steps, which are a sweep themselves). false: this model has no hinge.
    @discardableResult
    func setHinge(_ degrees: Float, sweep: Bool = true) -> Bool {
        guard vm.device.model.hasHinge else { return false }
        // Under 30 degrees is shut: iOS has no steady screen for a phone held a crack open
        // (measured at 20 degrees: it goes to the outer screen and back to the inner one).
        let to = degrees < 30 ? 0 : min(degrees.rounded(), 180)
        let crossed = (to >= 30) != unfolded
        hingeTarget = to
        vm.device.set(String(Int(to)), forKey: Self.hingeKey)
        vm.device.set(to >= 30, forKey: Self.unfoldedKey)
        if crossed { view.cancelTouch() }
        hingeMove?.invalidate()
        hingeMove = nil
        let from = hingeAngle
        if sweep && from != to {
            // A full sweep takes 0.6 s; a shorter one its share, and no less than 0.25 s.
            let duration = Double(max(0.25, 0.6 * abs(to - from) / 180))
            let start = Date()
            let move = Timer(timeInterval: 1.0 / 60, repeats: true) { [weak self] timer in
                guard let self else { timer.invalidate(); return }
                let t = Float(min(Date().timeIntervalSince(start) / duration, 1))
                let eased = t * t * (3 - 2 * t)
                self.hingeAngle = from + (to - from) * eased
                self.panel.motion.setHinge(self.hingeAngle)
                if t >= 1 { timer.invalidate(); self.hingeMove = nil }
            }
            RunLoop.main.add(move, forMode: .common)
            hingeMove = move
        } else {
            hingeAngle = to
            panel.motion.setHinge(to)
        }
        runFold()
        updateFoldItem()
        return true
    }

    // The fold as the window draws it: the inner screen's leaves (PanelView.spread), or what
    // shows of the other half beside the outer screen (PanelView.swing). It follows the
    // hinge, a little behind, and the window keeps its scale and takes the drawn width, about
    // its middle.
    private var foldShown: CGFloat = 1
    private var foldTick: Timer?
    // The points of the window a pixel of an iPhone Duo's panels takes, kept from the window
    // as the user left it: each size the fold gives the window is whole points, and a scale
    // read back from the last one would creep, a point a fold.
    private var foldScale: CGFloat?
    private var foldAim: CGFloat { min(max((CGFloat(hingeAngle) - 30) / 150, 0), 1) }
    private var swingAim: CGFloat { max(0, -cos(CGFloat(hingeAngle) * .pi / 180)) }

    private func runFold() {
        // (Turned to landscape it is drawn flat: the crease then runs across the window.)
        guard foldTick == nil, held == 0, vm.device.model.hasHinge, view.panelSize != .zero else { return }
        var last = Date()
        // In the common modes: a slider being dragged runs the loop in its tracking mode.
        let tick = Timer(timeInterval: 1.0 / 60, repeats: true) { [weak self] timer in
            guard let self, self.held == 0 else { timer.invalidate(); self?.foldTick = nil; return }
            let now = Date()
            let inner = self.view.spread != nil
            let aim = inner ? self.foldAim : self.swingAim, shown = inner ? self.foldShown : self.view.swing
            var next = shown + (aim - shown) * CGFloat(1 - exp(-now.timeIntervalSince(last) / 0.09))
            last = now
            if abs(aim - next) < 0.002 { next = aim }
            self.showFold(next)
            if next == aim && self.hingeMove == nil {
                timer.invalidate()
                self.foldTick = nil
            }
        }
        RunLoop.main.add(tick, forMode: .common)
        foldTick = tick
    }

    private func showFold(_ shown: CGFloat) {
        if view.spread != nil {
            guard shown != foldShown else { return }
            foldShown = shown
            view.spread = shown
        } else {
            guard shown != view.swing else { return }
            view.swing = shown
        }
        let shape = view.shapeSize
        guard shape.width > 0, shape.height > 0, !window.styleMask.contains(.fullScreen) else { return }
        window.contentAspectRatio = shape
        window.contentMinSize = minimumSize(for: shape)
        aboutMiddle {
            resizeWindow(width: foldScale.map { shape.width * $0 } ?? view.bounds.height * shape.width / shape.height)
        }
    }

    private static let foldItem = NSToolbarItem.Identifier("fold")
    private static let hingeItem = NSToolbarItem.Identifier("hinge")
    private static let tiltItem = NSToolbarItem.Identifier("tilt")
    private static let assistantItem = NSToolbarItem.Identifier("assistant")
    private var hingeControl: HingeControl?
    private var hingePopover: NSPopover?

    // The toolbar's Hinge button: a slider from shut to flat under it, and the three stops.
    @objc func showHinge(_ sender: Any?) {
        if let hingePopover, hingePopover.isShown {
            hingePopover.close()
            return
        }
        let control = HingeControl(degrees: hingeTarget)
        control.changed = { [weak self] degrees, sweep in
            self?.setHinge(degrees, sweep: sweep)
            // (The slider's last word comes as the button goes up: back to the toolbar's button.)
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { self?.placeHingePopover() }
        }
        let popover = NSPopover()
        popover.contentViewController = control
        popover.behavior = .transient
        // From the toolbar's button and above the screen, as the Tilt popover is, so that the
        // fold it drives can be seen; macOS puts it below where there is no room above.
        let button = window.toolbar?.items.first(where: { $0.itemIdentifier == Self.hingeItem })?.view
        if let button, button.window != nil {
            popover.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
        } else {
            popover.show(relativeTo: hingeAnchor, of: view, preferredEdge: .maxY)
        }
        hingeControl = control
        hingePopover = popover
        hingePopoverOrigin = control.view.window?.frame.origin
        // The window narrows about its middle as the hinge closes, which moves the toolbar's
        // button. While the slider is dragged the popover stays where it is on the screen,
        // under the pointer; with the button up it goes back to its button.
        hingeResize = NotificationCenter.default.addObserver(forName: NSWindow.didResizeNotification, object: window, queue: .main) { [weak self] _ in
            self?.placeHingePopover()
        }
        hingeClosed = NotificationCenter.default.addObserver(forName: NSPopover.didCloseNotification, object: popover, queue: .main) { [weak self] _ in
            guard let self else { return }
            for observer in [self.hingeResize, self.hingeClosed] { observer.map(NotificationCenter.default.removeObserver) }
            self.hingeResize = nil
            self.hingeClosed = nil
        }
    }
    private var hingePopoverOrigin: NSPoint?
    private var hingeResize: NSObjectProtocol?
    private var hingeClosed: NSObjectProtocol?
    private func placeHingePopover() {
        guard let hingePopover, hingePopover.isShown, let panel = hingePopover.contentViewController?.view.window else { return }
        if NSEvent.pressedMouseButtons & 1 != 0, let origin = hingePopoverOrigin {
            panel.setFrameOrigin(origin)
        } else if let button = window.toolbar?.items.first(where: { $0.itemIdentifier == Self.hingeItem })?.view, button.window != nil {
            hingePopover.positioningRect = button.bounds
            hingePopoverOrigin = panel.frame.origin
        }
    }

    private var hingeAnchor: CGRect { CGRect(x: view.bounds.midX - 1, y: view.bounds.maxY - 1, width: 2, height: 1) }

    private func updateFoldItem() {
        if hingePopover?.isShown == true { hingeControl?.show(hingeTarget) }
        guard let item = window.toolbar?.items.first(where: { $0.itemIdentifier == Self.foldItem }) else { return }
        let title = unfolded ? "Fold" : "Unfold"
        item.label = title
        item.toolTip = unfolded ? "Fold onto the outer screen" : "Unfold onto the inner screen"
        item.image = NSImage(systemSymbolName: unfolded ? "rectangle.portrait" : "rectangle.split.2x1",
                             accessibilityDescription: title)
    }

    // Device > Rotate Left / Rotate Right: the phone turned a quarter, as far as landscape.
    // iOS turns the app if it has a landscape layout; the window turns the picture either way.
    @objc func rotateDevice(_ sender: NSMenuItem) {
        turnDevice(to: held + sender.tag)
    }

    /// For agents and tweak developers: how the phone is held, and a shake (MotionSensors).
    func tilt(pitch: Float?, roll: Float?) {
        if let roll { tiltRoll = roll }
        if let pitch { tiltPitch = pitch }
        if tiltPopover?.isShown == true { tiltControl?.show(roll: tiltRoll, pitch: tiltPitch) }
        panel.motion.setTilt(pitch: pitch, roll: roll)
    }
    func shake() { panel.motion.shake() }

    /// The Digital Crown, turned by `steps` notches; false for a device without one.
    func turnCrown(_ steps: Int) -> Bool {
        guard vm.device.model.family == .watch || vm.device.model.family == .vision else { return false }
        view.turnCrown(steps)
        return true
    }

    // The toolbar's Tilt button: a popover with how far the phone leans to a side and how
    // upright it is held, a button that sets it level again and one that shakes it.
    private var tiltPopover: NSPopover?
    private weak var tiltControl: TiltControl?
    @objc func showTilt(_ sender: Any?) {
        if let tiltPopover, tiltPopover.isShown {
            tiltPopover.close()
            return
        }
        let control = TiltControl(roll: tiltRoll, pitch: tiltPitch)
        control.changed = { [weak self] pitch, roll in self?.tilt(pitch: pitch, roll: roll) }
        control.shaken = { [weak self] in self?.shake() }
        let popover = NSPopover()
        popover.contentViewController = control
        popover.behavior = .transient
        let button = window.toolbar?.items.first(where: { $0.itemIdentifier == Self.tiltItem })?.view
        if let button, button.window != nil {
            popover.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
        } else {
            popover.show(relativeTo: hingeAnchor, of: view, preferredEdge: .minY)
        }
        tiltControl = control
        tiltPopover = popover
    }

    // Device > Tilt Left / Tilt Right / Hold Level / Shake: what `carryseed tilt roll=` and
    // `shake` do, by hand. A tilt leans the phone 15 degrees more to that side, as far as on
    // its edge; Hold Level sets it straight again.
    private var tiltRoll: Float = 0
    private var tiltPitch: Float = MotionSensors.pitch
    static let tiltStep: Float = 15
    @objc func tiltDevice(_ sender: NSMenuItem) {
        let roll = sender.tag == 0 ? 0 : max(-90, min(90, tiltRoll + Float(sender.tag) * Self.tiltStep))
        tilt(pitch: sender.tag == 0 ? MotionSensors.pitch : nil, roll: roll)
        confirm(roll == 0 ? "Level" : "Tilted \(Int(abs(roll)))\u{00b0} \(roll < 0 ? "left" : "right")")
    }
    @objc func shakeDevice(_ sender: Any?) {
        shake()
        confirm("Shake")
    }

    // Quarter turns of the phone in the hand, 1 left, -1 right. The picture's own (view.turn)
    // is another on an iPhone Duo's inner screen.
    private var held = 0

    /// The device turned to portrait (0), or a quarter left (1) or right (-1). false: this model
    /// does not turn.
    @discardableResult
    func turnDevice(to wanted: Int) -> Bool {
        guard vm.device.model.supportsRotation else { return false }
        let turn = max(-1, min(1, wanted))
        guard turn != held else { return true }
        // The picture keeps its scale: points of the window a pixel of the panel.
        let before = view.shapeSize
        let scale = foldScale ?? (before.width > 0 ? view.bounds.width / before.width : 1.0 / vm.device.model.scale)
        held = turn
        if vm.device.model.hasHinge {
            let inner = view.panelSize != vm.device.model.pixels
            view.turn = (inner ? -1 : 0) + turn
            foldShown = foldAim
            view.spread = inner && turn == 0 ? foldShown : nil
            view.swing = inner || turn != 0 ? 0 : swingAim
        } else {
            view.turn = turn
        }
        panel.motion.setTurn(turn)
        fitWindowToPicture(width: view.shapeSize.width * scale)
        return true
    }

    // A picture as it is seen in the window, turned as the phone is.
    private func turnedImage(_ image: CGImage) -> CGImage {
        guard view.turn != 0 else { return image }
        let sideways = view.turn % 2 != 0
        let w = sideways ? image.height : image.width, h = sideways ? image.width : image.height
        guard let space = image.colorSpace ?? CGColorSpace(name: CGColorSpace.sRGB),
              let context = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
                                      space: space, bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue
                                          | CGBitmapInfo.byteOrder32Little.rawValue)
        else { return image }
        // Turned left, the picture's top goes to the left: counterclockwise.
        context.translateBy(x: CGFloat(w) / 2, y: CGFloat(h) / 2)
        context.rotate(by: CGFloat(view.turn) * .pi / 2)
        context.draw(image, in: CGRect(x: -CGFloat(image.width) / 2, y: -CGFloat(image.height) / 2,
                                       width: CGFloat(image.width), height: CGFloat(image.height)))
        return context.makeImage() ?? image
    }

    @objc private func screenshot() {
        guard let latest = latestImage, !wasDark else {
            confirm("No frame available")
            return
        }
        whenDue.append { [weak self] in self?.saveScreenshot($0) }
        nextPicture(or: latest)
    }

    /// The screen now, turned as the device is; nil where there is none.
    func look(_ done: @escaping (CGImage?) -> Void) {
        guard let latest = latestImage, !wasDark, !closing else { return done(nil) }
        whenDue.append { [weak self] in done(self?.turnedImage($0) ?? $0) }
        nextPicture(or: latest)
    }

    private func takeDue(_ image: CGImage) {
        screenshotDue = false
        let waiting = whenDue
        whenDue = []
        waiting.forEach { $0(image) }
    }

    private func nextPicture(or latest: CGImage) {
        guard !everyPicture else { return takeDue(latest) }
        // The panel link sends the picture that is on the screen now (present() saves it); the last
        // one it sent may be long gone from there, and serves only if none comes.
        screenshotDue = true
        choosePictures()
        Task {
            try? await Task.sleep(for: .seconds(1))
            guard screenshotDue else { return }
            takeDue(latestImage ?? latest)
            choosePictures()
        }
    }

    private func saveScreenshot(_ latest: CGImage) {
        let date = DateFormatter()
        date.locale = Locale(identifier: "en_US_POSIX")
        date.dateFormat = "yyyy-MM-dd 'at' HH.mm.ss.SSS"
        let name = "Carryseed Screenshot \(date.string(from: Date())).png"
        let image = turnedImage(latest)
        Task {
            do {
                try await Task.detached(priority: .userInitiated) {
                    let desktop = try FileManager.default.url(for: .desktopDirectory, in: .userDomainMask,
                                                              appropriateFor: nil, create: false)
                    guard let png = NSBitmapImageRep(cgImage: image).representation(using: .png, properties: [:])
                    else { throw CocoaError(.fileWriteUnknown) }
                    try png.write(to: desktop.appendingPathComponent(name), options: .withoutOverwriting)
                }.value
                confirm("Screenshot saved to Desktop")
            } catch {
                confirm("Couldn’t save screenshot. \(error.localizedDescription)")
            }
        }
    }

    private struct InstallJob: Decodable {
        let entry: String
        let app: String
    }

    private struct Receipt: Decodable {
        let state: String
        let detail: String?
        let done: Bool?
    }

    @objc func chooseApp() {
        let picker = NSOpenPanel()
        picker.allowedContentTypes = [UTType(filenameExtension: "ipa")!]
        picker.allowsMultipleSelection = true
        picker.message = "Choose unencrypted .ipa files to install in \(vm.device.model.os)"
        // Its own window: a sheet on the narrow phone-shaped window would not fit.
        picker.begin { [weak self] response in
            if response == .OK {
                self?.install(picker.urls.filter { $0.pathExtension.lowercased() == "ipa" })
            }
        }
    }

    private func storeEnvironment() async -> StoreEnvironment? {
        guard let base = vm.webPanelURL, let appVersion,
              let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String else { return nil }
        let request = URLRequest(url: base.appendingPathComponent("api/packages"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 2)
        guard let (data, response) = try? await URLSession.shared.data(for: request),
              (response as? HTTPURLResponse)?.statusCode == 200,
              let state = try? JSONDecoder().decode(PackagesState.self, from: data),
              state.error == nil, state.safeMode == nil, let installed = state.installed else { return nil }
        let packages: String
        if state.roothide == true, state.scheme == "roothide", installed { packages = "RootHide" }
        else if state.sileo, state.scheme == "rootless", installed {
            packages = state.tweaks ? "Rootless + tweaks" : "Rootless"
        } else if !installed, !state.sileo, state.roothide != true, !state.tweaks { packages = "Stock" }
        else { return nil }
        return StoreEnvironment(model: vm.device.model.identifier, osBuild: vm.device.model.system.build,
                                packages: packages, carryseed: appVersion, build: build)
    }

    @objc func browseAppStore() {
        guard vm.device.model.supportsAppInstall,
              [.phone, .pad].contains(vm.device.model.family) else { return }
        AppStoreWindow.open(deviceID: vm.device.id, deviceName: vm.device.name,
                            platform: vm.device.model.family == .pad ? "ipad" : "iphone",
                            versions: { [weak self] in
            guard let apps = await self?.refreshInstalledApps() else { return nil }
            return StoreInventory(
                versions: Dictionary(apps.map { ($0.bundle, $0.version) }, uniquingKeysWith: { first, _ in first }),
                builds: Dictionary(apps.compactMap { app in app.build.map { (app.bundle, $0) } },
                                   uniquingKeysWith: { first, _ in first }),
                environment: await self?.storeEnvironment())
        }, launch: { [weak self] bundle in
            guard let self, !self.closing, let base = self.vm.webPanelURL else { return false }
            var request = URLRequest(url: base.appendingPathComponent("api/open"), timeoutInterval: 10)
            request.httpMethod = "POST"
            request.setValue("application/json", forHTTPHeaderField: "Content-Type")
            request.httpBody = try? JSONSerialization.data(withJSONObject: ["bundle": bundle, "wait": true])
            guard let (data, response) = try? await URLSession.shared.data(for: request),
                  (response as? HTTPURLResponse)?.statusCode == 200,
                  let answer = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
                  answer["result"] as? String == "ok", !self.closing else { return false }
            self.window.makeKeyAndOrderFront(nil)
            return true
        }) { [weak self] file in
            guard let self, !self.closing else { return "The device window is closed." }
            await self.installTask?.value
            if let prior = self.storeInstallTask { _ = await prior.value }
            guard !self.closing, !Task.isCancelled else { return "Installation cancelled." }
            let job = Task { [self] in
                let failure = await self.installOne(file)
                self.hideStatus = Task { [weak self] in
                    try? await Task.sleep(for: .seconds(failure == nil ? 3 : 12))
                    if !Task.isCancelled { self?.view.installStatus.isHidden = true }
                }
                return failure
            }
            self.storeInstallTask = job
            let failure = await job.value
            self.storeInstallTask = nil
            return failure
        }
    }

    private func showInstall(_ message: String) {
        hideStatus?.cancel()
        guard view.installStatus.isHidden || view.installStatus.label.stringValue != message else { return }
        fputs("Install: \(message)\n", stderr)
        view.installStatus.label.stringValue = message
        view.installStatus.isHidden = false
    }

    // What was dropped on the window: apps are installed, pictures and videos go to Photos, the rest
    // to Files ("On My iPhone").
    func take(_ files: [URL]) {
        let apps = files.filter(PanelView.isApp), others = files.filter { !PanelView.isApp($0) }
        if !apps.isEmpty { install(apps) }
        guard !others.isEmpty, !closing else { return }
        guard let device = deviceFiles, vm.device.model.hasFilesAndPhotos else {
            view.confirmation.showTemporarily("\(vm.device.name) takes files once it is running")
            return
        }
        let before = addTask, installs = apps.isEmpty ? nil : installTask
        addTask = Task {
            await installs?.value
            await before?.value
            hideStatus?.cancel()
            var said: [String] = [], failed: [String] = []
            let pictures = others.filter(DeviceFiles.isPicture), documents = others.filter { !DeviceFiles.isPicture($0) }
            for (urls, place, name) in [(pictures, DeviceFiles.photos, "Photos"), (documents, DeviceFiles.files, "Files")] where !urls.isEmpty {
                do {
                    let (added, wrong) = try await device.add(urls, to: place) { [weak self] file, index, count, done in
                        let text = "Adding \(file)" + (count > 1 ? " (\(index) of \(count))" : "") + (done > 0 && done < 1 ? " \(Int(done * 100))%" : "")
                        Task { @MainActor in self?.showAdding(text) }
                    }
                    if added > 0 || wrong.isEmpty { said.append(added == 1 && urls.count == 1 ? "\(urls[0].lastPathComponent) to \(name)" : "\(added) to \(name)") }
                    failed += wrong
                } catch { failed.append(error.localizedDescription) }
            }
            adding = false
            showInstall((said.isEmpty ? "" : "Added " + said.joined(separator: ", ") + (failed.isEmpty ? "" : ". ")) + (failed.isEmpty ? "" : "Not added: " + failed.joined(separator: "; ")))
            hideStatus = Task {
                try? await Task.sleep(nanoseconds: failed.isEmpty ? 6_000_000_000 : 20_000_000_000)
                if !Task.isCancelled { view.installStatus.isHidden = true }
            }
        }
        adding = true
    }

    private var addTask: Task<Void, Never>?
    private var adding = false
    private func showAdding(_ text: String) { if adding { showInstall(text) } }

    /// The device's files, while it runs.
    var deviceFiles: DeviceFiles? { vm.webPanelURL.map { DeviceFiles(base: $0) } }

    // Files join a queue and install one at a time, in order; a failure does not stop the rest.
    func install(_ files: [URL]) {
        guard !closing else { return }
        guard vm.device.model.supportsAppInstall else {
            view.confirmation.showTemporarily("Apps cannot be installed on \(vm.device.name)")
            return
        }
        let new = files.filter { file in !installQueue.contains(file) }
        guard !new.isEmpty else { return }
        installQueue += new
        guard !installing else {
            showInstall(installStatusText ?? "Queued \(new.count) more")
            return
        }
        installing = true
        installBatch = 0
        installFailures = []
        hideStatus?.cancel()
        installTask = Task {
            if let storeInstallTask { _ = await storeInstallTask.value }
            while !installQueue.isEmpty && !Task.isCancelled {
                let file = installQueue.removeFirst()
                installBatch += 1
                if let failure = await installOne(file) { installFailures.append(failure) }
            }
            guard !Task.isCancelled else { return }
            if installBatch > 1 {
                showInstall(installFailures.isEmpty
                    ? "Installed \(installBatch) apps"
                    : "\(installBatch - installFailures.count) of \(installBatch) installed. Failed: "
                        + installFailures.joined(separator: "; "))
            }
            installing = false
            await refreshInstalledApps()
            hideStatus = Task {
                try? await Task.sleep(nanoseconds: installFailures.isEmpty ? 8_000_000_000 : 20_000_000_000)
                if !Task.isCancelled { view.installStatus.isHidden = true }
            }
        }
    }

    // "(2 of 3)" while more than one install is in this run.
    private var installCount: String {
        let total = installBatch + installQueue.count
        return total > 1 ? " (\(installBatch) of \(total))" : ""
    }

    private var installStatusText: String? {
        view.installStatus.isHidden ? nil : view.installStatus.label.stringValue
    }

    // Installs one file; returns nil when it installed, else a short reason naming the file.
    private func installOne(_ file: URL) async -> String? {
        let name = file.deletingPathExtension().lastPathComponent
        func fail(_ message: String) -> String {
            showInstall(message + installCount)
            return "\(name): \(message)"
        }
        startVM()
        let deadline = ProcessInfo.processInfo.systemUptime + 60
        showInstall("Waiting for Linux…")
        guard vm.active else { return fail(vm.failure ?? vm.device.model.unavailable ?? "Start cancelled.") }
        while !Task.isCancelled && vm.failure == nil && ProcessInfo.processInfo.systemUptime < deadline {
            if let base = vm.webPanelURL {
                let probe = URLRequest(url: base.appendingPathComponent("api/setup"),
                                       cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 1)
                if let (_, response) = try? await URLSession.shared.data(for: probe),
                   (response as? HTTPURLResponse)?.statusCode == 200 { break }
            }
            try? await Task.sleep(nanoseconds: 1_000_000_000)
        }
        guard let base = vm.webPanelURL else { return fail("Linux is unavailable.") }
        let url = base.appendingPathComponent("api/install")
        var request = URLRequest(url: url, timeoutInterval: 300)
        request.httpMethod = "POST"
        request.setValue("application/octet-stream", forHTTPHeaderField: "Content-Type")
        showInstall("Uploading \(file.lastPathComponent)…" + installCount)
        do {
            let decoder = JSONDecoder()
            let (data, response) = try await URLSession.shared.upload(for: request, fromFile: file)
            guard (response as? HTTPURLResponse)?.statusCode == 200 else {
                let problem = try? decoder.decode([String: String].self, from: data)
                return fail(problem?["error"] ?? "Upload rejected by \(base.absoluteString)")
            }
            let job = try decoder.decode(InstallJob.self, from: data)
            let poll = URLRequest(url: url.appendingPathComponent(job.entry),
                                  cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 5)
            let deadline = ProcessInfo.processInfo.systemUptime + 60
            repeat {
                // (While it installs, a busy device may not answer at once: ask again.)
                guard let (data, response) = try? await URLSession.shared.data(for: poll),
                      (response as? HTTPURLResponse)?.statusCode == 200,
                      let result = try? decoder.decode(Receipt.self, from: data) else {
                    try await Task.sleep(nanoseconds: 1_000_000_000)
                    continue
                }
                let detail = result.detail ?? ""
                let message = "\(job.app): \(result.state)" + (detail.isEmpty ? "" : " — " + detail)
                if result.done == true {
                    guard result.state == "installed" else { return fail(message) }
                    showInstall(message + installCount)
                    return nil
                }
                showInstall(message + installCount)
                try await Task.sleep(nanoseconds: 1_000_000_000)
            } while ProcessInfo.processInfo.systemUptime < deadline
            return fail("Timed out waiting for \(job.app) (\(job.entry))")
        } catch {
            return fail("Web panel \(base.absoluteString): \(error.localizedDescription)")
        }
    }

    // ---- The apps installed in iOS (the Apps menu) ----

    private struct InstalledApp: Decodable {
        let bundle: String
        let name: String
        let version: String
        let build: String?
    }

    private struct AppList: Decodable { let apps: [InstalledApp] }

    // Built from the last list the web panel gave; each opening asks for a fresh one.
    func menuNeedsUpdate(_ menu: NSMenu) {
        guard menu === appsMenu else { return }
        menu.removeAllItems()
        menu.addItem(withTitle: "Install App…", action: #selector(chooseApp), keyEquivalent: "").target = self
        if [.phone, .pad].contains(vm.device.model.family) {
            menu.addItem(withTitle: "Get App from App Store…", action: #selector(browseAppStore), keyEquivalent: "").target = self
        }
        menu.addItem(.separator())
        if installedApps.isEmpty {
            menu.addItem(withTitle: vm.webPanelURL == nil ? "\(vm.device.model.os) Is Not Running" : "No Apps Installed",
                         action: nil, keyEquivalent: "").isEnabled = false
        }
        for app in installedApps {
            let title = app.version.isEmpty ? app.name : "\(app.name) \(app.version)"
            let item = menu.addItem(withTitle: title, action: nil, keyEquivalent: "")
            let actions = NSMenu(title: app.name)
            for (title, action) in [("Open", #selector(openInstalledApp(_:))),
                                    ("Uninstall…", #selector(uninstallApp(_:)))] {
                let entry = actions.addItem(withTitle: title, action: action, keyEquivalent: "")
                entry.target = self
                entry.representedObject = app.bundle
            }
            item.submenu = actions
        }
        Task { await refreshInstalledApps() }
    }

    @discardableResult
    private func refreshInstalledApps() async -> [InstalledApp]? {
        guard let base = vm.webPanelURL else {
            installedApps = []
            return nil
        }
        let request = URLRequest(url: base.appendingPathComponent("api/apps"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 5)
        guard let (data, response) = try? await URLSession.shared.data(for: request),
              (response as? HTTPURLResponse)?.statusCode == 200,
              let list = try? JSONDecoder().decode(AppList.self, from: data) else { return nil }
        installedApps = list.apps
        return list.apps
    }

    private func postGuest(_ path: String, bundle: String) async -> Bool {
        guard let base = vm.webPanelURL else { return false }
        var request = URLRequest(url: base.appendingPathComponent(path), timeoutInterval: 5)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = try? JSONEncoder().encode(["bundle": bundle])
        guard let (_, response) = try? await URLSession.shared.data(for: request) else { return false }
        return (response as? HTTPURLResponse)?.statusCode == 200
    }

    @objc private func openInstalledApp(_ sender: NSMenuItem) {
        guard let bundle = sender.representedObject as? String else { return }
        Task { _ = await postGuest("api/open", bundle: bundle) }
    }

    @objc private func uninstallApp(_ sender: NSMenuItem) {
        guard let bundle = sender.representedObject as? String,
              let app = installedApps.first(where: { $0.bundle == bundle }) else { return }
        let alert = NSAlert()
        alert.messageText = "Uninstall “\(app.name)”?"
        alert.informativeText = "The app and its data are removed from \(vm.device.model.os)."
        alert.addButton(withTitle: "Uninstall").hasDestructiveAction = true
        alert.addButton(withTitle: "Cancel")
        alert.beginSheetModal(for: window) { [weak self] response in
            guard response == .alertFirstButtonReturn, let self else { return }
            Task { await self.uninstall(app) }
        }
    }

    // installd removes it in the background; it is gone once the list no longer has it.
    private func uninstall(_ app: InstalledApp) async {
        hideStatus?.cancel()
        showInstall("Uninstalling \(app.name)…")
        var gone = false
        if await postGuest("api/uninstall", bundle: app.bundle) {
            let deadline = ProcessInfo.processInfo.systemUptime + 30
            while !gone && ProcessInfo.processInfo.systemUptime < deadline {
                try? await Task.sleep(nanoseconds: 1_000_000_000)
                if let apps = await refreshInstalledApps() { gone = !apps.contains { $0.bundle == app.bundle } }
            }
        }
        showInstall(gone ? "\(app.name) uninstalled" : "Could not uninstall \(app.name)")
        hideStatus = Task {
            try? await Task.sleep(nanoseconds: 8_000_000_000)
            if !Task.isCancelled { view.installStatus.isHidden = true }
        }
    }

    func makeSettings() -> Settings {
        let preferences = Settings(vm: vm, cameraLink: cameraLink, location: location, motion: panel.motion)
        preferences.connection.stringValue = connection
        preferences.pinch.target = self
        preferences.pinch.action = #selector(togglePinchDrags(_:))
        preferences.pinch.state = view.pinchDrags ? .on : .off
        settings = preferences
        return preferences
    }

    // Device > Restart SpringBoard: the Home Screen starts again (POST /api/respring), as
    // Sileo's respring does, so that tweaks installed since load without restarting iOS.
    // Restart SpringBoard needs iOS running; the other items are as before (enabled).
    @objc func validateMenuItem(_ item: NSMenuItem) -> Bool {
        // The menu bar's items are the key window's; those of the window's own menu are its own,
        // key or not (it opens before a window of an app in the background has become key).
        guard window.isKeyWindow || chrome?.owns(item) == true else { return false }
        switch item.action {
        case #selector(toggleControls(_:)):
            // Only an iPhone's or iPad's window hides them.
            item.state = chrome == nil || DeviceChrome.always ? .on : .off
            return chrome != nil
        case #selector(toggleHUD(_:)): item.state = showHUD ? .on : .off
        case #selector(togglePinchDrags(_:)): item.state = view.pinchDrags ? .on : .off
        case #selector(chooseLocation(_:)):
            item.state = item.representedObject as? String == location.mode.rawValue ? .on : .off
            if item.representedObject as? String == LocationSync.Mode.custom.rawValue, let c = location.custom {
                item.title = String(format: "Custom Location (%.4f, %.4f)…", c.latitude, c.longitude)
            }
        case #selector(showAssistant(_:)): return vm.device.model.family != .watch
        case #selector(toggleAgentsStopped(_:)):
            item.title = assistant?.model.running == true ? "Stop" : ControlService.shared.stopped ? "Let Agents Continue" : "Stop Agents"
            return assistant?.model.running == true || ControlService.actions
        case #selector(rotateDevice(_:)): return vm.device.model.supportsRotation
        case #selector(toggleFold(_:)):
            item.title = unfolded ? "Fold" : "Unfold"
            item.isHidden = !vm.device.model.hasHinge
            return vm.device.model.hasHinge
        case #selector(showHingeMenu(_:)):
            item.isHidden = !vm.device.model.hasHinge
            return vm.device.model.hasHinge
        case #selector(chooseHinge(_:)):
            item.state = Int(hingeTarget) == item.tag ? .on : .off
            return vm.device.model.hasHinge
        case #selector(remoteButton(_:)):
            item.isHidden = vm.device.model.family != .tv
            return vm.device.model.family == .tv
        case #selector(chooseApp): return vm.device.model.supportsAppInstall
        case #selector(browseAppStore):
            return vm.device.model.supportsAppInstall && [.phone, .pad].contains(vm.device.model.family)
        case #selector(showSnapshots(_:)): return vm.device.installed
        case #selector(showFiles(_:)): return vm.device.installed && vm.webPanelURL != nil
        case #selector(restartSpringBoard): return vm.device.model.capabilities.packages && vm.webPanelURL != nil
        default: break
        }
        return true
    }

    @objc func showSnapshots(_ sender: Any?) { app.showSnapshots(of: vm.device) }
    @objc func showFiles(_ sender: Any?) { app.showFiles(of: vm.device) }

    @objc func restartSpringBoard() {
        guard let base = vm.webPanelURL else { NSSound.beep(); return }
        var request = URLRequest(url: base.appendingPathComponent("api/respring"),
                                 cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 5)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        request.httpBody = Data("{}".utf8)
        Task { _ = try? await URLSession.shared.data(for: request) }
    }

    struct Command {
        let title: String
        let symbol: String
        let key: String
        let action: Selector
        let tag: Int
        var id: NSToolbarItem.Identifier { .init(symbol) }
    }

    static let home = Command(title: "Home", symbol: "house", key: "H", action: #selector(pressButton(_:)), tag: 0x40)
    static let lock = Command(title: "Lock", symbol: "lock", key: "l", action: #selector(pressButton(_:)), tag: 0x30)
    static let commands = [
        home, lock,
        Command(title: "Volume Down", symbol: "speaker.minus", key: "\u{f701}", action: #selector(pressButton(_:)), tag: 0xea),
        Command(title: "Volume Up", symbol: "speaker.plus", key: "\u{f700}", action: #selector(pressButton(_:)), tag: 0xe9),
        Command(title: "Screenshot", symbol: "camera", key: "s", action: #selector(screenshot), tag: 0),
        Command(title: "Install App…", symbol: "square.and.arrow.down", key: "o", action: #selector(chooseApp), tag: 0),
        Command(title: "Get App from App Store…", symbol: "bag", key: "", action: #selector(browseAppStore), tag: 0),
    ]

    static let sideButton = Command(title: "Side Button", symbol: "power", key: "l",
                                    action: #selector(pressButton(_:)), tag: 0x30)
    static let playPause = Command(title: "Play/Pause", symbol: "playpause", key: "p",
                                   action: #selector(pressButton(_:)), tag: 0xcd)
    static let pasteItem = NSToolbarItem.Identifier("paste")
    // What an iPhone's or iPad's header shows as buttons; the rest is in its menu.
    private static let headerItems: Set<NSToolbarItem.Identifier> = [
        home.id, .init("camera"), .init("square.and.arrow.down"), assistantItem,
    ]

    private var toolbarCommands: [Command] {
        switch vm.device.model.family {
        case .watch: return [Self.home, Self.sideButton]
        // A Vision Pro has no lock button: its top button takes photos and videos, which here,
        // with no cameras, opens a viewfinder on a test pattern. It sleeps when taken off.
        case .vision: return Self.commands.filter { $0.tag != 0x30 }
        // An Apple TV: the remote's Home (TV) button, Play/Pause and a screenshot. Its menu
        // and clickpad are the keyboard's Escape, arrows and Return.
        case .tv: return [Self.home, Self.playPause] + Self.commands.filter { $0.tag == 0 && $0.symbol == "camera" }
        // A HomeView has no lock button and takes no apps.
        case .home: return Self.commands.filter { $0.tag != 0x30 && $0.action != #selector(chooseApp) }
        case .phone, .pad: return Self.commands
        }
    }

    // The app's own Settings, at the far right after the device buttons, apart from them.
    private static let settingsItem = NSToolbarItem.Identifier("settings")

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        let nonIOS = [.watch, .vision, .tv, .home].contains(vm.device.model.family)
        return [.flexibleSpace] + (vm.device.model.hasHinge ? [Self.foldItem, Self.hingeItem] : [])
            + (nonIOS ? [] : [Self.tiltItem]) + toolbarCommands.map(\.id)
            + [.space] + ([.watch, .tv, .home].contains(vm.device.model.family) ? [] : [Self.pasteItem])
            // (On an Apple Watch the assistant seldom gets a task done: not offered there yet.)
            + (vm.device.model.family == .watch ? [] : [Self.assistantItem]) + [Self.settingsItem]
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        toolbarDefaultItemIdentifiers(toolbar)
    }

    func toolbar(_ toolbar: NSToolbar, itemForItemIdentifier id: NSToolbarItem.Identifier,
                 willBeInsertedIntoToolbar flag: Bool) -> NSToolbarItem? {
        if id == Self.pasteItem {
            let item = NSToolbarItem(itemIdentifier: id)
            item.label = "Paste"
            item.paletteLabel = "Paste the Mac\u{2019}s Clipboard"
            item.toolTip = "Paste what the Mac\u{2019}s clipboard holds into \(vm.device.model.os)"
            item.image = NSImage(systemSymbolName: "doc.on.clipboard", accessibilityDescription: "Paste")
            item.target = self
            item.action = #selector(pasteMacClipboardItem)
            item.visibilityPriority = .high
            return item
        }
        if id == Self.assistantItem {
            let item = NSToolbarItem(itemIdentifier: id)
            item.label = "Assistant"
            item.paletteLabel = "Assistant"
            item.toolTip = "Tell the assistant what to do on this device (beta)"
            item.image = NSImage(systemSymbolName: "sparkles", accessibilityDescription: "Assistant")
            item.target = self
            item.action = #selector(showAssistant(_:))
            item.visibilityPriority = .high
            return item
        }
        if id == Self.settingsItem {
            let item = NSToolbarItem(itemIdentifier: id)
            item.label = "Settings"
            item.paletteLabel = "Settings"
            item.toolTip = "Settings"
            item.image = NSImage(systemSymbolName: "gearshape", accessibilityDescription: "Settings")
            item.target = app
            item.action = #selector(AppDelegate.showSettings)
            // A narrow window moves the device buttons into the overflow menu before this one.
            item.visibilityPriority = .high
            return item
        }
        if id == Self.foldItem {
            let item = NSToolbarItem(itemIdentifier: id)
            let title = unfolded ? "Fold" : "Unfold"
            item.label = title
            item.paletteLabel = "Unfold / Fold"
            item.toolTip = unfolded ? "Fold onto the outer screen" : "Unfold onto the inner screen"
            item.image = NSImage(systemSymbolName: unfolded ? "rectangle.portrait" : "rectangle.split.2x1",
                                 accessibilityDescription: title)
            item.target = self
            item.action = #selector(toggleFold(_:))
            return item
        }
        if id == Self.hingeItem {
            let item = NSToolbarItem(itemIdentifier: id)
            item.label = "Hinge"
            item.paletteLabel = "Hinge"
            item.toolTip = "Open the hinge part of the way"
            // A button of its own, as Tilt has: the popover hangs from it.
            let button = NSButton(image: NSImage(systemSymbolName: "angle", accessibilityDescription: "Hinge") ?? NSImage(),
                                  target: self, action: #selector(showHinge(_:)))
            button.bezelStyle = .toolbar
            button.setAccessibilityLabel("Hinge")
            item.view = button
            let overflow = NSMenuItem(title: "Hinge", action: #selector(showHinge(_:)), keyEquivalent: "")
            overflow.target = self
            item.menuFormRepresentation = overflow
            return item
        }
        if id == Self.tiltItem {
            let item = NSToolbarItem(itemIdentifier: id)
            item.label = "Tilt"
            item.paletteLabel = "Tilt"
            item.toolTip = "Tilt or shake the device"
            let button = NSButton(image: NSImage(systemSymbolName: "gyroscope", accessibilityDescription: "Tilt")
                                    ?? NSImage(systemSymbolName: "rotate.3d", accessibilityDescription: "Tilt") ?? NSImage(),
                                  target: self, action: #selector(showTilt(_:)))
            button.bezelStyle = .toolbar
            button.setAccessibilityLabel("Tilt")
            item.view = button
            let overflow = NSMenuItem(title: "Tilt", action: #selector(showTilt(_:)), keyEquivalent: "")
            overflow.target = self
            item.menuFormRepresentation = overflow
            return item
        }
        guard let command = toolbarCommands.first(where: { $0.id == id }) else { return nil }
        let item = NSToolbarItem(itemIdentifier: id)
        item.label = command.title
        item.paletteLabel = command.title
        item.toolTip = command.title
        item.image = NSImage(systemSymbolName: command.symbol, accessibilityDescription: command.title)
        item.target = self
        item.action = command.action
        item.tag = command.tag
        return item
    }

    @objc func chooseLocation(_ sender: NSMenuItem) {
        guard let mode = (sender.representedObject as? String).flatMap(LocationSync.Mode.init) else { return }
        switch mode {
        case .custom:
            MapPicker.open(location)
        case .mac:
            location.use(.mac)
            if location.denied {
                let alert = NSAlert()
                alert.messageText = "Carryseed can't use this Mac's location"
                alert.informativeText = "Allow Carryseed in System Settings > Privacy & Security > Location Services, "
                    + "or choose a custom location."
                alert.icon = NSApp.applicationIconImage
                alert.runModal()
            }
        case .none:
            location.use(.none)
        }
    }

    @objc func togglePinchDrags(_ sender: Any) {
        view.pinchDrags.toggle()
        let state: NSControl.StateValue = view.pinchDrags ? .on : .off
        settings?.pinch.state = state
    }

    @objc private func pressButton(_ sender: Any) {
        let tag = (sender as? NSMenuItem)?.tag ?? (sender as? NSToolbarItem)?.tag ?? (sender as? NSButton)?.tag ?? 0
        // A hidden menu item's shortcut still fires: a Vision Pro's has no Lock (toolbarCommands).
        // An Apple TV and a HomeView have no Lock either.
        if tag == 0x30 && [.vision, .tv, .home].contains(vm.device.model.family) { return }
        // An Apple TV's Home is its remote's TV button: its Menu button (0x40) is Back, which
        // the Mac's Escape key is.
        press(tag == 0x40 && vm.device.model.family == .tv ? 0x60 : tag)
    }

    // An Apple TV's remote, past what the toolbar and keyboard have: Play/Pause (1), the TV
    // button pressed twice (2, the app switcher) and held (3, Control Center).
    @objc func remoteButton(_ sender: Any) {
        guard vm.device.model.family == .tv, let session = view.session else { return }
        switch (sender as? NSMenuItem)?.tag ?? 0 {
        case 1: press(0xcd)
        case 2: press(0x60); press(0x60)
        case 3:
            guard buttonsDown[0x60] == nil,
                  panel.send(inputRecord(keyMagic, 0x0c, 0x60, 1, 0), session: session) else { return }
            buttonsDown[0x60] = session
            DispatchQueue.main.asyncAfter(deadline: .now() + .seconds(1)) {
                guard self.buttonsDown[0x60] == session else { return }
                self.buttonsDown[0x60] = nil
                _ = self.panel.send(inputRecord(keyMagic, 0x0c, 0x60, 0, 0), session: session)
            }
        default: break
        }
    }

    @objc private func pasteMacClipboardItem(_ sender: Any) {
        view.pasteMacClipboard(always: true)
    }

    private func press(_ tag: Int) {
        if tag == 0x40 && vm.device.model.capabilities.homeSwipe {
            view.homeSwipe()
            return
        }
        guard let session = view.session else { return }
        // A press while the last one is still down (each is held 80 ms) goes after it, so
        // quick clicks on the volume buttons each count. At most a few wait.
        if buttonsDown[tag] == session {
            queuedPresses[tag] = min((queuedPresses[tag] ?? 0) + 1, 8)
            return
        }
        let usage = UInt32(tag)
        guard panel.send(inputRecord(keyMagic, 0x0c, usage, 1, 0), session: session) else { return }
        buttonsDown[tag] = session
        DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(80)) {
            guard self.buttonsDown[tag] == session else { return }
            self.buttonsDown[tag] = nil
            _ = self.panel.send(inputRecord(keyMagic, 0x0c, usage, 0, 0), session: session)
            guard let queued = self.queuedPresses[tag], queued > 0 else { return }
            self.queuedPresses[tag] = queued - 1
            DispatchQueue.main.asyncAfter(deadline: .now() + .milliseconds(40)) {
                guard self.view.session == session else { self.queuedPresses[tag] = nil; return }
                self.press(tag)
            }
        }
    }
}

@MainActor
private final class AppDelegate: NSObject, NSApplicationDelegate, HomeWindowDelegate, ControlHost {
    private let updates = UpdateChecker()
    private var store: DeviceStore?
    private var home: HomeWindow?
    private var controllers = [String: DeviceController]()
    private var zones = [String: TimeZoneSync]()
    private var deviceActions = [NSMenuItem]()
    private let appsItem = NSMenuItem()
    private let emptyApps = NSMenu(title: "Apps")
    private let openMenu = NSMenu(title: "Open Device")
    private var pendingFiles = [URL]()
    private var launched = false
    private var quitting = false
    private var settings: Settings?
    private weak var editing: DeviceController?
    private var placeholder: NSWindow?

    private func makePlaceholder() -> NSWindow {
        let tabs = SettingsTabs()
        tabs.tabStyle = .toolbar
        for (title, symbol) in [("General", "gearshape"), ("Device", "iphone"), ("Packages", "shippingbox")] {
            tabs.addTab(title, symbol: symbol, content: NSTextField(labelWithString: "Open a device to edit its settings."),
                        height: 100)
        }
        tabs.addAgents()
        tabs.addAbout()
        tabs.selectedTabViewItemIndex = 0
        let window = NSWindow(contentViewController: tabs)
        window.title = "Carryseed Settings"
        window.styleMask = [.titled, .closable]
        window.setContentSize(CGSize(width: 420, height: 100))
        window.isReleasedWhenClosed = false
        window.center()
        placeholder = window
        return window
    }

    private var keyDevice: DeviceController? { NSApp.keyWindow?.delegate as? DeviceController }

    func applicationDidFinishLaunching(_ notification: Notification) {
        // Without the model table (Resources/devices.json) no device can be told from another.
        guard !DeviceModel.all.isEmpty else {
            let alert = NSAlert()
            alert.messageText = "This copy of Carryseed is incomplete."
            alert.informativeText = "Its list of device models is missing. Download Carryseed again from its releases."
            alert.runModal()
            NSApp.terminate(nil)
            return
        }
        DispatchQueue.global(qos: .utility).async { removeOldSockets() }
        let initial: [Device]
        do {
            if let path = ProcessInfo.processInfo.environment["CARRYSEED_DATA_DIR"] {
                let env = ProcessInfo.processInfo.environment
                guard let model = DeviceModel.named(env["CARRYSEED_DEVICE"] ?? "iPhone14,7", build: env["CARRYSEED_BUILD"]) else {
                    throw CocoaError(.fileReadCorruptFile, userInfo: [NSLocalizedDescriptionKey: "Unknown device or firmware build."])
                }
                initial = [Device(folder: URL(fileURLWithPath: path), model: model, legacy: true)]
            } else {
                // PLAN.md 10.5: no devices, the home window (and New Device); one, its own
                // window; several, the ones running at the last quit, else the home window.
                let store = try DeviceStore()
                self.store = store
                let saved = UserDefaults.standard.stringArray(forKey: "OpenDevices") ?? []
                initial = store.devices.filter { store.devices.count == 1 || saved.contains($0.id) }
            }
        } catch {
            NSApp.presentError(error)
            NSApp.terminate(nil)
            return
        }
        installMenus()
        ControlService.shared.attach(self)
        NotificationCenter.default.addObserver(self, selector: #selector(zoneChanged(_:)),
                                               name: .NSSystemTimeZoneDidChange, object: nil)
        NSApp.activate()
        if initial.isEmpty || (store?.devices.count ?? 0) > 1 { showDevices() }
        if store?.devices.isEmpty == true { home?.newDevice() }
        // Several devices: the ones open at the last quit start again. One: it starts again if it
        // was running then, and else waits at its Start page.
        let restoring = (store?.devices.count ?? 0) > 1
        let ran = UserDefaults.standard.stringArray(forKey: "RunningDevices") ?? []
        for device in initial { open(device, start: restoring || ran.contains(device.id)) }
        launched = true
        if !pendingFiles.isEmpty { application(NSApp, open: pendingFiles); pendingFiles = [] }
        updates.checkAtLaunch()
    }

    // Every device, for the control service: the ones with a window as they are, the rest stopped.
    func controlDevices() -> [ControlDevice] {
        let open = controllers.values.filter { !$0.closing }.map(\.controlDevice)
        let rest = (store?.devices ?? []).filter { device in !open.contains { $0.id == device.id } }.map {
            ControlDevice(id: $0.id, name: $0.name, model: $0.model.name, system: $0.model.os,
                          version: $0.model.system.version, build: $0.model.system.build, family: $0.model.family.rawValue, state: "Stopped", panelPort: nil, web: nil,
                          turn: 0, front: false, develop: $0.bool(forKey: GuestVM.developKey),
                          packages: $0.model.capabilities.packages)
        }
        return (open + rest).sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    func controlHinge(_ id: String, to degrees: Float) -> Bool {
        guard let controller = controllers[id], !controller.closing else { return false }
        return controller.setHinge(degrees)
    }

    func controlTurn(_ id: String, to turn: Int) -> Bool {
        guard let controller = controllers[id], !controller.closing else { return false }
        return controller.turnDevice(to: turn)
    }

    func controlTilt(_ id: String, pitch: Float?, roll: Float?) -> Bool {
        guard let controller = controllers[id], !controller.closing else { return false }
        controller.tilt(pitch: pitch, roll: roll)
        return true
    }

    func controlCrown(_ id: String, steps: Int) -> Bool? {
        guard let controller = controllers[id], !controller.closing else { return nil }
        return controller.turnCrown(steps)
    }

    func controlShake(_ id: String) -> Bool {
        guard let controller = controllers[id], !controller.closing else { return false }
        controller.shake()
        return true
    }

    func controlShow(_ id: String, _ mark: ControlMark) { controllers[id]?.showAgent(mark) }

    func controlTalk(_ id: String, sound: String?, seconds: Double, done: @escaping ([[String: Any]]) -> Void) -> Bool {
        controllers[id]?.talk(sound: sound, seconds: seconds, done: done) ?? false
    }

    func controlAssist(_ id: String, task: String, show: Bool,
                       done: @escaping (AssistantRunner.Event, AssistantRunner.Stats) -> Void) -> Bool {
        controllers[id]?.ask(task, show: show, done: done) ?? false
    }

    func controlRecord(_ id: String) -> URL? { controllers[id]?.assistant?.model.record }

    func controlStoppedChanged() {
        let stopped = ControlService.shared.stopped
        for controller in controllers.values { controller.agentsStopped(stopped) }
    }

    func controlAsk(_ id: String, title: String, detail: String, answer: @escaping (Bool) -> Void) -> () -> Void {
        guard let controller = controllers[id], !controller.closing else {
            answer(false)
            return {}
        }
        return controller.askAgent(title: title, detail: detail, answer: answer)
    }

    func controlStart(_ id: String) -> String? {
        guard !quitting, let device = store?.devices.first(where: { $0.id == id }) else { return "There is no such device." }
        if let why = device.model.unavailable { return why }
        guard !device.moving else { return "Carryseed is busy with \(device.name)'s disk: start it when that is done." }
        guard device.connected else {
            return "\(device.name)'s storage is not connected: \(device.storage.path). Connect the disk it is on."
        }
        guard device.installed else { return "\(device.name) is not set up yet: finish its setup in Carryseed." }
        // (A question on the Mac would hold up every agent until someone answers it.)
        if controllers[id]?.vm.active != true, let (needed, total) = crowded(by: device) {
            return "Starting \(device.name) as well would take \(needed / 1024) of this Mac's \(total / 1024) GiB of memory and leave less than 6 for macOS. Stop another device first, or ask the user to start this one in Carryseed."
        }
        open(device, start: true)
        return nil
    }

    // (The window stays, at its Start page: with one device, closing it would quit the app,
    // and the agent could not start the device again.)
    func controlStop(_ id: String) -> Bool {
        guard let controller = controllers[id], !controller.closing, controller.vm.active else { return false }
        controller.vm.stop { _ in }
        return true
    }

    private func open(_ device: Device, start: Bool) {
        guard !quitting else { return }
        let controller = controllers[device.id] ?? DeviceController(device: device, app: self)
        controllers[device.id] = controller
        controller.open(start: start)
    }

    private lazy var keeper: SnapshotKeeper = {
        let keeper = SnapshotKeeper(vm: { [weak self] in self?.controllers[$0.id]?.vm }, screen: { [weak self] device, done in
            guard let controller = self?.controllers[device.id] else { return done(nil) }
            controller.look(done)
        })
        keeper.changed = { [weak self] in
            self?.refreshDevices()
        }
        return keeper
    }()
    private var snapshotWindows = [String: SnapshotsWindow]()
    private var filesWindows = [String: FilesWindow]()

    func showFiles(of device: Device) {
        let window = filesWindows[device.id] ?? FilesWindow(system: device.model.os, deviceName: { device.name }, files: { [weak self] in
            self?.controllers[device.id]?.deviceFiles
        })
        filesWindows[device.id] = window
        window.show()
    }

    func showSnapshots(of device: Device) {
        let window = snapshotWindows[device.id] ?? SnapshotsWindow(device: device, keeper: keeper, store: store,
            state: { [weak self] in self?.state(of: device) ?? "Stopped" }, devicesChanged: { [weak self] in self?.showDevices(); self?.devicesChanged() })
        snapshotWindows[device.id] = window
        window.show()
    }

    /// `carryseed snapshot`: the device's snapshots, or one saved, gone back to or deleted.
    func controlSnapshot(_ id: String, action: String, snapshot wanted: String?, done: @escaping (Result<[String: Any], Error>) -> Void) {
        guard let device = controllers[id]?.vm.device ?? store?.devices.first(where: { $0.id == id }) else {
            return done(.failure(ControlError(message: "There is no such device.")))
        }
        func entry(_ snapshot: Snapshot) -> [String: Any] {
            var entry: [String: Any] = ["id": snapshot.id, "name": snapshot.name, "created": ISO8601DateFormatter().string(from: snapshot.created),
                                        "size": snapshot.own, "current": snapshot.id == device.snapshot]
            entry["parent"] = snapshot.parent
            if snapshot.automatic { entry["automatic"] = true }
            if snapshot.agent { entry["agent"] = true }
            if FileManager.default.fileExists(atPath: snapshot.picture.path) { entry["picture"] = snapshot.picture.path }
            return entry
        }
        func named() throws -> Snapshot {
            guard let wanted, !wanted.isEmpty else { throw ControlError(message: "`snapshot \(action)` needs \"name\": the snapshot's name or id (`snapshot list`).") }
            let all = device.snapshots
            let matches = all.filter { $0.id == wanted }.isEmpty ? all.filter { $0.name.caseInsensitiveCompare(wanted) == .orderedSame } : all.filter { $0.id == wanted }
            guard let found = matches.first else { throw ControlError(message: "\(device.name) has no snapshot \"\(wanted)\": `snapshot list` lists them.") }
            guard matches.count == 1 else { throw ControlError(message: "Several snapshots are named \"\(wanted)\": give the id.") }
            return found
        }
        Task {
            do {
                switch action {
                case "list":
                    var answer: [String: Any] = ["snapshots": device.snapshots.map(entry), "changed": device.snapshotChanged]
                    answer["current"] = device.snapshot
                    done(.success(answer))
                case "save":
                    let name = wanted?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                    let made = try await keeper.save(device, name: name.isEmpty ? device.freeSnapshotName() : String(name.prefix(80)), agent: true)
                    done(.success(["saved": entry(made)]))
                case "before":  // a tweak: saved by itself, one of each name
                    let name = String((wanted ?? "Before a tweak").prefix(80))
                    let old = device.snapshots.filter { $0.automatic && $0.agent && $0.name == name }
                    let made = try await keeper.save(device, name: name, automatic: true, agent: true)
                    for snapshot in old { try? device.delete(snapshot) }
                    device.trimSnapshots(keep: [made.id])
                    keeper.changed()
                    done(.success(["saved": entry(made)]))
                case "restore":
                    let target = try named()
                    let ran = controllers[id]?.vm.active == true
                    let kept = try await keeper.restore(device, to: target, keep: true, agent: true)
                    var answer: [String: Any] = ["restored": target.name, "running": ran]
                    if let kept { answer["kept"] = entry(kept) }
                    done(.success(answer))
                case "delete":
                    let target = try named()
                    guard target.agent else { throw ControlError(message: "\"\(target.name)\" is the user's own snapshot, which they delete themselves in Carryseed (Device > Snapshots). An agent deletes only what agents saved.") }
                    guard device.working == nil else { throw ControlError(message: "\(device.name) is busy (\(device.working ?? "")).") }
                    try device.delete(target)
                    keeper.changed()
                    done(.success(["deleted": target.name]))
                default: throw ControlError(message: "`snapshot` does list, save, restore and delete, not \"\(action)\".")
                }
            } catch { done(.failure(error)) }
        }
    }

    func openDevice(_ device: Device) { open(device, start: true) }
    func stopDevice(_ device: Device) {
        guard let controller = controllers[device.id], !controller.closing else { return }
        controller.window.close()
    }

    func state(of device: Device) -> String {
        guard let vm = controllers[device.id]?.vm, vm.active else { return "Stopped" }
        return vm.state
    }

    func controlsChanged() {
        for controller in controllers.values { controller.controlsChanged() }
    }

    func devicesChanged() {
        for controller in controllers.values { controller.nameChanged() }
        if let editing { settings?.window.title = "Settings for " + editing.vm.device.name }
        populate(openMenu)
        refreshDevices()
    }

    func refreshDevices() {
        if home?.isVisible == true { home?.refresh() }
        for (id, shown) in snapshotWindows {
            // (A device moved to the Trash takes its window along.)
            if let store, !store.devices.contains(where: { $0.id == id }) { shown.window.close(); snapshotWindows[id] = nil }
            else if shown.window.isVisible { shown.refresh() }
        }
    }

    @objc private func showDevices() {
        guard let store else { return }
        if home == nil { home = HomeWindow(store: store, delegate: self) }
        home?.show()
    }

    @objc private func newDevice() {
        showDevices()
        home?.newDevice()
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag && store != nil { showDevices(); return false }
        return true
    }

    /// The memory all would take with this device too, and the Mac's (MiB), where that leaves macOS little.
    private func crowded(by device: Device) -> (needed: Int, total: Int)? {
        if device.legacy { return nil }
        let total = Int(ProcessInfo.processInfo.physicalMemory / GuestVM.mib)
        let needed = controllers.values.reduce(device.memory + 2048) { sum, controller in
            sum + (controller.vm.active ? controller.vm.memory + 2048 : 0)
        }
        return needed > total - 6144 ? (needed, total) : nil
    }

    func allowStart(_ vm: GuestVM) -> Bool {
        guard !quitting else { return false }
        guard let (needed, total) = crowded(by: vm.device) else { return true }
        let alert = NSAlert()
        alert.messageText = "Running these together may make your Mac slow: \(needed / 1024) GiB of \(total / 1024) GiB"
        alert.informativeText = "Starting \(vm.device.name) would leave less than 6 GiB for macOS and other apps."
        alert.addButton(withTitle: "Start Anyway")
        alert.addButton(withTitle: "Cancel")
        // The device can close or the app can quit while the alert runs.
        return alert.runModal() == .alertFirstButtonReturn && !quitting && controllers[vm.device.id]?.closing == false
    }

    func closed(_ controller: DeviceController) {
        if editing === controller {
            settings?.window.close()
            settings = nil
            editing = nil
        }
        let id = controller.vm.device.id
        zones[id] = nil
        controller.vm.stop { [weak self] _ in
            self?.controllers[id] = nil
            self?.refreshDevices()
        }
        // With several devices, closing the last device window goes back to the home window.
        if !quitting, (store?.devices.count ?? 0) > 1,
           !NSApp.windows.contains(where: { $0.isVisible && $0 !== controller.window && $0.delegate is DeviceController }),
           home?.isVisible != true {
            DispatchQueue.main.async { [weak self] in if self?.quitting == false { self?.showDevices() } }
        }
    }

    // One device (or none): closing its window quits, as before. Several: the app stays, with
    // the home window.
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        (store?.devices.count ?? 0) <= 1
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        quitting = true
        if launched, store != nil {
            let ids = controllers.values.filter { !$0.closing }.map { $0.vm.device.id }
            UserDefaults.standard.set(ids, forKey: "OpenDevices")
            UserDefaults.standard.set(controllers.values.filter { !$0.closing && $0.vm.active }.map { $0.vm.device.id },
                                      forKey: "RunningDevices")
        }
        let running = controllers.values.filter { $0.vm.active }
        guard !running.isEmpty else { return .terminateNow }
        let group = DispatchGroup()
        for controller in running {
            controller.releaseKeys()
            group.enter()
            controller.vm.stop { _ in group.leave() }
        }
        group.notify(queue: .main) { sender.reply(toApplicationShouldTerminate: true) }
        return .terminateLater
    }

    func syncZone(_ vm: GuestVM) {
        let sync = TimeZoneSync(vm: vm)
        zones[vm.device.id] = sync
        sync.send()
    }

    @objc nonisolated private func zoneChanged(_ notification: Notification) {
        Task { @MainActor in zones.values.forEach { $0.send() } }
    }

    func focus(_ controller: DeviceController?) {
        let watch = controller?.vm.device.model.family == .watch
        let vision = controller?.vm.device.model.family == .vision
        let tv = controller?.vm.device.model.family == .tv
        let home = controller?.vm.device.model.family == .home
        for item in deviceActions {
            item.target = controller
            if item.tag == 0x30 {
                let command = watch ? DeviceController.sideButton : DeviceController.lock
                item.title = command.title
                item.image = NSImage(systemSymbolName: command.symbol, accessibilityDescription: command.title)
                item.isHidden = vision || tv || home
            }
            if item.tag == 0xea || item.tag == 0xe9 { item.isHidden = watch || tv }
        }
        appsItem.submenu = controller?.appsMenu ?? emptyApps
        appsItem.isEnabled = controller != nil
        if let controller { followSettings(controller) }
    }

    func devicesFocused() { followSettings(nil) }

    private func followSettings(_ controller: DeviceController?) {
        guard editing !== controller, let current = settings?.window ?? placeholder,
              current.isVisible else { return }
        presentSettings(controller, activate: false)
    }

    @objc func showBridgeServices(_ sender: Any?) {
        do {
            let installed = try NetworkBridge.installedServices()
            let alert = NSAlert()
            guard !installed.isEmpty else {
                alert.messageText = "No shared bridge services installed"
                alert.informativeText = "Choose Bridged in a device’s network settings to set one up."
                alert.runModal()
                return
            }
            let interfaces = NetworkBridge.interfaces()
            let picker = NSPopUpButton()
            picker.setAccessibilityLabel("Bridge service")
            for service in installed {
                let name = service.interface
                var title = interfaces.first { $0.name == name }?.title ?? name
                if installed.contains(where: { $0.interface == name && $0.label != service.label }) {
                    title += service.legacy ? " (Legacy)" : " (Per-interface)"
                }
                // A popup drops duplicate titles. Keep each menu index paired
                // with the service the user selected even on older installations.
                var unique = title
                var number = 1
                while picker.item(withTitle: unique) != nil {
                    number += 1
                    unique = "\(title) \(number)"
                }
                picker.addItem(withTitle: unique)
            }
            if let name = sender as? String, let index = installed.firstIndex(where: { $0.interface == name }) {
                picker.selectItem(at: index)
            }
            picker.frame = NSRect(x: 0, y: 0, width: 284, height: picker.fittingSize.height)
            alert.messageText = "Uninstall a shared bridge service?"
            alert.informativeText = "Stop all devices using this bridge first. Their network settings will stay the same. Carryseed can set up the bridge again when needed."
            alert.accessoryView = picker
            alert.addButton(withTitle: "Cancel")
            alert.addButton(withTitle: "Uninstall").hasDestructiveAction = true
            guard alert.runModal() == .alertSecondButtonReturn,
                  installed.indices.contains(picker.indexOfSelectedItem) else { return }
            let service = installed[picker.indexOfSelectedItem]
            try NetworkBridge.uninstall(service)
            let done = NSAlert()
            done.messageText = "Bridge service uninstalled on \(service.interface)"
            done.runModal()
        } catch CocoaError.userCancelled {
            return
        } catch {
            NSApp.presentError(error)
        }
    }

    @objc func showSettings() {
        if NSApp.keyWindow === settings?.window, settings != nil { return }
        presentSettings(keyDevice, activate: true)
    }

    private func presentSettings(_ controller: DeviceController?, activate: Bool) {
        let previous = settings?.window ?? placeholder
        if editing !== controller {
            guard previous?.attachedSheet == nil else { return }
            previous?.orderOut(nil)
            editing?.settings = nil
            editing = controller
            settings = controller?.makeSettings()
        }
        let window = settings?.window ?? placeholder ?? makePlaceholder()
        if let previous, window !== previous {
            if let old = previous.contentViewController as? SettingsTabs,
               let tabs = window.contentViewController as? SettingsTabs,
               old.tabViewItems.indices.contains(old.selectedTabViewItemIndex) {
                let title = old.tabViewItems[old.selectedTabViewItemIndex].label
                tabs.selectedTabViewItemIndex = tabs.tabViewItems.firstIndex { $0.label == title } ?? 0
            }
            window.setFrameTopLeftPoint(NSPoint(x: previous.frame.minX, y: previous.frame.maxY))
        }
        settings?.refresh()
        if activate { window.makeKeyAndOrderFront(nil) }
        else { window.orderFront(nil) }
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        guard !quitting else { return }
        let files = urls.filter { $0.isFileURL && $0.pathExtension.lowercased() == "ipa" }
        guard !files.isEmpty else { return }
        guard launched else { pendingFiles += files; return }
        if let target = keyDevice ?? (controllers.count == 1 ? controllers.values.first : nil), !target.closing, target.vm.device.model.supportsAppInstall {
            target.install(files)
        } else if let store {
            let devices = store.devices.filter { $0.model.supportsAppInstall && controllers[$0.id]?.closing != true }
            guard !devices.isEmpty else { return }
            let alert = NSAlert()
            alert.messageText = "Choose a device to install the apps on"
            let picker = NSPopUpButton(frame: NSRect(x: 0, y: 0, width: 240, height: 26))
            for device in devices {
                picker.menu?.addItem(withTitle: device.name, action: nil, keyEquivalent: "")
            }
            picker.selectItem(at: 0)
            alert.accessoryView = picker
            alert.addButton(withTitle: "Install")
            alert.addButton(withTitle: "Cancel")
            if alert.runModal() == .alertFirstButtonReturn, !quitting {
                let device = devices[picker.indexOfSelectedItem]
                open(device, start: false)
                controllers[device.id]?.install(files)
            }
        }
    }

    func applicationDockMenu(_ sender: NSApplication) -> NSMenu? {
        guard store != nil else { return nil }
        let menu = NSMenu()
        populate(menu)
        menu.addItem(.separator())
        menu.addItem(withTitle: "Devices", action: #selector(showDevices), keyEquivalent: "").target = self
        menu.addItem(withTitle: "New Device…", action: #selector(newDevice), keyEquivalent: "").target = self
        return menu
    }

    private func populate(_ menu: NSMenu) {
        menu.removeAllItems()
        for device in store?.devices ?? [] {
            let item = menu.addItem(withTitle: device.name, action: #selector(openFromMenu(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = device
        }
    }

    @objc private func openFromMenu(_ item: NSMenuItem) {
        if let device = item.representedObject as? Device { openDevice(device) }
    }

    @objc private func checkForUpdates() { updates.check(userInitiated: true) }

    @objc private func showAbout() {
        var options: [NSApplication.AboutPanelOptionKey: Any] = [
            .applicationName: "Carryseed",
            .applicationIcon: NSApp.applicationIconImage as Any,
            .credits: NSAttributedString(string: credits, attributes: [.foregroundColor: NSColor.labelColor]),
        ]
        if let appVersion { options[.applicationVersion] = appVersion }
        NSApp.orderFrontStandardAboutPanel(options: options)
    }

    @objc private func openLink(_ sender: NSMenuItem) {
        if let url = URL(string: sender.representedObject as? String ?? "") { NSWorkspace.shared.open(url) }
    }

    private func installMenus() {
        let bar = NSMenu()
        func menu(_ title: String) -> NSMenu {
            let item = NSMenuItem()
            bar.addItem(item)
            let submenu = NSMenu(title: title)
            item.submenu = submenu
            return submenu
        }
        let app = menu("Carryseed")
        app.addItem(withTitle: "About Carryseed", action: #selector(showAbout), keyEquivalent: "").target = self
        app.addItem(withTitle: "Check for Updates…", action: #selector(checkForUpdates), keyEquivalent: "").target = self
        app.addItem(.separator())
        app.addItem(withTitle: "Settings…", action: #selector(showSettings), keyEquivalent: ",").target = self
        app.addItem(withTitle: "Bridge Services…", action: #selector(showBridgeServices(_:)), keyEquivalent: "").target = self
        app.addItem(.separator())
        app.addItem(withTitle: "Hide Carryseed", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        app.addItem(withTitle: "Hide Others", action: #selector(NSApplication.hideOtherApplications(_:)),
                    keyEquivalent: "h").keyEquivalentModifierMask = [.command, .option]
        app.addItem(withTitle: "Show All", action: #selector(NSApplication.unhideAllApplications(_:)), keyEquivalent: "")
        app.addItem(.separator())
        app.addItem(withTitle: "Quit Carryseed", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")

        let file = menu("File")
        if store != nil {
            file.addItem(withTitle: "New Device…", action: #selector(newDevice), keyEquivalent: "n").target = self
            // The home window, where someone with one device (who never sees it at launch) looks
            // for it; Window > Devices has the key.
            file.addItem(withTitle: "Devices", action: #selector(showDevices), keyEquivalent: "").target = self
            file.addItem(.separator())
        }
        file.addItem(withTitle: "Install App…", action: #selector(DeviceController.chooseApp), keyEquivalent: "o")
        file.addItem(withTitle: "Get App from App Store…", action: #selector(DeviceController.browseAppStore), keyEquivalent: "")

        let device = menu("Device")
        for command in DeviceController.commands {
            let item = device.addItem(withTitle: command.title, action: command.action, keyEquivalent: command.key == "o" ? "" : command.key)
            item.tag = command.tag
            item.image = NSImage(systemSymbolName: command.symbol, accessibilityDescription: command.title)
        }
        // An Apple TV's remote (shown for one alone).
        for (title, symbol, key, tag) in [("Play/Pause", "playpause", "p", 1), ("App Switcher", "square.stack", "", 2),
                                          ("Control Center", "switch.2", "", 3)] {
            let item = device.addItem(withTitle: title, action: #selector(DeviceController.remoteButton(_:)), keyEquivalent: key)
            item.tag = tag
            item.image = NSImage(systemSymbolName: symbol, accessibilityDescription: title)
        }
        device.addItem(.separator())
        _ = device.addItem(withTitle: "Two-Finger Drag", action: #selector(DeviceController.togglePinchDrags(_:)),
                                   keyEquivalent: "")
        device.addItem(.separator())
        for (title, key, tag) in [("Rotate Left", "\u{f702}", 1), ("Rotate Right", "\u{f703}", -1)] {
            let item = device.addItem(withTitle: title, action: #selector(DeviceController.rotateDevice(_:)), keyEquivalent: key)
            item.tag = tag
            item.image = NSImage(systemSymbolName: tag > 0 ? "rotate.left" : "rotate.right", accessibilityDescription: title)
        }
        // How the phone is held, for apps and tweaks that read the motion sensors.
        for (title, key, tag, symbol) in [("Tilt Left", "\u{f702}", -1, "arrow.turn.up.left"), ("Tilt Right", "\u{f703}", 1, "arrow.turn.up.right"),
                                          ("Hold Level", "\u{f701}", 0, "level")] {
            let item = device.addItem(withTitle: title, action: #selector(DeviceController.tiltDevice(_:)), keyEquivalent: key)
            item.keyEquivalentModifierMask = [.command, .option]
            item.tag = tag
            item.image = NSImage(systemSymbolName: symbol, accessibilityDescription: title)
        }
        device.addItem(withTitle: "Shake", action: #selector(DeviceController.shakeDevice(_:)), keyEquivalent: "z")
            .keyEquivalentModifierMask = [.command, .control]
        device.addItem(withTitle: "Unfold", action: #selector(DeviceController.toggleFold(_:)), keyEquivalent: "f")
            .keyEquivalentModifierMask = [.command, .option]
        // An iPhone Duo's hinge at its three stops; the toolbar's slider has the rest.
        let hinge = NSMenu(title: "Hinge")
        for (title, degrees) in [("Shut", 0), ("Half Open", Int(DeviceController.hingeHalf)), ("Flat", 180)] {
            hinge.addItem(withTitle: title, action: #selector(DeviceController.chooseHinge(_:)), keyEquivalent: "").tag = degrees
        }
        let hingeItem = device.addItem(withTitle: "Hinge", action: #selector(DeviceController.showHingeMenu(_:)), keyEquivalent: "")
        hingeItem.submenu = hinge
        let snapshots = device.addItem(withTitle: "Snapshots…", action: #selector(DeviceController.showSnapshots(_:)), keyEquivalent: "s")
        snapshots.keyEquivalentModifierMask = [.command, .shift]
        snapshots.image = NSImage(systemSymbolName: "clock.arrow.trianglehead.counterclockwise.rotate.90", accessibilityDescription: "Snapshots")
        let files = device.addItem(withTitle: "Files…", action: #selector(DeviceController.showFiles(_:)), keyEquivalent: "f")
        files.keyEquivalentModifierMask = [.command, .shift]
        files.image = NSImage(systemSymbolName: "folder", accessibilityDescription: "Files")
        device.addItem(withTitle: "Restart SpringBoard", action: #selector(DeviceController.restartSpringBoard),
                       keyEquivalent: "")
        device.addItem(.separator())
        let assistant = device.addItem(withTitle: "Assistant (Beta)", action: #selector(DeviceController.showAssistant(_:)), keyEquivalent: "k")
        assistant.image = NSImage(systemSymbolName: "sparkles", accessibilityDescription: "Assistant")
        // Command-period, the Mac's "stop what you are doing".
        device.addItem(withTitle: "Stop Agents", action: #selector(DeviceController.toggleAgentsStopped(_:)), keyEquivalent: ".")
            .image = NSImage(systemSymbolName: "hand.raised", accessibilityDescription: "Stop Agents")
        device.addItem(.separator())
        let place = NSMenu(title: "Location")
        for (title, mode) in [("None", LocationSync.Mode.none), ("This Mac's Location", .mac),
                              ("Custom Location…", .custom)] {
            let item = place.addItem(withTitle: title, action: #selector(DeviceController.chooseLocation(_:)), keyEquivalent: "")
            item.representedObject = mode.rawValue
        }
        let placeItem = device.addItem(withTitle: "Location", action: nil, keyEquivalent: "")
        placeItem.image = NSImage(systemSymbolName: "location", accessibilityDescription: "Location")
        placeItem.submenu = place
        appsItem.submenu = emptyApps
        appsItem.isEnabled = false
        bar.addItem(appsItem)

        let display = menu("View")
        for (title, key, tag) in [("Actual Size", "0", 0), ("Zoom In", "+", 1), ("Zoom Out", "-", -1)] {
            let item = display.addItem(withTitle: title, action: #selector(DeviceController.zoomDisplay(_:)), keyEquivalent: key)
            item.tag = tag
        }
        display.addItem(.separator())
        // As the Mac's Show / Hide Toolbar.
        display.addItem(withTitle: "Always Show Device Controls", action: #selector(DeviceController.toggleControls(_:)),
                        keyEquivalent: "t").keyEquivalentModifierMask = [.command, .option]
        display.addItem(withTitle: "Show Performance HUD", action: #selector(DeviceController.toggleHUD(_:)), keyEquivalent: "")
        display.addItem(.separator())
        deviceActions = [file, device, place, display].flatMap { $0.items }.filter { $0.action != nil && $0.target !== self }
        let full = display.addItem(withTitle: "Enter Full Screen", action: #selector(NSWindow.toggleFullScreen(_:)),
                                   keyEquivalent: "f")
        full.keyEquivalentModifierMask = [.command, .control]

        let windows = menu("Window")
        windows.addItem(withTitle: "Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windows.addItem(withTitle: "Zoom", action: #selector(NSWindow.performZoom(_:)), keyEquivalent: "")
        windows.addItem(.separator())
        windows.addItem(withTitle: "Bring All to Front", action: #selector(NSApplication.arrangeInFront(_:)), keyEquivalent: "")
        if store != nil {
            windows.addItem(.separator())
            windows.addItem(withTitle: "Devices", action: #selector(showDevices), keyEquivalent: "2")
                .keyEquivalentModifierMask = [.command, .shift]
            windows.items.last?.target = self
            let list = windows.addItem(withTitle: "Open Device", action: nil, keyEquivalent: "")
            list.submenu = openMenu
            populate(openMenu)
        }
        NSApp.windowsMenu = windows

        let help = menu("Help")
        for (title, url) in projectLinks {
            let item = help.addItem(withTitle: title == "Website" ? "Carryseed Website" : title,
                                    action: #selector(openLink(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = url
        }
        NSApp.helpMenu = help
        NSApp.mainMenu = bar
    }
}

/// The Tilt button's popover: Lean (roll, right edge down is positive), Upright (pitch: 0
/// flat on its back, 90 upright), Level and Shake. Sliders tell as they are dragged.
final class TiltControl: NSViewController {
    var changed: ((_ pitch: Float?, _ roll: Float?) -> Void)?
    var shaken: (() -> Void)?
    private let roll = NSSlider(value: 0, minValue: -90, maxValue: 90, target: nil, action: nil)
    private let pitch = NSSlider(value: 0, minValue: 0, maxValue: 90, target: nil, action: nil)
    private let rollText = NSTextField(labelWithString: "")
    private let pitchText = NSTextField(labelWithString: "")

    init(roll: Float, pitch: Float) {
        super.init(nibName: nil, bundle: nil)
        show(roll: roll, pitch: pitch)
    }
    required init?(coder: NSCoder) { fatalError() }

    func show(roll r: Float, pitch p: Float) {
        roll.doubleValue = Double(max(-90, min(90, r)))
        pitch.doubleValue = Double(max(0, min(90, p)))
        say()
    }

    private func say() {
        let r = Int(roll.doubleValue.rounded()), p = Int(pitch.doubleValue.rounded())
        rollText.stringValue = r == 0 ? "0\u{00b0}" : "\(abs(r))\u{00b0} \(r < 0 ? "left" : "right")"
        pitchText.stringValue = "\(p)\u{00b0}"
    }

    override func loadView() {
        func row(_ title: String, _ slider: NSSlider, _ text: NSTextField, _ id: String) -> NSView {
            let name = NSTextField(labelWithString: title)
            name.widthAnchor.constraint(equalToConstant: 56).isActive = true
            slider.target = self
            slider.action = #selector(dragged(_:))
            slider.isContinuous = true
            slider.identifier = NSUserInterfaceItemIdentifier(id)
            slider.setAccessibilityLabel(title)
            slider.widthAnchor.constraint(equalToConstant: 180).isActive = true
            text.alignment = .right
            text.font = .monospacedDigitSystemFont(ofSize: NSFont.systemFontSize, weight: .regular)
            text.textColor = .secondaryLabelColor
            text.widthAnchor.constraint(equalToConstant: 64).isActive = true
            let stack = NSStackView(views: [name, slider, text])
            stack.spacing = 8
            return stack
        }
        let level = NSButton(title: "Level", target: self, action: #selector(setLevel))
        let shake = NSButton(title: "Shake", target: self, action: #selector(doShake))
        let buttons = NSStackView(views: [level, shake])
        buttons.spacing = 8
        let stack = NSStackView(views: [row("Lean", roll, rollText, "TiltRoll"), row("Upright", pitch, pitchText, "TiltPitch"), buttons])
        stack.orientation = .vertical
        stack.alignment = .trailing
        stack.spacing = 10
        view = padded(stack)
    }

    @objc private func dragged(_ sender: NSSlider) {
        say()
        if sender === roll { changed?(nil, Float(roll.doubleValue.rounded())) }
        else { changed?(Float(pitch.doubleValue.rounded()), nil) }
    }

    @objc private func setLevel() {
        changed?(MotionSensors.pitch, 0)
        show(roll: 0, pitch: MotionSensors.pitch)
    }

    @objc private func doShake() { shaken?() }
}

/// An app opened from the Finder may hold 256 files, and a device's VM (krun-vm, which takes
/// the app's limit) holds a socket for each iOS process that draws with the GPU and a pipe pair
/// beside them: about 260 on an iPhone Duo at its Home Screen. At the limit the next process
/// got no link to the GPU ("no host there") and the device stopped while starting, or lived on
/// with processes that could not draw. From a shell, whose limit is high, it never showed.
private func raiseFileLimit() {
    var limit = rlimit()
    guard getrlimit(RLIMIT_NOFILE, &limit) == 0 else { return }
    var most: Int32 = 0
    var size = MemoryLayout<Int32>.size
    // (macOS refuses a soft limit over kern.maxfilesperproc, also where the hard one is unlimited.)
    guard sysctlbyname("kern.maxfilesperproc", &most, &size, nil, 0) == 0, most > 0 else { return }
    let wanted = min(limit.rlim_max, rlim_t(min(most, 65536)))
    if wanted > limit.rlim_cur {
        limit.rlim_cur = wanted
        setrlimit(RLIMIT_NOFILE, &limit)
    }
}

@MainActor
private func runApplication() {
    raiseFileLimit()
    let app = NSApplication.shared
    app.setActivationPolicy(.regular)
    let delegate = AppDelegate()
    app.delegate = delegate
    withExtendedLifetime(delegate) { app.run() }
}

// `--check-models` (Models.swift) answers and ends without starting the app.
if CommandLine.arguments.count > 1, CommandLine.arguments[1] == "--check-models" {
    exit(checkModels(CommandLine.arguments))
}
MainActor.assumeIsolated { runApplication() }
