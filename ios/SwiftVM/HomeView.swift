import SwiftUI

/// Adapted directly from Henge's HomeView: one featured Linux VM hero card and one big action button.
struct HomeView: View {
    @ObservedObject private var machines = Machines.shared
    @ObservedObject private var jit = JITManager.shared
    @Binding var running: LinuxVM?

    @State private var chosen: UUID?
    @State private var showCreate = false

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
                            FactTile(title: "Memory", value: "\(vm.ramMB) MB")
                            FactTile(title: "CPUs", value: "\(vm.ncpus) vCPU")
                            FactTile(title: "Last used", value: vm.lastUsedText)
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
                    Menu {
                        Button("New Linux VM…") { showCreate = true }
                        Button("Create ARM64 Smoke Test") {
                            let smoke = machines.ensureSmokeTestVM()
                            chosen = smoke.id
                        }
                    } label: {
                        Image(systemName: "plus")
                    }
                    .accessibilityLabel("Add a VM")
                }
            }
            .sheet(isPresented: $showCreate) {
                CreateVMView { created in
                    chosen = created.id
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
                    Image(systemName: "terminal.fill")
                        .font(.system(size: 46, weight: .light))
                        .foregroundStyle(Desk.accentLight)
                    Text(vm.cmdline)
                        .font(.system(size: 12, design: .monospaced))
                        .foregroundStyle(Desk.dim)
                        .lineLimit(2)
                        .multilineTextAlignment(.center)
                        .padding(.horizontal, 16)
                }
            }

            HStack {
                VStack(alignment: .leading, spacing: 2) {
                    Text(vm.name).font(.system(size: 24, weight: .bold)).foregroundStyle(Desk.text)
                    Text(vm.summary).font(.system(size: 14)).foregroundStyle(Desk.dim)
                }
                Spacer()
                Button(role: .destructive) {
                    machines.delete(vm)
                    if chosen == vm.id { chosen = nil }
                } label: {
                    Image(systemName: "trash")
                        .font(.system(size: 15))
                        .foregroundStyle(Desk.dim)
                        .padding(10)
                        .background(Desk.raised.opacity(0.6), in: Circle())
                }
            }
            .padding(.horizontal, 4)

            if jit.isReady {
                Button("Start") {
                    machines.markUsed(vm.id)
                    running = vm
                }
                .buttonStyle(DeskButtonStyle())
            } else {
                Button("Enable JIT") {
                    jit.refresh()
                    if !jit.isReady { jit.openStikDebug() }
                }
                .buttonStyle(DeskButtonStyle())

                Text(jit.routeDescription)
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
            Text("No Linux VM yet").font(.system(size: 24, weight: .bold))
            Text("Import an ARM64 16KB Linux Image from Files, or run the built-in ARM64 smoke test.")
                .font(.system(size: 15)).foregroundStyle(Desk.dim).multilineTextAlignment(.center)
            Button("New Linux VM") { showCreate = true }.buttonStyle(DeskButtonStyle())
            Button("Run Built-in Smoke Test") {
                let smoke = machines.ensureSmokeTestVM()
                chosen = smoke.id
                if jit.isReady {
                    machines.markUsed(smoke.id)
                    running = smoke
                }
            }
            .font(.system(size: 15, weight: .semibold)).foregroundStyle(Desk.accentLight)
        }
        .padding(14)
        .deskCard(radius: 30)
    }

    @ViewBuilder
    private func otherVMs(besides shown: LinuxVM) -> some View {
        let rest = machines.all.filter { $0.id != shown.id }
        if !rest.isEmpty {
            DeskHeading("Other VMs")
            VStack(spacing: 0) {
                ForEach(rest) { other in
                    Button { chosen = other.id } label: {
                        HStack {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(other.name).font(.system(size: 16, weight: .medium)).foregroundStyle(Desk.text)
                                Text(other.summary).font(.system(size: 13)).foregroundStyle(Desk.dim)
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
