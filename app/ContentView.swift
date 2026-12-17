import SwiftUI
import os

private let managerLogger = Logger(
    subsystem: "com.TapTurtle.ProxyAudio",
    category: "manager"
)

private enum DriverOperation: String {
    case install
    case update
    case uninstall

    var progressMessage: String {
        switch self {
        case .install: return "Installing driver…"
        case .update: return "Updating driver…"
        case .uninstall: return "Removing driver…"
        }
    }
}

struct ContentView: View {
    @State private var driverDetected = false
    @State private var installedDriverVersion: String?
    @State private var hasChecked = false
    @State private var processingOperation: DriverOperation?
    @State private var errorMessage: String?
    @State private var showUninstallConfirm = false

    private let halPath = "/Library/Audio/Plug-Ins/HAL/ProxyAudio.driver"

    private var isProcessing: Bool { processingOperation != nil }

    var body: some View {
        VStack(alignment: .leading, spacing: 20) {
            HStack(spacing: 12) {
                Image(nsImage: NSApp.applicationIconImage)
                    .resizable()
                    .scaledToFit()
                    .frame(width: 44, height: 44)
                    .clipShape(RoundedRectangle(cornerRadius: 10))

                VStack(alignment: .leading, spacing: 3) {
                    Text("Proxy Audio")
                        .font(.title2.bold())
                    Text("Virtual audio driver")
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                    Text("App version \(appVersion ?? "Unknown")")
                        .font(.caption)
                        .foregroundStyle(.tertiary)
                }
                Spacer(minLength: 0)
            }

            if !hasChecked || isProcessing {
                HStack(spacing: 10) {
                    ProgressView().controlSize(.small)
                    Text(processingOperation?.progressMessage ?? "Checking driver…")
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(14)
                .background(.quaternary.opacity(0.45), in: RoundedRectangle(cornerRadius: 12))
            } else {
                statusView
            }
        }
        .padding(24)
        .frame(width: 360)
        .task { refreshStatus() }
        .alert("Error", isPresented: showErrorBinding) {
            Button("OK") { errorMessage = nil }
        } message: {
            Text(errorMessage ?? "")
        }
        .alert("Uninstall Driver?", isPresented: $showUninstallConfirm) {
            Button("Cancel", role: .cancel) {}
            Button("Uninstall", role: .destructive) { performUninstall() }
        } message: {
            Text("This will remove the Proxy Audio driver and restart the audio system.")
        }
    }

    private var statusView: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack(spacing: 12) {
                Image(systemName: driverDetected ? "checkmark.circle.fill" : "minus.circle")
                    .font(.title2)
                    .foregroundStyle(driverDetected ? .green : .secondary)
                VStack(alignment: .leading, spacing: 3) {
                    Text(driverDetected ? "Driver installed" : "Driver not installed")
                        .font(.headline)
                    if let installedDriverVersion {
                        Text("Version \(installedDriverVersion)")
                            .font(.subheadline)
                            .foregroundStyle(.secondary)
                    }
                }
                Spacer(minLength: 0)
            }
            .padding(14)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(.quaternary.opacity(0.45), in: RoundedRectangle(cornerRadius: 12))

            if !driverDetected {
                Button("Install Driver") {
                    performInstall()
                }
                .controlSize(.large)
                .buttonStyle(.borderedProminent)
                .frame(maxWidth: .infinity)
                .disabled(isProcessing || appVersion == nil || bundledDriverURL == nil)
            } else if updateAvailable {
                Button("Update Driver") {
                    performInstall()
                }
                .controlSize(.large)
                .buttonStyle(.borderedProminent)
                .frame(maxWidth: .infinity)
                .disabled(isProcessing)
            } else {
                Label(versionStatusMessage, systemImage: versionStatusIcon)
                    .font(.subheadline)
                    .foregroundStyle(versionStatusColor)
                    .frame(maxWidth: .infinity, alignment: .center)
            }

            if driverDetected {
                Button("Uninstall Driver", role: .destructive) {
                    showUninstallConfirm = true
                }
                .frame(maxWidth: .infinity)
                .disabled(isProcessing)
            }
        }
    }

    private var showErrorBinding: Binding<Bool> {
        Binding(get: { errorMessage != nil }, set: { if !$0 { errorMessage = nil } })
    }

    private var updateAvailable: Bool {
        guard let appVersion,
              let installedDriverVersion,
              let comparison = compareVersions(appVersion, installedDriverVersion) else {
            return false
        }
        return comparison == .orderedDescending
    }

    private var versionStatusMessage: String {
        guard let installedDriverVersion else { return "Driver version unavailable" }
        guard let appVersion,
              let comparison = compareVersions(appVersion, installedDriverVersion) else {
            return "Could not compare driver versions"
        }
        if comparison == .orderedSame { return "Driver is up to date" }
        if comparison == .orderedAscending { return "Installed driver is newer than this app" }
        return "Update available: version \(appVersion)"
    }

    private var versionStatusIcon: String {
        updateAvailable ? "arrow.down.circle" : "checkmark.circle"
    }

    private var versionStatusColor: Color {
        updateAvailable ? .orange : .secondary
    }

    private var appVersion: String? {
        Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String
    }

    private var bundledDriverURL: URL? {
        guard let resourceURL = Bundle.main.resourceURL else { return nil }
        let driverURL = resourceURL.appendingPathComponent("ProxyAudio.driver", isDirectory: true)
        return FileManager.default.fileExists(atPath: driverURL.path) ? driverURL : nil
    }

    private func refreshStatus() {
        installedDriverVersion = installedProxyAudioDriverVersion(at: halPath)
        driverDetected = installedDriverVersion != nil
        hasChecked = true
        managerLogger.info(
            "Refreshed driver status: installed=\(self.driverDetected, privacy: .public), installedVersion=\(self.installedDriverVersion ?? "unknown", privacy: .public), appVersion=\(self.appVersion ?? "unknown", privacy: .public)"
        )
    }

    private func performInstall() {
        guard appVersion != nil else {
            errorMessage = "The app version could not be read. Rebuild the app before installing."
            return
        }
        guard let source = bundledDriverURL?.path else {
            errorMessage = "Driver bundle not found in app resources."
            return
        }
        let operation: DriverOperation = driverDetected ? .update : .install
        processingOperation = operation
        let cmds = [
            "/usr/bin/codesign --verify --strict \(shellQuote(source)) || { echo 'The bundled driver signature is invalid.'; exit 1; }",
            "(/usr/bin/codesign -dv --verbose=4 \(shellQuote(source)) 2>&1 | /usr/bin/grep -q '^Authority=') || { echo 'The bundled driver has no certificate-backed CMS signature. Renew the Apple Development certificate, rebuild the driver, and rebuild the app.'; exit 1; }",
            "rm -rf \(shellQuote(halPath)) || { echo 'Could not remove the existing driver bundle.'; exit 1; }",
            "cp -R \(shellQuote(source)) \(shellQuote(halPath)) || { echo 'Could not copy the driver into the system audio plug-ins folder.'; exit 1; }",
            "chown -R root:wheel \(shellQuote(halPath)) || { echo 'Could not set driver ownership.'; exit 1; }",
            "test -d \(shellQuote(halPath)) || { echo 'The driver bundle was not installed.'; exit 1; }"
        ].joined(separator: " && ")
        runPrivileged(cmds, operation: operation)
    }

    private func performUninstall() {
        processingOperation = .uninstall
        let cmds = [
            "rm -rf \(shellQuote(halPath)) || { echo 'Could not remove the driver bundle.'; exit 1; }",
            "test ! -e \(shellQuote(halPath)) || { echo 'The driver bundle is still present after removal.'; exit 1; }"
        ].joined(separator: " && ")
        runPrivileged(cmds, operation: .uninstall)
    }

    private func runPrivileged(_ command: String, operation: DriverOperation) {
        managerLogger.info("Starting privileged driver operation: \(operation.rawValue, privacy: .public)")
        DispatchQueue.global(qos: .userInitiated).async {
            let prompt = "Proxy Audio needs administrator access to \(operation.rawValue) the driver."
            var outputPointer: UnsafeMutablePointer<CChar>?
            let status = command.withCString { commandPointer in
                prompt.withCString { promptPointer in
                    proxyAudioRunPrivileged(commandPointer, promptPointer, &outputPointer)
                }
            }
            let output = outputPointer.map { String(cString: $0) } ?? ""
            if let outputPointer { free(outputPointer) }

            if status == 0 {
                if !output.isEmpty {
                    managerLogger.info("Privileged driver operation output: \(output, privacy: .public)")
                }
                managerLogger.info("Privileged driver operation completed: \(operation.rawValue, privacy: .public)")
            } else if status == 1 {
                managerLogger.info("Privileged driver operation canceled: \(operation.rawValue, privacy: .public)")
            } else {
                let message = output.isEmpty
                    ? "The privileged operation could not complete. Please try again."
                    : output
                managerLogger.error(
                    "Privileged driver operation failed: \(operation.rawValue, privacy: .public): \(message, privacy: .public)"
                )
                DispatchQueue.main.async { errorMessage = message }
            }

            DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) {
                processingOperation = nil
                refreshStatus()
            }
        }
    }

    // Quote one argument for the POSIX shell used by `do shell script`.
    private func shellQuote(_ argument: String) -> String {
        "'\(argument.replacingOccurrences(of: "'", with: "'\\''"))'"
    }
}

@_silgen_name("proxy_audio_run_privileged")
private func proxyAudioRunPrivileged(
    _ command: UnsafePointer<CChar>,
    _ prompt: UnsafePointer<CChar>,
    _ output: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>
) -> Int32

private func installedProxyAudioDriverVersion(at path: String) -> String? {
    let infoPlistURL = URL(fileURLWithPath: path, isDirectory: true)
        .appendingPathComponent("Contents/Info.plist")
    guard FileManager.default.fileExists(atPath: path),
          let infoPlistData = try? Data(contentsOf: infoPlistURL),
          let propertyList = try? PropertyListSerialization.propertyList(
              from: infoPlistData,
              options: [],
              format: nil
          ),
          let info = propertyList as? [String: Any],
          info["CFBundleIdentifier"] as? String == "com.TapTurtle.ProxyAudio",
          let version = info["CFBundleShortVersionString"] as? String,
          !version.isEmpty else {
        return nil
    }
    return version
}

private func compareVersions(_ lhs: String, _ rhs: String) -> ComparisonResult? {
    func components(_ version: String) -> [Int]? {
        let parts = version.split(separator: ".", omittingEmptySubsequences: false)
        guard !parts.isEmpty else { return nil }
        var values: [Int] = []
        for part in parts {
            guard let value = Int(part), value >= 0 else { return nil }
            values.append(value)
        }
        return values
    }

    guard let left = components(lhs), let right = components(rhs) else { return nil }
    for index in 0..<max(left.count, right.count) {
        let leftPart = index < left.count ? left[index] : 0
        let rightPart = index < right.count ? right[index] : 0
        if leftPart < rightPart { return .orderedAscending }
        if leftPart > rightPart { return .orderedDescending }
    }
    return .orderedSame
}
