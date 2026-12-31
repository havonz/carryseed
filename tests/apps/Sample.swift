// SPDX-License-Identifier: GPL-3.0-or-later
import SwiftUI

// Ten operations crossed with payloads around page boundaries. Each bundle has
// its own container. A second launch reads the original bytes without rewriting.
struct Sample {
    let index = Int(Bundle.main.bundleIdentifier!.split(separator: ".").last!)!
    let url = URL.documentsDirectory.appendingPathComponent("result")
    let fm = FileManager.default
    var size: Int { [8, 31, 255, 4095, 4096, 4097, 16383, 16384, 16385, 65537][index / 10] }
    var kind: Int { index % 10 }

    func bytes(_ token: String) -> Data {
        Data(token.utf8) + Data((8..<size).map { UInt8(truncatingIfNeeded: $0 + index) })
    }

    func write(_ token: String) throws {
        let data = bytes(token)
        let temp = url.appendingPathExtension("temp")
        if Bundle.main.bundleIdentifier!.hasPrefix("org.carryseed.append.") {
            // Append a record with a placeholder, then fill in the header without moving EOF.
            let fd = open(url.path, O_WRONLY | O_CREAT | O_EXCL | O_APPEND, 0o600)
            guard fd >= 0 else { throw CocoaError(.fileWriteUnknown) }
            defer { close(fd) }
            var record = data
            record.resetBytes(in: 0..<4)
            let written = record.withUnsafeBytes { Darwin.write(fd, $0.baseAddress!, $0.count) }
            let patched = data.withUnsafeBytes { Darwin.pwrite(fd, $0.baseAddress!, 4, 0) }
            guard written == size, patched == 4 else { throw CocoaError(.fileWriteUnknown) }
            return
        }
        switch kind {
        case 0: try data.write(to: url, options: .atomic)
        case 1:
            try data.write(to: temp)
            try fm.moveItem(at: temp, to: url)
        case 2:
            try data.write(to: temp)
            try fm.copyItem(at: temp, to: url)
            try fm.removeItem(at: temp)
        case 3:
            try data.write(to: temp)
            try fm.linkItem(at: temp, to: url)
            try fm.removeItem(at: temp)
        case 4:
            try Data(data.prefix(4)).write(to: url)
            let file = try FileHandle(forWritingTo: url)
            try file.seekToEnd()
            try file.write(contentsOf: data.dropFirst(4))
            try file.synchronize()
            try file.close()
        case 5:
            try (data + data).write(to: url)
            let file = try FileHandle(forWritingTo: url)
            try file.truncate(atOffset: UInt64(data.count))
            try file.close()
        case 6: try JSONEncoder().encode([data]).write(to: url)
        case 7: try PropertyListEncoder().encode([data]).write(to: url)
        case 8:
            try data.write(to: temp)
            try fm.createSymbolicLink(atPath: url.path, withDestinationPath: temp.lastPathComponent)
        default: try data.write(to: url, options: .withoutOverwriting)
        }
    }

    func read() throws -> String {
        var data = try Data(contentsOf: url, options: kind == 9 ? .alwaysMapped : [])
        if kind == 6 { data = try JSONDecoder().decode([Data].self, from: data).first ?? Data() }
        if kind == 7 { data = try PropertyListDecoder().decode([Data].self, from: data).first ?? Data() }
        let token = String(decoding: data.prefix(8), as: UTF8.self)
        guard token.count == 8, data == bytes(token) else { throw CocoaError(.fileReadCorruptFile) }
        return token
    }
}

@main struct Fixture: App {
    var body: some Scene { WindowGroup {
        if Bundle.main.bundleIdentifier!.hasPrefix("org.carryseed.fault.") {
            switch Sample().index {
            case 0: Color.white.ignoresSafeArea()
            case 1: Text("Loading").font(.largeTitle)
            case 2: Text("Network unavailable").font(.title)
            default: Text("Starting").onAppear { fatalError("Controlled lab crash") }
            }
        } else {
            Page()
        }
    } }
}

struct Page: View {
    let sample = Sample()
    @State var state = "Loading"
    var body: some View {
        VStack(spacing: 32) {
            Text(state)
            if state == "Ready" {
                Button("Save") {
                    do {
                        let token = String(Int.random(in: 10000000...99999999))
                        try sample.write(token)
                        guard try sample.read() == token else { throw CocoaError(.fileReadCorruptFile) }
                        NSLog("LabSaved %@", token)
                        state = "Saved"
                    } catch { state = "Failed" }
                }.buttonStyle(.borderedProminent)
            }
        }.font(.largeTitle).onAppear {
            if !sample.fm.fileExists(atPath: sample.url.path) {
                state = "Ready"
            } else if let token = try? sample.read() {
                NSLog("LabRestored %@", token)
                state = "Restored"
            } else { state = "Failed" }
        }
    }
}
