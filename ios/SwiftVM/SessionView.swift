import SwiftUI
import UIKit

@MainActor
final class SessionController: ObservableObject {
    static let shared = SessionController()

    enum State {
        case starting, running, exited(String), failed, stopped
    }

    @Published var output: String = ""
    @Published var isRunning: Bool = false
    @Published var state: State = .starting

    nonisolated(unsafe) private static let ansiRegex = try? NSRegularExpression(
        pattern: #"\u{001B}\[[0-9;?]*[A-Za-z]|\u{001B}\][^\u{0007}\u{001B}]*(\u{0007}|\u{001B}\\)"#
    )

    func statusLabel(lang: AppLanguage) -> String {
        switch state {
        case .starting: return L10n.t("Starting…", "正在启动…", lang: lang)
        case .running: return L10n.t("Running", "运行中", lang: lang)
        case .exited(let r): return L10n.t("Exited (\(r))", "已退出（\(r)）", lang: lang)
        case .failed: return L10n.t("Failed", "启动失败", lang: lang)
        case .stopped: return L10n.t("Stopped", "已停止", lang: lang)
        }
    }

    func start(vm: LinuxVM) {
        output = ""
        state = .running
        isRunning = true

        var err = [CChar](repeating: 0, count: 256)
        let rc = svm_ios_start(
            vm.kernelURL.path,
            vm.initrdURL?.path,
            vm.diskURL?.path,
            vm.cmdline,
            UInt64(vm.ramMB),
            Int32(vm.ncpus),
            JITManager.jitRegionBytes,
            { ptr, len in
                guard let ptr, len > 0 else { return }
                let raw = String(decoding: Data(bytes: ptr, count: len), as: UTF8.self)
                let cleaned = SessionController.stripANSI(raw)
                Task { @MainActor in
                    let c = SessionController.shared
                    c.output.append(cleaned)
                    if c.output.count > 98304 {
                        c.output.removeFirst(c.output.count - 65536)
                    }
                }
            },
            { _, reasonPtr in
                let reason = reasonPtr.map { String(cString: $0) } ?? "halt"
                Task { @MainActor in
                    let c = SessionController.shared
                    c.isRunning = false
                    c.state = .exited(reason)
                }
            },
            &err,
            err.count
        )

        if rc != 0 {
            isRunning = false
            let msg = String(cString: err)
            state = .failed
            output = "[swiftvm] \(msg)\n"
        }
    }

    nonisolated private static func stripANSI(_ s: String) -> String {
        let noCR = s.replacingOccurrences(of: "\r", with: "")
        guard let regex = ansiRegex else { return noCR }
        let range = NSRange(noCR.startIndex..., in: noCR)
        return regex.stringByReplacingMatches(in: noCR, range: range, withTemplate: "")
    }

    func send(_ bytes: [UInt8]) {
        guard isRunning, !bytes.isEmpty else { return }
        bytes.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress else { return }
            svm_ios_send_uart(base, buf.count)
        }
    }

    func sendText(_ s: String) {
        send(Array(s.utf8))
    }

    func stop() {
        svm_ios_stop()
        isRunning = false
        state = .stopped
    }
}

struct SessionView: View {
    let vm: LinuxVM
    let onClose: () -> Void

    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @AppStorage("swiftvm.fontSize") private var fontSize: Double = 12.5
    @ObservedObject private var session = SessionController.shared

    @State private var inputLine = ""
    @State private var history: [String] = []
    @State private var historyIndex: Int?
    @State private var copiedToast = false

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 10) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(vm.name).font(.system(size: 16, weight: .semibold)).foregroundStyle(.white)
                    Text(session.statusLabel(lang: lang))
                        .font(.system(size: 12))
                        .foregroundStyle(session.isRunning ? Desk.good : Desk.dim)
                }
                Spacer()
                Button {
                    UIPasteboard.general.string = session.output
                    copiedToast = true
                    DispatchQueue.main.asyncAfter(deadline: .now() + 1.2) { copiedToast = false }
                } label: {
                    Image(systemName: copiedToast ? "checkmark" : "doc.on.doc")
                        .font(.system(size: 14, weight: .medium))
                        .foregroundStyle(.white)
                        .padding(8)
                        .background(Color.white.opacity(0.14), in: Circle())
                }
                Button(L10n.t("Close", "关闭", lang: lang)) {
                    session.stop()
                    onClose()
                }
                .font(.system(size: 15, weight: .semibold))
                .foregroundStyle(.white)
                .padding(.horizontal, 14)
                .padding(.vertical, 7)
                .background(Color.white.opacity(0.14), in: Capsule())
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 10)
            .background(Color(white: 0.08))

            ScrollViewReader { proxy in
                ScrollView {
                    Text(session.output.isEmpty
                         ? L10n.t("Waiting for PL011 UART output…", "等待 PL011 串口输出…", lang: lang)
                         : session.output)
                        .font(.system(size: fontSize, design: .monospaced))
                        .foregroundStyle(Color(red: 0.88, green: 0.96, blue: 0.90))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(12)
                        .id("bottom")
                }
                .background(Color.black)
                .onChange(of: session.output) { _ in
                    proxy.scrollTo("bottom", anchor: .bottom)
                }
            }

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 8) {
                    keyPill("Esc") { session.send([0x1b]) }
                    keyPill("Tab") { session.send([0x09]) }
                    keyPill("↑") { stepHistory(-1) }
                    keyPill("↓") { stepHistory(1) }
                    keyPill("Ctrl-C") { session.send([0x03]) }
                    keyPill("Ctrl-D") { session.send([0x04]) }
                    keyPill("Ctrl-Z") { session.send([0x1a]) }
                    keyPill("Ctrl-L") { session.send([0x0c]) }
                    keyPill("A-") { fontSize = max(9.5, fontSize - 1) }
                    keyPill("A+") { fontSize = min(20.0, fontSize + 1) }
                    keyPill(L10n.t("Clear", "清屏", lang: lang)) { session.output = "" }
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 8)
            }
            .background(Color(white: 0.1))

            HStack(spacing: 8) {
                TextField(L10n.t("Enter command…", "输入命令…", lang: lang), text: $inputLine)
                    .font(.system(size: 14, design: .monospaced))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 9)
                    .background(Color.white.opacity(0.12), in: RoundedRectangle(cornerRadius: 10))
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .onSubmit { submit() }

                Button(L10n.t("Send", "发送", lang: lang)) { submit() }
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 14)
                    .padding(.vertical, 9)
                    .background(Desk.accent, in: RoundedRectangle(cornerRadius: 10))
                    .disabled(!session.isRunning)
            }
            .padding(10)
            .background(Color(white: 0.08))
        }
        .preferredColorScheme(.dark)
        .onAppear { session.start(vm: vm) }
        .onDisappear { session.stop() }
    }

    private func submit() {
        let cmd = inputLine
        if !cmd.isEmpty {
            history.append(cmd)
            if history.count > 100 { history.removeFirst() }
        }
        historyIndex = nil
        session.sendText(cmd + "\n")
        inputLine = ""
    }

    private func stepHistory(_ delta: Int) {
        guard !history.isEmpty else { return }
        if let idx = historyIndex {
            let next = idx + delta
            if next < 0 {
                historyIndex = 0
                inputLine = history[0]
            } else if next >= history.count {
                historyIndex = nil
                inputLine = ""
            } else {
                historyIndex = next
                inputLine = history[next]
            }
        } else if delta < 0 {
            historyIndex = history.count - 1
            inputLine = history[history.count - 1]
        }
    }

    private func keyPill(_ label: String, action: @escaping () -> Void) -> some View {
        Button(label, action: action)
            .font(.system(size: 12, weight: .medium, design: .monospaced))
            .foregroundStyle(.white)
            .padding(.horizontal, 10)
            .padding(.vertical, 6)
            .background(Color.white.opacity(0.14), in: Capsule())
    }
}
