// SPDX-License-Identifier: GPL-3.0-or-later

import AppKit
import SystemConfiguration
import vmnet

enum NetworkBridge {
    private static let jobs = URL(fileURLWithPath: "/Library/LaunchDaemons", isDirectory: true)

    struct Service {
        let interface: String
        let label: String
        var legacy: Bool { label.hasSuffix(".emulator.vmnet") }
    }

    // Only the two recognized service layouts are managed. A stopped job or
    // unplugged adapter must remain selectable for removal.
    static func installedServices() throws -> [Service] {
        try query(["list", ""]).split(separator: "\n").compactMap { row in
            let fields = row.split(separator: " ")
            guard fields.count == 2 else { return nil }
            return Service(interface: String(fields[0]), label: String(fields[1]))
        }
    }

    private static func query(_ arguments: [String]) throws -> String {
        let task = Process()
        task.executableURL = URL(fileURLWithPath: "/bin/sh")
        task.arguments = ["-eu", "-c", serviceScript, "Carryseed"] + arguments
        let pipe = Pipe()
        task.standardOutput = pipe
        task.standardError = pipe
        try task.run()
        let reply = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        task.waitUntilExit()
        guard task.terminationStatus == 0 else {
            throw NSError(domain: "Carryseed", code: 25, userInfo: [NSLocalizedDescriptionKey:
                reply.isEmpty ? "Cannot check the shared bridge service." : reply])
        }
        return reply
    }

    struct Connection {
        let socket: String
        let lock: FileHandle?
    }

    private static func resolve(_ interface: String) throws -> Connection? {
        let result = try query(["resolve", interface])
        if result.isEmpty {
            // Continue to support independently managed socket_vmnet jobs without
            // offering to uninstall them in either app.
            return runningSocket(for: interface, in: jobs).map { Connection(socket: $0, lock: nil) }
        }
        let fields = result.split(separator: " ")
        guard fields.count == 2,
              fields[0].wholeMatch(of: #/com\.[a-zA-Z0-9-]+\.emulator\.vmnet/#) != nil || fields[0] == "dev.carryseed.bridge.\(interface)",
              fields[1] == "/var/run/\(fields[0]).sock" else { throw CocoaError(.fileReadCorruptFile) }
        let path = jobs.appendingPathComponent("\(fields[0]).plist").path
        let fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_SHLOCK)
        guard fd >= 0 else {
            throw NSError(domain: "Carryseed", code: 25, userInfo: [NSLocalizedDescriptionKey:
                "The bridge on \(interface) is changing. Try again when setup or removal finishes."])
        }
        return Connection(socket: String(fields[1]), lock: FileHandle(fileDescriptor: fd, closeOnDealloc: true))
    }

    // Ask vmnet itself. A Mac with no bridge installed must still offer its
    // physical interfaces, and not every interface can be bridged.
    static func interfaces() -> [(name: String, title: String)] {
        guard let list = vmnet_copy_shared_interface_list() else { return [] }
        var titles = [String: String]()
        for adapter in (SCNetworkInterfaceCopyAll() as? [SCNetworkInterface]) ?? [] {
            if let name = SCNetworkInterfaceGetBSDName(adapter) as String? {
                titles[name] = SCNetworkInterfaceGetLocalizedDisplayName(adapter) as String?
            }
        }
        var choices = [(name: String, title: String)]()
        for i in 0..<xpc_array_get_count(list) {
            guard let raw = xpc_array_get_string(list, i) else { continue }
            let name = String(cString: raw)
            guard name.range(of: "^[a-zA-Z]+[0-9]+$", options: .regularExpression) != nil else { continue }
            choices.append((name, titles[name].map { "\($0) · \(name)" } ?? name))
        }
        return choices.sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    // A shared or host-only socket cannot provide a router lease. A stopped
    // daemon can leave its socket behind, so check that it accepts connections.
    static func runningSocket(for interface: String, in directory: URL) -> String? {
        let files = FileManager.default
        let jobs = (try? files.contentsOfDirectory(at: directory, includingPropertiesForKeys: nil)) ?? []
        for job in jobs.sorted(by: { $0.path < $1.path }) where job.pathExtension == "plist" {
            guard job.lastPathComponent.wholeMatch(of: #/com\.[a-zA-Z0-9-]+\.emulator\.vmnet\.plist/#) == nil,
                  !job.lastPathComponent.hasPrefix("dev.carryseed.bridge."),
                  let data = try? Data(contentsOf: job),
                  let plist = try? PropertyListSerialization.propertyList(from: data, format: nil) as? [String: Any],
                  let args = plist["ProgramArguments"] as? [String],
                  args.first?.hasSuffix("socket_vmnet") == true,
                  let path = args.last, path.hasPrefix("/") else { continue }
            func option(_ key: String) -> String? {
                for (index, arg) in args.dropLast().enumerated() {
                    if arg == key { return args[index + 1] }
                    if arg.hasPrefix(key + "=") { return String(arg.dropFirst(key.count + 1)) }
                }
                return nil
            }
            guard option("--vmnet-mode") == "bridged", option("--vmnet-interface") == interface,
                  let fd = connectUnix(path) else { continue }
            close(fd)
            return path
        }
        return nil
    }

    @MainActor
    static func connection(for interface: String) throws -> Connection {
        guard interfaces().contains(where: { $0.name == interface }) else {
            throw NSError(domain: "Carryseed", code: 22, userInfo: [NSLocalizedDescriptionKey:
                "This Mac cannot bridge \(interface). Choose another network in Network…"])
        }
        if let bridge = try resolve(interface) { return bridge }

        let alert = NSAlert()
        alert.messageText = "Set up bridged networking on \(interface)?"
        alert.informativeText = "Carryseed needs administrator approval to install a background service. Devices using this network can share it."
        alert.addButton(withTitle: "Set Up")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { throw CocoaError(.userCancelled) }

        let helper = Bundle.main.bundleURL.appendingPathComponent("Contents/Helpers/socket_vmnet")
        guard FileManager.default.isExecutableFile(atPath: helper.path) else {
            throw NSError(domain: "Carryseed", code: 23, userInfo: [NSLocalizedDescriptionKey:
                "The network helper is missing from this copy of Carryseed. Reinstall the app."])
        }
        try runAuthorized(["install", interface, helper.path, bridgeHelperDigest])
        guard let bridge = try resolve(interface) else {
            throw NSError(domain: "Carryseed", code: 24, userInfo: [NSLocalizedDescriptionKey:
                "Could not set up bridging on \(interface). Check the connection or choose Shared (NAT)."])
        }
        return bridge
    }

    @MainActor
    static func uninstall(_ service: Service) throws {
        // Check before the password prompt and again inside the privileged
        // operation. A VM may have started while macOS waited for approval.
        _ = try query(["check", service.interface, service.label])
        try runAuthorized(["remove", service.interface, service.label])
    }

    // Pass a fixed script as data. Quote each shell argument before the AppleScript string.
    @MainActor
    private static func runAuthorized(_ arguments: [String]) throws {
        let command = (["/bin/sh", "-eu", "-c", serviceScript, "Carryseed"] + arguments)
            .map { "'" + $0.replacingOccurrences(of: "'", with: "'\\''") + "'" }
            .joined(separator: " ")
        let source = command.replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"")
            .replacingOccurrences(of: "\n", with: "\\n")
            .replacingOccurrences(of: "\r", with: "\\r")
        var error: NSDictionary?
        let request = NSAppleScript(source: "do shell script \"\(source)\" with administrator privileges")
        if request?.executeAndReturnError(&error) == nil || error != nil {
            if error?[NSAppleScript.errorNumber] as? Int == -128 { throw CocoaError(.userCancelled) }
            let detail = error?[NSAppleScript.errorMessage] as? String ?? "Check your administrator permissions and try again."
            throw NSError(domain: "Carryseed", code: 26, userInfo: [NSLocalizedDescriptionKey:
                "Could not update the bridge service. \(detail)"])
        }
    }

    private static let serviceScript = #"""
    set -eu
    export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C
    umask 022
    jobs=/Library/LaunchDaemons
    tools=/Library/PrivilegedHelperTools
    action=$1
    interface=$2
    if [ "$action" != list ]; then
        case "$interface" in ''|*[!a-zA-Z0-9]*) exit 2 ;; esac
        printf '%s\n' "$interface" | grep -Eq '^[a-zA-Z]+[0-9]+$' || exit 2
    fi

    # Legacy jobs use a single adapter. Check the complete service layout before
    # managing one and never pass an arbitrary path from a plist to rm.
    identify() {
        label=$1
        case "$label" in ''|*[!a-zA-Z0-9.-]*) return 1 ;; esac
        plist="$jobs/$label.plist"
        [ ! -L "$plist" ] && [ -f "$plist" ] &&
            [ "$(stat -f '%Su:%Sg:%Lp' "$plist")" = root:wheel:644 ] || return 1
        adapter=$(plutil -extract ProgramArguments.3 raw "$plist" 2>/dev/null) || return 1
        case "$adapter" in --vmnet-interface=*) adapter=${adapter#*=} ;; *) return 1 ;; esac
        case "$adapter" in ''|*[!a-zA-Z0-9]*) return 1 ;; esac
        printf '%s\n' "$adapter" | grep -Eq '^[a-zA-Z]+[0-9]+$' || return 1
        case "$label" in
            com.*.emulator.vmnet)
                printf '%s\n' "$label" | grep -Eq '^com\.[a-zA-Z0-9-]+\.emulator\.vmnet$' || return 1
                program="$tools/${label%.vmnet}.socket_vmnet"
                [ "$(plutil -extract UserName raw "$plist")" = root ] &&
                    [ "$(plutil -extract StandardOutPath raw "$plist")" = "/var/log/$label.stdout.log" ] &&
                    [ "$(plutil -extract StandardErrorPath raw "$plist")" = "/var/log/$label.stderr.log" ] || return 1
                ;;
            "dev.carryseed.bridge.$adapter") program="$tools/$label.socket_vmnet" ;;
            *) return 1 ;;
        esac
        socket="/var/run/$label.sock"
        [ "$(plutil -extract Label raw "$plist")" = "$label" ] &&
            [ "$(plutil -extract ProgramArguments.0 raw "$plist")" = "$program" ] &&
            [ "$(plutil -extract ProgramArguments.1 raw "$plist")" = --socket-group=staff ] &&
            [ "$(plutil -extract ProgramArguments.2 raw "$plist")" = --vmnet-mode=bridged ] &&
            [ "$(plutil -extract ProgramArguments.4 raw "$plist")" = "$socket" ] || return 1
        if declared=$(plutil -extract Program raw "$plist" 2>/dev/null); then
            [ "$declared" = "$program" ] || return 1
        elif [ "$label" != "dev.carryseed.bridge.$adapter" ]; then
            return 1
        fi
        [ ! -L "$program" ] && [ ! -L "$socket" ] || return 1
        if [ -e "$program" ]; then
            [ -f "$program" ] && [ "$(stat -f '%Su:%Sg:%Lp' "$program")" = root:wheel:755 ] || return 1
            # Never offer to remove a third-party executable based on its name alone.
            case "$action" in
                list|check|remove) trusted_helper || return 1 ;;
            esac
        fi
        if [ -e "$socket" ]; then
            [ -S "$socket" ] && [ "$(stat -f '%Su:%Sg:%Lp' "$socket")" = root:staff:770 ] || return 1
        fi
    }

    trusted_helper() {
        [ -x "$program" ] || return 1
        # Release builds of Carryseed sign the upstream helper for notarization.
        case "$(shasum -a 256 < "$program" | cut -d ' ' -f 1)" in
            b8a72a62237312f2f756027dea504a844edeb40014702d4a320292c026d282b0|526086c810df74a2465da6fd841a6e7a9a6a74679029dc76eee9dee2291b4929) return 0 ;;
        esac
        case "$label" in
            dev.carryseed.bridge.*) codesign --verify --strict -R='anchor apple generic and identifier "socket_vmnet"' "$program" 2>/dev/null ;;
            *) return 1 ;;
        esac
    }

    ready() {
        [ -S "$socket" ] && trusted_helper || return 1
        launchctl print "system/$label" 2>/dev/null | grep -q 'state = running' || return 1
        /usr/bin/perl -MIO::Socket::UNIX -e 'alarm 2; IO::Socket::UNIX->new(Peer=>shift) or exit 1' "$socket"
    }

    # Each VM holds a shared lock on the manifest. Older clients
    # have no lock, but their accepted connections are visible on the Unix socket.
    require_idle() {
        exec 9< "$plist"
        if ! /usr/bin/perl -MFcntl=:flock -e 'open my $fd, "<&=9" or die; flock($fd,LOCK_EX|LOCK_NB) or exit 1'; then
            echo "Bridge $adapter is in use. Stop its virtual machines first." >&2
            exit 40
        fi
        connections=$(netstat -an -f unix) || exit 41
        printf '%s\n' "$connections" | awk -v path="$socket" '
            $1=="Address" && $6=="Conn" { header=1 }
            $2=="stream" && $NF==path && $6 !~ /^0+$/ { used=1 }
            END { if (!header || used) exit 1 }' || {
            echo "Cannot confirm that bridge $adapter is idle. Stop its virtual machines first." >&2
            exit 40
        }
    }

    [ ! -L "$jobs" ] && [ ! -L "$tools" ] || exit 2
    case "$action" in
        list)
            for job in "$jobs"/com.*.emulator.vmnet.plist "$jobs"/dev.carryseed.bridge.*.plist; do
                [ -f "$job" ] || continue
                base=${job##*/}
                if identify "${base%.plist}"; then printf '%s %s\n' "$adapter" "$label"; fi
            done
            exit 0 ;;
        check|remove)
            identify "$3" && [ "$adapter" = "$interface" ] || { echo "The bridge configuration has changed." >&2; exit 3; }
            require_idle
            [ "$action" = remove ] || exit 0
            if launchctl print "system/$label" >/dev/null 2>&1; then
                launchctl bootout "system/$label"
            fi
            for _ in $(seq 1 50); do
                if launchctl print "system/$label" >/dev/null 2>&1; then
                    sleep 0.1
                else
                    [ "$?" = 113 ] || exit 1
                    rm -f "$socket" "$program"
                    if [ "$label" != "dev.carryseed.bridge.$adapter" ]; then
                        rm -f "/var/log/$label.stdout.log" "/var/log/$label.stderr.log"
                    fi
                    rm "$plist"
                    exit 0
                fi
            done
            echo "The bridge is still running." >&2
            exit 1 ;;
        resolve|install) ;;
        *) exit 2 ;;
    esac

    # Prefer an existing legacy bridge to avoid moving active clients.
    canonical="dev.carryseed.bridge.$interface"
    existing=
    for job in "$jobs"/com.*.emulator.vmnet.plist "$jobs/$canonical.plist"; do
        [ -f "$job" ] || continue
        base=${job##*/}
        candidate=${base%.plist}
        if identify "$candidate" && [ "$adapter" = "$interface" ]; then
            if ready; then
                printf '%s %s\n' "$label" "$socket"
                exit 0
            fi
            [ -n "$existing" ] || existing=$candidate
        fi
    done
    [ "$action" = install ] || exit 0
    if [ -n "$existing" ]; then
        identify "$existing" && [ "$adapter" = "$interface" ] || exit 3
        require_idle
        trusted_helper || { echo "The bridge helper is missing or unrecognized. Uninstall the service and retry." >&2; exit 3; }
        if launchctl print "system/$label" >/dev/null 2>&1; then
            launchctl kickstart "system/$label"
        else
            launchctl bootstrap system "$plist"
        fi
    else
        label=$canonical
        program="$tools/$label.socket_vmnet"
        plist="$jobs/$label.plist"
        socket="/var/run/$label.sock"
        for path in "$program" "$plist" "$socket"; do
            if [ -e "$path" ] || [ -L "$path" ]; then echo "Unexpected bridge files on $interface." >&2; exit 3; fi
        done
        if [ ! -d "$tools" ]; then install -d -o root -g wheel -m 755 "$tools"; fi
        stage=$(mktemp -d "$tools/.$label.XXXXXXXX")
        # shellcheck disable=SC2329 # Invoked by the EXIT trap.
        cleanup() {
            status=$?
            if [ "$status" != 0 ]; then
                if [ -e "$stage/loaded" ]; then launchctl bootout "system/$label"; fi
                if [ "$stage/helper" -ef "$program" ]; then rm "$program"; fi
                if [ "$stage/job" -ef "$plist" ]; then rm "$plist"; fi
            fi
            rm -f "$stage/loaded" "$stage/helper" "$stage/job"
            rmdir "$stage"
        }
        trap cleanup EXIT
        install -o root -g wheel -m 755 "$3" "$stage/helper"
        [ "$(shasum -a 256 < "$stage/helper" | cut -d ' ' -f 1)" = "$4" ] || exit 4
        cat > "$stage/job" <<EOF
    <?xml version="1.0" encoding="UTF-8"?>
    <plist version="1.0"><dict>
      <key>Label</key><string>$label</string>
      <key>ProgramArguments</key><array>
        <string>$program</string>
        <string>--socket-group=staff</string>
        <string>--vmnet-mode=bridged</string>
        <string>--vmnet-interface=$interface</string>
        <string>$socket</string>
      </array>
      <key>RunAtLoad</key><true/>
      <key>KeepAlive</key><true/>
      <key>ProcessType</key><string>Interactive</string>
    </dict></plist>
    EOF
        plutil -lint "$stage/job" >/dev/null
        # Exclusive publication prevents simultaneous first launches replacing an existing job.
        ln "$stage/helper" "$program"
        ln "$stage/job" "$plist"
        launchctl bootstrap system "$plist"
        touch "$stage/loaded"
    fi
    for _ in $(seq 1 50); do
        if ready; then exit 0; fi
        sleep 0.1
    done
    echo "The bridge did not start." >&2
    exit 1
    """#
}
