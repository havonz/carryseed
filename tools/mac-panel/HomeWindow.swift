// SPDX-License-Identifier: GPL-3.0-or-later
//
// The home window: the device library (PLAN.md, section 10). The devices are listed on the left
// under a small Carryseed mark; the one selected is on the right, with Start (or Show Window and
// Stop while it runs), its memory and CPUs, and Rename, Duplicate, Show in Finder and Move to
// Trash. With no devices the window is the big seed, the name and New Device. Each device's
// own window shows only its screen.

import AppKit

@MainActor
protocol HomeWindowDelegate: AnyObject {
    func openDevice(_ device: Device)
    func stopDevice(_ device: Device)
    func showSnapshots(of device: Device)
    func showBridgeServices(_ sender: Any?)
    func state(of device: Device) -> String
    func devicesChanged()
    func devicesFocused()
}

@MainActor
final class HomeWindow: NSObject, NSWindowDelegate, NSTableViewDelegate, NSTableViewDataSource, NSMenuDelegate {
    private let store: DeviceStore
    private unowned let delegate: HomeWindowDelegate
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 760, height: 500),
                          styleMask: [.titled, .closable, .miniaturizable, .resizable],
                          backing: .buffered, defer: false)
    private let table = NSTableView()
    private let sidebar = NSVisualEffectView()
    private let detail = NSView()
    private let empty = NSView()
    private var timer: Timer?
    private var shownRows = [String]()

    // The detail pane.
    private let picture = NSImageView()
    private let name = NSTextField(labelWithString: "")
    private let subtitle = NSTextField(labelWithString: "")
    private let status = NSTextField(labelWithString: "")
    /// Where the disk is, for a device kept outside Carryseed's own folder.
    private let place = NSTextField(labelWithString: "")
    private lazy var primary = button("Start", #selector(primaryPressed))
    private lazy var stop = button("Stop", #selector(stopSelected))
    private lazy var snapshots = button("Snapshots…", #selector(snapshotsSelected))
    private let firstStart = NSTextField(wrappingLabelWithString: "")
    private let cpu = NSStepper()
    private let memory = NSStepper()
    private let cpuText = NSTextField(labelWithString: "")
    private let memoryText = NSTextField(labelWithString: "")
    private lazy var editUDID = button("UDID…", #selector(editDeviceUDID(_:)))
    private lazy var network = button("Network…", #selector(editNetwork(_:)))
    private lazy var rename = button("Rename…", #selector(renameSelected))
    private lazy var duplicate = button("Duplicate", #selector(duplicateSelected))
    private lazy var move = button("Move…", #selector(moveSelected))
    private lazy var reveal = button("Show in Finder", #selector(revealSelected))
    private lazy var delete = button("Move to Trash…", #selector(deleteSelected))

    private static let selectedKey = "SelectedDevice"
    /// The device selected at the last quit, read before the table selects its first row by itself.
    private var restoring = UserDefaults.standard.string(forKey: HomeWindow.selectedKey)

    private var selected: Device? {
        let index = table.selectedRow
        return store.devices.indices.contains(index) ? store.devices[index] : nil
    }

    private func button(_ title: String, _ action: Selector) -> NSButton {
        NSButton(title: title, target: self, action: action)
    }

    private func label(_ text: String, size: CGFloat, weight: NSFont.Weight = .regular,
                       color: NSColor = .labelColor) -> NSTextField {
        let label = NSTextField(labelWithString: text)
        label.font = .systemFont(ofSize: size, weight: weight)
        label.textColor = color
        return label
    }

    init(store: DeviceStore, delegate: HomeWindowDelegate) {
        self.store = store
        self.delegate = delegate
        super.init()
        window.title = "Carryseed"
        window.isReleasedWhenClosed = false
        window.delegate = self
        window.contentMinSize = NSSize(width: 640, height: 440)
        window.center()
        window.setFrameAutosaveName("CarryseedHome")
        let content = window.contentView!
        for view in [sidebar, detail, empty] as [NSView] {
            view.translatesAutoresizingMaskIntoConstraints = false
            content.addSubview(view)
        }
        NSLayoutConstraint.activate([
            sidebar.topAnchor.constraint(equalTo: content.topAnchor),
            sidebar.bottomAnchor.constraint(equalTo: content.bottomAnchor),
            sidebar.leadingAnchor.constraint(equalTo: content.leadingAnchor),
            sidebar.widthAnchor.constraint(equalToConstant: 230),
            detail.topAnchor.constraint(equalTo: content.topAnchor),
            detail.bottomAnchor.constraint(equalTo: content.bottomAnchor),
            detail.leadingAnchor.constraint(equalTo: sidebar.trailingAnchor),
            detail.trailingAnchor.constraint(equalTo: content.trailingAnchor),
            empty.topAnchor.constraint(equalTo: content.topAnchor),
            empty.bottomAnchor.constraint(equalTo: content.bottomAnchor),
            empty.leadingAnchor.constraint(equalTo: content.leadingAnchor),
            empty.trailingAnchor.constraint(equalTo: content.trailingAnchor),
        ])
        buildSidebar()
        buildDetail()
        buildEmpty()
    }

    // MARK: Layout

    private func buildSidebar() {
        sidebar.material = .sidebar
        sidebar.blendingMode = .behindWindow
        let mark = NSImageView(image: NSApp.applicationIconImage ?? NSImage())
        mark.imageScaling = .scaleProportionallyUpOrDown
        mark.widthAnchor.constraint(equalToConstant: 24).isActive = true
        mark.heightAnchor.constraint(equalToConstant: 24).isActive = true
        mark.setAccessibilityElement(false)
        let header = NSStackView(views: [mark, label("Carryseed", size: 14, weight: .semibold)])
        header.spacing = 8
        let section = label("Devices", size: 11, weight: .semibold, color: .secondaryLabelColor)

        let list = NSScrollView()
        list.drawsBackground = false
        list.hasVerticalScroller = true
        table.headerView = nil
        table.style = .sourceList
        table.backgroundColor = .clear
        table.rowHeight = 44
        table.allowsEmptySelection = false
        let column = NSTableColumn(identifier: .init("Device"))
        table.columnAutoresizingStyle = .lastColumnOnlyAutoresizingStyle
        table.addTableColumn(column)
        table.delegate = self
        table.dataSource = self
        table.target = self
        table.doubleAction = #selector(primaryPressed)
        table.setAccessibilityLabel("Devices")
        let menu = NSMenu()
        menu.delegate = self
        menu.autoenablesItems = false
        table.menu = menu
        list.documentView = table

        let add = NSButton(title: "New Device", target: self, action: #selector(newDevice))
        add.image = NSImage(systemSymbolName: "plus", accessibilityDescription: nil)
        add.imagePosition = .imageLeading
        add.bezelStyle = .accessoryBarAction
        add.isBordered = false
        add.contentTintColor = .secondaryLabelColor

        for view in [header, section, list, add] as [NSView] {
            view.translatesAutoresizingMaskIntoConstraints = false
            sidebar.addSubview(view)
        }
        NSLayoutConstraint.activate([
            header.topAnchor.constraint(equalTo: sidebar.safeAreaLayoutGuide.topAnchor, constant: 10),
            header.leadingAnchor.constraint(equalTo: sidebar.leadingAnchor, constant: 16),
            section.topAnchor.constraint(equalTo: header.bottomAnchor, constant: 16),
            section.leadingAnchor.constraint(equalTo: sidebar.leadingAnchor, constant: 18),
            list.topAnchor.constraint(equalTo: section.bottomAnchor, constant: 4),
            list.leadingAnchor.constraint(equalTo: sidebar.leadingAnchor),
            list.trailingAnchor.constraint(equalTo: sidebar.trailingAnchor),
            add.topAnchor.constraint(equalTo: list.bottomAnchor, constant: 8),
            add.leadingAnchor.constraint(equalTo: sidebar.leadingAnchor, constant: 12),
            add.bottomAnchor.constraint(equalTo: sidebar.bottomAnchor, constant: -12),
        ])
    }

    private func buildDetail() {
        picture.symbolConfiguration = .init(pointSize: 72, weight: .ultraLight)
        picture.contentTintColor = .secondaryLabelColor
        picture.heightAnchor.constraint(equalToConstant: 110).isActive = true
        name.font = .systemFont(ofSize: 22, weight: .semibold)
        name.lineBreakMode = .byTruncatingTail
        subtitle.font = .systemFont(ofSize: 13)
        subtitle.textColor = .secondaryLabelColor
        status.font = .systemFont(ofSize: 12)
        status.textColor = .secondaryLabelColor
        place.font = .systemFont(ofSize: 11)
        place.textColor = .tertiaryLabelColor
        place.lineBreakMode = .byTruncatingMiddle
        place.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        place.widthAnchor.constraint(lessThanOrEqualToConstant: 420).isActive = true

        primary.bezelStyle = .push
        primary.controlSize = .large
        primary.bezelColor = .controlAccentColor
        primary.keyEquivalent = "\r"
        primary.imagePosition = .imageLeading
        stop.controlSize = .large
        snapshots.controlSize = .large
        let actions = NSStackView(views: [primary, stop, snapshots])
        actions.spacing = 10
        actions.setHuggingPriority(.required, for: .horizontal)

        firstStart.font = .systemFont(ofSize: 12)
        firstStart.textColor = .secondaryLabelColor
        firstStart.alignment = .center
        firstStart.preferredMaxLayoutWidth = 340

        for (stepper, range, step) in [(cpu, GuestVM.cpuRange, 1), (memory, GuestVM.memoryRange, 1024)] {
            stepper.minValue = Double(range.lowerBound)
            stepper.maxValue = Double(range.upperBound)
            stepper.increment = Double(step)
            stepper.target = self
            stepper.action = #selector(changeResource(_:))
            stepper.setAccessibilityLabel(stepper === cpu ? "CPUs" : "Memory in MiB")
        }
        editUDID.controlSize = .small
        network.controlSize = .small
        let resources = NSStackView(views: [memoryText, memory, cpuText, cpu, editUDID, network])
        resources.setHuggingPriority(.required, for: .horizontal)
        resources.setCustomSpacing(12, after: memory)
        resources.setCustomSpacing(12, after: cpu)
        let note = label("Changes apply at the next start.", size: 11, color: .tertiaryLabelColor)

        let more = NSStackView(views: [rename, duplicate, move, reveal, delete])
        more.spacing = 8
        more.setHuggingPriority(.required, for: .horizontal)
        for item in [rename, duplicate, move, reveal, delete] { item.controlSize = .small }

        let column = NSStackView(views: [picture, name, subtitle, status, place, actions, firstStart, resources, note, more])
        column.orientation = .vertical
        column.alignment = .centerX
        column.spacing = 6
        column.setCustomSpacing(14, after: picture)
        column.setCustomSpacing(10, after: status)
        column.setCustomSpacing(10, after: place)
        column.setCustomSpacing(10, after: actions)
        column.setCustomSpacing(26, after: firstStart)
        column.setCustomSpacing(4, after: resources)
        column.setCustomSpacing(26, after: note)
        column.translatesAutoresizingMaskIntoConstraints = false
        detail.addSubview(column)
        NSLayoutConstraint.activate([
            column.centerXAnchor.constraint(equalTo: detail.centerXAnchor),
            column.centerYAnchor.constraint(equalTo: detail.centerYAnchor, constant: 10),
            column.widthAnchor.constraint(lessThanOrEqualTo: detail.widthAnchor, constant: -40),
            name.widthAnchor.constraint(lessThanOrEqualTo: detail.widthAnchor, constant: -60),
        ])
    }

    private func buildEmpty() {
        let seed = SeedView(size: 112)
        let title = label("Carryseed", size: 30, weight: .bold)
        let line = label("iOS on your Mac", size: 15, color: .secondaryLabelColor)
        let create = NSButton(title: "New Device", target: self, action: #selector(newDevice))
        create.image = NSImage(systemSymbolName: "plus", accessibilityDescription: nil)
        create.imagePosition = .imageLeading
        create.controlSize = .large
        create.bezelColor = .controlAccentColor
        create.keyEquivalent = "\r"
        let note = NSTextField(wrappingLabelWithString:
            "Choose an iPhone, iPhone Duo, iPad, Apple Watch, Apple Vision Pro or Apple TV. Each one downloads its system from Apple "
            + "the first time it starts.")
        note.font = .systemFont(ofSize: 12)
        note.textColor = .secondaryLabelColor
        note.alignment = .center
        note.preferredMaxLayoutWidth = 340
        let column = NSStackView(views: [seed, title, line, create, note])
        column.orientation = .vertical
        column.alignment = .centerX
        column.spacing = 6
        column.setCustomSpacing(18, after: seed)
        column.setCustomSpacing(28, after: line)
        column.setCustomSpacing(14, after: create)
        column.translatesAutoresizingMaskIntoConstraints = false
        empty.addSubview(column)
        NSLayoutConstraint.activate([
            column.centerXAnchor.constraint(equalTo: empty.centerXAnchor),
            column.centerYAnchor.constraint(equalTo: empty.centerYAnchor),
        ])
    }

    // MARK: Showing

    func show(selecting device: Device? = nil) {
        refresh()
        if let device, let row = store.devices.firstIndex(where: { $0 === device }) { select(row) }
        window.makeKeyAndOrderFront(nil)
        if timer == nil {
            timer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
                MainActor.assumeIsolated { self?.refreshStates() }
            }
        }
    }

    var isVisible: Bool { window.isVisible }

    func windowDidBecomeKey(_ notification: Notification) {
        delegate.devicesFocused()
        refresh()
    }

    func windowWillClose(_ notification: Notification) {
        timer?.invalidate()
        timer = nil
    }

    func refresh() {
        let none = store.devices.isEmpty
        empty.isHidden = !none
        sidebar.isHidden = none
        detail.isHidden = none
        let previous = restoring ?? selected?.id
        restoring = nil
        shownRows = store.devices.map(\.id)
        table.reloadData()
        if !none {
            select(store.devices.firstIndex { $0.id == previous } ?? 0)
        }
        updateDetail()
    }

    /// The states change by themselves (a device starting or stopping): redraw the rows and
    /// the selected device without touching the selection.
    private func refreshStates() {
        guard window.isVisible else { return }
        if shownRows != store.devices.map(\.id) { refresh(); return }
        table.reloadData(forRowIndexes: IndexSet(integersIn: 0..<store.devices.count), columnIndexes: [0])
        updateDetail()
    }

    private func select(_ row: Int) {
        table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false)
        table.scrollRowToVisible(row)
    }

    func numberOfRows(in tableView: NSTableView) -> Int { store.devices.count }

    private func stateText(_ device: Device) -> (String, NSColor) {
        let state = delegate.state(of: device)
        switch state {
        case "Running": return ("Running", .systemGreen)
        case "Stopped":
            if let working = device.working { return (working, .systemOrange) }
            guard device.connected else { return ("Storage not connected", .systemOrange) }
            return device.installed ? ("Stopped", .secondaryLabelColor) : ("Not set up", .tertiaryLabelColor)
        default: return (state, .systemOrange)
        }
    }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        let device = store.devices[row]
        let icon = NSImageView(image: NSImage(systemSymbolName: device.model.cardSymbol,
                                              accessibilityDescription: device.model.name)!)
        icon.symbolConfiguration = .init(pointSize: 18, weight: .regular)
        icon.widthAnchor.constraint(equalToConstant: 24).isActive = true
        let title = label(device.name, size: 13, weight: .medium)
        title.lineBreakMode = .byTruncatingTail
        title.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        let (text, color) = stateText(device)
        let state = label(text, size: 11, color: color)
        let labels = NSStackView(views: [title, state])
        labels.orientation = .vertical
        labels.alignment = .leading
        labels.spacing = 1
        let stack = NSStackView(views: [icon, labels])
        stack.spacing = 10
        stack.edgeInsets = NSEdgeInsets(top: 0, left: 6, bottom: 0, right: 6)
        return stack
    }

    func tableViewSelectionDidChange(_ notification: Notification) {
        if let selected, restoring == nil { UserDefaults.standard.set(selected.id, forKey: Self.selectedKey) }
        updateDetail()
    }

    private func updateDetail() {
        guard let device = selected else { return }
        let state = delegate.state(of: device)
        picture.image = NSImage(systemSymbolName: device.model.cardSymbol, accessibilityDescription: device.model.name)
        name.stringValue = device.name
        subtitle.stringValue = device.model.subtitle
        let (text, color) = stateText(device)
        var line = text
        if device.installed {
            let size = try? device.disk.resourceValues(forKeys: [.totalFileAllocatedSizeKey]).totalFileAllocatedSize
            line += " · " + ByteCountFormatter.string(fromByteCount: Int64(size ?? 0), countStyle: .file) + " on disk"
        }
        place.isHidden = !device.external
        (status.superview as? NSStackView)?.setCustomSpacing(device.external ? 2 : 10, after: status)
        place.stringValue = (device.storage.deletingLastPathComponent().path as NSString).abbreviatingWithTildeInPath
        place.toolTip = device.storage.path
        let mode = device.string(forKey: "bridgeInterface").map { "Bridged (\($0))" } ?? "NAT"
        status.stringValue = line + " · " + mode
        status.textColor = color == .tertiaryLabelColor ? .secondaryLabelColor : color
        let stopped = state == "Stopped"
        primary.title = stopped ? "Start" : state == "Stopping" ? "Stopping…" : "Show Window"
        primary.image = NSImage(systemSymbolName: stopped ? "play.fill" : "macwindow", accessibilityDescription: nil)
        // A model this Mac cannot run (Models.swift) says why where the first start's note is.
        let unavailable = device.model.unavailable
        primary.isEnabled = state != "Stopping" && ((unavailable == nil && device.connected && !device.moving) || !stopped)
        stop.isHidden = stopped || state == "Stopping"
        firstStart.stringValue = unavailable ?? device.firstStart
        firstStart.isHidden = unavailable == nil && (device.installed || !device.connected)
        snapshots.isHidden = !device.installed || !device.connected
        duplicate.isEnabled = stopped && device.installed && !device.moving
        editUDID.isHidden = device.model.family != .phone
        editUDID.isEnabled = stopped && device.connected && !device.moving
        editUDID.toolTip = stopped ? nil : "Stop the iPhone to change its UDID."
        network.isEnabled = stopped && device.connected && !device.moving
        network.toolTip = stopped ? nil : "Stop the device to change its network."
        move.isEnabled = stopped && device.connected && !device.moving
        delete.isEnabled = stopped && !device.moving
        cpu.integerValue = device.cpu
        memory.integerValue = device.setting("vmMemory", device.model.defaultMemory, GuestVM.memoryRange)
        cpuText.stringValue = "CPUs: \(device.cpu)"
        memoryText.stringValue = "Memory: \(device.memory / 1024) GiB"
    }

    // MARK: Context Menu

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.removeAllItems()
        // A click names its row; the keyboard's menu (Control-Return, VoiceOver) has no click
        // and is the selected device's.
        let row = table.clickedRow >= 0 ? table.clickedRow : table.selectedRow
        guard store.devices.indices.contains(row) else {
            let item = NSMenuItem(title: "New Device…", action: #selector(newDevice), keyEquivalent: "")
            item.target = self
            item.image = NSImage(systemSymbolName: "plus", accessibilityDescription: nil)
            item.isEnabled = window.attachedSheet == nil
            menu.addItem(item)
            return
        }
        let device = store.devices[row]
        let state = delegate.state(of: device)
        let stopped = state == "Stopped"
        let unavailable = device.model.unavailable

        func addItem(_ title: String, symbol: String, action: Selector, enabled: Bool = true) {
            let item = NSMenuItem(title: title, action: action, keyEquivalent: "")
            item.target = self
            item.representedObject = device
            item.image = NSImage(systemSymbolName: symbol, accessibilityDescription: nil)
            item.isEnabled = enabled
            menu.addItem(item)
        }

        let primaryTitle = stopped ? "Start" : state == "Stopping" ? "Stopping…" : "Show Window"
        let primaryEnabled = state != "Stopping" && ((unavailable == nil && device.connected && !device.moving) || !stopped)
        addItem(primaryTitle, symbol: stopped ? "play.fill" : "macwindow", action: #selector(contextPrimary(_:)), enabled: primaryEnabled)
        if !stopped && state != "Stopping" {
            addItem("Stop", symbol: "stop.fill", action: #selector(contextStop(_:)))
        }
        addItem("Snapshots…", symbol: "clock.arrow.trianglehead.counterclockwise.rotate.90", action: #selector(contextSnapshots(_:)),
            enabled: device.installed && device.connected)
        menu.addItem(.separator())
        addItem("Rename…", symbol: "pencil", action: #selector(contextRename(_:)))
        if device.model.family == .phone {
            addItem("Edit UDID…", symbol: "number", action: #selector(editDeviceUDID(_:)),
                    enabled: stopped && device.connected && !device.moving)
        }
        addItem("Network…", symbol: "network", action: #selector(editNetwork(_:)),
                enabled: stopped && device.connected && !device.moving)
        addItem("Duplicate", symbol: "plus.square.on.square", action: #selector(contextDuplicate(_:)),
            enabled: stopped && device.installed && !device.moving)
        addItem("Move…", symbol: "folder", action: #selector(contextMove(_:)),
            enabled: stopped && device.connected && !device.moving && window.attachedSheet == nil)
        addItem("Show in Finder", symbol: "arrow.up.right.square", action: #selector(contextReveal(_:)))
        menu.addItem(.separator())
        addItem("Move to Trash…", symbol: "trash", action: #selector(contextDelete(_:)),
            enabled: stopped && !device.moving)
    }

    @objc private func contextPrimary(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performPrimary(d) } }
    @objc private func contextStop(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performStop(d) } }
    @objc private func contextSnapshots(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { delegate.showSnapshots(of: d) } }
    @objc private func contextRename(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performRename(d) } }
    @objc private func contextDuplicate(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performDuplicate(d) } }
    @objc private func contextMove(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performMove(d) } }
    @objc private func contextReveal(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performReveal(d) } }
    @objc private func contextDelete(_ sender: NSMenuItem) { if let d = sender.representedObject as? Device { performDelete(d) } }

    // MARK: Actions

    @objc private func changeResource(_ sender: NSStepper) {
        selected?.set(sender.integerValue, forKey: sender === cpu ? "vmCPU" : "vmMemory")
        updateDetail()
    }

    @objc private func primaryPressed() {
        if let selected { performPrimary(selected) }
    }

    private func performPrimary(_ device: Device) {
        let state = delegate.state(of: device)
        guard state != "Stopping" else { return }
        guard device.model.unavailable == nil || state != "Stopped" else { return }
        guard (device.connected && !device.moving) || state != "Stopped" else { return }
        delegate.openDevice(device)
        refreshStates()
    }

    @objc private func stopSelected() {
        if let selected { performStop(selected) }
    }

    @objc private func snapshotsSelected() {
        if let selected { delegate.showSnapshots(of: selected) }
    }

    private func performStop(_ device: Device) {
        delegate.stopDevice(device)
        refreshStates()
    }

    @objc private func revealSelected() {
        if let selected { performReveal(selected) }
    }

    private func performReveal(_ device: Device) {
        NSWorkspace.shared.activateFileViewerSelecting([device.connected ? device.storage : device.folder])
    }

    private func add(_ makeDevice: () throws -> Device) {
        do {
            let device = try makeDevice()
            delegate.devicesChanged()
            refresh()
            if let row = store.devices.firstIndex(where: { $0 === device }) { select(row) }
        } catch { NSApp.presentError(error) }
    }

    @objc func newDevice() {
        guard window.attachedSheet == nil else { return }
        if !window.isVisible { show() }
        let sheet = NewDeviceSheet(store: store)
        window.beginSheet(sheet.window) { [weak self] response in
            guard response == .OK, let self else { return }
            self.add { try self.store.create(model: sheet.model, name: sheet.chosenName, location: sheet.location, firmware: sheet.firmware) }
            _ = sheet
        }
    }

    @objc private func duplicateSelected() {
        if let selected { performDuplicate(selected) }
    }

    private func performDuplicate(_ device: Device) {
        guard delegate.state(of: device) == "Stopped", device.installed, !device.moving else { return }
        add { try store.duplicate(device) }
    }

    // Move…: where to (the same choice as New Device's Location), then a sheet with how far
    // the disk's copy is and Cancel while the files go.
    @objc private func moveSelected() {
        if let selected { performMove(selected) }
    }

    private func performMove(_ device: Device) {
        guard delegate.state(of: device) == "Stopped", device.connected, !device.moving,
              window.attachedSheet == nil else { return }
        let alert = NSAlert()
        alert.messageText = "Move \(device.name)"
        alert.informativeText = "Its disk, with \(device.model.os) and all its apps and files, goes to the place you choose. To another volume this copies it, which can take minutes."
        let picker = LocationPicker()
        picker.button.frame = NSRect(x: 0, y: 0, width: 320, height: 26)
        alert.accessoryView = picker.button
        alert.addButton(withTitle: "Move")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn, delegate.state(of: device) == "Stopped" else { return }
        let work = DiskMove()
        let sheet = MoveSheet(name: device.name, work: work)
        store.move(device, to: picker.location, work: work) { [weak self] error in
            guard let self else { return }
            if sheet.window.sheetParent != nil { self.window.endSheet(sheet.window) }
            sheet.finish()
            self.delegate.devicesChanged()
            self.refreshStates()
            if let error, (error as? CocoaError)?.code != .userCancelled { NSApp.presentError(error) }
        }
        // Still going (a copy, not a rename on one volume): show how far.
        if device.moving { window.beginSheet(sheet.window) }
        refreshStates()
    }

    @objc private func editDeviceUDID(_ sender: Any) {
        guard let device = ((sender as? NSMenuItem)?.representedObject as? Device) ?? selected,
              device.model.family == .phone else { return }
        let alert = NSAlert()
        alert.messageText = "UDID for \(device.name)"
        alert.informativeText = "Leave blank to use the automatic UDID. Changing it may require you to reconnect services."
        let field = NSTextField(string: device.string(forKey: "udid") ?? "")
        field.placeholderString = device.automaticUDID
        field.font = .monospacedSystemFont(ofSize: 13, weight: .regular)
        field.frame = NSRect(x: 0, y: 0, width: 284, height: 24)
        field.setAccessibilityLabel("UDID")
        alert.accessoryView = field
        alert.window.initialFirstResponder = field
        alert.addButton(withTitle: "Save")
        alert.addButton(withTitle: "Cancel")
        while alert.runModal() == .alertFirstButtonReturn {
            guard delegate.state(of: device) == "Stopped", device.connected, !device.moving else { return }
            do {
                try store.setUDID(field.stringValue, for: device)
                delegate.devicesChanged()
                return
            } catch {
                alert.informativeText = error.localizedDescription
                field.selectText(nil)
            }
        }
    }

    @objc private func editNetwork(_ sender: Any) {
        guard let device = ((sender as? NSMenuItem)?.representedObject as? Device) ?? selected else { return }
        let alert = NSAlert()
        alert.messageText = "Network for \(device.name)"
        let bridges = NetworkBridge.interfaces()
        let current = device.string(forKey: "bridgeInterface")
        let mode = NSPopUpButton()
        mode.setAccessibilityLabel("Network mode")
        mode.autoenablesItems = false
        mode.addItem(withTitle: "Shared (NAT)")
        for bridge in bridges {
            mode.addItem(withTitle: "Bridged (\(bridge.title))")
            mode.lastItem?.representedObject = bridge.name
            if current == bridge.name { mode.select(mode.lastItem) }
        }
        if let current, !bridges.contains(where: { $0.name == current }) {
            mode.addItem(withTitle: "Bridged (\(current), unavailable)")
            mode.lastItem?.representedObject = current
            mode.select(mode.lastItem)
        }
        alert.informativeText = bridges.isEmpty
            ? "No network on this Mac currently supports bridging. Connect to Wi-Fi or Ethernet and try again."
            : "Bridged devices get their own address from your router. Other devices on the network can connect to their services. Use bridging only on trusted networks."
        mode.frame = NSRect(x: 0, y: 0, width: 284, height: mode.fittingSize.height)
        alert.accessoryView = mode
        alert.addButton(withTitle: "Save")
        alert.addButton(withTitle: "Cancel")
        alert.addButton(withTitle: "Bridge Services…")
        while true {
            let response = alert.runModal()
            if response == .alertThirdButtonReturn {
                delegate.showBridgeServices(mode.selectedItem?.representedObject)
                return
            }
            guard response == .alertFirstButtonReturn else { return }
            guard delegate.state(of: device) == "Stopped", device.connected, !device.moving else { return }
            do {
                let interface = mode.selectedItem?.representedObject as? String
                if let interface { _ = try NetworkBridge.connection(for: interface) }
                guard delegate.state(of: device) == "Stopped", device.connected, !device.moving else { return }
                try store.setNetwork(interface: interface, for: device)
                delegate.devicesChanged()
                refreshStates()
                return
            } catch CocoaError.userCancelled {
                continue
            } catch {
                alert.informativeText = error.localizedDescription
            }
        }
    }

    @objc private func renameSelected() {
        if let selected { performRename(selected) }
    }

    private func performRename(_ device: Device) {
        let alert = NSAlert()
        alert.messageText = "Rename \(device.name)"
        let field = NSTextField(string: device.name)
        field.frame = NSRect(x: 0, y: 0, width: 260, height: 24)
        alert.accessoryView = field
        alert.window.initialFirstResponder = field
        alert.addButton(withTitle: "Rename")
        alert.addButton(withTitle: "Cancel")
        guard alert.runModal() == .alertFirstButtonReturn else { return }
        let name = field.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !name.isEmpty else { return }
        do {
            try store.rename(device, to: name)
            delegate.devicesChanged()
        } catch { NSApp.presentError(error) }
    }

    @objc private func deleteSelected() {
        if let selected { performDelete(selected) }
    }

    private func performDelete(_ device: Device) {
        guard delegate.state(of: device) == "Stopped", !device.moving else { return }
        let alert = NSAlert()
        alert.messageText = "Move \(device.name) to the Trash?"
        alert.informativeText = device.connected ? "This removes its apps, files, settings and snapshots."
            : "Its storage is not connected, so its disk stays there: \(device.storage.path). Only its entry here is removed."
        alert.addButton(withTitle: "Cancel")
        alert.addButton(withTitle: "Move to Trash").hasDestructiveAction = true
        guard alert.runModal() == .alertSecondButtonReturn, delegate.state(of: device) == "Stopped" else { return }
        do {
            try store.delete(device)
            delegate.stopDevice(device)
            delegate.devicesChanged()
        } catch { NSApp.presentError(error) }
    }
}

// Shown while a device's disk is copied to another volume: how far it is, and Cancel.
@MainActor
private final class MoveSheet: NSObject {
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 380, height: 120),
                          styleMask: [.titled], backing: .buffered, defer: false)
    private let work: DiskMove
    private let bar = NSProgressIndicator()
    private let cancelButton = NSButton(title: "Cancel", target: nil, action: nil)
    private var timer: Timer?

    init(name: String, work: DiskMove) {
        self.work = work
        super.init()
        let title = NSTextField(labelWithString: "Moving \(name)…")
        title.font = .systemFont(ofSize: 13, weight: .semibold)
        bar.isIndeterminate = true
        bar.minValue = 0
        bar.maxValue = 1
        bar.startAnimation(nil)
        cancelButton.target = self
        cancelButton.action = #selector(cancel)
        cancelButton.keyEquivalent = "\u{1b}"
        let buttons = NSStackView(views: [NSView(), cancelButton])
        let column = NSStackView(views: [title, bar, buttons])
        column.orientation = .vertical
        column.alignment = .leading
        column.spacing = 12
        column.edgeInsets = NSEdgeInsets(top: 20, left: 20, bottom: 16, right: 20)
        column.translatesAutoresizingMaskIntoConstraints = false
        let content = window.contentView!
        content.addSubview(column)
        NSLayoutConstraint.activate([
            column.topAnchor.constraint(equalTo: content.topAnchor),
            column.bottomAnchor.constraint(equalTo: content.bottomAnchor),
            column.leadingAnchor.constraint(equalTo: content.leadingAnchor),
            column.trailingAnchor.constraint(equalTo: content.trailingAnchor),
            column.widthAnchor.constraint(equalToConstant: 380),
            bar.widthAnchor.constraint(equalTo: column.widthAnchor, constant: -40),
            buttons.widthAnchor.constraint(equalTo: column.widthAnchor, constant: -40),
        ])
        timer = Timer.scheduledTimer(withTimeInterval: 0.5, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, let fraction = self.work.fraction else { return }
                self.bar.isIndeterminate = false
                self.bar.doubleValue = fraction
            }
        }
    }

    func finish() { timer?.invalidate(); timer = nil }

    @objc private func cancel() {
        work.cancel()
        cancelButton.isEnabled = false
    }
}

// Where a device's disk goes, for New Device and Move: Carryseed's own folder, the folder
// chosen last (while it is still there and fit), and Choose….
@MainActor
final class LocationPicker: NSObject {
    let button = NSPopUpButton()
    /// The folder chosen; nil is Carryseed's own (Application Support).
    private(set) var location: URL?
    private static let key = "NewDeviceLocation"

    override init() {
        super.init()
        if let last = UserDefaults.standard.string(forKey: Self.key) {
            let url = URL(fileURLWithPath: last, isDirectory: true)
            if (try? DeviceStore.check(location: url)) != nil { location = url }
        }
        button.target = self
        button.action = #selector(chosen)
        button.setAccessibilityLabel("Location")
        button.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        (button.cell as? NSPopUpButtonCell)?.lineBreakMode = .byTruncatingMiddle
        fill()
    }

    private func fill() {
        button.removeAllItems()
        button.addItem(withTitle: "Carryseed’s Folder (This Mac)")
        if let location {
            button.addItem(withTitle: (location.path as NSString).abbreviatingWithTildeInPath)
            button.lastItem?.image = NSWorkspace.shared.icon(forFile: location.path)
            button.lastItem?.image?.size = NSSize(width: 16, height: 16)
        }
        button.menu?.addItem(.separator())
        button.addItem(withTitle: "Choose…")
        button.selectItem(at: location == nil ? 0 : 1)
    }

    @objc private func chosen() {
        if button.indexOfSelectedItem == 0 {
            location = nil
        } else if button.indexOfSelectedItem == button.numberOfItems - 1 {
            let panel = NSOpenPanel()
            panel.canChooseFiles = false
            panel.canChooseDirectories = true
            panel.canCreateDirectories = true
            panel.prompt = "Choose"
            panel.message = "The device’s disk goes in a folder named Carryseed inside the one you choose. It needs an APFS volume."
            if panel.runModal() == .OK, let url = panel.url {
                do {
                    try DeviceStore.check(location: url)
                    location = url
                } catch { NSAlert(error: error).runModal() }
            }
        }
        UserDefaults.standard.set(location?.path, forKey: Self.key)
        fill()
    }
}

// New Device: the models of the table (Models.swift) in one list, by kind, each with its
// system and what its first start downloads; then what the chosen one needs, and its name.
// A model this Mac's processor cannot run is dimmed, says why, and cannot be chosen.
@MainActor
private final class NewDeviceSheet: NSObject, NSTextFieldDelegate {
    let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 520, height: 560),
                          styleMask: [.titled], backing: .buffered, defer: false)
    private let store: DeviceStore
    private(set) var model = DeviceModel.first
    private var rows = [DeviceModel: ModelRow]()
    private let note = NSTextField(wrappingLabelWithString: "")
    private let nameField = NSTextField(string: "")
    private var nameEdited = false
    private let picker = LocationPicker()
    /// The folder chosen for the device's disk; nil is Carryseed's own (Application Support).
    var location: URL? { picker.location }
    private let experimental = NSButton(checkboxWithTitle: "Show experimental systems", target: nil, action: nil)
    private let version = NSPopUpButton()
    private let source = NSPopUpButton()
    /// The firmware file chosen for this model; nil downloads it from Apple.
    private(set) var firmware: URL? { didSet { fillSource() } }

    var chosenName: String {
        let name = nameField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        return name.isEmpty ? store.freeName(for: model) : name
    }

    init(store: DeviceStore) {
        self.store = store
        super.init()
        let title = NSTextField(labelWithString: "New Device")
        title.font = .systemFont(ofSize: 15, weight: .semibold)
        experimental.target = self
        experimental.action = #selector(showExperimental)
        experimental.controlSize = .small
        experimental.font = .systemFont(ofSize: 12)
        let headingRow = NSStackView(views: [title, NSView(), experimental])
        let list = NSStackView()
        list.orientation = .vertical
        list.alignment = .leading
        list.spacing = 6
        for (family, heading) in [(DeviceModel.Family.phone, "iPhone"), (.pad, "iPad"), (.watch, "Apple Watch"), (.vision, "Apple Vision Pro"), (.tv, "Apple TV"), (.home, "Apple HomeView")] {
            let models = DeviceModel.offered.filter { $0.family == family }
            guard !models.isEmpty else { continue }
            let header = NSTextField(labelWithString: heading)
            header.font = .systemFont(ofSize: 11, weight: .semibold)
            header.textColor = .secondaryLabelColor
            if let last = list.arrangedSubviews.last { list.setCustomSpacing(14, after: last) }
            list.addArrangedSubview(header)
            for model in models {
                let row = ModelRow(model: model) { [weak self] in self?.choose(model) }
                row.isHidden = model.experimental != nil
                rows[model] = row
                list.addArrangedSubview(row)
                row.widthAnchor.constraint(equalTo: list.widthAnchor).isActive = true
            }
        }
        let scroll = NSScrollView()
        scroll.drawsBackground = false
        scroll.hasVerticalScroller = true
        scroll.autohidesScrollers = true
        scroll.documentView = list
        list.translatesAutoresizingMaskIntoConstraints = false
        let height = min(542, max(185, (NSScreen.main?.visibleFrame.height ?? 860) - 370))
        NSLayoutConstraint.activate([
            scroll.heightAnchor.constraint(equalToConstant: height),
            list.topAnchor.constraint(equalTo: scroll.contentView.topAnchor),
            list.leadingAnchor.constraint(equalTo: scroll.contentView.leadingAnchor),
            list.widthAnchor.constraint(equalTo: scroll.contentView.widthAnchor),
        ])
        note.font = .systemFont(ofSize: 12)
        note.textColor = .secondaryLabelColor
        note.preferredMaxLayoutWidth = 480
        nameField.delegate = self
        nameField.setAccessibilityLabel("Name")
        let nameLabel = NSTextField(labelWithString: "Name:")
        let name = NSStackView(views: [nameLabel, nameField])
        let place = picker.button
        let placeLabel = NSTextField(labelWithString: "Location:")
        let places = NSStackView(views: [placeLabel, place])
        version.target = self
        version.action = #selector(versionChosen)
        version.setAccessibilityLabel("System version")
        version.setContentCompressionResistancePriority(.required, for: .horizontal)
        source.target = self
        source.action = #selector(sourceChosen)
        source.setAccessibilityLabel("Firmware")
        source.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        (source.cell as? NSPopUpButtonCell)?.lineBreakMode = .byTruncatingMiddle
        let sourceLabel = NSTextField(labelWithString: "Firmware:")
        sourceLabel.alignment = .right
        let sources = NSStackView(views: [sourceLabel, version, source])
        fillSource()
        nameLabel.alignment = .right
        placeLabel.alignment = .right
        let cancel = NSButton(title: "Cancel", target: self, action: #selector(cancel))
        cancel.keyEquivalent = "\u{1b}"
        let create = NSButton(title: "Create", target: self, action: #selector(create))
        create.keyEquivalent = "\r"
        let buttons = NSStackView(views: [NSView(), cancel, create])
        let column = NSStackView(views: [headingRow, scroll, note, name, places, sources, buttons])
        column.orientation = .vertical
        column.alignment = .leading
        column.spacing = 14
        column.edgeInsets = NSEdgeInsets(top: 20, left: 20, bottom: 20, right: 20)
        column.translatesAutoresizingMaskIntoConstraints = false
        window.contentView!.addSubview(column)
        let content = window.contentView!
        NSLayoutConstraint.activate([
            column.topAnchor.constraint(equalTo: content.topAnchor),
            column.bottomAnchor.constraint(equalTo: content.bottomAnchor),
            column.leadingAnchor.constraint(equalTo: content.leadingAnchor),
            column.trailingAnchor.constraint(equalTo: content.trailingAnchor),
            column.widthAnchor.constraint(equalToConstant: 520),
        ])
        for label in [nameLabel, placeLabel] {
            label.widthAnchor.constraint(equalTo: sourceLabel.widthAnchor).isActive = true
        }
        sourceLabel.setContentCompressionResistancePriority(.required, for: .horizontal)
        for view in [headingRow, scroll, note, name, places, sources, buttons] {
            view.widthAnchor.constraint(equalTo: column.widthAnchor, constant: -40).isActive = true
        }
        window.initialFirstResponder = nameField
        // The first model this Mac can run; with none (no table lists such a Mac), nothing to create.
        if let first = DeviceModel.offered.first(where: { $0.unavailable == nil }) {
            choose(first)
        } else {
            create.isEnabled = false
            note.stringValue = DeviceModel.first.unavailable ?? ""
        }
    }

    @objc private func showExperimental() {
        for (device, row) in rows {
            row.isHidden = device.experimental != nil && experimental.state != .on
        }
        let base = DeviceModel.named(model.identifier) ?? .first
        choose(experimental.state == .off && base.experimental != nil ? .first : base)
    }

    private func choose(_ model: DeviceModel) {
        guard model.unavailable == nil else { return }
        let choices = model.releases.filter { $0.experimental == nil || experimental.state == .on }
        version.removeAllItems()
        for choice in choices {
            let title = "\(choice.os) \(choice.system.version)" + (choice.experimental != nil ? " (Experimental)" : "")
            let item = NSMenuItem(title: title, action: nil, keyEquivalent: "")
            item.representedObject = choice
            version.menu?.addItem(item)
        }
        version.isHidden = choices.count < 2
        if !choices.contains(self.model) {
            self.model = model
            firmware = nil
        }
        version.selectItem(at: choices.firstIndex(of: self.model) ?? 0)
        for (each, row) in rows {
            row.selected = each.identifier == model.identifier
            row.showFirmware(row.selected ? self.model : each)
        }
        fillSource()
        if !nameEdited { nameField.stringValue = store.freeName(for: model) }
    }

    @objc private func versionChosen() {
        guard let choice = version.selectedItem?.representedObject as? DeviceModel, choice != model else { return }
        model = choice
        rows.first { $0.key.identifier == choice.identifier }?.value.showFirmware(choice)
        firmware = nil  // A local IPSW belongs to one specific build.
    }

    func controlTextDidChange(_ obj: Notification) { nameEdited = true }

    // Where the first start gets the system from: Apple, or a file of it on this Mac.
    private func fillSource() {
        source.removeAllItems()
        source.addItem(withTitle: "Download from Apple")
        if let firmware { source.addItem(withTitle: firmware.lastPathComponent) }
        source.menu?.addItem(.separator())
        source.addItem(withTitle: "Choose File…")
        source.selectItem(at: firmware == nil ? 0 : 1)
        source.toolTip = firmware?.path
        let details = firmware == nil ? model.firstStart
            : "Installs from this file on its first start and needs about \(model.download.diskGB) GB of disk. The file stays as it is."
        note.stringValue = [model.experimental, details].compactMap { $0 }.joined(separator: " ")
    }

    @objc private func sourceChosen() {
        if source.indexOfSelectedItem == 0 {
            firmware = nil
        } else if source.indexOfSelectedItem == source.numberOfItems - 1 {
            let panel = NSOpenPanel()
            panel.prompt = "Choose"
            panel.message = "Choose \(model.system.name) \(model.system.version) (\(model.system.build)) for \(model.title), as downloaded from Apple: \(model.firmware.name)"
            if panel.runModal() == .OK, let url = panel.url {
                do {
                    try DeviceStore.check(firmware: url, for: model)
                    firmware = url
                    return
                } catch { NSAlert(error: error).runModal() }
            }
            fillSource()
        }
    }

    @objc private func cancel() { window.sheetParent?.endSheet(window, returnCode: .cancel) }
    @objc private func create() { window.sheetParent?.endSheet(window, returnCode: .OK) }
}

// A model in New Device's list: its symbol, its name, and under it its system and what the
// first start downloads, or why this Mac cannot run it.
@MainActor
private final class ModelRow: NSBox {
    private let chosen: () -> Void
    private let icon: NSImageView
    private let detail = NSTextField(labelWithString: "")
    private let available: Bool

    var selected = false {
        didSet {
            borderWidth = selected ? 2 : 1
            borderColor = selected ? .controlAccentColor : .separatorColor
            fillColor = selected ? .controlAccentColor.withAlphaComponent(0.08) : .controlBackgroundColor
            icon.contentTintColor = selected ? .controlAccentColor : available ? .secondaryLabelColor : .tertiaryLabelColor
            setAccessibilityValue(selected ? "Selected" : nil)
        }
    }

    init(model: DeviceModel, chosen: @escaping () -> Void) {
        self.chosen = chosen
        let reason = model.unavailable
        available = reason == nil
        icon = NSImageView(image: NSImage(systemSymbolName: model.cardSymbol, accessibilityDescription: nil)!)
        super.init(frame: .zero)
        boxType = .custom
        cornerRadius = 8
        titlePosition = .noTitle
        contentViewMargins = .zero
        icon.symbolConfiguration = .init(pointSize: 18, weight: .regular)
        icon.widthAnchor.constraint(equalToConstant: 28).isActive = true
        let name = NSTextField(labelWithString: model.title)
        name.font = .systemFont(ofSize: 13, weight: .semibold)
        name.textColor = available ? .labelColor : .tertiaryLabelColor
        showFirmware(model)
        detail.font = .systemFont(ofSize: 11)
        detail.textColor = .secondaryLabelColor
        detail.lineBreakMode = .byTruncatingTail
        detail.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        let labels = NSStackView(views: [name, detail])
        labels.orientation = .vertical
        labels.alignment = .leading
        labels.spacing = 1
        let body = NSStackView(views: [icon, labels])
        body.spacing = 8
        body.translatesAutoresizingMaskIntoConstraints = false
        contentView?.addSubview(body)
        NSLayoutConstraint.activate([
            body.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 10),
            body.trailingAnchor.constraint(lessThanOrEqualTo: trailingAnchor, constant: -10),
            body.centerYAnchor.constraint(equalTo: centerYAnchor),
            heightAnchor.constraint(equalToConstant: 44),
        ])
        setAccessibilityElement(true)
        setAccessibilityRole(.button)
        setAccessibilityLabel(model.title)
        setAccessibilityEnabled(available)
        toolTip = reason
        selected = false
    }

    required init?(coder: NSCoder) { nil }

    func showFirmware(_ model: DeviceModel) {
        let facts = [model.detail, "\(model.os) \(model.system.version)", model.experimental != nil ? "Experimental" : nil,
                     "first start downloads about \(model.download.downloadGB) GB"].compactMap { $0 }
        detail.stringValue = model.unavailable ?? facts.joined(separator: " · ")
        setAccessibilityHelp(detail.stringValue)
    }

    override func mouseDown(with event: NSEvent) { if available { chosen() } }
    override func accessibilityPerformPress() -> Bool {
        guard available else { return false }
        chosen()
        return true
    }
}
