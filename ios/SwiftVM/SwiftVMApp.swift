import SwiftUI

@main
struct SwiftVMApp: App {
    var body: some Scene {
        WindowGroup {
            RootView()
        }
    }
}

struct RootView: View {
    enum Tab: Hashable { case machines, settings }

    @AppStorage(DeskAppearance.key) private var appearanceRaw = DeskAppearance.system.rawValue
    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @State private var tab: Tab = .machines
    @State private var runningVM: LinuxVM?

    private var appearance: DeskAppearance {
        DeskAppearance(rawValue: appearanceRaw) ?? .system
    }

    private var lang: AppLanguage {
        AppLanguage(rawValue: langRaw) ?? .system
    }

    var body: some View {
        TabView(selection: $tab) {
            HomeView(running: $runningVM)
                .tabItem { Label(L10n.t("Machines", "虚拟机", lang: lang), systemImage: "terminal") }
                .tag(Tab.machines)

            SettingsView()
                .tabItem { Label(L10n.t("Settings", "设置", lang: lang), systemImage: "gearshape") }
                .tag(Tab.settings)
        }
        .tint(Desk.accent)
        .background(WindowStyle(style: runningVM != nil ? .dark : appearance.style))
        .fullScreenCover(item: $runningVM) { vm in
            SessionView(vm: vm) {
                runningVM = nil
            }
        }
    }
}
