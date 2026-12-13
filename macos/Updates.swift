import AppKit
import Combine
import Foundation

#if canImport(Sparkle)
import Sparkle
#endif

@MainActor
final class AppUpdates: ObservableObject {
    private static let releases = URL(string: "https://github.com/Lanntern/sitemap-validator/releases/latest")!
    private static let api = URL(string: "https://api.github.com/repos/Lanntern/sitemap-validator/releases/latest")!
    @Published private(set) var version: String?
    @Published private(set) var checking = false
    @Published var message: String?
    @Published private(set) var progress: String?
    @Published private(set) var cancel: (() -> Void)?
    var busy: (() -> Bool)?
    var holdForRelaunch: ((Bool) -> Void)?

    fileprivate func setProgress(_ text: String, cancel: (() -> Void)? = nil) {
        checking = true
        progress = text
        self.cancel = cancel
    }

    private var completionID = UUID()

    fileprivate func finishCheck(_ text: String? = nil) {
        holdForRelaunch?(false)
        completionID = UUID()
        let token = completionID
        checking = false
        cancel = nil
        progress = text
        if let text {
            Task {
                try? await Task.sleep(for: .seconds(4))
                if completionID == token && !checking && progress == text { progress = nil }
            }
        }
    }

    @Published var automaticallyInstall = false {
        didSet {
            #if canImport(Sparkle)
            sparkle?.automaticallyDownloadsUpdates = automaticallyInstall
            #endif
        }
    }

    #if canImport(Sparkle)
    private var sparkle: SPUUpdater?
    private let driver = UpdateDriver()
    #endif

    init() {
        #if canImport(Sparkle)
        if Bundle.main.object(forInfoDictionaryKey: "SUFeedURL") is String,
           Bundle.main.object(forInfoDictionaryKey: "SUPublicEDKey") is String {
            driver.owner = self
            let updater = SPUUpdater(hostBundle: .main, applicationBundle: .main, userDriver: driver, delegate: nil)
            do {
                try updater.start()
                sparkle = updater
                automaticallyInstall = updater.automaticallyDownloadsUpdates
            } catch {
                message = error.localizedDescription
            }
        }
        #endif
    }

    var hasSignedChannel: Bool {
        #if canImport(Sparkle)
        sparkle != nil
        #else
        false
        #endif
    }

    func scheduledChecks() async {
        guard !hasSignedChannel else { return }
        while !Task.isCancelled {
            await checkRelease(interactive: false)
            do { try await Task.sleep(for: .seconds(86_400)) }
            catch { return }
        }
    }

    func checkNow() {
        #if canImport(Sparkle)
        if let sparkle {
            guard !checking, sparkle.canCheckForUpdates else { return }
            sparkle.checkForUpdates()
            return
        }
        #endif
        Task { await checkRelease(interactive: true) }
    }

    func openReleases() { NSWorkspace.shared.open(Self.releases) }

    private struct Release: Decodable {
        let tag_name: String
        let draft: Bool
        let prerelease: Bool
        let assets: [Asset]
        struct Asset: Decodable { let name: String }
    }

    private func checkRelease(interactive: Bool) async {
        guard !checking else { return }
        checking = true
        defer { checking = false }
        do {
            var request = URLRequest(url: Self.api, timeoutInterval: 12)
            request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
            let (data, response) = try await URLSession.shared.data(for: request)
            guard (response as? HTTPURLResponse)?.statusCode == 200 else {
                if interactive { message = "Couldn’t check GitHub for updates." }
                return
            }
            let release = try JSONDecoder().decode(Release.self, from: data)
            let current = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
            #if arch(arm64)
            let archive = "Site-Audit-macOS-arm64.zip"
            #else
            let archive = "Site-Audit-macOS-x86_64.zip"
            #endif
            if !release.draft, !release.prerelease,
               release.tag_name.range(of: #"^v[0-9]+\.[0-9]+\.[0-9]+$"#, options: .regularExpression) != nil,
               release.assets.contains(where: { $0.name == archive }) {
                let latest = String(release.tag_name.dropFirst())
                version = latest.compare(current, options: .numeric) == .orderedDescending ? latest : nil
            }
            if interactive && version == nil { message = "You’re up to date." }
        } catch is CancellationError {
        } catch {
            if interactive { message = "Couldn’t check GitHub for updates." }
        }
    }
}

#if canImport(Sparkle)
// Only explicit checks opt into an unattended install. Sparkle retains control
// of scheduled checks, informational releases, signatures and authorization.
@MainActor
private final class UpdateDriver: NSObject, SPUUserDriver {
    private let standard = SPUStandardUserDriver(hostBundle: .main, delegate: nil)
    weak var owner: AppUpdates?
    private var manual = false
    private var generation = 0

    func show(_ request: SPUUpdatePermissionRequest) async -> SUUpdatePermissionResponse {
        await standard.show(request)
    }

    func showUserInitiatedUpdateCheck(cancellation: @escaping () -> Void) {
        manual = true
        owner?.setProgress("Checking for updates…", cancel: cancellation)
    }

    private func ready() async -> SPUUserUpdateChoice {
        let session = generation
        while owner?.busy?() == true {
            owner?.setProgress("Waiting for the current task to finish…")
            do { try await Task.sleep(for: .milliseconds(300)) } catch { return .dismiss }
            guard generation == session else { return .dismiss }
        }
        guard let owner, manual else { return .dismiss }
        owner.holdForRelaunch?(true)
        owner.setProgress("Restarting Site Audit…")
        return .install
    }

    func showUpdateFound(with item: SUAppcastItem, state: SPUUserUpdateState) async -> SPUUserUpdateChoice {
        manual = state.userInitiated && !item.isInformationOnlyUpdate
        guard manual else {
            owner?.finishCheck()
            return await standard.showUpdateFound(with: item, state: state)
        }
        if state.stage == .installing { return await ready() }
        owner?.setProgress("Preparing update…")
        return .install
    }

    func showUpdateReleaseNotes(with data: SPUDownloadData) {
        if !manual { standard.showUpdateReleaseNotes(with: data) }
    }
    func showUpdateReleaseNotesFailedToDownloadWithError(_ error: Error) {
        if !manual { standard.showUpdateReleaseNotesFailedToDownloadWithError(error) }
    }
    func showUpdateNotFoundWithError(_ error: Error) async {
        if manual { owner?.finishCheck("You’re up to date.") }
        else { await standard.showUpdateNotFoundWithError(error) }
    }
    func showUpdaterError(_ error: Error) async {
        if manual { owner?.finishCheck(); owner?.message = error.localizedDescription }
        else { await standard.showUpdaterError(error) }
    }
    func showDownloadInitiated(cancellation: @escaping () -> Void) {
        if manual { owner?.setProgress("Downloading update…", cancel: cancellation) }
        else { standard.showDownloadInitiated(cancellation: cancellation) }
    }
    func showDownloadDidReceiveExpectedContentLength(_ length: UInt64) {
        if !manual { standard.showDownloadDidReceiveExpectedContentLength(length) }
    }
    func showDownloadDidReceiveData(ofLength length: UInt64) {
        if !manual { standard.showDownloadDidReceiveData(ofLength: length) }
    }
    func showDownloadDidStartExtractingUpdate() {
        if manual { owner?.setProgress("Extracting update…") }
        else { standard.showDownloadDidStartExtractingUpdate() }
    }
    func showExtractionReceivedProgress(_ progress: Double) {
        if !manual { standard.showExtractionReceivedProgress(progress) }
    }
    func showReadyToInstallAndRelaunch() async -> SPUUserUpdateChoice {
        if manual { return await ready() }
        return await standard.showReadyToInstallAndRelaunch()
    }
    func showInstallingUpdate(withApplicationTerminated terminated: Bool, retryTerminatingApplication retry: @escaping () -> Void) {
        if !manual { standard.showInstallingUpdate(withApplicationTerminated: terminated, retryTerminatingApplication: retry) }
        else if !terminated { owner?.setProgress("Restarting Site Audit…") }
    }
    func showUpdateInstalledAndRelaunched(_ relaunched: Bool) async {
        if !manual { await standard.showUpdateInstalledAndRelaunched(relaunched) }
    }
    func dismissUpdateInstallation() {
        generation += 1
        if !manual { standard.dismissUpdateInstallation() }
        if owner?.checking == true { owner?.finishCheck() }
        manual = false
    }
}
#endif
