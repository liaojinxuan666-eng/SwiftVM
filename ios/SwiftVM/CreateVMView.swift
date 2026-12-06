import SwiftUI
import UniformTypeIdentifiers

struct CreateVMView: View {
    @Environment(\.dismiss) private var dismiss
    @ObservedObject private var machines = Machines.shared

    let onCreated: (LinuxVM) -> Void

    @State private var name = "Linux ARM64"
    @State private var ramMB = 1024
    @State private var ncpus = 2
    @State private var cmdline = "console=ttyAMA0 earlycon=pl011,0x09000000"

    @State private var kernelURL: URL?
    @State private var initrdURL: URL?
    @State private var diskURL: URL?

    enum PickerKind: Identifiable {
        case kernel, initrd, disk
        var id: Int { hashValue }
    }
    @State private var activePicker: PickerKind?

    var body: some View {
        NavigationStack {
            Form {
                Section("Machine") {
                    TextField("Name", text: $name)
                    Picker("Memory", selection: $ramMB) {
                        ForEach([256, 512, 1024, 2048, 4096], id: \.self) { mb in
                            Text("\(mb) MB").tag(mb)
                        }
                    }
                    Picker("vCPUs", selection: $ncpus) {
                        ForEach(1...8, id: \.self) { n in
                            Text("\(n)").tag(n)
                        }
                    }
                }

                Section("Boot Files") {
                    fileRow("Kernel (Image)", url: kernelURL, required: true) { activePicker = .kernel }
                    fileRow("Initrd (optional)", url: initrdURL, required: false) { activePicker = .initrd }
                    fileRow("Disk (optional raw .img)", url: diskURL, required: false) { activePicker = .disk }
                }

                Section("Kernel Bootargs") {
                    TextField("console=ttyAMA0 ...", text: $cmdline, axis: .vertical)
                        .font(.system(.footnote, design: .monospaced))
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                }
            }
            .navigationTitle("New Linux VM")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Create") {
                        guard let kernelURL else { return }
                        if let vm = machines.createVM(name: name, kernelSrc: kernelURL, initrdSrc: initrdURL,
                                                      diskSrc: diskURL, ramMB: ramMB, ncpus: ncpus, cmdline: cmdline) {
                            onCreated(vm)
                            dismiss()
                        }
                    }
                    .disabled(kernelURL == nil)
                }
            }
            .fileImporter(
                isPresented: Binding(get: { activePicker != nil }, set: { if !$0 { activePicker = nil } }),
                allowedContentTypes: [.data, .item]
            ) { result in
                guard case let .success(url) = result else { return }
                switch activePicker {
                case .kernel: kernelURL = url
                case .initrd: initrdURL = url
                case .disk: diskURL = url
                case .none: break
                }
                activePicker = nil
            }
        }
    }

    private func fileRow(_ label: String, url: URL?, required: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack {
                Text(label).foregroundStyle(Desk.text)
                Spacer()
                Text(url?.lastPathComponent ?? (required ? "Choose…" : "None"))
                    .foregroundStyle(url == nil ? Desk.dim : Desk.accentLight)
                    .lineLimit(1)
            }
        }
    }
}
