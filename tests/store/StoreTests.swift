// SPDX-License-Identifier: GPL-3.0-or-later
// swiftc -parse-as-library tools/mac-panel/AppStoreWindow.swift tools/mac-panel/StoreCompatibility.swift tests/store/StoreTests.swift -o build/store-tests
import Foundation

@main
struct StoreTests {
    // Run the test executable as the subprocess too. Never contact the store or read the Keychain.
    static func tool(_ args: [String]) throws {
        let app = #"{"id":123,"bundleID":"demo.app","name":"Demo","price":0,"version":"2.10"}"#
        if args.contains("integration-info") { print(#"{"version":"0.7.0","protocol":1}"#) }
        else if args.contains("auth") { print(#"{"name":"Demo","email":"demo@example.invalid","country":"CA"}"#) }
        else if args.contains("lookup") {
            precondition(args == ["--format","json","lookup","--app-id","123","--platform","ipad","--country","CA"])
            print(app)
        } else if args.contains("offline") {
            FileHandle.standardError.write(Data("Network offline demo@example.invalid".utf8))
            exit(1)
        } else if args.contains("integration-search") {
            print(#"{"apps":["# + app + "]}")
        } else if args.contains("download") {
            if let failure = ProcessInfo.processInfo.environment["STORE_FIXTURE_FAILURE"] {
                FileHandle.standardError.write(Data(failure.utf8))
                exit(1)
            }
            for n in [0, 4000, 8000] {
                let event = #"{"event":"progress","stage":"Downloading","completed":\#(n),"total":10000}"#
                FileHandle.standardError.write(Data((event + "\n").utf8))
                Thread.sleep(forTimeInterval: 0.4)
            }
            let file = args.last!
            try Data("fixture".utf8).write(to: URL(fileURLWithPath: file))
            try Data(#"{"plaintext_verified":true}"#.utf8).write(to: URL(fileURLWithPath: file + ".json"))
            print(#"{"output":"\#(file)","decryptedOutput":"\#(file)","report":"\#(file).json"}"#)
        } else { exit(2) }
    }

    static func compatibility() throws {
        let data = try Data(contentsOf: URL(fileURLWithPath: "compatibility/compatibility.json"))
        let decoder = JSONDecoder()
        let catalog = try decoder.decode(StoreCatalog.self, from: data)
        precondition(catalog.schema == 1 && catalog.checks.count >= 5)
        precondition(Set(catalog.checks.map(\.storeID)).count >= 3)
        for check in catalog.checks {
            let listing = StoreApp(id: check.storeID, bundleID: check.bundleID, name: "App",
                                   version: check.version, price: 0, artworkURL: nil)
            let current = catalog.lookup(listing, environment: check.environment, build: check.build)
            precondition(current.current != nil && !check.build.isEmpty && !check.task.isEmpty)
            precondition(!check.environment.osBuild.isEmpty && !check.date.isEmpty)
            precondition(current.rating == check.rating)
            if check.use == .blocked { precondition(check.rating == .untested) }
            if check.rating == .verified {
                precondition([check.install, check.launch, check.use, check.reboot].allSatisfy { $0 == .pass })
            }
        }
        let app = StoreApp(id: 1266544660, bundleID: "com.terrychou.ivim", name: "iVim",
                           version: "2.55", price: 0, artworkURL: nil)
        let env = StoreEnvironment(model: "iPhone19,4", osBuild: "24B91034", packages: "RootHide",
                                   carryseed: "0.17.2", build: "152")
        let result = catalog.lookup(app, environment: env, build: nil)
        precondition(result.rating == .verified && result.history.count >= 2)
        precondition(catalog.lookup(app, environment: nil, build: nil).rating == .untested)
        precondition(catalog.lookup(app, environment: env, build: "5").rating == .untested)
        precondition(StoreCatalog(schema: 2, checks: catalog.checks).lookup(app, environment: env, build: nil).current == nil)
        for (id, bundle, version) in [(app.id + 1, app.bundleID, app.version),
                                       (app.id, "other", app.version), (app.id, app.bundleID, "2.56")] {
            let different = StoreApp(id: id, bundleID: bundle, name: app.name, version: version, price: 0, artworkURL: nil)
            let record = catalog.lookup(different, environment: env, build: nil)
            precondition(record.rating == .untested)
            precondition(record.history.isEmpty == (version == app.version))
        }
        let fields = [env.model, env.osBuild, env.packages, env.carryseed, env.build]
        for i in fields.indices {
            var values = fields
            values[i] = "other"
            let other = StoreEnvironment(model: values[0], osBuild: values[1], packages: values[2],
                                         carryseed: values[3], build: values[4])
            precondition(catalog.lookup(app, environment: other, build: "4").rating == .untested)
        }
        let source = try JSONSerialization.jsonObject(with: data) as! [String: Any]
        let rows = source["checks"] as! [[String: Any]]
        let base = rows.first {
            $0["bundleID"] as? String == app.bundleID &&
            ($0["environment"] as? [String: String])?["model"] == env.model
        }!
        func sample(_ changes: [String: Any]) throws -> StoreCheck {
            let record = base.merging(changes) { _, new in new }
            return try decoder.decode(StoreCheck.self, from: JSONSerialization.data(withJSONObject: record))
        }
        let limited = try sample(["reboot":"fail", "limitation":"Cannot reopen"])
        let unreviewed = try sample(["reviewed":false])
        let partial = try sample(["use":"not_run"])
        let blocked = try sample(["use":"blocked", "limitation":"Sign-in required"])
        let once = try sample(["usable":false,"use":"fail","cleanFailures":1,"limitation":"Cannot edit"])
        let twice = try sample(["usable":false,"use":"fail","cleanFailures":2,"limitation":"Cannot edit"])
        precondition(limited.rating == .limited && twice.rating == .fails)
        precondition([unreviewed, partial, blocked, once].allSatisfy { $0.rating == .untested })
        let conflict = StoreCatalog(schema: 1, checks: catalog.checks + [twice])
        let another = try sample(["build":"5"])
        let multiple = StoreCatalog(schema: 1, checks: catalog.checks + [another])
        precondition(conflict.lookup(app, environment: env, build: "4").rating == .untested)
        precondition(multiple.lookup(app, environment: env, build: nil).rating == .untested)
        precondition(multiple.lookup(app, environment: env, build: "4").rating == .verified)
        precondition((try? decoder.decode(StoreCatalog.self, from: Data("{}".utf8))) == nil)
    }

    @MainActor static func main() async throws {
        if CommandLine.arguments.count > 1 { try tool(Array(CommandLine.arguments.dropFirst())); return }
        try compatibility()
        let executable = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL.path
        setenv("CARRYSEED_IPATOOL", "/nonexistent/store-test", 1)
        var attempts = 0, launches = 0
        var previous: URL?
        let model = StoreModel(deviceName: "iPad", platform: "ipad", versions: {
            StoreInventory(versions: ["demo.app": attempts >= 2 ? "2.10" : "2.9"])
        }, launch: { bundle in
            precondition(bundle == "demo.app")
            launches += 1
            return launches == 2
        }, install: { url in
            attempts += 1
            precondition(FileManager.default.fileExists(atPath: url.path))
            if let previous { precondition(previous == url) }
            previous = url
            return attempts == 1 ? "Device unavailable" : nil
        })
        func waitFor(_ done: () -> Bool) async throws {
            for _ in 0..<500 {
                if done() { return }
                try await Task.sleep(for: .milliseconds(20))
            }
            fatalError("Timeout: \(model.status)")
        }
        func idle() async throws { try await waitFor { !model.busy } }
        model.refresh()
        try await idle()
        precondition(!model.toolReady && !model.toolInstalled)
        setenv("CARRYSEED_IPATOOL", executable, 1)
        model.refresh()
        try await idle()
        precondition(model.toolReady && model.country == "CA")
        model.query = "https://apps.apple.com/us/app/demo/id123?tracking=ignore"
        model.search()
        try await idle()
        let app = model.selected!
        precondition(model.action(app) == "Update")
        precondition(model.query == "https://apps.apple.com/app/id123")
        precondition(app.action(installed: nil) == "Get and Install")
        precondition(app.action(installed: "2.11") != "Update")
        precondition(app.action(installed: "beta") != "Update")
        var meter = StoreMeter()
        precondition(meter.update(0, total: nil, now: 0).isEmpty)
        let unknownSize = meter.update(1000, total: nil, now: 1)
        precondition(unknownSize.contains("/s") && !unknownSize.contains("left"))
        precondition(meter.update(0, total: 500, now: 2).isEmpty)
        let paid = StoreApp(id: 456, bundleID: "demo.paid", name: "Paid", version: "1", price: 1, artworkURL: nil)
        model.selected = paid
        model.downloadAndInstall(paid)
        precondition(!model.busy)
        model.selected = app
        model.country = "US"
        model.downloadAndInstall(app)
        precondition(!model.busy && !model.canDownloadInBrowseRegion)
        model.country = "CA"
        for term in ["https://apps.apple.com.invalid/app/id123","https://apps.apple.com/app/id-1","offline"] {
            model.query = term
            model.search()
            try await idle()
            precondition(model.selected == nil && !model.status.contains("@"))
        }
        model.query = "Demo"
        model.search()
        try await idle()
        for (error, expected) in [("No space left on device","storage"), ("session expired","Sign in")] {
            setenv("STORE_FIXTURE_FAILURE",error,1)
            model.downloadAndInstall(app)
            try await idle()
            precondition(model.detail.contains(expected) && !model.canRetryInstall)
            precondition(model.action(app) == "Retry Download")
        }
        unsetenv("STORE_FIXTURE_FAILURE")
        model.downloadAndInstall(app)
        try await waitFor { model.transferPhase == .download }
        model.cancel()
        try await idle()
        precondition(attempts == 0 && !model.canRetryInstall)
        model.downloadAndInstall(app)
        try await waitFor { model.transferRate.contains("/s") && model.transferRate.contains("left") }
        precondition(model.busy && attempts == 0)
        try await idle()
        precondition(model.canRetryInstall && attempts == 1)
        model.selected = paid
        model.retryInstall()
        precondition(!model.busy)
        model.selected = app
        model.account = "another@example.invalid"
        model.retryInstall()
        precondition(!model.busy)
        model.account = "demo@example.invalid"
        model.retryInstall()
        try await idle()
        precondition(attempts == 2 && model.installed && model.action(app) == "Reinstall")
        precondition(!FileManager.default.fileExists(atPath: previous!.path))
        model.openApp(app)
        try await idle()
        precondition(model.status.contains("Couldn’t open"))
        model.openApp(app)
        try await idle()
        precondition(launches == 2 && attempts == 2 && model.status.contains("Opened"))
        print("Store tests passed")
    }
}
