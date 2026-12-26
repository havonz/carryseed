// SPDX-License-Identifier: GPL-3.0-or-later
// `carryseed app new`, `app build` and `app run`: an app's project on this Mac, built here with
// Xcode, installed on a device in Carryseed and opened there, with what it prints. Not among the
// MCP server's tools, for the reason TweakProject.swift gives: a project runs what it likes here.
//
// No Apple Account and no provisioning profile is needed. Xcode builds the app unsigned, and
// this signs it ad hoc, each bundle with the entitlements its target asks for: iOS in Carryseed
// takes that, and App Groups and the keychain work as in an app signed by a team.
import Foundation

private func place(_ path: String) -> URL { URL(fileURLWithPath: (path as NSString).expandingTildeInPath).standardizedFileURL }

/// What Xcode calls the system a device runs.
private struct Platform {
    let sdk: String, name: String, supported: String
    static func of(_ family: String) -> Platform {
        switch family {
        case "watch": return Platform(sdk: "watchos", name: "watchOS", supported: "watchos")
        case "tv", "home": return Platform(sdk: "appletvos", name: "tvOS", supported: "appletvos")
        case "vision": return Platform(sdk: "xros", name: "visionOS", supported: "xros")
        default: return Platform(sdk: "iphoneos", name: "iOS", supported: "iphoneos")
        }
    }
}

private func note(_ text: String) { FileHandle.standardError.write(Data((text + "\n").utf8)) }

/// Runs a program and gives its status, what it wrote, and (apart) its errors.
private func run(_ program: String, _ arguments: [String], in folder: URL? = nil, together: Bool = false) throws -> (status: Int32, out: Data, errors: String) {
    let process = Process(), out = Pipe(), errors = Pipe()
    process.executableURL = URL(fileURLWithPath: program)
    process.arguments = arguments
    if let folder { process.currentDirectoryURL = folder }
    process.standardInput = FileHandle.nullDevice
    process.standardOutput = out
    process.standardError = together ? out : errors
    do { try process.run() } catch { throw Failure(message: "Cannot run \(program): \(error.localizedDescription)") }
    final class Box: @unchecked Sendable { var data = Data() }
    let box = Box(), read = DispatchSemaphore(value: 0)
    if together { read.signal() } else {
        DispatchQueue.global().async { box.data = errors.fileHandleForReading.readDataToEndOfFile(); read.signal() }
    }
    let data = out.fileHandleForReading.readDataToEndOfFile()
    process.waitUntilExit()
    read.wait()
    return (process.terminationStatus, data, String(decoding: box.data, as: UTF8.self))
}

private func xcodebuild(_ arguments: [String], in folder: URL, together: Bool = false) throws -> (status: Int32, out: Data, errors: String) {
    try run("/usr/bin/xcrun", ["xcodebuild"] + arguments, in: folder, together: together)
}

private func json(_ data: Data) -> Any? {
    // (xcodebuild now and then says something else first.)
    if let whole = try? JSONSerialization.jsonObject(with: data) { return whole }
    let text = String(decoding: data, as: UTF8.self)
    guard let start = text.range(of: "\n[")?.lowerBound ?? text.range(of: "\n{")?.lowerBound else { return nil }
    return try? JSONSerialization.jsonObject(with: Data(text[start...].utf8))
}

// MARK: Building

/// Builds the app of a folder for a system and returns the signed bundle.
private func build(_ folder: URL, _ platform: Platform, _ request: [String: Any]) throws -> URL {
    let files = FileManager.default
    let names = ((try? files.contentsOfDirectory(atPath: folder.path)) ?? []).sorted()
    guard !names.isEmpty else { throw Failure(message: "\(folder.path) is not a folder with a project in it.") }
    // A folder with a build.sh of its own (`app new` makes one): it says what to build for in SDK.
    if names.contains("build.sh"), !names.contains(where: { $0.hasSuffix(".xcodeproj") || $0.hasSuffix(".xcworkspace") }) {
        let started = Date()
        let done = try run("/usr/bin/env", ["SDK=\(platform.sdk)", "/bin/sh", "build.sh"], in: folder, together: true)
        let said = String(decoding: done.out, as: UTF8.self)
        guard done.status == 0 else { throw Failure(message: "It does not build; nothing was installed.\n" + said.suffix(8000)) }
        if !said.isEmpty { note(said) }
        let made = try files.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil).filter { $0.pathExtension == "app" }
            .first { ((try? files.attributesOfItem(atPath: $0.appendingPathComponent("Info.plist").path))?[.modificationDate] as? Date ?? .distantPast) >= started.addingTimeInterval(-2) }
        guard let made else { throw Failure(message: "build.sh ended well and made no .app in \(folder.path).") }
        try sign(made, targets: [], debug: true)
        return made
    }
    let workspaces = names.filter { $0.hasSuffix(".xcworkspace") }, projects = names.filter { $0.hasSuffix(".xcodeproj") }
    var which: [String]
    if let project = request["project"] as? String { which = [project.hasSuffix(".xcworkspace") ? "-workspace" : "-project", project] }
    else if workspaces.count == 1 { which = ["-workspace", workspaces[0]] }
    else if workspaces.isEmpty, projects.count == 1 { which = ["-project", projects[0]] }
    else if workspaces.isEmpty, projects.isEmpty { throw Failure(message: "\(folder.path) has no Xcode project, no workspace and no build.sh (`app new` makes a folder with one).") }
    else { throw Failure(message: "Say which with project=: \((workspaces + projects).joined(separator: ", ")).") }

    let configuration = request["configuration"] as? String ?? "Debug"
    let listed = try xcodebuild(["-list", "-json"] + which, in: folder)
    guard listed.status == 0, let about = json(listed.out) as? [String: Any],
          let schemes = ((about["workspace"] ?? about["project"]) as? [String: Any])?["schemes"] as? [String], !schemes.isEmpty else {
        throw Failure(message: "xcodebuild finds no scheme in \(folder.path).\n" + listed.errors.suffix(3000))
    }
    /// The app a scheme builds for this system, by its build settings.
    func app(of scheme: String) throws -> [String: String]? {
        let shown = try xcodebuild(which + ["-scheme", scheme, "-configuration", configuration, "-destination", "generic/platform=\(platform.name)", "-showBuildSettings", "-json"], in: folder)
        guard shown.status == 0, let targets = json(shown.out) as? [[String: Any]] else { return nil }
        return targets.compactMap { $0["buildSettings"] as? [String: String] }.first {
            ($0["PRODUCT_TYPE"] ?? "").hasPrefix("com.apple.product-type.application")
                && ($0["SUPPORTED_PLATFORMS"] ?? "").split(separator: " ").contains(Substring(platform.supported))
        }
    }
    var scheme = request["scheme"] as? String ?? "", settings: [String: String]?
    if !scheme.isEmpty {
        guard schemes.contains(scheme) else { throw Failure(message: "There is no scheme \"\(scheme)\": \(schemes.joined(separator: ", ")).") }
        settings = try app(of: scheme)
    } else {
        // The one named as the project is, first; then the first that builds an app for this system.
        let base = ((which[1] as NSString).lastPathComponent as NSString).deletingPathExtension
        for name in schemes.filter({ $0 == base }) + schemes.filter({ $0 != base }) where settings == nil {
            settings = try app(of: name)
            scheme = name
        }
    }
    guard let settings, let wrapper = settings["WRAPPER_NAME"] else {
        throw Failure(message: "No app for \(platform.name) in \(scheme.isEmpty || request["scheme"] == nil ? "the schemes \(schemes.joined(separator: ", "))" : "the scheme \(scheme)"). Its target must support \(platform.name) (Supported Destinations in Xcode).")
    }

    // Built in a folder of Carryseed's own, so that Xcode's own builds of the project stay as they are.
    let derived = builds(of: folder)
    note("Building \(scheme) (\(configuration)) for \(platform.name)…")
    let built = try xcodebuild(which + ["-scheme", scheme, "-configuration", configuration, "-destination", "generic/platform=\(platform.name)",
                                        "-derivedDataPath", derived.path, "-quiet", "CODE_SIGNING_ALLOWED=NO", "DEBUG_INFORMATION_FORMAT=dwarf-with-dsym", "ENABLE_DEBUG_DYLIB=NO", "build"], in: folder, together: true)
    guard built.status == 0 else {
        // The errors, each with the lines of source under it; all of it where none is marked.
        let lines = String(decoding: built.out, as: UTF8.self).components(separatedBy: "\n")
        var kept: [String] = [], more = 0
        for line in lines {
            if line.contains("error:") { more = 4 }
            if more > 0, !line.contains("warning:"), !line.contains("note: ") { kept.append(line); more -= 1 }
        }
        throw Failure(message: "It does not build; nothing was installed.\n" + (kept.isEmpty ? lines.suffix(60) : kept.prefix(120)).joined(separator: "\n"))
    }
    let made = derived.appendingPathComponent("Build/Products/\(configuration)-\(platform.sdk)/\(wrapper)")
    guard files.fileExists(atPath: made.path) else { throw Failure(message: "The build ended well, but there is no \(made.path).") }

    // What each target asks for: the app's own from above, and those of the bundles in it from the
    // projects here (a scheme names only its own target).
    var targets = [settings]
    let inside = nested(made)
    if inside.contains(where: { $0.pathExtension != "framework" && $0.pathExtension != "dylib" }) {
        let own = settings["PROJECT_FILE_PATH"].map { [URL(fileURLWithPath: $0)] } ?? []
        for project in Set(own + projects.map { folder.appendingPathComponent($0) }) {
            let shown = try xcodebuild(["-project", project.path, "-alltargets", "-configuration", configuration, "-sdk", platform.sdk, "-showBuildSettings", "-json"], in: folder)
            targets += (json(shown.out) as? [[String: Any]] ?? []).compactMap { $0["buildSettings"] as? [String: String] }
        }
    }
    // (Signed in a copy: the next build compares its product with what it made.)
    let copy = derived.appendingPathComponent("Signed/\(wrapper)")
    try? files.removeItem(at: copy.deletingLastPathComponent())
    try files.createDirectory(at: copy.deletingLastPathComponent(), withIntermediateDirectories: true)
    try files.copyItem(at: made, to: copy)
    for item in (try? files.contentsOfDirectory(at: made.deletingLastPathComponent(), includingPropertiesForKeys: nil)) ?? [] where item.pathExtension == "dSYM" {
        try? files.createSymbolicLink(at: copy.deletingLastPathComponent().appendingPathComponent(item.lastPathComponent), withDestinationURL: item)
    }
    try sign(copy, targets: targets, debug: configuration != "Release")
    return copy
}

/// Carryseed's folder for the builds of a project's folder.
private func builds(of folder: URL) -> URL {
    let key = String(folder.path.utf8.reduce(UInt64(0xcbf29ce484222325)) { ($0 ^ UInt64($1)) &* 0x100000001b3 }, radix: 16)
    return FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0].appendingPathComponent("\(carryseedFolder)/Builds/\(folder.lastPathComponent)-\(key)")
}

/// What was installed last from a folder for a system, with its dSYMs: `app debug attach=true`
/// needs the very build that runs on the device, not one of the sources as they are by now.
private func installed(_ folder: URL, _ platform: Platform) -> URL { builds(of: folder).appendingPathComponent("Installed-\(platform.sdk)") }

private func keep(_ app: URL, _ folder: URL, _ platform: Platform) throws -> URL {
    let files = FileManager.default, place = installed(folder, platform)
    try? files.removeItem(at: place)
    try files.createDirectory(at: place, withIntermediateDirectories: true)
    let kept = place.appendingPathComponent(app.lastPathComponent)
    try files.copyItem(at: app, to: kept)
    for item in try files.contentsOfDirectory(at: app.deletingLastPathComponent(), includingPropertiesForKeys: nil) where item.pathExtension == "dSYM" {
        try files.copyItem(at: item.resolvingSymlinksInPath(), to: place.appendingPathComponent(item.lastPathComponent))
    }
    return kept
}

/// The code inside a bundle that has a signature of its own, the innermost first.
private func nested(_ bundle: URL) -> [URL] {
    let all = FileManager.default.enumerator(at: bundle, includingPropertiesForKeys: nil)?.compactMap { $0 as? URL } ?? []
    return all.filter { ["framework", "dylib", "appex", "app", "xctest"].contains($0.pathExtension) }
        .sorted { $0.pathComponents.count > $1.pathComponents.count }
}

private func sign(_ app: URL, targets: [[String: String]], debug: Bool) throws {
    for bundle in nested(app) + [app] {
        var arguments = ["-f", "-s", "-"]
        if bundle.pathExtension == "app" || bundle.pathExtension == "appex" {
            guard let info = NSDictionary(contentsOf: bundle.appendingPathComponent("Info.plist")) as? [String: Any],
                  let identifier = info["CFBundleIdentifier"] as? String else {
                throw Failure(message: "\(bundle.lastPathComponent) has no bundle identifier in its Info.plist.")
            }
            let target = targets.first { $0["PRODUCT_BUNDLE_IDENTIFIER"] == identifier }
            let team = target?["DEVELOPMENT_TEAM"].flatMap { $0.isEmpty ? nil : $0 } ?? "CARRYSEED0"
            var entitlements: [String: Any] = [:]
            if let target, let name = target["CODE_SIGN_ENTITLEMENTS"], !name.isEmpty {
                let file = name.hasPrefix("/") ? URL(fileURLWithPath: name) : URL(fileURLWithPath: target["SRCROOT"] ?? ".").appendingPathComponent(name)
                guard let read = NSDictionary(contentsOf: file) as? [String: Any] else { throw Failure(message: "Cannot read \(file.path), the entitlements of \(bundle.lastPathComponent).") }
                var values = target
                values["AppIdentifierPrefix"] = team + "."
                values["TeamIdentifierPrefix"] = team + "."
                values["CFBundleIdentifier"] = identifier
                entitlements = expanded(read, values) as? [String: Any] ?? [:]
            }
            entitlements["application-identifier"] = "\(team).\(identifier)"
            entitlements["com.apple.developer.team-identifier"] = team
            if entitlements["keychain-access-groups"] == nil { entitlements["keychain-access-groups"] = ["\(team).\(identifier)"] }
            if debug { entitlements["get-task-allow"] = true }
            let file = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString + ".plist")
            defer { try? FileManager.default.removeItem(at: file) }
            try PropertyListSerialization.data(fromPropertyList: entitlements, format: .xml, options: 0).write(to: file)
            arguments += ["--entitlements", file.path, "--generate-entitlement-der", bundle.path]
            let signed = try run("/usr/bin/codesign", arguments, together: true)
            guard signed.status == 0 else { throw Failure(message: "Cannot sign \(bundle.lastPathComponent): \(String(decoding: signed.out, as: UTF8.self))") }
        } else {
            let signed = try run("/usr/bin/codesign", arguments + [bundle.path], together: true)
            guard signed.status == 0 else { throw Failure(message: "Cannot sign \(bundle.lastPathComponent): \(String(decoding: signed.out, as: UTF8.self))") }
        }
    }
}

/// A property list with its $(NAME) and ${NAME} replaced from the build settings.
private func expanded(_ value: Any, _ settings: [String: String]) -> Any {
    if let text = value as? String {
        var result = text
        for _ in 0..<4 {
            guard let range = result.range(of: #"\$[({][A-Za-z0-9_]+(:[A-Za-z0-9_]+)?[)}]"#, options: .regularExpression) else { break }
            let name = result[range].dropFirst(2).dropLast().split(separator: ":")[0]
            result.replaceSubrange(range, with: settings[String(name)] ?? "")
        }
        return result
    }
    if let list = value as? [Any] { return list.map { expanded($0, settings) } }
    if let table = value as? [String: Any] { return table.mapValues { expanded($0, settings) } }
    return value
}

private func pack(_ app: URL, to ipa: URL) throws {
    let files = FileManager.default, folder = files.temporaryDirectory.appendingPathComponent("carryseed-\(UUID().uuidString)")
    defer { try? files.removeItem(at: folder) }
    try files.createDirectory(at: folder.appendingPathComponent("Payload"), withIntermediateDirectories: true)
    try files.copyItem(at: app, to: folder.appendingPathComponent("Payload/\(app.lastPathComponent)"))
    try? files.removeItem(at: ipa)
    let done = try run("/usr/bin/zip", ["-qry1", ipa.path, "Payload"], in: folder, together: true)
    guard done.status == 0 else { throw Failure(message: "Cannot write \(ipa.path): \(String(decoding: done.out, as: UTF8.self))") }
}

// MARK: The commands

private func say(_ answer: [String: Any]) -> Never {
    let data = (try? JSONSerialization.data(withJSONObject: answer, options: [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes])) ?? Data()
    print(String(decoding: data, as: UTF8.self))
    exit(answer["ok"] as? Bool == true ? 0 : 1)
}

func appCommand(_ request: [String: Any]) throws -> Never {
    let folder = place(request["dir"] as? String ?? ".")
    switch request["action"] as? String {
    case "new": try newApp(request)
    case "build":
        guard ["ios", "watchos", "tvos", "visionos"].contains(request["for"] as? String ?? "ios") else { throw Failure(message: "`for` is ios, watchos, tvos or visionos.") }
        let app = try build(folder, .of(["watchos": "watch", "tvos": "tv", "visionos": "vision"][request["for"] as? String ?? ""] ?? "phone"), request)
        let ipa = place(request["file"] as? String ?? app.deletingPathExtension().lastPathComponent + ".ipa")
        try pack(app, to: ipa)
        say(["ok": true, "made": ipa.path, "bundle": (NSDictionary(contentsOf: app.appendingPathComponent("Info.plist"))?["CFBundleIdentifier"] as? String) ?? ""])
    case "run", "debug": try runApp(folder, request)
    default: throw Failure(message: "`app` takes new, build, run or debug.")
    }
}

private func runApp(_ folder: URL, _ request: [String: Any]) throws -> Never {
    /// One request to Carryseed that has to work.
    func ask(_ more: [String: Any]) throws -> [String: Any] {
        var asked = more
        if asked["device"] == nil, let device = request["device"] { asked["device"] = device }
        let answer = try call(asked)
        guard answer["ok"] as? Bool == true else { throw Failure(message: answer["error"] as? String ?? "Carryseed refused `\(asked["op"] ?? "")`.") }
        return answer
    }
    // The device first: no build for nothing, and it says what to build for.
    let looked = try ask(["op": "screen", "image": false, "text": false])
    guard let id = looked["device"] as? String,
          let device = (try ask(["op": "devices"])["devices"] as? [[String: Any]])?.first(where: { $0["id"] as? String == id }),
          let family = device["family"] as? String else { throw Failure(message: "Carryseed does not say what the device is.") }
    let debugged = request["action"] as? String == "debug", attached = debugged && request["attach"] as? Bool == true
    let app: URL
    if attached {
        let place = installed(folder, .of(family))
        guard let last = ((try? FileManager.default.contentsOfDirectory(at: place, includingPropertiesForKeys: nil)) ?? []).first(where: { $0.pathExtension == "app" }) else {
            throw Failure(message: "Nothing was installed from \(folder.path) yet: `app run` or `app debug` first.")
        }
        app = last
    } else {
        app = try keep(build(folder, .of(family), request), folder, .of(family))
    }
    let bundle = NSDictionary(contentsOf: app.appendingPathComponent("Info.plist"))?["CFBundleIdentifier"] as? String ?? ""
    if attached {
        let stands = try ask(["op": "debug", "bundle": bundle, "device": id])
        try debug(app, at: stands["address"] as? String ?? "", request, "The app stands where it was.")
    }
    let ipa = FileManager.default.temporaryDirectory.appendingPathComponent(app.deletingPathExtension().lastPathComponent + "-\(UUID().uuidString.prefix(8)).ipa")
    defer { try? FileManager.default.removeItem(at: ipa) }
    try pack(app, to: ipa)
    let before = (try? ask(["op": "crash", "action": "list", "device": id]))?["reports"] as? [[String: Any]] ?? []
    note("Installing on \(device["name"] ?? id)…")
    _ = try ask(["op": "install", "file": ipa.path, "device": id])
    try? FileManager.default.removeItem(at: ipa)
    if debugged {
        let stands = try ask(["op": "debug", "bundle": bundle, "device": id, "start": true])
        try debug(app, at: stands["address"] as? String ?? "", request, "The app stands before its first instruction: set breakpoints, then `continue`.")
    }
    let opened = try ask(["op": "open", "bundle": bundle, "device": id])
    if request["follow"] as? Bool == true { try followLog(["op": "log", "bundle": bundle, "device": id, "since": 0]) }
    // What it printed in its first seconds, and whether it is still there.
    Thread.sleep(forTimeInterval: min(max(request["seconds"] as? Double ?? 2, 0), 60))
    var answer: [String: Any] = ["ok": true, "bundle": bundle, "device": id, "installed": true]
    if let note = opened["note"] { answer["note"] = note }
    do {
        let log = try ask(["op": "log", "bundle": bundle, "device": id, "lines": request["lines"] ?? 100])
        answer["log"] = log["lines"] ?? []
        let known = Set(before.compactMap { $0["file"] as? String })
        let reports = try ask(["op": "crash", "action": "list", "device": id])["reports"] as? [[String: Any]] ?? []
        let programs = Set((nested(app) + [app]).filter { $0.pathExtension == "app" || $0.pathExtension == "appex" }
            .compactMap { NSDictionary(contentsOf: $0.appendingPathComponent("Info.plist"))?["CFBundleExecutable"] as? String })
        if let report = reports.first(where: { !known.contains($0["file"] as? String ?? "") && programs.contains($0["process"] as? String ?? "") }) {
            let summary = try ask(["op": "crash", "action": "show", "report": report["file"] ?? "", "device": id])["summary"]
            answer["crash"] = (summary as? [String]).map { named($0, app, folder) } ?? summary ?? report
            answer["ok"] = false
            answer["error"] = "\(report["process"] ?? bundle) crashed."
        }
    } catch let failure as Failure {
        // (No development commands on this device: it runs all the same.)
        answer["log"] = failure.message
    }
    say(answer)
}

/// This command becomes lldb, joined to the app on the device (tools/gdbserve), with the build
/// here for its source lines. With script=FILE it runs those commands and ends.
private func debug(_ app: URL, at address: String, _ request: [String: Any], _ hint: String) throws -> Never {
    func quoted(_ path: String) -> String { "\"" + path.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"") + "\"" }
    // (complete: the names of the system's functions, read from the app's memory; lldb needs
    // libobjc's to step into a call.)
    var commands = ["settings set target.memory-module-load-level complete"]
    for (index, bundle) in ([app] + nested(app)).enumerated() where index == 0 || ["framework", "dylib"].contains(bundle.pathExtension) {
        let name = NSDictionary(contentsOf: bundle.appendingPathComponent("Info.plist"))?["CFBundleExecutable"] as? String ?? bundle.deletingPathExtension().lastPathComponent
        let program = bundle.pathExtension == "dylib" ? bundle : bundle.appendingPathComponent(name)
        let symbols = symbols(program, app).map { "--symfile " + quoted($0) + " " } ?? ""
        commands.append((index == 0 ? "target create " : "target modules add ") + symbols + quoted(program.path))
    }
    let file = FileManager.default.temporaryDirectory.appendingPathComponent("carryseed-\(UUID().uuidString.prefix(8)).lldb")
    try (commands.joined(separator: "\n") + "\n").write(to: file, atomically: true, encoding: .utf8)
    var arguments = ["xcrun", "lldb", "-o", "command source -e false -s true " + quoted(file.path),
                     "-o", "process connect connect://\(address)"]
    if let script = request["script"] as? String {
        guard FileManager.default.isReadableFile(atPath: place(script).path) else { throw Failure(message: "Cannot read \(place(script).path).") }
        arguments += ["-b", "-s", place(script).path]
    }
    note(hint)
    fflush(stdout)
    var words = arguments.map { strdup($0) } + [nil]
    execv("/usr/bin/xcrun", &words)
    throw Failure(message: "Cannot start lldb: \(String(cString: strerror(errno))).")
}

/// A crash's lines, the frames in the app's own code with their function, file and line, as the
/// build here tells them (atos, with the dSYM beside the build or the program's own symbols).
private func named(_ lines: [String], _ app: URL, _ folder: URL) -> [String] {
    var programs: [String: URL] = [:]
    for bundle in nested(app) + [app] {
        let name = bundle.pathExtension == "dylib" ? bundle.lastPathComponent : bundle.deletingPathExtension().lastPathComponent
        let program = bundle.pathExtension == "dylib" ? bundle : bundle.appendingPathComponent(
            NSDictionary(contentsOf: bundle.appendingPathComponent("Info.plist"))?["CFBundleExecutable"] as? String ?? name)
        programs[program.lastPathComponent] = program
    }
    return lines.map { line in
        // "0   Hi    0x00000001000050c0 0x100000000 + 20672"
        let words = line.split(separator: " ", omittingEmptySubsequences: true).map(String.init)
        guard words.count >= 6, Int(words[0]) != nil, words[words.count - 2] == "+", let program = programs[words[1..<(words.count - 4)].joined(separator: " ")],
              let done = try? run("/usr/bin/xcrun", ["atos", "-o", symbols(program, app) ?? program.path, "-arch", "arm64", "-l", words[words.count - 3], words[words.count - 4]]),
              done.status == 0 else { return line }
        let said = String(decoding: done.out, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        return said.isEmpty || said.hasPrefix("0x") ? line : "\(words[0])   \(said)"
    }
}

/// The dSYM's own file for a program of the build, where the build made one (`build` links them
/// beside the signed copy, a build.sh leaves them beside its .app).
private func symbols(_ program: URL, _ app: URL) -> String? {
    let place = app.deletingLastPathComponent()
    let found = ((try? FileManager.default.contentsOfDirectory(at: place, includingPropertiesForKeys: nil)) ?? []).filter { $0.pathExtension == "dSYM" }
        .map { $0.appendingPathComponent("Contents/Resources/DWARF/\(program.lastPathComponent)") }
    return found.first { FileManager.default.fileExists(atPath: $0.path) }?.path
}

/// `log follow=true`: what an app prints, as it prints it, until this command is ended.
func followLog(_ asked: [String: Any]) throws -> Never {
    setvbuf(stdout, nil, _IOLBF, 0)
    var request = asked
    let match = request["match"] as? String
    request["lines"] = request["lines"] ?? 5000
    var since = request["since"] as? Int, half = ""
    var silent = 0
    while true {
        request["since"] = since
        if since != nil { request["match"] = nil }  // (a line may come in two parts: matched here)
        let answer = try call(request)
        guard answer["ok"] as? Bool == true else {
            // A device that restarts or is busy is asked again for a while.
            silent += 1
            guard silent < 20 else { throw Failure(message: answer["error"] as? String ?? "Carryseed does not answer.") }
            Thread.sleep(forTimeInterval: 1)
            continue
        }
        silent = 0
        if let text = answer["text"] as? String {
            if answer["again"] as? Bool == true, since != 0 { half = ""; note("-- started again --") }
            var lines = (half + text).components(separatedBy: "\n")
            half = lines.removeLast()
            for line in lines where match.map(line.contains) ?? true { print(line) }
        } else {
            for line in answer["lines"] as? [String] ?? [] { print(line) }
        }
        since = answer["size"] as? Int ?? 0
        if let run = answer["run"] { request["run"] = run }
        Thread.sleep(forTimeInterval: 0.5)
    }
}

// MARK: A project to start from

private func newApp(_ request: [String: Any]) throws -> Never {
    guard let name = request["name"] as? String, name.range(of: "^[A-Za-z][A-Za-z0-9]{0,63}$", options: .regularExpression) != nil else {
        throw Failure(message: "`app new` needs name=NAME: letters and digits, a letter first.")
    }
    let bundle = request["bundle"] as? String ?? "dev.example.\(name.lowercased())"
    guard bundle.range(of: "^[A-Za-z0-9-]+(\\.[A-Za-z0-9-]+)+$", options: .regularExpression) != nil else { throw Failure(message: "\"\(bundle)\" is not a bundle identifier.") }
    let folder = place(request["dir"] as? String ?? ".").appendingPathComponent(name)
    guard !FileManager.default.fileExists(atPath: folder.path) else { throw Failure(message: "\(folder.path) is there already.") }
    let source = """
    // \(name): an app in SwiftUI. Build it, install it and open it:
    //   carryseed app run dir=\(name)
    import SwiftUI

    @main
    struct \(name)App: App {
        var body: some Scene {
            WindowGroup { ContentView() }
        }
    }

    struct ContentView: View {
        @State private var count = 0

        var body: some View {
            VStack(spacing: 20) {
                Text("Hello from \(name)").font(.title2)
                Button("Pressed \\(count) times") {
                    count += 1
                    print("pressed \\(count)")  // `carryseed log bundle=\(bundle)` shows it
                }
                .buttonStyle(.borderedProminent)
            }
        }
    }

    """
    let build = """
    #!/bin/sh
    # Builds \(name).app from the .swift files here, for iOS, or what SDK says: watchos, appletvos,
    # xros (`carryseed app run` says it, by the device). Xcode has to be installed.
    set -eu
    cd "$(dirname "$0")"
    SDK=${SDK:-iphoneos}
    case "$SDK" in
      iphoneos) TARGET=arm64-apple-ios17.0 PLATFORM=iPhoneOS FAMILY='<integer>1</integer><integer>2</integer>' MORE= ;;
      watchos) TARGET=arm64-apple-watchos27.0 PLATFORM=WatchOS FAMILY='<integer>4</integer>' MORE='<key>WKApplication</key><true/><key>WKWatchOnly</key><true/>' ;;
      appletvos) TARGET=arm64-apple-tvos17.0 PLATFORM=AppleTVOS FAMILY='<integer>3</integer>' MORE= ;;
      xros) TARGET=arm64-apple-xros2.0 PLATFORM=XROS FAMILY='<integer>7</integer>' MORE= ;;
      *) echo "SDK=$SDK?" >&2; exit 1 ;;
    esac
    rm -rf \(name).app \(name).dSYM
    mkdir \(name).app
    xcrun --sdk "$SDK" swiftc -parse-as-library -Onone -g -target "$TARGET" ./*.swift -o \(name).app/\(name)
    mv \(name).app/\(name).dSYM .  # (what tells a crash's lines; not for the device)
    cat > \(name).app/Info.plist <<PLIST
    <?xml version="1.0" encoding="UTF-8"?>
    <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
    <plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>\(bundle)</string>
    <key>CFBundleExecutable</key><string>\(name)</string>
    <key>CFBundleName</key><string>\(name)</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>MinimumOSVersion</key><string>${TARGET##*[a-z]}</string>
    <key>CFBundleSupportedPlatforms</key><array><string>$PLATFORM</string></array>
    <key>DTPlatformName</key><string>$SDK</string>
    <key>UIDeviceFamily</key><array>$FAMILY</array>
    <key>UILaunchScreen</key><dict/>
    <key>UIApplicationSceneManifest</key><dict><key>UIApplicationSupportsMultipleScenes</key><false/></dict>
    <key>UISupportedInterfaceOrientations</key><array><string>UIInterfaceOrientationPortrait</string><string>UIInterfaceOrientationLandscapeLeft</string><string>UIInterfaceOrientationLandscapeRight</string></array>
    $MORE
    </dict></plist>
    PLIST

    """
    do {
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        try Data(source.utf8).write(to: folder.appendingPathComponent("\(name)App.swift"))
        let script = folder.appendingPathComponent("build.sh")
        try Data(build.utf8).write(to: script)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: script.path)
    } catch { throw Failure(message: "Cannot write in \(folder.path): \(error.localizedDescription)") }
    say(["ok": true, "made": folder.path, "bundle": bundle, "files": ["\(name)App.swift", "build.sh"],
         "next": "carryseed app run dir=\(folder.path)"])
}
