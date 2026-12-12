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
    @Published var automaticallyInstall = false {
        didSet {
            #if canImport(Sparkle)
            sparkle?.updater.automaticallyDownloadsUpdates = automaticallyInstall
            #endif
        }
    }

    #if canImport(Sparkle)
    private let sparkle: SPUStandardUpdaterController?
    #endif

    init() {
        #if canImport(Sparkle)
        if Bundle.main.object(forInfoDictionaryKey: "SUFeedURL") is String,
           Bundle.main.object(forInfoDictionaryKey: "SUPublicEDKey") is String {
            sparkle = SPUStandardUpdaterController(startingUpdater: true, updaterDelegate: nil, userDriverDelegate: nil)
            automaticallyInstall = sparkle?.updater.automaticallyDownloadsUpdates ?? false
        } else {
            sparkle = nil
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
            sparkle.checkForUpdates(nil)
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
