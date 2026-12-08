import SwiftUI

/// Drives automated first-boot Linux provisioning (hostname, user, passwords, sudo, mirror, packages)
/// over the live PL011 UART without requiring any special guest daemon.
@MainActor
final class LinuxInstallerRunner: ObservableObject {
    static let shared = LinuxInstallerRunner()

    enum Phase {
        case idle, booting, configuring, installingPackages, done, failed(String)
    }

    @Published var phase: Phase = .idle
    @Published var progress: Double = 0
    @Published var log: String = ""

    private var scriptSent = false
    private var pendingScript = ""
    private var targetVMId: UUID?
    private var targetUsername = ""
    private var targetHostname = ""
    private var tailBuffer = ""

    private nonisolated static let rxLock = NSLock()
    private nonisolated(unsafe) static var rxBuf: [UInt8] = []
    private nonisolated(unsafe) static var rxScheduled = false

    func phaseTitle(lang: AppLanguage) -> String {
        switch phase {
        case .idle: return L10n.t("Ready", "准备就绪", lang: lang)
        case .booting: return L10n.t("Booting Linux kernel…", "正在启动 Linux 内核…", lang: lang)
        case .configuring: return L10n.t("Creating user, password & hostname…", "正在配置主机名、用户与密码…", lang: lang)
        case .installingPackages: return L10n.t("Installing selected packages…", "正在安装所选软件包…", lang: lang)
        case .done: return L10n.t("Setup Complete!", "安装配置完成！", lang: lang)
        case .failed(let msg): return L10n.t("Setup failed: \(msg)", "安装失败：\(msg)", lang: lang)
        }
    }

    func start(vm: LinuxVM, hostname: String, username: String, password: String,
               rootPassword: String, passwordlessSudo: Bool, timezone: String,
               useChinaMirror: Bool, packages: [String]) {
        Self.rxLock.lock()
        Self.rxBuf.removeAll(keepingCapacity: true)
        Self.rxScheduled = false
        Self.rxLock.unlock()

        log = ""
        tailBuffer = ""
        scriptSent = false
        targetVMId = vm.id
        targetUsername = username
        targetHostname = hostname
        phase = .booting
        progress = 0.15

        pendingScript = buildProvisionScript(
            hostname: hostname,
            username: username,
            password: password,
            rootPassword: rootPassword.isEmpty ? password : rootPassword,
            passwordlessSudo: passwordlessSudo,
            timezone: timezone,
            useChinaMirror: useChinaMirror,
            packages: packages
        )

        var err = [CChar](repeating: 0, count: 256)
        let rc = svm_ios_start(
            vm.kernelURL.path,
            vm.initrdURL?.path,
            vm.diskURL?.path,
            vm.cmdline,
            UInt64(vm.ramMB),
            Int32(vm.ncpus),
            JITManager.jitRegionBytes,
            { ptr, len in
                guard let ptr, len > 0 else { return }
                LinuxInstallerRunner.enqueue(UnsafeBufferPointer(start: ptr, count: len))
            },
            { _, reasonPtr in
                let reason = reasonPtr.map { String(cString: $0) } ?? "halt"
                DispatchQueue.main.async {
                    let r = LinuxInstallerRunner.shared
                    if case .done = r.phase { return }
                    if case .idle = r.phase { return }
                    r.phase = .failed("VM exited (\(reason))")
                }
            },
            &err,
            err.count
        )

        if rc != 0 {
            phase = .failed(String(cString: err))
        }
    }

    func cancel() {
        svm_ios_stop()
        phase = .idle
        progress = 0
    }

    private nonisolated static func enqueue(_ slice: UnsafeBufferPointer<UInt8>) {
        rxLock.lock()
        rxBuf.append(contentsOf: slice)
        let schedule = !rxScheduled
        if schedule { rxScheduled = true }
        rxLock.unlock()
        if schedule {
            DispatchQueue.main.async {
                LinuxInstallerRunner.shared.drain()
            }
        }
    }

    private func drain() {
        Self.rxLock.lock()
        let bytes = Self.rxBuf
        Self.rxBuf.removeAll(keepingCapacity: true)
        Self.rxScheduled = false
        Self.rxLock.unlock()

        guard !bytes.isEmpty else { return }
        let chunk = String(decoding: bytes, as: UTF8.self).replacingOccurrences(of: "\r", with: "")
        log.append(chunk)
        if log.count > 49152 { log.removeFirst(log.count - 32768) }

        tailBuffer.append(chunk)
        if tailBuffer.count > 1024 { tailBuffer.removeFirst(tailBuffer.count - 512) }

        // Detect shell prompt and inject provisioning script once
        if !scriptSent && (tailBuffer.contains("~#") || tailBuffer.contains("# ") || tailBuffer.contains("root@")) {
            scriptSent = true
            phase = .configuring
            progress = 0.45
            sendString("\n" + pendingScript + "\n")
        }

        if tailBuffer.contains("__SWIFTVM_STEP_PKGS__") {
            phase = .installingPackages
            progress = 0.72
        }

        if tailBuffer.contains("__SWIFTVM_INSTALL_DONE__") {
            progress = 1.0
            phase = .done
            if let id = targetVMId {
                Machines.shared.markInstalled(id, username: targetUsername, hostname: targetHostname)
            }
            // Flush disk & stop cleanly so user can open full interactive SessionView
            sendString("sync\n")
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.6) {
                svm_ios_stop()
            }
        }
    }

    private func sendString(_ s: String) {
        let bytes = Array(s.utf8)
        bytes.withUnsafeBufferPointer { buf in
            guard let base = buf.baseAddress else { return }
            svm_ios_send_uart(base, buf.count)
        }
    }

    private func shQuote(_ s: String) -> String {
        "'" + s.replacingOccurrences(of: "'", with: "'\\''") + "'"
    }

    private func buildProvisionScript(hostname: String, username: String, password: String,
                                      rootPassword: String, passwordlessSudo: Bool,
                                      timezone: String, useChinaMirror: Bool,
                                      packages: [String]) -> String {
        let h = shQuote(hostname)
        let u = shQuote(username)
        let p = shQuote(password)
        let rp = shQuote(rootPassword)
        let tz = shQuote(timezone)

        var lines: [String] = [
            "set +e",
            "echo \(h) > /etc/hostname",
            "hostname \(h) 2>/dev/null || true",
            "grep -q '127.0.0.1' /etc/hosts 2>/dev/null || echo '127.0.0.1 localhost' > /etc/hosts",
            "echo \"127.0.1.1 \(hostname)\" >> /etc/hosts",
            "echo \"root:\(rootPassword)\" | chpasswd 2>/dev/null || (printf '%s\\n%s\\n' \(rp) \(rp) | passwd root 2>/dev/null) || true",
        ]

        if !username.isEmpty && username != "root" {
            lines.append(contentsOf: [
                "if ! id \(u) >/dev/null 2>&1; then",
                "  if command -v useradd >/dev/null 2>&1; then useradd -m -s /bin/sh \(u); else adduser -D -s /bin/sh \(u); fi",
                "fi",
                "echo \"\(username):\(password)\" | chpasswd 2>/dev/null || (printf '%s\\n%s\\n' \(p) \(p) | passwd \(u) 2>/dev/null) || true",
                "addgroup \(u) wheel 2>/dev/null || usermod -aG sudo \(u) 2>/dev/null || usermod -aG wheel \(u) 2>/dev/null || true",
            ])
            if passwordlessSudo {
                lines.append("mkdir -p /etc/sudoers.d && echo \"\(username) ALL=(ALL) NOPASSWD: ALL\" > /etc/sudoers.d/swiftvm && chmod 440 /etc/sudoers.d/swiftvm")
            }
        }

        lines.append("if [ -f \"/usr/share/zoneinfo/\(timezone)\" ]; then ln -sf \"/usr/share/zoneinfo/\(timezone)\" /etc/localtime; fi")

        if useChinaMirror {
            lines.append(contentsOf: [
                "if [ -f /etc/apk/repositories ]; then sed -i 's|dl-cdn.alpinelinux.org|mirrors.tuna.tsinghua.edu.cn|g' /etc/apk/repositories; fi",
                "if [ -f /etc/apt/sources.list ]; then sed -i 's|deb.debian.org|mirrors.tuna.tsinghua.edu.cn|g; s|ports.ubuntu.com|mirrors.tuna.tsinghua.edu.cn|g' /etc/apt/sources.list; fi",
            ])
        }

        if !packages.isEmpty {
            let pkgList = packages.joined(separator: " ")
            lines.append("echo __SWIFTVM_STEP_PKGS__")
            lines.append(contentsOf: [
                "if command -v apk >/dev/null 2>&1; then apk update && apk add --no-cache \(pkgList); fi",
                "if command -v apt-get >/dev/null 2>&1; then DEBIAN_FRONTEND=noninteractive apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y \(pkgList); fi",
                "if command -v pacman >/dev/null 2>&1; then pacman -Sy --noconfirm \(pkgList); fi",
            ])
        }

        lines.append("sync")
        lines.append("echo __SWIFTVM_INSTALL_DONE__")
        return lines.joined(separator: "\n")
    }
}

struct LinuxInstallerView: View {
    @Environment(\.dismiss) private var dismiss
    @AppStorage(AppLanguage.key) private var langRaw = AppLanguage.system.rawValue
    @ObservedObject private var runner = LinuxInstallerRunner.shared
    @ObservedObject private var jit = JITManager.shared

    let vm: LinuxVM
    let onFinishAndOpen: () -> Void

    @State private var step = 0 // 0: Account, 1: Environment & Packages, 2: Installing
    @State private var hostname = "swiftvm"
    @State private var username = "linux"
    @State private var password = ""
    @State private var rootPassword = ""
    @State private var passwordlessSudo = true
    @State private var timezone = "Asia/Shanghai"
    @State private var useChinaMirror = true
    @State private var selectedPackages: Set<String> = ["curl", "git", "vim"]
    @State private var showRawLog = false

    private let availablePackages = ["curl", "git", "vim", "nano", "htop", "tmux", "openssh", "python3", "nodejs", "sudo"]
    private let timezones = ["Asia/Shanghai", "Asia/Tokyo", "UTC", "America/Los_Angeles", "Europe/London"]

    private var lang: AppLanguage { AppLanguage(rawValue: langRaw) ?? .system }

    var body: some View {
        NavigationStack {
            Group {
                if step == 0 {
                    accountStep
                } else if step == 1 {
                    environmentStep
                } else {
                    installingStep
                }
            }
            .navigationTitle(L10n.t("Linux Installer", "Linux 安装向导", lang: lang))
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    if step < 2 {
                        Button(L10n.t("Skip", "跳过", lang: lang)) { dismiss() }
                    } else if case .done = runner.phase {
                        EmptyView()
                    } else {
                        Button(L10n.t("Cancel", "取消", lang: lang)) {
                            runner.cancel()
                            dismiss()
                        }
                    }
                }
            }
        }
        .interactiveDismissDisabled(step == 2)
    }

    private var accountStep: some View {
        Form {
            Section {
                HStack(spacing: 12) {
                    Image(systemName: "person.crop.circle.badge.plus")
                        .font(.system(size: 32))
                        .foregroundStyle(Desk.accentLight)
                    VStack(alignment: .leading, spacing: 2) {
                        Text(vm.name).font(.headline)
                        Text(L10n.t("Step 1 of 2 · User & Hostname", "第 1/2 步 · 账户与主机名", lang: lang))
                            .font(.caption).foregroundStyle(Desk.dim)
                    }
                }
            }

            Section(L10n.t("System Identity", "系统标识", lang: lang)) {
                TextField(L10n.t("Hostname", "主机名", lang: lang), text: $hostname)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                TextField(L10n.t("Username", "用户名", lang: lang), text: $username)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
            }

            Section(L10n.t("Passwords", "密码设置", lang: lang)) {
                SecureField(L10n.t("User Password", "用户密码", lang: lang), text: $password)
                SecureField(L10n.t("Root Password (optional, same as user)", "Root 密码（留空则同用户密码）", lang: lang), text: $rootPassword)
                Toggle(L10n.t("Passwordless sudo", "免密 sudo 权限", lang: lang), isOn: $passwordlessSudo)
            }

            Section {
                Button(L10n.t("Next: Region & Packages", "下一步：时区与预装软件", lang: lang)) {
                    step = 1
                }
                .disabled(username.trimmingCharacters(in: .whitespaces).isEmpty || password.isEmpty)
            }
        }
    }

    private var environmentStep: some View {
        Form {
            Section(L10n.t("Region & Mirror", "时区与软件源", lang: lang)) {
                Picker(L10n.t("Timezone", "时区", lang: lang), selection: $timezone) {
                    ForEach(timezones, id: \.self) { tz in Text(tz).tag(tz) }
                }
                Toggle(L10n.t("Use Tsinghua TUNA Mirror (China)", "启用清华 TUNA 镜像源加速", lang: lang), isOn: $useChinaMirror)
            }

            Section(L10n.t("Starter Packages (requires network)", "预装常用工具（需联网）", lang: lang)) {
                ForEach(availablePackages, id: \.self) { pkg in
                    Button {
                        if selectedPackages.contains(pkg) { selectedPackages.remove(pkg) }
                        else { selectedPackages.insert(pkg) }
                    } label: {
                        HStack {
                            Text(pkg).font(.system(.body, design: .monospaced)).foregroundStyle(Desk.text)
                            Spacer()
                            if selectedPackages.contains(pkg) {
                                Image(systemName: "checkmark").foregroundStyle(Desk.accentLight)
                            }
                        }
                    }
                }
            }

            Section {
                Button(L10n.t("Start Installation", "开始安装配置", lang: lang)) {
                    step = 2
                    runner.start(
                        vm: vm,
                        hostname: hostname.trimmingCharacters(in: .whitespacesAndNewlines),
                        username: username.trimmingCharacters(in: .whitespacesAndNewlines),
                        password: password,
                        rootPassword: rootPassword,
                        passwordlessSudo: passwordlessSudo,
                        timezone: timezone,
                        useChinaMirror: useChinaMirror,
                        packages: Array(selectedPackages).sorted()
                    )
                }
                .disabled(!jit.isReady)

                if !jit.isReady {
                    Text(jit.statusText(lang: lang))
                        .font(.footnote)
                        .foregroundStyle(Desk.warn)
                }

                Button(L10n.t("Back", "上一步", lang: lang)) { step = 0 }
                    .foregroundStyle(Desk.dim)
            }
        }
    }

    private var installingStep: some View {
        ScrollView {
            VStack(spacing: 16) {
                VStack(spacing: 14) {
                    Image(systemName: isDone ? "checkmark.circle.fill" : "gearshape.2.fill")
                        .font(.system(size: 48))
                        .foregroundStyle(isDone ? Desk.good : Desk.accentLight)

                    Text(runner.phaseTitle(lang: lang))
                        .font(.system(size: 18, weight: .semibold))
                        .multilineTextAlignment(.center)

                    ProgressView(value: runner.progress)
                        .tint(isDone ? Desk.good : Desk.accent)

                    if isDone {
                        Text(L10n.t("Account '\(username)@\(hostname)' is ready.",
                                    "账户 \(username)@\(hostname) 已配置完成。", lang: lang))
                            .font(.system(size: 14))
                            .foregroundStyle(Desk.dim)

                        Button(L10n.t("Open Terminal", "进入终端", lang: lang)) {
                            dismiss()
                            onFinishAndOpen()
                        }
                        .buttonStyle(DeskButtonStyle())
                    }
                }
                .padding(20)
                .deskCard(radius: 26)

                DisclosureGroup(
                    L10n.t("Live Console Output", "查看实时安装日志", lang: lang),
                    isExpanded: $showRawLog
                ) {
                    ScrollView {
                        Text(runner.log.isEmpty ? "…" : runner.log)
                            .font(.system(size: 11, design: .monospaced))
                            .foregroundStyle(Color(red: 0.85, green: 0.95, blue: 0.88))
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .padding(10)
                    }
                    .frame(height: 220)
                    .background(Color.black, in: RoundedRectangle(cornerRadius: 12))
                }
                .padding(14)
                .deskCard(radius: 20)
            }
            .padding(16)
            .deskColumn()
        }
        .background(Desk.page)
    }

    private var isDone: Bool {
        if case .done = runner.phase { return true }
        return false
    }
}
