import SwiftUI

struct SettingsView: View {
    @AppStorage(DeskAppearance.key) private var appearanceRaw = DeskAppearance.system.rawValue
    @ObservedObject private var jit = JITManager.shared

    var body: some View {
        NavigationStack {
            ScrollView {
                VStack(spacing: 12) {
                    DeskHeading("JIT")
                    VStack(alignment: .leading, spacing: 10) {
                        HStack {
                            Circle()
                                .fill(jit.isReady ? Desk.good : Desk.warn)
                                .frame(width: 10, height: 10)
                            Text(jit.isReady ? "JIT Active" : "JIT Not Active")
                                .font(.system(size: 16, weight: .semibold))
                                .foregroundStyle(Desk.text)
                            Spacer()
                            Button("Re-check") { jit.refresh() }
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(Desk.accentLight)
                        }
                        Text(jit.routeDescription)
                            .font(.system(size: 13))
                            .foregroundStyle(Desk.dim)
                        if jit.availableMemoryBytes > 0 {
                            Text("Available app memory: \(ByteText.string(jit.availableMemoryBytes))")
                                .font(.system(size: 13))
                                .foregroundStyle(Desk.dim)
                        }
                        if !jit.isReady {
                            Button("Open StikDebug") { jit.openStikDebug() }
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(Desk.accentLight)
                        }
                    }
                    .padding(16)
                    .deskCard()

                    DeskHeading("Appearance")
                    Picker("Appearance", selection: $appearanceRaw) {
                        ForEach(DeskAppearance.allCases) { item in
                            Text(item.title).tag(item.rawValue)
                        }
                    }
                    .pickerStyle(.segmented)
                    .padding(14)
                    .deskCard()

                    DeskHeading("About")
                    VStack(alignment: .leading, spacing: 6) {
                        Text("SwiftVM 0.1.0")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(Desk.text)
                        Text("ARM64-to-ARM64 full-system Linux VM using a 1:1 binary translator and 16 KB software TLB (engine derived from Henge, GPL-2.0-or-later).")
                            .font(.system(size: 13))
                            .foregroundStyle(Desk.dim)
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(16)
                    .deskCard()
                }
                .padding(.horizontal, 16)
                .padding(.bottom, 24)
                .deskColumn()
            }
            .background(Desk.page)
            .navigationTitle("Settings")
        }
    }
}
