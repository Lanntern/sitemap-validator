import Security
import Foundation

struct SmokeFailure: LocalizedError {
    let errorDescription: String?
    init(_ message: String) { errorDescription = message }
}

@main
struct MacSmoke {
    @MainActor
    static func main() async throws {
        let input = CommandLine.arguments
        let engine = URL(fileURLWithPath: input[1])
        let target = input[2]
        let root = URL(fileURLWithPath: input[3], isDirectory: true)
        let suite = "site-audit.fixture." + UUID().uuidString
        guard let defaults = UserDefaults(suiteName: suite) else { throw SmokeFailure("Cannot create isolated preferences") }
        defer { defaults.removePersistentDomain(forName: suite) }
        let workspace = Workspace(disk: ReportDisk(root: root), defaults: defaults, engineOverride: engine)
        await workspace.load()
        try check(workspace.records.isEmpty, "A new library should be empty")
        try check(try ScanTarget.parse("HTTPS://EXAMPLE.com:443").absoluteString == "https://example.com/",
                  "Address normalization")
        do {
            _ = try ScanTarget.parse("https://user@example.com")
            throw SmokeFailure("Unexpected credentialed URL")
        } catch AppError.invalidAddress {}
        var preset = ScanOptions()
        try check(preset.presetTitle == "Quick check", "Incorrect default preset")
        preset.applyPreset(.experiments)
        try check(preset.requiresBrowser && preset.experiments == true && preset.browserScenarios == true,
                  "Experiments must enable browser measurements")
        preset.applyPreset(.browser)
        try check(preset.presetTitle == "Browser checks" && preset.strictQuality == nil && preset.experiments == nil,
                  "Browser preset retained experimental checks")
        preset.browserScenarios = true
        preset.stagingJourneys = true
        preset.cruxFieldData = true
        preset.applyPreset(.quick)
        let quick = try preset.scanProfile()
        try check(!preset.requiresBrowser && quick["browser"] as? Bool == false &&
                  quick["crux"] == nil && quick["journeys"] == nil,
                  "Quick check must not start local or advanced browser checks")
        try check(preset.scopeSummary.contains("100") && preset.scopeSummary.hasSuffix("No browser checks."),
                  "Quick check scope must state the native budget and no browser")
        preset.applyPreset(.full)
        try check(preset.presetTitle == "Full audit" && preset.mode == .deep && preset.requiresBrowser &&
                  preset.scopeSummary.contains("3 URLs get browser checks"), "Full audit must budget strict checks")
        preset.limitPages = true
        preset.pageBudget = 17
        try check(preset.scopeSummary.contains("17 URLs"), "Explicit page budget must override full defaults")
        preset.applyPreset(.verify)
        do {
            _ = try preset.scanProfile()
            throw SmokeFailure("Targeted verification accepted no paths")
        } catch AppError.verifyPaths {}
        preset.changedRoutes = "/good\n/gone"
        let verify = try preset.scanProfile()
        try check(preset.presetTitle == "Verify a fix" && verify["verify_routes"] as? Bool == true,
                  "Verify a fix must explicitly narrow coverage to the supplied paths")
        preset.skipBrowserChecks()
        let fallback = try preset.scanProfile()
        try check(!preset.requiresBrowser && fallback["verify_routes"] as? Bool == true &&
                  fallback["changes"] as? String == "/good\n/gone" &&
                  preset.scopeSummary.hasSuffix("No browser checks."), "Browser fallback must preserve focused HTTP scope")
        var remote = ScanOptions()
        remote.pageSpeed = "both"
        try check((try remote.scanProfile()["pagespeed_pages"] as? Int) == 1,
                  "Bulk PageSpeed queries must be opt-in")
        remote.pageSpeedPages = 8
        try check((try remote.scanProfile()["pagespeed_pages"] as? Int) == 8, "PageSpeed limit was ignored")
        try check(AuditKeychain.Credential.pageSpeed.query[kSecAttrService as String] as? String !=
                  AuditKeychain.Credential.crux.query[kSecAttrService as String] as? String, "API keys must be separate")
        var robots = ScanOptions()
        robots.mode = .robots
        robots.browser = true
        robots.diagnostics = true
        try check((try robots.scanProfile()["kind"] as? String) == "robots",
                  "Mode-specific options must not leak")

        let legacyPreferences = try JSONEncoder().encode(remote)
        try check(try decodePreference(ScanOptions.self, from: legacyPreferences) == remote, "Legacy scan preferences were lost")
        let current = try encodePreference(remote)
        try check(try decodePreference(ScanOptions.self, from: current) == remote, "Scan preferences did not round-trip")

        var focused = ScanOptions()
        focused.changedRoutes = "/docs/"
        focused.focusedRule = "page.redirect"
        let focusedProfile = try focused.scanProfile()
        try check(focusedProfile["changes"] as? String == "/docs/" &&
                  focusedProfile["focused_rule"] as? String == "page.redirect", "Retest did not narrow the page sample")
        let fixtures = root.appendingPathComponent("TestingBrowsers", isDirectory: true)
        func fakeBrowser(_ name: String, identifier: String) throws -> (URL, URL) {
            let app = fixtures.appendingPathComponent(name + ".app", isDirectory: true)
            let contents = app.appendingPathComponent("Contents", isDirectory: true)
            let binaries = contents.appendingPathComponent("MacOS", isDirectory: true)
            try FileManager.default.createDirectory(at: binaries, withIntermediateDirectories: true)
            let info: [String: String] = ["CFBundleIdentifier": identifier, "CFBundleExecutable": name,
                                         "CFBundlePackageType": "APPL"]
            let plist = try PropertyListSerialization.data(fromPropertyList: info, format: .xml, options: 0)
            try plist.write(to: contents.appendingPathComponent("Info.plist"))
            let executable = binaries.appendingPathComponent(name)
            try Data("#!/bin/sh\nexit 0\n".utf8).write(to: executable)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: executable.path)
            return (app, executable)
        }
        let (ordinaryApp, ordinary) = try fakeBrowser("Google Chrome", identifier: "com.google.Chrome")
        let (testApp, browser) = try fakeBrowser("Google Chrome for Testing", identifier: "com.google.chrome.for.testing")
        try check(Workspace.testingBrowserExecutable(at: ordinaryApp) == nil &&
                  Workspace.testingBrowserExecutable(at: ordinary) == nil, "Ordinary Chrome was accepted")
        let browserPath = browser.resolvingSymlinksInPath().path
        try check(Workspace.testingBrowserExecutable(at: testApp)?.path == browserPath &&
                  Workspace.testingBrowserExecutable(at: browser)?.path == browserPath, "Chrome for Testing was rejected")
        let shell = fixtures.appendingPathComponent("chrome-headless-shell")
        try FileManager.default.copyItem(at: browser, to: shell)
        try check(Workspace.testingBrowserExecutable(at: shell)?.path == shell.resolvingSymlinksInPath().path,
                  "Standalone testing binary was rejected")
        defaults.set(ordinary.path, forKey: "BrowserPath")
        try check(workspace.configuredBrowser() == nil, "A previously saved ordinary browser was launched")
        let (safariApp, _) = try fakeBrowser("Safari", identifier: "com.apple.Safari")
        let detected = workspace.installedBrowsers { identifier in
            switch identifier {
            case "com.google.Chrome": [ordinaryApp]
            case "com.apple.Safari": [safariApp]
            default: []
            }
        }
        try check(detected.contains { $0.id == "com.google.Chrome" && $0.executable != nil },
                  "Installed Chrome was missing from the picker")
        try check(detected.contains { $0.id == "com.apple.Safari" && $0.executable == nil },
                  "Safari was not displayed as unsupported")
        try check(!workspace.selectBrowser(ordinary), "Regular Chrome was selected without explicit opt-in")
        try check(workspace.selectBrowser(ordinaryApp, allowPersonal: true), "Regular Chrome could not be selected")
        try check(workspace.configuredBrowser()?.path == ordinary.resolvingSymlinksInPath().path &&
                  workspace.usesPersonalBrowser, "The explicit Chrome selection was not respected")
        do {
            try await workspace.testBrowser()
            throw SmokeFailure("An executable without a DevTools connection passed the browser test")
        } catch AppError.processFailed(let detail) {
            try check(!detail.isEmpty, "Missing browser-test diagnostic")
        }
        let reopenedBrowser = Workspace(disk: ReportDisk(root: root), defaults: defaults, engineOverride: engine)
        try check(reopenedBrowser.configuredBrowser()?.path == ordinary.resolvingSymlinksInPath().path,
                  "The explicit Chrome selection was not persisted")
        try check(workspace.selectBrowser(nil) && !workspace.usesPersonalBrowser, "Automatic mode retained an opt-in")
        try FileManager.default.removeItem(at: fixtures)
        defaults.removeObject(forKey: "BrowserPath")

        workspace.options.pageBudget = 57
        workspace.savePreset("  Review  ")
        try check(!workspace.canSavePreset("review") && !workspace.canSavePreset(" "), "Invalid preset name")
        workspace.address = target
        workspace.saveSite(name: "Fixture")
        try check(workspace.sites.count == 1, "Saved site did not persist")
        try check(workspace.canRunSelectedScan, "A valid composer URL did not enable the primary action")
        workspace.runSelectedScan()
        try check(workspace.phase.canCancel && !workspace.canRunSelectedScan,
                  "Primary action did not switch from Run scan to Cancel")
        try await finish(workspace)
        try check(workspace.records.count == 1, "First scan did not publish")
        let iconKey = ReportArchive.siteKey(target)
        let iconDeadline = ContinuousClock.now + .seconds(4)
        while workspace.favicons.images[iconKey] == nil && ContinuousClock.now < iconDeadline {
            try await Task.sleep(for: .milliseconds(25))
        }
        try check(workspace.favicons.images[iconKey] != nil, "The site-declared favicon was not loaded")
        let site = workspace.sites[0]
        workspace.selection = .site(site.id)
        try check(workspace.selectedReport?.id == workspace.records[0].id, "Saved site did not show latest scan")
        try check(workspace.canRunSelectedScan, "Primary action did not follow the saved site")
        let past = Date(timeIntervalSinceNow: -9 * 86400)
        workspace.setSchedule(.weekly, for: site, now: past)
        let now = Date()
        workspace.runDueScan(now: now)
        workspace.runDueScan(now: now)
        try await finish(workspace)
        try check(workspace.records.count == 2, "Due schedule was missed or ran more than once")
        try check(workspace.selection == .site(site.id), "Scheduled scan changed the sidebar selection")
        try check(workspace.sites[0].schedule.map { $0.nextRun > now && $0.frequency == .weekly } == true,
                  "Weekly schedule did not advance")
        try check(workspace.sites[0].schedule?.lastAttempt == now, "Scheduled attempt missing")
        let recent = workspace.records[0]
        try check((workspace.sites[0].schedule?.lastComplete != nil) == recent.snapshot.coverageComplete,
                  "Scheduled completion disagrees with coverage")
        workspace.selection = .history(recent.siteKey)
        try check(workspace.selectedReport?.id == recent.id, "History site did not show latest scan")
        guard let old = workspace.previous(for: recent).first else { throw SmokeFailure("Previous scan missing") }
        await workspace.display(recent)
        guard let changes = workspace.comparison, changes.previousID == old.id else {
            throw SmokeFailure("Repeat scan did not open on its prior compatible baseline")
        }
        try check(workspace.visibleHTML(recent) == changes.html, "Share or preview would open the un-compared report")
        let changesHTML = try String(contentsOf: changes.html, encoding: .utf8)
        try check(changesHTML.contains("<h2 id=changes>Changes</h2>") &&
                  (changesHTML.contains("<p>No changes.") || changesHTML.contains("<p>No new or worsened findings.</p>")),
                  "Repeat scan did not show a clean baseline summary")
        workspace.removeComparison()
        try check(workspace.visibleHTML(recent) == workspace.availableHTML(recent),
                  "Share or preview did not restore the single-scan view")
        workspace.compare(recent, with: old)
        try await finish(workspace)
        try check(workspace.comparison.map { FileManager.default.fileExists(atPath: $0.html.path) } == true,
                  "Comparison report did not render")
        workspace.prepareExport(.csv, record: recent)
        try await finish(workspace)
        guard let csv = workspace.exportCandidate else { throw SmokeFailure("CSV path missing") }
        let contents = try String(contentsOf: csv, encoding: .utf8)
        try check(contents.hasPrefix("severity,code,url"), "CSV failed")
        workspace.finishExport()
        workspace.updateNote(recent, note: "Saved observation")
        let portable = root.appendingPathComponent("roundtrip.siteaudit")
        try workspace.disk.restore(old, to: portable)
        workspace.importReport(portable)
        try await finish(workspace)
        try check(workspace.records.count == 3, "Imported report did not publish")
        let imported = workspace.records[0]
        let roundtrip = root.appendingPathComponent("restored.json")
        try workspace.disk.restore(imported, to: roundtrip)
        try check(try Data(contentsOf: portable) == Data(contentsOf: roundtrip), "Archive changed the report bytes")
        let oldIndex = try ReportArchive.open(old.directory)
        let importedIndex = try ReportArchive.open(imported.directory)
        try check(oldIndex.chunks == importedIndex.chunks, "Identical scans have different chunk indexes")
        let shared = oldIndex.chunks[0]
        let oldChunk = old.directory.appendingPathComponent("chunks-v2/" + shared)
        let importedChunk = imported.directory.appendingPathComponent("chunks-v2/" + shared)
        let oldAttrs = try FileManager.default.attributesOfItem(atPath: oldChunk.path)
        let importedAttrs = try FileManager.default.attributesOfItem(atPath: importedChunk.path)
        try check(oldAttrs[.systemFileNumber] as? NSNumber == importedAttrs[.systemFileNumber] as? NSNumber,
                  "Identical content should share one inode")
        try FileManager.default.removeItem(at: old.directory)
        let remaining = root.appendingPathComponent("remaining.json")
        try workspace.disk.restore(imported, to: remaining)
        try check(try Data(contentsOf: remaining) == Data(contentsOf: portable), "Removing an older scan broke history")

        let legacy = ReportMetadata(id: UUID(), created: Date(timeIntervalSince1970: 0), title: "Legacy",
                                    options: nil, note: "Preserved")
        let folder = workspace.disk.history.appendingPathComponent(legacy.id.uuidString)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false)
        try workspace.disk.write(legacy, to: folder)
        try FileManager.default.copyItem(at: portable, to: folder.appendingPathComponent("report.json"))

        workspace.address = target + "slow.xml"
        workspace.startComposedScan()
        let deadline = ContinuousClock.now + .seconds(3)
        while workspace.progress.stage != "sitemaps" && ContinuousClock.now < deadline {
            try await Task.sleep(for: .milliseconds(25))
        }
        try check(workspace.progress.stage == "sitemaps" && workspace.progress.item?.hasSuffix("slow.xml") == true,
                  "A slow fetch did not report the stage and URL before it finished")
        await workspace.cancelAndWait()
        try check(workspace.records.count == 3, "A cancelled scan was published")
        try check(!workspace.phase.isBusy, "Cancelled scan did not release its state")

        let reopened = Workspace(disk: ReportDisk(root: root), defaults: defaults, engineOverride: engine)
        await reopened.load()
        reopened.newScan()
        try check(reopened.options.pageBudget == 57 && reopened.presets["Review"] == reopened.options,
                  "Manual scan preferences or named preset lost")
        reopened.deletePreset("Review")
        try check(reopened.presets.isEmpty && reopened.options.pageBudget == 57, "Deleting a preset changed settings")
        try check(reopened.records.count == 3 && reopened.sites.count == 1, "History or saved site not restored")
        try check(reopened.sites[0].schedule == workspace.sites[0].schedule, "Schedule was not persisted")
        try check(reopened.records.first(where: { $0.id == recent.id })?.metadata.note == "Saved observation",
                  "Report note was not restored")
        guard let migrated = reopened.records.first(where: { $0.id == legacy.id }) else {
            throw SmokeFailure("Legacy report was lost")
        }
        try check(migrated.metadata.note == "Preserved", "Legacy migration lost metadata")
        let migratedJSON = root.appendingPathComponent("migrated.json")
        try reopened.disk.restore(migrated, to: migratedJSON)
        try check(try Data(contentsOf: migratedJSON) == Data(contentsOf: portable), "Legacy migration lost report content")

        reopened.selection = .report(imported.id)
        await reopened.display(imported)
        try check(reopened.availableHTML(imported) != nil, "Reopened report did not render from archived data")
        print("macOS progress, scheduled scan, latest report, cancellation, comparison, archive and export passed")
    }

    private static func check(_ condition: Bool, _ message: String) throws {
        if !condition { throw SmokeFailure(message) }
    }

    @MainActor
    private static func finish(_ workspace: Workspace) async throws {
        let clock = ContinuousClock()
        let deadline = clock.now + .seconds(25)
        while workspace.phase.isBusy && clock.now < deadline {
            try await Task.sleep(for: .milliseconds(25))
        }
        try check(!workspace.phase.isBusy, "The operation did not finish")
        if let message = workspace.issue { throw SmokeFailure(message) }
    }
}
