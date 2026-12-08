import SwiftUI
import UniformTypeIdentifiers

struct CreateVMView: View {
    @Environment(\.dismiss) private var dismiss
    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @ObservedObject private var machines = Machines.shared

    let onCreated: (LinuxVM, Bool) -> Void

    @State private var preset: DistroPreset = .debian
    @State private var name = "Debian 12"
    @State private var ramMB = 1024
    @State private var ncpus = 2
    @State private var cmdline = DistroPreset.debian.defaultCmdline
    @State private var runInstallerAfterCreate = true

    @State private var kernelURL: URL?
    @State private var initrdURL: URL?
    @State private var diskURL: URL?

    enum PickerKind {
        case kernel, initrd, disk
    }
    @State private var pickingKind: PickerKind = .kernel
    @State private var showPicker = false

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

    var body: some View {
        NavigationStack {
            Form {
                Section(L10n.t("Distro Preset", "发行版预设", lang: lang)) {
                    Picker(L10n.t("Template", "预设模板", lang: lang), selection: $preset) {
                        ForEach(DistroPreset.allCases) { p in
                            Text(p.title).tag(p)
                        }
                    }
                    .onChange(of: preset) { newPreset in
                        name = newPreset.title
                        ramMB = newPreset.recommendedRAM
                        cmdline = newPreset.defaultCmdline
                    }
                }

                Section(L10n.t("Machine", "硬件配置", lang: lang)) {
                    TextField(L10n.t("Name", "名称", lang: lang), text: $name)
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

                Section(L10n.t("Boot Files", "引导文件", lang: lang)) {
                    fileRow(L10n.t("Kernel (Image)", "内核 (Image)", lang: lang),
                            url: kernelURL, required: true) {
                        pickingKind = .kernel
                        showPicker = true
                    }
                    fileRow(L10n.t("Disk (rootfs.img)", "磁盘镜像 (rootfs.img)", lang: lang),
                            url: diskURL, required: false) {
                        pickingKind = .disk
                        showPicker = true
                    }
                    fileRow(L10n.t("Initrd (optional)", "Initrd（可选）", lang: lang),
                            url: initrdURL, required: false) {
                        pickingKind = .initrd
                        showPicker = true
                    }
                }

                Section(L10n.t("First-Boot Setup", "首次安装向导", lang: lang)) {
                    Toggle(L10n.t("Run LinuxInstaller (user, password, packages)",
                                  "创建后启动安装向导（设用户名、密码、装工具）", lang: lang),
                           isOn: $runInstallerAfterCreate)
                }

                Section(L10n.t("Kernel Bootargs", "内核启动参数", lang: lang)) {
                    TextField("console=ttyAMA0 ...", text: $cmdline, axis: .vertical)
                        .font(.system(.footnote, design: .monospaced))
                        .autocorrectionDisabled()
                        .textInputAutocapitalization(.never)
                }
            }
            .navigationTitle(L10n.t("New Linux VM", "新建 Linux 虚拟机", lang: lang))
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button(L10n.t("Cancel", "取消", lang: lang)) { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button(L10n.t("Create", "创建", lang: lang)) {
                        guard let kernelURL else { return }
                        if let vm = machines.createVM(name: name, preset: preset,
                                                      kernelSrc: kernelURL, initrdSrc: initrdURL,
                                                      diskSrc: diskURL, ramMB: ramMB,
                                                      ncpus: ncpus, cmdline: cmdline) {
                            onCreated(vm, runInstallerAfterCreate)
                            dismiss()
                        }
                    }
                    .disabled(kernelURL == nil)
                }
            }
            .fileImporter(
                isPresented: $showPicker,
                allowedContentTypes: [.data, .item]
            ) { result in
                guard case let .success(url) = result else { return }
                switch pickingKind {
                case .kernel: kernelURL = url
                case .initrd: initrdURL = url
                case .disk: diskURL = url
                }
            }
        }
    }

    private func fileRow(_ label: String, url: URL?, required: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack {
                Text(label).foregroundStyle(Desk.text)
                Spacer()
                Text(url?.lastPathComponent ?? (required
                    ? L10n.t("Choose…", "选择…", lang: lang)
                    : L10n.t("None", "无", lang: lang)))
                    .foregroundStyle(url == nil ? Desk.dim : Desk.accentLight)
                    .lineLimit(1)
            }
        }
    }
}
