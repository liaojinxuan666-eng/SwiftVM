import SwiftUI
import UniformTypeIdentifiers

struct VMDetailView: View {
    @Environment(\.dismiss) private var dismiss
    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @ObservedObject private var machines = Machines.shared

    let vm: LinuxVM
    let onDeleted: () -> Void

    @State private var name: String
    @State private var preset: DistroPreset
    @State private var ramMB: Int
    @State private var ncpus: Int
    @State private var cmdline: String
    @State private var replaceSlot: Machines.FileSlot = .kernel
    @State private var showReplacePicker = false
    @State private var confirmDelete = false

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

    private var currentVM: LinuxVM {
        machines.all.first(where: { $0.id == vm.id }) ?? vm
    }

    init(vm: LinuxVM, onDeleted: @escaping () -> Void) {
        self.vm = vm
        self.onDeleted = onDeleted
        _name = State(initialValue: vm.name)
        _preset = State(initialValue: vm.preset)
        _ramMB = State(initialValue: vm.ramMB)
        _ncpus = State(initialValue: vm.ncpus)
        _cmdline = State(initialValue: vm.cmdline)
    }

    var body: some View {
        NavigationStack {
            Form {
                Section(L10n.t("Machine", "硬件配置", lang: lang)) {
                    TextField(L10n.t("Name", "名称", lang: lang), text: $name)
                    Picker(L10n.t("Preset", "发行版", lang: lang), selection: $preset) {
                        ForEach(DistroPreset.allCases) { p in
                            Text(p.title).tag(p)
                        }
                    }
                    Picker(L10n.t("Memory", "内存", lang: lang), selection: $ramMB) {
                        ForEach([256, 512, 1024, 1536, 2048, 3072, 4096], id: \.self) { mb in
                            Text("\(mb) MB").tag(mb)
                        }
                    }
                    Picker("vCPUs", selection: $ncpus) {
                        ForEach(1...8, id: \.self) { n in
                            Text("\(n)").tag(n)
                        }
                    }
                }

                Section(L10n.t("Kernel Bootargs", "内核启动参数", lang: lang)) {
                    TextField("console=ttyAMA0 ...", text: $cmdline, axis: .vertical)
                        .font(.system(.footnote, design: .monospaced))
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                    Button(L10n.t("Reset to Preset Default", "恢复当前发行版默认参数", lang: lang)) {
                        cmdline = preset.defaultCmdline
                    }
                }

                Section(L10n.t("Boot Files", "引导与磁盘文件", lang: lang)) {
                    Button {
                        replaceSlot = .kernel
                        showReplacePicker = true
                    } label: {
                        HStack {
                            Text(L10n.t("Replace Kernel (Image)", "更换内核 (Image)", lang: lang)).foregroundStyle(Desk.text)
                            Spacer()
                            Text(currentVM.kernelFile).foregroundStyle(Desk.accentLight)
                        }
                    }
                    Button {
                        replaceSlot = .disk
                        showReplacePicker = true
                    } label: {
                        HStack {
                            Text(L10n.t("Replace Disk (rootfs.img)", "更换磁盘 (rootfs.img)", lang: lang)).foregroundStyle(Desk.text)
                            Spacer()
                            Text(currentVM.diskFile ?? L10n.t("None", "无", lang: lang)).foregroundStyle(Desk.accentLight)
                        }
                    }
                    Button {
                        replaceSlot = .initrd
                        showReplacePicker = true
                    } label: {
                        HStack {
                            Text(L10n.t("Replace Initrd", "更换 Initrd", lang: lang)).foregroundStyle(Desk.text)
                            Spacer()
                            Text(currentVM.initrdFile ?? L10n.t("None", "无", lang: lang)).foregroundStyle(Desk.accentLight)
                        }
                    }
                    if currentVM.initrdFile != nil {
                        Button(L10n.t("Remove Initrd", "移除 Initrd", lang: lang), role: .destructive) {
                            machines.removeOptionalFile(for: vm.id, slot: .initrd)
                        }
                    }
                }

                Section {
                    HStack {
                        Text(L10n.t("Storage Used", "占用空间", lang: lang))
                        Spacer()
                        Text(ByteText.string(currentVM.bytesUsed)).foregroundStyle(Desk.dim)
                    }
                    Button(L10n.t("Delete Virtual Machine", "删除虚拟机", lang: lang), role: .destructive) {
                        confirmDelete = true
                    }
                }
            }
            .navigationTitle(L10n.t("VM Settings", "虚拟机设置", lang: lang))
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button(L10n.t("Cancel", "取消", lang: lang)) { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button(L10n.t("Save", "保存", lang: lang)) {
                        var updated = currentVM
                        updated.name = name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? preset.title : name
                        updated.preset = preset
                        updated.ramMB = ramMB
                        updated.ncpus = ncpus
                        updated.cmdline = cmdline
                        machines.update(updated)
                        dismiss()
                    }
                }
            }
            .fileImporter(
                isPresented: $showReplacePicker,
                allowedContentTypes: [.data, .item]
            ) { result in
                guard case let .success(url) = result else { return }
                _ = machines.replaceFile(for: vm.id, slot: replaceSlot, source: url)
            }
            .confirmationDialog(
                L10n.t("Delete this virtual machine?", "确定要删除这台虚拟机吗？", lang: lang),
                isPresented: $confirmDelete,
                titleVisibility: .visible
            ) {
                Button(L10n.t("Delete VM & Disk Files", "删除虚拟机及镜像文件", lang: lang), role: .destructive) {
                    machines.delete(currentVM)
                    onDeleted()
                    dismiss()
                }
                Button(L10n.t("Cancel", "取消", lang: lang), role: .cancel) {}
            }
        }
    }
}
