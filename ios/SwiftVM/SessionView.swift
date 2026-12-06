import SwiftUI

@MainActor
final class SessionController: ObservableObject {
    static let shared = SessionController()

    @Published var output: String = ""
    @Published var isRunning: Bool = false
    @Published var status: String = "Starting…"

    func start(vm: LinuxVM) {
        output = ""
        status = "Running"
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
                let text = String(decoding: Data(bytes: ptr, count: len), as: UTF8.self)
                Task { @MainActor in
                    let c = SessionController.shared
                    c.output.append(text)
                    if c.output.count > 65536 {
                        c.output.removeFirst(c.output.count - 49152)
                    }
                }
            },
            { _, reasonPtr in
                let reason = reasonPtr.map { String(cString: $0) } ?? "halt"
                Task { @MainActor in
                    let c = SessionController.shared
                    c.isRunning = false
                    c.status = "Exited (\(reason))"
                }
            },
            &err,
            err.count
        )

        if rc != 0 {
            isRunning = false
            let msg = String(cString: err)
            status = "Failed"
            output = "[swiftvm] \(msg)\n"
        }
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
        status = "Stopped"
    }
}

struct SessionView: View {
    let vm: LinuxVM
    let onClose: () -> Void

    @ObservedObject private var session = SessionController.shared
    @State private var inputLine = ""

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                VStack(alignment: .leading, spacing: 2) {
                    Text(vm.name).font(.system(size: 16, weight: .semibold)).foregroundStyle(.white)
                    Text(session.status).font(.system(size: 12)).foregroundStyle(session.isRunning ? Desk.good : Desk.dim)
                }
                Spacer()
                Button("Close") {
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
                    Text(session.output.isEmpty ? "Waiting for PL011 UART output…" : session.output)
                        .font(.system(size: 12.5, design: .monospaced))
                        .foregroundStyle(Color(red: 0.88, green: 0.96, blue: 0.90))
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(12)
                        .id("bottom")
                }
                .background(Color.black)
                .onChange(of: session.output) { _ in
                    proxy.scrollTo("bottom", anchor: .bottom)
                }
            }

            HStack(spacing: 8) {
                keyPill("Esc") { session.send([0x1b]) }
                keyPill("Tab") { session.send([0x09]) }
                keyPill("Ctrl-C") { session.send([0x03]) }
                keyPill("Ctrl-D") { session.send([0x04]) }
                Spacer()
                keyPill("Clear") { session.output = "" }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 8)
            .background(Color(white: 0.1))

            HStack(spacing: 8) {
                TextField("Command…", text: $inputLine)
                    .font(.system(size: 14, design: .monospaced))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 9)
                    .background(Color.white.opacity(0.12), in: RoundedRectangle(cornerRadius: 10))
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .onSubmit { submit() }

                Button("Send") { submit() }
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
        session.sendText(inputLine + "\n")
        inputLine = ""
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
