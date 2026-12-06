import Foundation
import SwiftUI

enum AppLanguage: String, CaseIterable, Identifiable {
    case system, zh, en
    static let key = "swiftvm.language"

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .system: return L10n.isChinese(.system) ? "跟随系统" : "System"
        case .zh: return "中文"
        case .en: return "English"
        }
    }
}

enum L10n {
    static func isChinese(_ lang: AppLanguage) -> Bool {
        switch lang {
        case .zh: return true
        case .en: return false
        case .system:
            let preferred = Locale.preferredLanguages.first ?? "en"
            return preferred.lowercased().hasPrefix("zh")
        }
    }

    static var current: AppLanguage {
        let raw = UserDefaults.standard.string(forKey: AppLanguage.key) ?? AppLanguage.system.rawValue
        return AppLanguage(rawValue: raw) ?? .system
    }

    static func t(_ en: String, _ zh: String, lang: AppLanguage? = nil) -> String {
        isChinese(lang ?? current) ? zh : en
    }
}
