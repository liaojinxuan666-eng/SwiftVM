import Foundation

struct LinuxVM: Identifiable, Codable, Hashable {
    var id: UUID = UUID()
    var name: String
    var kernelFile: String
    var initrdFile: String?
    var diskFile: String?
    var ramMB: Int = 1024
    var ncpus: Int = 2
    var cmdline: String = "console=ttyAMA0 earlycon=pl011,0x09000000"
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

    var lastUsedText: String {
        guard let lastUsed else { return "Never" }
        let fmt = RelativeDateTimeFormatter()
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

    func delete(_ vm: LinuxVM) {
        try? FileManager.default.removeItem(at: vm.directory)
        all.removeAll { $0.id == vm.id }
        save()
    }

    func createVM(name: String, kernelSrc: URL, initrdSrc: URL?, diskSrc: URL?,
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

            let vm = LinuxVM(id: id, name: name.isEmpty ? "Linux ARM64" : name,
                             kernelFile: kName, initrdFile: rName, diskFile: dName,
                             ramMB: ramMB, ncpus: ncpus, cmdline: cmdline)
            all.insert(vm, at: 0)
            save()
            lastError = nil
            return vm
        } catch {
            try? FileManager.default.removeItem(at: dir)
            lastError = "Failed to import VM files: \(error.localizedDescription)"
            return nil
        }
    }

    /// Creates a built-in bare-metal ARM64 smoke-test VM so you can verify JIT + PL011 + PSCI on device immediately.
    func ensureSmokeTestVM() -> LinuxVM {
        if let existing = all.first(where: { $0.name == "ARM64 Smoke Test" }) {
            return existing
        }
        let id = UUID()
        let dir = Self.rootDirectory.appendingPathComponent(id.uuidString, isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let imgURL = dir.appendingPathComponent("Image")
        try? Self.buildSmokeImageData().write(to: imgURL, options: .atomic)
        let vm = LinuxVM(id: id, name: "ARM64 Smoke Test", kernelFile: "Image",
                         initrdFile: nil, diskFile: nil, ramMB: 64, ncpus: 1,
                         cmdline: "console=ttyAMA0")
        all.insert(vm, at: 0)
        save()
        return vm
    }

    private func copySecurityScoped(from src: URL, to dst: URL) throws {
        let accessed = src.startAccessingSecurityScopedResource()
        defer { if accessed { src.stopAccessingSecurityScopedResource() } }
        if FileManager.default.fileExists(atPath: dst.path) {
            try FileManager.default.removeItem(at: dst)
        }
        try FileManager.default.copyItem(at: src, to: dst)
    }

    private static func buildSmokeImageData() -> Data {
        var hdr = [UInt8](repeating: 0, count: 64)
        func put32(_ arr: inout [UInt8], _ off: Int, _ v: UInt32) {
            arr[off] = UInt8(v & 0xff)
            arr[off + 1] = UInt8((v >> 8) & 0xff)
            arr[off + 2] = UInt8((v >> 16) & 0xff)
            arr[off + 3] = UInt8((v >> 24) & 0xff)
        }
        func put64(_ arr: inout [UInt8], _ off: Int, _ v: UInt64) {
            put32(&arr, off, UInt32(v & 0xffffffff))
            put32(&arr, off + 4, UInt32(v >> 32))
        }
        put32(&hdr, 0x00, 0x14000010) // b +0x40
        put32(&hdr, 0x04, 0xd503201f) // nop
        put64(&hdr, 0x08, 0x00080000) // text_offset
        put64(&hdr, 0x10, 0x00010000) // image_size
        put32(&hdr, 0x38, 0x644d5241) // "ARM\x64"

        var code: [UInt32] = [0xd2a12001] // movz x1, #0x0900, lsl #16
        for b in "SWIFTVM_IOS_OK\n".utf8 {
            code.append(0x52800000 | (UInt32(b) << 5) | 2) // movz w2, #b
            code.append(0xb9000022)                        // str w2, [x1]
        }
        code.append(0xd2800100) // movz x0, #0x0008
        code.append(0xf2b08000) // movk x0, #0x8400, lsl #16
        code.append(0xd4000002) // hvc #0 (PSCI SYSTEM_OFF)
        code.append(0x14000000) // b .

        var out = Data(hdr)
        for insn in code {
            var le = insn.littleEndian
            withUnsafeBytes(of: &le) { out.append(contentsOf: $0) }
        }
        return out
    }
}
