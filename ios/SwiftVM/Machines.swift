import Foundation

enum DistroPreset: String, CaseIterable, Identifiable, Codable {
    case alpine, debian, ubuntu, arch, custom

    var id: String { rawValue }

    var title: String {
        switch self {
        case .alpine: return "Alpine Linux"
        case .debian: return "Debian 12"
        case .ubuntu: return "Ubuntu 24.04"
        case .arch: return "Arch Linux ARM"
        case .custom: return "Custom Linux"
        }
    }

    var badge: String {
        switch self {
        case .alpine: return "ALPINE"
        case .debian: return "DEBIAN"
        case .ubuntu: return "UBUNTU"
        case .arch: return "ARCH"
        case .custom: return "LINUX"
        }
    }

    var defaultCmdline: String {
        switch self {
        case .alpine:
            return "console=ttyAMA0 earlycon=pl011,0x09000000 root=/dev/vda rw rootwait init=/sbin/swiftvm-init"
        case .debian, .ubuntu, .arch:
            return "console=ttyAMA0 earlycon=pl011,0x09000000 root=/dev/vda rw rootwait"
        case .custom:
            return "console=ttyAMA0 earlycon=pl011,0x09000000 root=/dev/vda rw rootwait"
        }
    }

    var recommendedRAM: Int {
        switch self {
        case .alpine: return 512
        case .debian, .ubuntu, .arch, .custom: return 1024
        }
    }
}

struct LinuxVM: Identifiable, Codable, Hashable {
    var id: UUID = UUID()
    var name: String
    var preset: DistroPreset = .custom
    var kernelFile: String
    var initrdFile: String?
    var diskFile: String?
    var ramMB: Int = 1024
    var ncpus: Int = 2
    var cmdline: String = "console=ttyAMA0 earlycon=pl011,0x09000000 root=/dev/vda rw rootwait"
    var created: Date = Date()
    var lastUsed: Date?

    var directory: URL {
        Machines.rootDirectory.appendingPathComponent(id.uuidString, isDirectory: true)
    }

    var kernelURL: URL { directory.appendingPathComponent(kernelFile) }
    var initrdURL: URL? { initrdFile.map { directory.appendingPathComponent($0) } }
    var diskURL: URL? { diskFile.map { directory.appendingPathComponent($0) } }

    var summary: String {
        "\(ramMB) MB RAM · \(ncpus) vCPU"
    }

    var bytesUsed: UInt64 {
        let fm = FileManager.default
        guard let items = try? fm.contentsOfDirectory(at: directory, includingPropertiesForKeys: [.fileSizeKey]) else {
            return 0
        }
        return items.reduce(0) { acc, url in
            let sz = (try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize) ?? 0
            return acc + UInt64(max(sz, 0))
        }
    }

    func lastUsedText(lang: AppLanguage) -> String {
        guard let lastUsed else { return L10n.t("Never", "从未启动", lang: lang) }
        let fmt = RelativeDateTimeFormatter()
        fmt.locale = Locale(identifier: L10n.isChinese(lang) ? "zh_Hans" : "en_US")
        fmt.unitsStyle = .abbreviated
        return fmt.localizedString(for: lastUsed, relativeTo: Date())
    }
}

@MainActor
final class Machines: ObservableObject {
    static let shared = Machines()

    nonisolated static var rootDirectory: URL {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        let dir = docs.appendingPathComponent("Machines", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }

    private static var indexURL: URL {
        rootDirectory.appendingPathComponent("machines.json")
    }

    @Published var all: [LinuxVM] = []
    @Published var lastError: String?

    private init() {
        load()
    }

    func load() {
        guard let data = try? Data(contentsOf: Self.indexURL),
              let decoded = try? JSONDecoder().decode([LinuxVM].self, from: data) else {
            return
        }
        all = decoded
    }

    func save() {
        if let data = try? JSONEncoder().encode(all) {
            try? data.write(to: Self.indexURL, options: .atomic)
        }
    }

    func markUsed(_ id: UUID) {
        if let idx = all.firstIndex(where: { $0.id == id }) {
            all[idx].lastUsed = Date()
            save()
        }
    }

    func update(_ vm: LinuxVM) {
        if let idx = all.firstIndex(where: { $0.id == vm.id }) {
            all[idx] = vm
            save()
        }
    }

    func delete(_ vm: LinuxVM) {
        try? FileManager.default.removeItem(at: vm.directory)
        all.removeAll { $0.id == vm.id }
        save()
    }

    func createVM(name: String, preset: DistroPreset, kernelSrc: URL, initrdSrc: URL?, diskSrc: URL?,
                  ramMB: Int, ncpus: Int, cmdline: String) -> LinuxVM? {
        let id = UUID()
        let dir = Self.rootDirectory.appendingPathComponent(id.uuidString, isDirectory: true)
        do {
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            let kName = "Image"
            try copySecurityScoped(from: kernelSrc, to: dir.appendingPathComponent(kName))

            var rName: String? = nil
            if let initrdSrc {
                rName = "initrd.cpio.gz"
                try copySecurityScoped(from: initrdSrc, to: dir.appendingPathComponent(rName!))
            }

            var dName: String? = nil
            if let diskSrc {
                dName = "rootfs.img"
                try copySecurityScoped(from: diskSrc, to: dir.appendingPathComponent(dName!))
            }

            let vm = LinuxVM(
                id: id,
                name: name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? preset.title : name,
                preset: preset,
                kernelFile: kName,
                initrdFile: rName,
                diskFile: dName,
                ramMB: ramMB,
                ncpus: ncpus,
                cmdline: cmdline
            )
            all.insert(vm, at: 0)
            save()
            lastError = nil
            return vm
        } catch {
            try? FileManager.default.removeItem(at: dir)
            lastError = L10n.t("Failed to import VM files: \(error.localizedDescription)",
                               "导入虚拟机文件失败：\(error.localizedDescription)")
            return nil
        }
    }

    enum FileSlot { case kernel, initrd, disk }

    func replaceFile(for id: UUID, slot: FileSlot, source: URL) -> Bool {
        guard let idx = all.firstIndex(where: { $0.id == id }) else { return false }
        var vm = all[idx]
        let fileName: String
        switch slot {
        case .kernel: fileName = "Image"
        case .initrd: fileName = "initrd.cpio.gz"
        case .disk: fileName = "rootfs.img"
        }
        do {
            try copySecurityScoped(from: source, to: vm.directory.appendingPathComponent(fileName))
            switch slot {
            case .kernel: vm.kernelFile = fileName
            case .initrd: vm.initrdFile = fileName
            case .disk: vm.diskFile = fileName
            }
            all[idx] = vm
            save()
            lastError = nil
            return true
        } catch {
            lastError = L10n.t("Failed to replace file: \(error.localizedDescription)",
                               "替换文件失败：\(error.localizedDescription)")
            return false
        }
    }

    func removeOptionalFile(for id: UUID, slot: FileSlot) {
        guard let idx = all.firstIndex(where: { $0.id == id }) else { return }
        var vm = all[idx]
        switch slot {
        case .kernel: return
        case .initrd:
            if let url = vm.initrdURL { try? FileManager.default.removeItem(at: url) }
            vm.initrdFile = nil
        case .disk:
            if let url = vm.diskURL { try? FileManager.default.removeItem(at: url) }
            vm.diskFile = nil
        }
        all[idx] = vm
        save()
    }

    private func copySecurityScoped(from src: URL, to dst: URL) throws {
        let accessed = src.startAccessingSecurityScopedResource()
        defer { if accessed { src.stopAccessingSecurityScopedResource() } }
        if FileManager.default.fileExists(atPath: dst.path) {
            try FileManager.default.removeItem(at: dst)
        }
        try FileManager.default.copyItem(at: src, to: dst)
    }
}
