import SwiftUI

struct SettingsView: View {
    @AppStorage(DeskAppearance.key) private var appearanceRaw = DeskAppearance.system.rawValue
    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @ObservedObject private var jit = JITManager.shared

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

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
                            Text(jit.isReady
                                 ? L10n.t("JIT Active", "JIT 已激活", lang: lang)
                                 : L10n.t("JIT Not Active", "JIT 未激活", lang: lang))
                                .font(.system(size: 16, weight: .semibold))
                                .foregroundStyle(Desk.text)
                            Spacer()
                            Button(L10n.t("Re-check", "重新检测", lang: lang)) { jit.refresh() }
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(Desk.accentLight)
                        }
                        Text(jit.statusText(lang: lang))
                            .font(.system(size: 13))
                            .foregroundStyle(Desk.dim)
                        if jit.availableMemoryBytes > 0 {
                            Text(L10n.t("Available app memory: \(ByteText.string(jit.availableMemoryBytes))",
                                        "当前可用应用内存：\(ByteText.string(jit.availableMemoryBytes))",
                                        lang: lang))
                                .font(.system(size: 13))
                                .foregroundStyle(Desk.dim)
                        }
                        if !jit.isReady {
                            Button(L10n.t("Open StikDebug", "打开 StikDebug", lang: lang)) { jit.openStikDebug() }
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(Desk.accentLight)
                        }
                    }
                    .padding(16)
                    .deskCard()

                    DeskHeading(L10n.t("Language", "语言 / Language", lang: lang))
                    Picker("Language", selection: $langRaw) {
                        ForEach(AppLanguage.allCases) { item in
                            Text(item.displayName).tag(item.rawValue)
                        }
                    }
                    .pickerStyle(.segmented)
                    .padding(14)
                    .deskCard()

                    DeskHeading(L10n.t("Appearance", "外观", lang: lang))
                    Picker("Appearance", selection: $appearanceRaw) {
                        ForEach(DeskAppearance.allCases) { item in
                            Text(item.title(lang: lang)).tag(item.rawValue)
                        }
                    }
                    .pickerStyle(.segmented)
                    .padding(14)
                    .deskCard()

                    DeskHeading(L10n.t("About", "关于", lang: lang))
                    VStack(alignment: .leading, spacing: 6) {
                        Text("SwiftVM 0.2.0")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(Desk.text)
                        Text(L10n.t(
                            "ARM64-to-ARM64 full-system Linux VM using a 1:1 binary translator and 16 KB software TLB (engine derived from Henge, GPL-2.0-or-later).",
                            "面向 iOS 的 ARM64→ARM64 全系统 Linux 虚拟机，基于 1:1 原生二进制翻译与 16KB 内联软件 TLB（引擎核心衍生自 Henge，GPL-2.0-or-later）。",
                            lang: lang))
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
            .navigationTitle(L10n.t("Settings", "设置", lang: lang))
        }
    }
}
