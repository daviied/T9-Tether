import SwiftUI
import AppKit
import ServiceManagement

struct DaemonStatus: Codable {
    var state: String
    var detail: String
    var pid: Int32
    var time: Int
    var ip: String
    var gateway: String
    var dns: String
    var iface: String
    var device: String
}

@MainActor
final class TetherModel: ObservableObject {
    @Published var status: DaemonStatus?
    @Published var running = false
    @Published var message = ""
    @Published var launchAtLogin = SMAppService.mainApp.status == .enabled

    let dir: URL
    var statusURL: URL { dir.appendingPathComponent("status.json") }
    var stopURL: URL { dir.appendingPathComponent("stop") }
    var logURL: URL { dir.appendingPathComponent("t9tetherd.log") }
    var daemonPath: String { Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS/t9tetherd").path }
    private var timer: Timer?
    private var launchedAt = Date.distantPast

    init() {
        dir = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
            .appendingPathComponent("T9Tether", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.refresh() }
        }
        refresh()
    }

    var connected: Bool { running && status?.state == "connected" }

    func refresh() {
        if let data = try? Data(contentsOf: statusURL),
           let s = try? JSONDecoder().decode(DaemonStatus.self, from: data) {
            status = s
            let alive = kill(s.pid, 0) == 0 || errno == EPERM   // helper runs as root
            running = s.state != "stopped" && alive
        } else {
            status = nil
            running = Date().timeIntervalSince(launchedAt) < 5   // helper still starting
        }
    }

    func connect() {
        guard !running else { return }
        try? FileManager.default.removeItem(at: stopURL)
        try? FileManager.default.removeItem(at: statusURL)
        func q(_ s: String) -> String { "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'" }
        let cmd = "\(q(daemonPath)) --status \(q(statusURL.path)) --stop-file \(q(stopURL.path)) "
            + "--owner-pid \(getpid()) > \(q(logURL.path)) 2>&1 &"
        let escaped = cmd.replacingOccurrences(of: "\\", with: "\\\\").replacingOccurrences(of: "\"", with: "\\\"")
        let src = "do shell script \"\(escaped)\" with administrator privileges "
            + "with prompt \"T9 Tether needs admin rights to create the network interface.\""
        var err: NSDictionary?
        NSAppleScript(source: src)?.executeAndReturnError(&err)
        if let err = err {
            message = (err[NSAppleScript.errorMessage] as? String) ?? "Could not start helper"
        } else {
            message = ""
            launchedAt = Date()
            running = true
        }
    }

    func disconnect() {
        FileManager.default.createFile(atPath: stopURL.path, contents: nil)
        message = "Disconnecting…"
    }

    func openLog() { NSWorkspace.shared.open(logURL) }

    func diagnose() {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: daemonPath)
        p.arguments = ["--list"]
        let out = dir.appendingPathComponent("usb-devices.txt")
        FileManager.default.createFile(atPath: out.path, contents: nil)
        if let h = try? FileHandle(forWritingTo: out) {
            p.standardOutput = h
            p.standardError = h
            try? p.run()
            p.waitUntilExit()
            try? h.close()
            NSWorkspace.shared.open(out)
        }
    }

    func setLaunchAtLogin(_ on: Bool) {
        do {
            if on { try SMAppService.mainApp.register() } else { try SMAppService.mainApp.unregister() }
        } catch { message = error.localizedDescription }
        launchAtLogin = SMAppService.mainApp.status == .enabled
    }
}

struct MenuView: View {
    @ObservedObject var model: TetherModel

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Circle().fill(color).frame(width: 10, height: 10)
                Text(title).font(.headline)
            }
            if let s = model.status {
                Text(s.detail).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
                if s.state == "connected" {
                    Grid(alignment: .leading, horizontalSpacing: 8, verticalSpacing: 2) {
                        row("IP", s.ip); row("Gateway", s.gateway); row("DNS", s.dns); row("Interface", s.iface)
                    }.font(.caption.monospaced())
                }
            }
            if !model.message.isEmpty {
                Text(model.message).font(.caption).foregroundStyle(.red)
            }
            Divider()
            if model.running {
                Button("Disconnect") { model.disconnect() }.keyboardShortcut("d")
            } else {
                Button("Connect") { model.connect() }.keyboardShortcut("c")
            }
            Toggle("Launch at login", isOn: Binding(get: { model.launchAtLogin }, set: { model.setLaunchAtLogin($0) }))
            HStack {
                Button("Log") { model.openLog() }
                Button("USB devices") { model.diagnose() }
                Spacer()
                Button("Quit") {
                    if model.running { model.disconnect() }
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { NSApp.terminate(nil) }
                }
            }
        }
        .padding(12)
        .frame(width: 280)
    }

    @ViewBuilder func row(_ k: String, _ v: String) -> some View {
        GridRow { Text(k).foregroundStyle(.secondary); Text(v).textSelection(.enabled) }
    }

    var title: String {
        guard model.running, let s = model.status else { return "Not connected" }
        switch s.state {
        case "connected": return "Connected"
        case "searching": return "Waiting for device"
        case "connecting": return "Connecting…"
        case "error": return "Error"
        default: return s.state.capitalized
        }
    }

    var color: Color {
        guard model.running, let s = model.status else { return .gray }
        switch s.state {
        case "connected": return .green
        case "error": return .red
        default: return .orange
        }
    }
}

@main
struct T9TetherApp: App {
    @StateObject private var model = TetherModel()

    var body: some Scene {
        MenuBarExtra {
            MenuView(model: model)
        } label: {
            Image(systemName: model.connected ? "antenna.radiowaves.left.and.right"
                                              : "antenna.radiowaves.left.and.right.slash")
        }
        .menuBarExtraStyle(.window)
    }
}
