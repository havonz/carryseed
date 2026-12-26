// SPDX-License-Identifier: GPL-3.0-or-later

// A record of what the assistant did, to look over afterwards or to send with a report: each task
// a folder with a page (record.html, whole in itself, its pictures within) and the same without
// the pictures for programs (record.json). Off until the user turns it on (Settings > Agents);
// nothing of it leaves the Mac by itself, and only the newest are kept.

import Foundation

final class AssistantRecord {
    static let enabledKey = "AssistantRecords"
    static var enabled: Bool { UserDefaults.standard.bool(forKey: enabledKey) }
    static let kept = 50

    static let folder = URL.applicationSupportDirectory.appendingPathComponent("\(carryseedFolder)/Records")

    private struct Step {
        let at: Double
        var kind: String      // look, action, failed, said, note
        var text: String
        var line: String?     // the action as the model wrote it
        var picture: String?  // JPEG, base64
        var mark: [Double]?   // where it touched, as shares of the picture
    }

    private let device: String
    private let task: String
    private let started = Date()
    private let began = ProcessInfo.processInfo.systemUptime
    private var name = "", model = "", system = ""
    private var steps: [Step] = []
    private var last: String?     // the picture before, which is not kept twice

    init(device: String, task: String) {
        self.device = device
        self.task = task
        let known = (try? ControlService.shared.assist(["op": "about", "device": device])) ?? [:]
        name = known["name"] as? String ?? ""
        model = known["model"] as? String ?? ""
        system = known["system"] as? String ?? ""
    }

    private func add(_ kind: String, _ text: String, line: String? = nil, picture: String? = nil, mark: [Double]? = nil) {
        let same = picture != nil && picture == last
        if picture != nil { last = picture }
        steps.append(Step(at: ProcessInfo.processInfo.systemUptime - began, kind: kind, text: text, line: line, picture: same && mark == nil ? nil : picture, mark: mark))
    }

    /// The screen now; none where it is an app kept from agents.
    private func screen() -> ScreenLook? {
        (try? ControlService.shared.assist(["op": "screen", "device": device, "text": false])).map(ScreenLook.init)
    }

    /// What the model was shown.
    func look(_ look: ScreenLook) { add("look", "Looked at the screen", picture: look.picture) }

    /// Just before an action is made: the screen, and where it will touch.
    func touch(_ op: String, x: Double?, y: Double?) {
        guard let look = screen() else { return }
        let mark = x.flatMap { x in y.map { [x / max(1, look.width), $0 / max(1, look.height)] } }
        // (A tap refused because the screen still moved is made again: one step.)
        if op != "swipe", steps.last?.kind == "touch", steps.last?.text == op { steps.removeLast() }
        add("touch", op, picture: look.picture, mark: mark)
    }

    /// The action was made: its picture is the one taken before it.
    func action(_ words: String, line: String) {
        guard let at = steps.lastIndex(where: { $0.kind == "touch" }), at == steps.count - 1 else { return add("action", words, line: line) }
        // (One that took several touches keeps them; the last has the name.)
        steps[at].kind = "action"
        steps[at].text = words
        steps[at].line = line
    }

    func failed(_ why: String) { add("failed", why, picture: screen()?.picture) }
    func said(_ text: String) { add("said", text) }

    /// Writes it, and lets go of the oldest. Returns the page.
    func finish(how: String, text: String, stats: AssistantRunner.Stats) -> URL? {
        if let end = screen()?.picture { add("end", "The screen at the end", picture: end) }
        let stamp = DateFormatter()
        stamp.locale = Locale(identifier: "en_US_POSIX")
        stamp.dateFormat = "yyyy-MM-dd HH.mm.ss"
        let safe = name.components(separatedBy: CharacterSet(charactersIn: "/:\\").union(.controlCharacters)).joined(separator: "-")
        let place = Self.folder.appendingPathComponent("\(stamp.string(from: started)) \(safe)")
        let page = place.appendingPathComponent("record.html")
        let version = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? ""
        let json: [String: Any] = [
            "carryseed": version, "started": ISO8601DateFormatter().string(from: started), "device": name, "model": model, "system": system,
            "task": task, "result": how, "text": text, "seconds": Self.tenth(ProcessInfo.processInfo.systemUptime - began),
            "looks": stats.looks, "actions": stats.actions, "assistantModel": CodexServer.model,
            "steps": steps.map { step -> [String: Any] in
                var entry: [String: Any] = ["at": Self.tenth(step.at), "kind": step.kind, "text": step.text]
                entry["line"] = step.line
                entry["mark"] = step.mark?.map { NSDecimalNumber(string: String(format: "%.4f", $0)) }
                return entry
            },
        ]
        let files = FileManager.default, own: [FileAttributeKey: Any] = [.posixPermissions: 0o700]
        do {
            try files.createDirectory(at: place, withIntermediateDirectories: true, attributes: own)
            try? files.setAttributes(own, ofItemAtPath: Self.folder.path)
            try JSONSerialization.data(withJSONObject: json, options: [.prettyPrinted, .sortedKeys, .withoutEscapingSlashes]).write(to: place.appendingPathComponent("record.json"))
            try Data(html(how, text, version).utf8).write(to: page)
        } catch { return nil }
        for old in Self.all().dropFirst(Self.kept) { try? files.removeItem(at: old) }
        return page
    }

    /// The records' folders, the newest first: only what `finish` made.
    static func all() -> [URL] {
        let files = FileManager.default
        return ((try? files.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)) ?? [])
            .filter { files.fileExists(atPath: $0.appendingPathComponent("record.json").path) }
            .sorted { $0.lastPathComponent > $1.lastPathComponent }
    }

    static func deleteAll() { for one in all() { try? FileManager.default.removeItem(at: one) } }

    private static func tenth(_ value: Double) -> NSDecimalNumber { NSDecimalNumber(string: String(format: "%.1f", value)) }

    /// What came from the user, the model or the screen is text on the page, never markup.
    private static func plain(_ text: String) -> String {
        text.replacingOccurrences(of: "&", with: "&amp;").replacingOccurrences(of: "<", with: "&lt;")
            .replacingOccurrences(of: ">", with: "&gt;").replacingOccurrences(of: "\"", with: "&quot;")
    }

    private func html(_ how: String, _ text: String, _ version: String) -> String {
        let rows = steps.map { step -> String in
            var row = "<li class=\"\(step.kind)\"><div class=\"what\"><time>\(String(format: "%.1f s", step.at))</time><p>\(Self.plain(step.text))</p>"
            if let line = step.line { row += "<code>\(Self.plain(line))</code>" }
            row += "</div>"
            if let picture = step.picture {
                row += "<figure><img alt=\"The device\u{2019}s screen\" src=\"data:image/jpeg;base64,\(picture)\">"
                if let mark = step.mark, mark.count == 2 { row += String(format: "<i style=\"left:%.2f%%;top:%.2f%%\"></i>", mark[0] * 100, mark[1] * 100) }
                row += "</figure>"
            }
            return row + "</li>"
        }.joined(separator: "\n")
        let about = [name, model == name ? "" : model, system, started.formatted(date: .long, time: .standard), "Carryseed \(version)"].filter { !$0.isEmpty }.map(Self.plain).joined(separator: " \u{00B7} ")
        return """
        <!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width">
        <meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src data:; style-src 'unsafe-inline'">
        <title>\(Self.plain(String(task.prefix(80))))</title>
        <style>
        :root { color-scheme: light dark; --line: #8884; --dim: #777; }
        body { font: 15px/1.5 -apple-system, sans-serif; max-width: 860px; margin: 2rem auto; padding: 0 1rem; }
        h1 { font-size: 1.4rem; margin-bottom: .2rem; overflow-wrap: anywhere; } .about, time { color: var(--dim); font-size: .85rem; }
        .result { border-left: 3px solid #34a853; padding-left: .8rem; overflow-wrap: anywhere; } .result.problem { border-color: #e8710a; } .result.stopped { border-color: var(--dim); }
        ol { list-style: none; padding: 0; } li { display: flex; gap: 1rem; justify-content: space-between; border-top: 1px solid var(--line); padding: .8rem 0; }
        .what { flex: 1; min-width: 0; } p { margin: .1rem 0; overflow-wrap: anywhere; } code { color: var(--dim); font-size: .8rem; overflow-wrap: anywhere; }
        .failed p { color: #e8710a; } .said p::before { content: "You: "; font-weight: 600; }
        figure { position: relative; margin: 0; flex: 0 0 auto; align-self: flex-start; } img { display: block; max-width: 260px; max-height: 420px; border-radius: 10px; border: 1px solid var(--line); }
        i { position: absolute; width: 26px; height: 26px; margin: -13px; border-radius: 50%; border: 3px solid #ff3b30; box-sizing: border-box; box-shadow: 0 0 0 1px #fff; }
        </style>
        <h1>\(Self.plain(task))</h1><p class="about">\(about)</p>
        <p class="result \(how)">\(Self.plain(text))</p>
        <ol>
        \(rows)
        </ol></html>
        """
    }
}
