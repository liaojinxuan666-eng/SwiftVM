import SwiftUI

struct HomeView: View {
    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITManager.shared
    @Binding var running: LinuxVM?

    @State private var chosen: UUID?
    @State private var showCreate = false
    @State private var editingVM: LinuxVM?
    @State private var installingVM: LinuxVM?
    @State private var pendingDelete: LinuxVM?

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

    private var activeVM: LinuxVM? {
        if let chosen, let vm = machines.all.first(where: { $0.id == chosen }) { return vm }
        return machines.all.max { ($0.lastUsed ?? $0.created) < ($1.lastUsed ?? $1.created) }
    }

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(spacing: 14) {
                    if let error = machines.lastError {
                        NoticeRow(symbol: "exclamationmark.triangle.fill", text: error, tint: Desk.bad)
                    }

                    if let vm = activeVM {
                        vmHeroCard(vm)
                        HStack(spacing: 10) {
                            FactTile(title: L10n.t("Disk", "磁盘占用", lang: lang),
                                     value: ByteText.string(vm.bytesUsed))
                            FactTile(title: L10n.t("Last used", "上次使用", lang: lang),
                                     value: vm.lastUsedText(lang: lang))
                        }
                        HStack(spacing: 10) {
                            FactTile(title: L10n.t("Memory", "内存", lang: lang),
                                     value: "\(vm.ramMB) MB")
                            FactTile(title: L10n.t("CPUs", "核心数", lang: lang),
                                     value: "\(vm.ncpus) vCPU")
                        }
                        otherVMs(besides: vm)
                    } else {
                        emptyCard
                    }
                }
                .padding(.horizontal, 16)
                .padding(.bottom, 24)
                .deskColumn()
            }
            .background(Desk.page)
            .navigationTitle("SwiftVM")
            .toolbar {
                ToolbarItem(placement: .primaryAction) {
                    Button { showCreate = true } label: {
                        Image(systemName: "plus")
                    }
                    .accessibilityLabel(L10n.t("New Linux VM", "新建 Linux 虚拟机", lang: lang))
                }
            }
            .sheet(isPresented: $showCreate) {
                CreateVMView { created, shouldInstall in
                    chosen = created.id
                    if shouldInstall {
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                            installingVM = created
                        }
                    }
                }
            }
            .sheet(item: $installingVM) { vm in
                LinuxInstallerView(vm: vm) {
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                        machines.markUsed(vm.id)
                        running = machines.all.first(where: { $0.id == vm.id }) ?? vm
                    }
                }
            }
            .sheet(item: $editingVM) { vm in
                VMDetailView(vm: vm) {
                    if chosen == vm.id { chosen = nil }
                }
            }
            .confirmationDialog(
                L10n.t("Delete this virtual machine?", "确定要删除这台虚拟机吗？", lang: lang),
                isPresented: Binding(get: { pendingDelete != nil }, set: { if !$0 { pendingDelete = nil } }),
                titleVisibility: .visible
            ) {
                Button(L10n.t("Delete VM & Disk Files", "删除虚拟机及镜像文件", lang: lang), role: .destructive) {
                    if let vm = pendingDelete {
                        machines.delete(vm)
                        if chosen == vm.id { chosen = nil }
                    }
                    pendingDelete = nil
                }
                Button(L10n.t("Cancel", "取消", lang: lang), role: .cancel) {
                    pendingDelete = nil
                }
            }
            .task {
                while !Task.isCancelled {
                    if !jit.isReady { jit.refresh() }
                    try? await Task.sleep(nanoseconds: 2_000_000_000)
                }
            }
        }
    }

    private func vmHeroCard(_ vm: LinuxVM) -> some View {
        VStack(spacing: 14) {
            ZStack {
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                    .fill(Desk.raised.opacity(0.55))
                    .frame(height: 170)
                VStack(spacing: 10) {
                    Text(vm.preset.badge)
                        .font(.system(size: 11, weight: .bold, design: .monospaced))
                        .foregroundStyle(Desk.accentLight)
                        .padding(.horizontal, 10)
                        .padding(.vertical, 4)
                        .background(Desk.accent.opacity(0.14), in: Capsule())

                    Image(systemName: "terminal.fill")
                        .font(.system(size: 40, weight: .light))
                        .foregroundStyle(Desk.accentLight)

                    Text(vm.cmdline)
                        .font(.system(size: 11.5, design: .monospaced))
                        .foregroundStyle(Desk.dim)
                        .lineLimit(2)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal, 16)
                }
            }

            HStack(spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(vm.name).font(.system(size: 24, weight: .bold)).foregroundStyle(Desk.text)
                    Text(vm.summary).font(.system(size: 14)).foregroundStyle(Desk.dim)
                }
                Spacer()
                Button { installingVM = vm } label: {
                    Image(systemName: "wand.and.stars")
                        .font(.system(size: 15))
                        .foregroundStyle(Desk.accentLight)
                        .padding(10)
                        .background(Desk.raised.opacity(0.65), in: Circle())
                }
                .accessibilityLabel(L10n.t("Linux Installer", "运行安装向导", lang: lang))
                Button { editingVM = vm } label: {
                    Image(systemName: "slider.horizontal.3")
                        .font(.system(size: 15))
                        .foregroundStyle(Desk.text)
                        .padding(10)
                        .background(Desk.raised.opacity(0.65), in: Circle())
                }
                Button(role: .destructive) { pendingDelete = vm } label: {
                    Image(systemName: "trash")
                        .font(.system(size: 15))
                        .foregroundStyle(Desk.dim)
                        .padding(10)
                        .background(Desk.raised.opacity(0.65), in: Circle())
                }
            }
            .padding(.horizontal, 4)

            if jit.isReady {
                Button(L10n.t("Start", "启动", lang: lang)) {
                    machines.markUsed(vm.id)
                    running = vm
                }
                .buttonStyle(DeskButtonStyle())
            } else {
                Button(L10n.t("Enable JIT", "启用 JIT", lang: lang)) {
                    jit.refresh()
                    if !jit.isReady { jit.openStikDebug() }
                }
                .buttonStyle(DeskButtonStyle())

                Text(jit.statusText(lang: lang))
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
                    .multilineTextAlignment(.center)
            }
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    private var emptyCard: some View {
        VStack(spacing: 14) {
            Image(systemName: "terminal")
                .font(.system(size: 54, weight: .light))
                .foregroundStyle(Desk.accentLight)
                .frame(maxWidth: .infinity)
                .frame(height: 190)
                .background(Desk.raised.opacity(0.5), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            Text(L10n.t("No Linux VM yet", "还没有 Linux 虚拟机", lang: lang))
                .font(.system(size: 24, weight: .bold))
            Text(L10n.t("Import a 16KB-page ARM64 Linux kernel Image and a Debian, Ubuntu, Arch, or Alpine rootfs from Files.",
                        "从「文件」导入 16KB 页 ARM64 Linux 内核 Image 与 Debian、Ubuntu、Arch 或 Alpine 磁盘镜像即可启动。",
                        lang: lang))
                .font(.system(size: 15)).foregroundStyle(Desk.dim).multilineTextAlignment(.center)
            Button(L10n.t("New Linux VM", "新建 Linux 虚拟机", lang: lang)) { showCreate = true }
                .buttonStyle(DeskButtonStyle())
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    @ViewBuilder
    private func otherVMs(besides shown: LinuxVM) -> some View {
        let rest = machines.all.filter { $0.id != shown.id }
        if !rest.isEmpty {
            DeskHeading(L10n.t("Other VMs", "其他虚拟机", lang: lang))
            VStack(spacing: 0) {
                ForEach(rest) { other in
                    Button { chosen = other.id } label: {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(other.name).font(.system(size: 16, weight: .medium)).foregroundStyle(Desk.text)
                                Text("\(other.preset.badge) · \(other.summary)")
                                    .font(.system(size: 13)).foregroundStyle(Desk.dim)
                            }
                            Spacer()
                            Image(systemName: "chevron.right").font(.system(size: 13)).foregroundStyle(Desk.faint)
                        }
                        .padding(.horizontal, 16)
                        .padding(.vertical, 14)
                    }
                    if other.id != rest.last?.id {
                        Divider().padding(.leading, 16)
                    }
                }
            }
            .deskCard()
        }
    }
}
