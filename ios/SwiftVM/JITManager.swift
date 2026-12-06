import Foundation
import UIKit

@MainActor
final class JITManager: ObservableObject {
    static let shared = JITManager()

    static let jitRegionBytes: Int = 256 * 1024 * 1024

    @Published var isReady: Bool = false
    @Published var routeDescription: String = "Checking JIT…"
    @Published var availableMemoryBytes: UInt64 = 0

    private var trapInstalled = false

    private init() {
        bootstrap()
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
                routeDescription = "Ready (\(String(cString: r)))"
            } else {
                routeDescription = "Ready (StikDebug / Debugger)"
            }
            return
        }

        // Try StikDebug / debugger trap route first, then self MAP_JIT (TrollStore / jailbreak).
        if henge_ios_jit_prewarm(Self.jitRegionBytes) {
            isReady = true
            routeDescription = "Ready (StikDebug / Debugger)"
            return
        }
        if henge_ios_jit_prewarm_self(Self.jitRegionBytes) {
            isReady = true
            let route = henge_ios_jit_self_route().map { String(cString: $0) } ?? "MAP_JIT"
            routeDescription = "Ready (\(route))"
            return
        }

        isReady = false
        routeDescription = "Not enabled — launch via StikDebug, TrollStore, or jailbreak"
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
