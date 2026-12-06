import Foundation
import UIKit

@MainActor
final class JITManager: ObservableObject {
    static let shared = JITManager()

    static let jitRegionBytes: Int = 256 * 1024 * 1024

    enum Route {
        case checking
        case debugger
        case selfRoute(String)
        case unavailable
    }

    @Published var isReady: Bool = false
    @Published var route: Route = .checking
    @Published var availableMemoryBytes: UInt64 = 0

    private var trapInstalled = false

    private init() {
        bootstrap()
    }

    func statusText(lang: AppLanguage) -> String {
        switch route {
        case .checking:
            return L10n.t("Checking JIT…", "正在检测 JIT…", lang: lang)
        case .debugger:
            return L10n.t("Ready (StikDebug / Debugger)", "已就绪（StikDebug / 调试器）", lang: lang)
        case .selfRoute(let name):
            return L10n.t("Ready (\(name))", "已就绪（\(name)）", lang: lang)
        case .unavailable:
            return L10n.t("Not enabled — launch via StikDebug, TrollStore, or jailbreak",
                          "未启用 — 请通过 StikDebug、TrollStore 或越狱环境启动", lang: lang)
        }
    }

    func bootstrap() {
        if !trapInstalled {
            henge_ios_jit_install_trap_handler()
            trapInstalled = true
        }
        refresh()
    }

    func refresh() {
        availableMemoryBytes = UInt64(henge_ios_available_memory())
        if henge_ios_jit_is_available() {
            isReady = true
            if let r = henge_ios_jit_self_route() {
                route = .selfRoute(String(cString: r))
            } else {
                route = .debugger
            }
            return
        }

        if henge_ios_jit_prewarm(Self.jitRegionBytes) {
            isReady = true
            route = .debugger
            return
        }
        if henge_ios_jit_prewarm_self(Self.jitRegionBytes) {
            isReady = true
            let name = henge_ios_jit_self_route().map { String(cString: $0) } ?? "MAP_JIT"
            route = .selfRoute(name)
            return
        }

        isReady = false
        route = .unavailable
    }

    func openStikDebug() {
        let bundle = Bundle.main.bundleIdentifier ?? "com.swiftvm.app"
        let urls = [
            "stikdebug://enable-jit?bundle-id=\(bundle)",
            "stikjit://enable-jit?bundle-id=\(bundle)"
        ]
        for s in urls {
            if let url = URL(string: s), UIApplication.shared.canOpenURL(url) {
                UIApplication.shared.open(url)
                return
            }
        }
    }
}
