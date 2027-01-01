import SwiftTerm
import SwiftUI
import UIKit

/// Thread-safe UART byte coalescer + VM lifecycle bridge for SwiftTerm.
@MainActor
final class SessionController: ObservableObject {
    static let shared = SessionController()

    enum State {
        case starting, running, exited(String), failed, stopped
    }

    @Published var isRunning: Bool = false
    @Published var state: State = .starting

    weak var terminalView: TerminalView?

    private nonisolated static let rxLock = NSLock()
    private nonisolated(unsafe) static var rxPending: [UInt8] = []
    private nonisolated(unsafe) static var rxScheduled = false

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
        Self.rxLock.lock()
        Self.rxPending.removeAll(keepingCapacity: true)
        Self.rxScheduled = false
        Self.rxLock.unlock()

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
                let slice = UnsafeBufferPointer(start: ptr, count: len)
                SessionController.enqueueUART(slice)
            },
            { _, reasonPtr in
                let reason = reasonPtr.map { String(cString: $0) } ?? "halt"
                DispatchQueue.main.async {
                    let c = SessionController.shared
                    c.isRunning = false
                    c.state = .exited(reason)
                    let note = Array("\r\n[swiftvm] exited (\(reason))\r\n".utf8)
                    c.terminalView?.feed(byteArray: note[...])
                }
            },
            &err,
            err.count
        )

        if rc != 0 {
            isRunning = false
            let msg = String(cString: err)
            state = .failed
            let note = Array("\r\n[swiftvm] \(msg)\r\n".utf8)
            terminalView?.feed(byteArray: note[...])
        }
    }

    private nonisolated static func enqueueUART(_ buf: UnsafeBufferPointer<UInt8>) {
        rxLock.lock()
        rxPending.append(contentsOf: buf)
        let needSchedule = !rxScheduled
        if needSchedule { rxScheduled = true }
        rxLock.unlock()

        if needSchedule {
            DispatchQueue.main.async {
                SessionController.shared.drainUART()
            }
        }
    }

    private func drainUART() {
        Self.rxLock.lock()
        let chunk = Self.rxPending
        Self.rxPending.removeAll(keepingCapacity: true)
        Self.rxScheduled = false
        Self.rxLock.unlock()

        guard !chunk.isEmpty else { return }
        terminalView?.feed(byteArray: chunk[...])
    }

    func send(_ bytes: [UInt8]) {
        guard isRunning, !bytes.isEmpty else { return }
        bytes.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress else { return }
            svm_ios_send_uart(base, buf.count)
        }
    }

    func stop() {
        svm_ios_stop()
        isRunning = false
        state = .stopped
    }
}

/// NewTerm + iSH style keyboard accessory toolbar placed directly above the iOS keyboard.
private final class TerminalAccessoryBar: UIInputView {
    var onSend: (([UInt8]) -> Void)?
    var onToggleCtrl: ((Bool) -> Void)?
    var onPaste: (() -> Void)?
    var onDismissKeyboard: (() -> Void)?
    var onMore: ((UIView) -> Void)?

    private let ctrlButton = UIButton(type: .system)
    private(set) var ctrlArmed = false

    init() {
        super.init(frame: CGRect(x: 0, y: 0, width: UIScreen.main.bounds.width, height: 46), inputViewStyle: .keyboard)
        backgroundColor = UIColor(red: 28 / 255, green: 28 / 255, blue: 30 / 255, alpha: 0.98)
        allowsSelfSizing = true
        buildLayout()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    func setCtrlArmed(_ armed: Bool) {
        ctrlArmed = armed
        ctrlButton.backgroundColor = armed
            ? UIColor(red: 46 / 255, green: 107 / 255, blue: 1, alpha: 1)
            : UIColor(white: 0.25, alpha: 1)
        ctrlButton.tintColor = .white
    }

    private func makeKey(title: String? = nil, systemImage: String? = nil, width: CGFloat = 42,
                         height: CGFloat = 34, action: @escaping () -> Void) -> UIButton {
        let btn = UIButton(type: .system)
        btn.translatesAutoresizingMaskIntoConstraints = false
        btn.backgroundColor = UIColor(white: 0.25, alpha: 1)
        btn.tintColor = .white
        btn.layer.cornerRadius = 6
        btn.titleLabel?.font = .systemFont(ofSize: 13, weight: .medium)
        if let title { btn.setTitle(title, for: .normal) }
        if let systemImage {
            let cfg = UIImage.SymbolConfiguration(pointSize: 13, weight: .semibold)
            btn.setImage(UIImage(systemName: systemImage, withConfiguration: cfg), for: .normal)
        }
        btn.addAction(UIAction { _ in action() }, for: .touchUpInside)
        NSLayoutConstraint.activate([
            btn.widthAnchor.constraint(equalToConstant: width),
            btn.heightAnchor.constraint(equalToConstant: height),
        ])
        return btn
    }

    private func buildLayout() {
        // Left cluster (NewTerm + iSH): ctrl, esc, tab, more
        ctrlButton.translatesAutoresizingMaskIntoConstraints = false
        ctrlButton.backgroundColor = UIColor(white: 0.25, alpha: 1)
        ctrlButton.tintColor = .white
        ctrlButton.layer.cornerRadius = 6
        ctrlButton.titleLabel?.font = .systemFont(ofSize: 13, weight: .medium)
        ctrlButton.setTitle("ctrl", for: .normal)
        ctrlButton.addAction(UIAction { [weak self] _ in
            guard let self else { return }
            self.setCtrlArmed(!self.ctrlArmed)
            self.onToggleCtrl?(self.ctrlArmed)
        }, for: .touchUpInside)
        NSLayoutConstraint.activate([
            ctrlButton.widthAnchor.constraint(equalToConstant: 44),
            ctrlButton.heightAnchor.constraint(equalToConstant: 34),
        ])

        let escBtn = makeKey(title: "esc", width: 42) { [weak self] in self?.onSend?([0x1b]) }
        let tabBtn = makeKey(title: "tab", width: 42) { [weak self] in self?.onSend?([0x09]) }
        let moreBtn = makeKey(systemImage: "ellipsis", width: 36) { [weak self] in
            guard let self else { return }
            self.onMore?(self)
        }

        let leftStack = UIStackView(arrangedSubviews: [ctrlButton, escBtn, tabBtn, moreBtn])
        leftStack.axis = .horizontal
        leftStack.spacing = 6

        // Right cluster (NewTerm stacked arrows + iSH paste/hide keyboard)
        let leftArrow = makeKey(systemImage: "arrow.left", width: 34) { [weak self] in self?.onSend?([0x1b, 0x5b, 0x44]) }
        let upArrow = makeKey(systemImage: "arrow.up", width: 34, height: 16) { [weak self] in self?.onSend?([0x1b, 0x5b, 0x41]) }
        let downArrow = makeKey(systemImage: "arrow.down", width: 34, height: 16) { [weak self] in self?.onSend?([0x1b, 0x5b, 0x42]) }
        let rightArrow = makeKey(systemImage: "arrow.right", width: 34) { [weak self] in self?.onSend?([0x1b, 0x5b, 0x43]) }

        let udStack = UIStackView(arrangedSubviews: [upArrow, downArrow])
        udStack.axis = .vertical
        udStack.spacing = 2

        let pasteBtn = makeKey(systemImage: "doc.on.clipboard", width: 34) { [weak self] in self?.onPaste?() }
        let hideBtn = makeKey(systemImage: "keyboard.chevron.compact.down", width: 36) { [weak self] in self?.onDismissKeyboard?() }

        let rightStack = UIStackView(arrangedSubviews: [leftArrow, udStack, rightArrow, pasteBtn, hideBtn])
        rightStack.axis = .horizontal
        rightStack.spacing = 5
        rightStack.alignment = .center

        let root = UIStackView(arrangedSubviews: [leftStack, UIView(), rightStack])
        root.translatesAutoresizingMaskIntoConstraints = false
        root.axis = .horizontal
        root.alignment = .center

        addSubview(root)
        NSLayoutConstraint.activate([
            root.leadingAnchor.constraint(equalTo: safeAreaLayoutGuide.leadingAnchor, constant: 6),
            root.trailingAnchor.constraint(equalTo: safeAreaLayoutGuide.trailingAnchor, constant: -6),
            root.centerYAnchor.constraint(equalTo: centerYAnchor),
        ])
    }
}

private struct SwiftTermCanvas: UIViewRepresentable {
    let fontSize: Double
    let onReady: (TerminalView) -> Void
    let onMoreRequested: () -> Void

    func makeCoordinator() -> Coordinator {
        Coordinator(onMoreRequested: onMoreRequested)
    }

    func makeUIView(context: Context) -> TerminalView {
        let tv = TerminalView(frame: .zero)
        tv.backgroundColor = .black
        tv.nativeBackgroundColor = .black
        tv.nativeForegroundColor = UIColor(white: 0.94, alpha: 1.0)
        tv.caretColor = UIColor(white: 0.92, alpha: 0.9)
        tv.font = .monospacedSystemFont(ofSize: CGFloat(fontSize), weight: .regular)
        tv.terminalDelegate = context.coordinator
        tv.autocorrectionType = .no
        tv.autocapitalizationType = .none
        tv.smartQuotesType = .no
        tv.smartDashesType = .no
        tv.smartInsertDeleteType = .no
        tv.keyboardAppearance = .dark

        let bar = TerminalAccessoryBar()
        bar.onSend = { bytes in
            SessionController.shared.send(bytes)
        }
        bar.onToggleCtrl = { armed in
            context.coordinator.ctrlArmed = armed
        }
        bar.onPaste = {
            if let text = UIPasteboard.general.string, !text.isEmpty {
                SessionController.shared.send(Array(text.utf8))
            }
        }
        bar.onDismissKeyboard = { [weak tv] in
            tv?.resignFirstResponder()
        }
        bar.onMore = { _ in
            context.coordinator.onMoreRequested()
        }
        context.coordinator.accessoryBar = bar
        tv.inputAccessoryView = bar

        DispatchQueue.main.async {
            onReady(tv)
            _ = tv.becomeFirstResponder()
        }
        return tv
    }

    func updateUIView(_ tv: TerminalView, context: Context) {
        let target = CGFloat(fontSize)
        if abs(tv.font.pointSize - target) > 0.1 {
            tv.font = .monospacedSystemFont(ofSize: target, weight: .regular)
        }
    }

    final class Coordinator: NSObject, TerminalViewDelegate {
        var ctrlArmed = false
        weak var accessoryBar: TerminalAccessoryBar?
        let onMoreRequested: () -> Void

        init(onMoreRequested: @escaping () -> Void) {
            self.onMoreRequested = onMoreRequested
        }

        func sizeChanged(source: TerminalView, newCols: Int, newRows: Int) {}
        func setTerminalTitle(source: TerminalView, title: String) {}
        func hostCurrentDirectoryUpdate(source: TerminalView, directory: String?) {}
        func scrolled(source: TerminalView, position: Double) {}
        func rangeChanged(source: TerminalView, startY: Int, endY: Int) {}

        func requestOpenLink(source: TerminalView, link: String, params: [String: String]) {
            if let url = URL(string: link) {
                DispatchQueue.main.async { UIApplication.shared.open(url) }
            }
        }

        func clipboardCopy(source: TerminalView, content: Data) {
            if let s = String(data: content, encoding: .utf8) {
                UIPasteboard.general.string = s
            }
        }

        func send(source: TerminalView, data: ArraySlice<UInt8>) {
            var bytes = Array(data)
            if ctrlArmed, bytes.count == 1 {
                let b = bytes[0]
                if (b >= 0x61 && b <= 0x7a) || (b >= 0x41 && b <= 0x5a) || (b >= 0x5b && b <= 0x5f) {
                    bytes[0] = b & 0x1f
                }
                ctrlArmed = false
                DispatchQueue.main.async { [weak self] in
                    self?.accessoryBar?.setCtrlArmed(false)
                }
            }
            Task { @MainActor in
                SessionController.shared.send(bytes)
            }
        }
    }
}

struct SessionView: View {
    let vm: LinuxVM
    let onClose: () -> Void

    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @AppStorage("swiftvm.fontSize") private var fontSize: Double = 13.0
    @ObservedObject private var session = SessionController.shared

    @State private var showMoreSheet = false
    @State private var started = false

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

    var body: some View {
        VStack(spacing: 0) {
            // Compact NewTerm-style top bar
            HStack(spacing: 10) {
                Circle()
                    .fill(session.isRunning ? Desk.good : Desk.dim)
                    .frame(width: 8, height: 8)
                Text(vm.name)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(.white)
                    .lineLimit(1)
                Text(session.statusLabel(lang: lang))
                    .font(.system(size: 12))
                    .foregroundStyle(Desk.dim)
                Spacer()
                Button { fontSize = max(9.5, fontSize - 1) } label: {
                    Text("A-")
                        .font(.system(size: 12, weight: .semibold, design: .monospaced))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 5)
                        .background(Color.white.opacity(0.12), in: Capsule())
                }
                Button { fontSize = min(20.0, fontSize + 1) } label: {
                    Text("A+")
                        .font(.system(size: 12, weight: .semibold, design: .monospaced))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 5)
                        .background(Color.white.opacity(0.12), in: Capsule())
                }
                Button {
                    session.stop()
                    onClose()
                } label: {
                    Image(systemName: "xmark")
                        .font(.system(size: 13, weight: .bold))
                        .foregroundStyle(.white)
                        .padding(7)
                        .background(Color.white.opacity(0.14), in: Circle())
                }
            }
            .padding(.horizontal, 14)
            .padding(.vertical, 8)
            .background(Color(red: 22 / 255, green: 22 / 255, blue: 24 / 255))

            // Full-screen pure black SwiftTerm VT100 terminal
            SwiftTermCanvas(
                fontSize: fontSize,
                onReady: { tv in
                    session.terminalView = tv
                    if !started {
                        started = true
                        session.start(vm: vm)
                    }
                },
                onMoreRequested: {
                    showMoreSheet = true
                }
            )
            .background(Color.black)
            .ignoresSafeArea(.container, edges: .bottom)
        }
        .background(Color.black)
        .preferredColorScheme(.dark)
        .confirmationDialog(
            L10n.t("Quick Keys", "快捷按键", lang: lang),
            isPresented: $showMoreSheet,
            titleVisibility: .visible
        ) {
            Button("Ctrl-C (SIGINT)") { session.send([0x03]) }
            Button("Ctrl-D (EOF)") { session.send([0x04]) }
            Button("Ctrl-Z (SIGTSTP)") { session.send([0x1a]) }
            Button("Ctrl-L (Clear)") { session.send([0x0c]) }
            Button("|  (Pipe)") { session.send(Array("|".utf8)) }
            Button("~  (Tilde)") { session.send(Array("~".utf8)) }
            Button("/  (Slash)") { session.send(Array("/".utf8)) }
            Button(L10n.t("Cancel", "取消", lang: lang), role: .cancel) {}
        }
        .onDisappear {
            session.stop()
            session.terminalView = nil
        }
    }
}