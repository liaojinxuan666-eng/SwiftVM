import SwiftUI

/// Minimal SwiftUI console starter for SwiftVM.
/// Link `build/ios/libswiftvm.a` and set `ios/SwiftVMBridge.h` as the Objective-C Bridging Header.
@MainActor
final class SwiftVMConsoleModel: ObservableObject {
    static let shared = SwiftVMConsoleModel()

    @Published var output: String = ""
    @Published var isRunning: Bool = false
    @Published var statusText: String = "Idle"

    func start(
        kernelURL: URL,
        initrdURL: URL? = nil,
        diskURL: URL? = nil,
        ramMB: UInt64 = 1024,
        ncpus: Int32 = 2,
        jitRX: UnsafeMutableRawPointer? = nil,
        jitRW: UnsafeMutableRawPointer? = nil,
        jitBytes: Int = 256 * 1024 * 1024
    ) {
        var err = [CChar](repeating: 0, count: 256)
        let rc = svm_ios_start(
            kernelURL.path,
            initrdURL?.path,
            diskURL?.path,
            "console=ttyAMA0 earlycon=pl011,0x09000000",
            ramMB,
            ncpus,
            jitRX,
            jitRW,
            jitBytes,
            { ptr, len in
                guard let ptr, len > 0 else { return }
                let data = Data(bytes: ptr, count: len)
                let text = String(decoding: data, as: UTF8.self)
                Task { @MainActor in
                    SwiftVMConsoleModel.shared.output.append(text)
                }
            },
            { _, reasonPtr in
                let reason = reasonPtr.map { String(cString: $0) } ?? "stopped"
                Task { @MainActor in
                    SwiftVMConsoleModel.shared.isRunning = false
                    SwiftVMConsoleModel.shared.statusText = "Exited (\(reason))"
                }
            },
            &err,
            err.count
        )
        if rc == 0 {
            isRunning = true
            statusText = "Running"
        } else {
            statusText = "Error: \(String(cString: err))"
        }
    }

    func sendLine(_ line: String) {
        let payload = line + "\n"
        payload.utf8CString.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress, buf.count > 1 else { return }
            base.withMemoryRebound(to: UInt8.self, capacity: buf.count - 1) { u8 in
                svm_ios_send_uart(u8, buf.count - 1)
            }
        }
    }

    func stop() {
        svm_ios_stop()
        isRunning = false
        statusText = "Stopped"
    }
}

struct SwiftVMView: View {
    @ObservedObject var model = SwiftVMConsoleModel.shared
    @State private var inputLine: String = ""

    var body: some View {
        VStack(spacing: 8) {
            HStack {
                Text("SwiftVM — \(model.statusText)")
                    .font(.headline)
                Spacer()
                if model.isRunning {
                    Button("Stop") { model.stop() }
                }
            }
            .padding(.horizontal)

            ScrollView {
                Text(model.output)
                    .font(.system(.footnote, design: .monospaced))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(8)
            }
            .background(Color.black.opacity(0.9))
            .foregroundColor(.green)
            .cornerRadius(8)
            .padding(.horizontal)

            HStack {
                TextField("Send command to ttyAMA0...", text: $inputLine)
                    .textFieldStyle(.roundedBorder)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                Button("Send") {
                    model.sendLine(inputLine)
                    inputLine = ""
                }
                .disabled(!model.isRunning)
            }
            .padding([.horizontal, .bottom])
        }
    }
}
