import AppKit
import Combine
import Foundation
import Darwin
import UserNotifications

struct ReportDisk: Sendable {
    let root: URL
    let archiveEngine: URL
    var history: URL { root.appendingPathComponent("Reports", isDirectory: true) }
    var staging: URL { root.appendingPathComponent("Work", isDirectory: true) }
    var cache: URL { root.appendingPathComponent("HTTP Cache", isDirectory: true) }

    init(root: URL? = nil, archiveEngine: URL? = nil) {
        self.archiveEngine = archiveEngine ?? ReportArchive.bundledEngine
        self.root = root ?? URL.applicationSupportDirectory.appendingPathComponent("Site Audit", isDirectory: true)
    }

    func prepare() throws {
        for directory in [root, history, staging, cache] {
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        }
    }

    func createWork() throws -> URL {
        try prepare()
        let directory = staging.appendingPathComponent(UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
        return directory
    }

    func createTemporaryWork() throws -> URL {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("site-audit-view-" + UUID().uuidString, isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
        return directory
    }

    func load() throws -> [ReportRecord] {
        try prepare()
        let folders = try FileManager.default.contentsOfDirectory(
            at: history, includingPropertiesForKeys: [.isDirectoryKey, .isSymbolicLinkKey], options: [.skipsHiddenFiles]
        )
        var bySite: [String: [URL]] = [:]
        var records: [ReportRecord] = []
        for folder in folders.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }) {
            guard let attributes = try? folder.resourceValues(forKeys: [.isDirectoryKey, .isSymbolicLinkKey]),
                  attributes.isDirectory == true, attributes.isSymbolicLink != true
            else { continue }
            let metadataPath = folder.appendingPathComponent("scan.json")
            guard let bytes = try? Data(contentsOf: metadataPath),
                  let metadata = try? JSONDecoder().decode(ReportMetadata.self, from: bytes),
                  folder.lastPathComponent == metadata.id.uuidString else { continue }
            let archive = try? ReportArchive.open(folder)
            let json = folder.appendingPathComponent("report.json")
            guard let snapshot = archive?.snapshot ?? (try? ReportSnapshot.read(from: json)) else { continue }
            let record = ReportRecord(metadata: metadata, snapshot: snapshot, directory: folder)
            if archive == nil {
                do {
                    try ReportArchive.seal(snapshot: snapshot, in: folder, reusing: bySite[record.siteKey, default: []],
                                           engine: archiveEngine)
                } catch {
                    records.append(record)
                    continue
                }
            }
            bySite[record.siteKey, default: []].append(folder)
            try? FileManager.default.removeItem(at: json)
            try? FileManager.default.removeItem(at: folder.appendingPathComponent("report.html"))
            records.append(record)
        }
        return records.sorted(by: ReportDisk.newestFirst)
    }

    func restore(_ record: ReportRecord, to file: URL) throws {
        if FileManager.default.fileExists(atPath: record.directory.appendingPathComponent("archive.json").path) {
            try ReportArchive.restore(from: record.directory, to: file, engine: archiveEngine)
        } else {
            try FileManager.default.copyItem(at: record.directory.appendingPathComponent("report.json"), to: file)
        }
    }

    static func newestFirst(_ a: ReportRecord, _ b: ReportRecord) -> Bool {
        if a.metadata.created == b.metadata.created { return a.id.uuidString > b.id.uuidString }
        return a.metadata.created > b.metadata.created
    }

    func write(_ metadata: ReportMetadata, to directory: URL) throws {
        let data = try JSONEncoder().encode(metadata)
        try data.write(to: directory.appendingPathComponent("scan.json"), options: .atomic)
    }

    func publish(_ stage: URL, metadata: ReportMetadata, snapshot: ReportSnapshot) throws -> ReportRecord {
        let destination = history.appendingPathComponent(metadata.id.uuidString, isDirectory: true)
        try FileManager.default.moveItem(at: stage, to: destination)
        return ReportRecord(metadata: metadata, snapshot: snapshot, directory: destination)
    }
}

@MainActor
final class Engine {
    private var child: Process?
    var executableOverride: URL?

    func run(_ arguments: [String], in directory: URL, findingsAreSuccess: Bool,
             searchConsoleToken: String? = nil, cruxKey: String? = nil, pageSpeedKey: String? = nil, usesPageSpeed: Bool = false,
             progress: ((ScanProgress) -> Void)? = nil) async throws {
        try Task.checkCancellation()
        guard child == nil else { throw AppError.launchFailed }
        let bundled = Bundle.main.bundleURL.appendingPathComponent("Contents/Helpers/site-audit")
        let actorExecutable = executableOverride ?? bundled
        guard FileManager.default.isExecutableFile(atPath: actorExecutable.path) else { throw AppError.engineMissing }
        let log = directory.appendingPathComponent("execution.log")
        guard FileManager.default.createFile(atPath: log.path, contents: nil) else { throw AppError.launchFailed }
        let output = try FileHandle(forWritingTo: log)
        defer { try? output.close() }

        let process = Process()
        process.executableURL = actorExecutable
        process.currentDirectoryURL = directory
        process.arguments = arguments
        var environment = ProcessInfo.processInfo.environment
        environment["SITE_AUDIT_GSC_TOKEN"] = searchConsoleToken
        environment["SITE_AUDIT_CRUX_KEY"] = cruxKey
        if let pageSpeedKey { environment["SITE_AUDIT_PAGESPEED_KEY"] = pageSpeedKey }
        if !usesPageSpeed { environment.removeValue(forKey: "SITE_AUDIT_PAGESPEED_KEY") }
        environment["SITE_AUDIT_MAC_SYSTEM_CA"] = "1"
        process.environment = environment
        process.standardOutput = FileHandle.nullDevice
        process.standardError = output
        process.standardInput = FileHandle.nullDevice
        child = process
        defer { child = nil }

        let observer: Task<Void, Never>? = progress.map { update in
            Task { @MainActor in
                guard let input = try? FileHandle(forReadingFrom: log) else { return }
                defer { try? input.close() }
                var reader = ScanEventReader()
                while !Task.isCancelled {
                    if let event = reader.latest(from: input) { update(event) }
                    do { try await Task.sleep(for: .milliseconds(150)) }
                    catch { break }
                }
            }
        }
        defer { observer?.cancel() }

        let status: Int32 = try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                process.terminationHandler = { finished in
                    continuation.resume(returning: finished.terminationStatus)
                }
                do {
                    try Task.checkCancellation()
                    try process.run()
                } catch {
                    process.terminationHandler = nil
                    continuation.resume(throwing: error)
                }
            }
        } onCancel: { [weak self, weak process] in
            Task { @MainActor in
                if let process, self?.child === process { self?.stop() }
            }
        }
        try Task.checkCancellation()
        if status != 0 && !(findingsAreSuccess && (status == 1 || status == 3)) {
            let input = try? FileHandle(forReadingFrom: log)
            defer { try? input?.close() }
            if let end = try? input?.seekToEnd() {
                try? input?.seek(toOffset: end > 8192 ? end - 8192 : 0)
            }
            let tail = (try? input?.read(upToCount: 8192)) ?? Data()
            let lines = String(decoding: tail, as: UTF8.self).split(whereSeparator: \.isNewline)
            for line in lines.reversed() where line.hasPrefix("{") {
                if let event = try? JSONDecoder().decode(ScanProgress.self, from: Data(line.utf8)),
                   let failure = event.error {
                    throw AppError.processFailed(failure.detail + "\n" + failure.remedy)
                }
            }
            if arguments.first == "browser-test", let reason = lines.first {
                throw AppError.processFailed(String(reason))
            }
            let detail = lines.last(where: { !$0.hasPrefix("{") }).map(String.init)
            throw AppError.processFailed(detail ?? "The audit engine exited with status \(status).")
        }
    }

    func stop() {
        guard let child, child.isRunning else { return }
        child.terminate()
        Task { @MainActor [weak self, weak child] in
            try? await Task.sleep(for: .seconds(2))
            if let child, self?.child === child, child.isRunning {
                _ = Darwin.kill(child.processIdentifier, SIGKILL)
            }
        }
    }
}

@MainActor
final class Workspace: ObservableObject {
    enum Kind { case scan, compare, importing, export
        var activity: String {
            switch self {
            case .scan: "Scanning"
            case .compare: "Comparing reports"
            case .importing: "Importing report"
            case .export: "Preparing export"
            }
        }
    }
    struct Job {
        let started: Date
        let id: UUID
        let kind: Kind
        let task: Task<Void, Never>
    }
    enum Phase {
        case ready, busy(Job), stopping(Job)
        var isBusy: Bool { if case .ready = self { false } else { true } }
        var activity: String? {
            switch self {
            case .ready: nil
            case let .busy(job): job.kind.activity
            case .stopping: "Cancelling"
            }
        }
        var started: Date? {
            switch self {
            case .ready: nil
            case let .busy(job), let .stopping(job): job.started
            }
        }
        var isScan: Bool {
            if case let .busy(job) = self { return job.kind == .scan }
            return false
        }
        var canCancel: Bool { if case .busy = self { true } else { false } }
    }
    struct Comparison {
        let currentID: UUID
        let previousID: UUID
        let html: URL
    }

    @Published var selection: SidebarSelection? = .compose
    @Published var address = ""
    @Published var restartingForUpdate = false
    @Published var options = ScanOptions()
    @Published private(set) var presets: [String: ScanOptions] = [:]
    @Published var search = ""
    struct BrowserFallback {
        let target: String
        let options: ScanOptions
        let title: String?
    }
    @Published var issue: String?
    @Published var browserFallback: BrowserFallback?
    @Published private(set) var phase: Phase = .ready
    @Published private(set) var progress = ScanProgress(stage: "preparing")
    @Published private(set) var lastProgress = Date()
    @Published private(set) var scanTarget: URL?
    private(set) var estimateSeconds: Int?
    @Published private(set) var completedInBackground: UUID?
    let favicons: FaviconStore
    @Published private(set) var records: [ReportRecord] = []
    @Published private(set) var sites: [SavedSite] = []
    @Published private(set) var scheduledNotificationDenied = false
    @Published private(set) var loaded = false
    private var loading = false
    @Published private(set) var comparison: Comparison?
    @Published var previewURL: URL?
    @Published var exportCandidate: URL?
    @Published var exportFormat: ReportFormat = .siteaudit
    @Published var exportName = "Site Audit Report"
    let disk: ReportDisk
    private let engine = Engine()
    private let defaults: UserDefaults
    private var comparisonWork: [URL] = []
    private var dismissedAutomaticComparison = Set<UUID>()
    private var exportWork: URL?

    init(disk: ReportDisk = ReportDisk(), defaults: UserDefaults = .standard, engineOverride: URL? = nil) {
        self.disk = engineOverride.map { ReportDisk(root: disk.root, archiveEngine: $0) } ?? disk
        self.favicons = FaviconStore(root: disk.root.appendingPathComponent("Favicons"))
        self.defaults = defaults
        engine.executableOverride = engineOverride
        if let data = defaults.data(forKey: "SavedSites"),
           let sites = try? decodePreference([SavedSite].self, from: data) {
            self.sites = sites
        }
        if let data = defaults.data(forKey: "ScanPresets"),
           let saved = try? decodePreference([String: ScanOptions].self, from: data) {
            presets = saved
        }
        options = lastOptions
    }

    var selectedReport: ReportRecord? {
        switch selection {
        case let .report(id): records.first { $0.id == id }
        case let .history(origin): records.first { $0.siteKey == origin }
        case .site: selectedSite.flatMap { site in
            records.first { sameTarget($0, site.target) }
        }
        default: nil
        }
    }

    var selectedSite: SavedSite? {
        guard case let .site(id) = selection else { return nil }
        return sites.first { $0.id == id }
    }

    private func sameTarget(_ record: ReportRecord, _ target: URL) -> Bool {
        record.snapshot.target == target.absoluteString || (try? ScanTarget.parse(record.snapshot.target)) == target
    }

    func savedSite(for report: ReportRecord) -> SavedSite? {
        sites.first { sameTarget(report, $0.target) }
    }

    var filteredRecords: [ReportRecord] {
        guard !search.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return records }
        return records.filter {
            $0.title.localizedStandardContains(search) ||
            $0.snapshot.target.localizedStandardContains(search) ||
            ($0.metadata.note?.localizedStandardContains(search) ?? false)
        }
    }

    var filteredSites: [SavedSite] {
        guard !search.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return sites }
        return sites.filter { $0.name.localizedStandardContains(search) || $0.target.absoluteString.localizedStandardContains(search) }
    }

    var defaultOptions: ScanOptions {
        if let data = defaults.data(forKey: "DefaultOptions"),
           let value = try? JSONDecoder().decode(ScanOptions.self, from: data) { return value }
        return ScanOptions()
    }

    var lastOptions: ScanOptions {
        if let data = defaults.data(forKey: "LastScanOptions"),
           let saved = try? decodePreference(ScanOptions.self, from: data) { return saved }
        return defaultOptions
    }

    func canSavePreset(_ raw: String) -> Bool {
        let name = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        let used = Array(presets.keys) + ["Scan Defaults", "Last Scan", "Custom"]
        return !name.isEmpty && name.count <= 64 &&
            !used.contains { $0.localizedCaseInsensitiveCompare(name) == .orderedSame }
    }

    func savePreset(_ raw: String) {
        guard canSavePreset(raw) else { return }
        presets[raw.trimmingCharacters(in: .whitespacesAndNewlines)] = options
        persistPresets()
    }

    func deletePreset(_ name: String) {
        presets.removeValue(forKey: name)
        persistPresets()
    }

    private func persistPresets() {
        if let data = try? encodePreference(presets) {
            defaults.set(data, forKey: "ScanPresets")
        }
    }

    func setDefaultOptions(_ value: ScanOptions) {
        if let encoded = try? JSONEncoder().encode(value) {
            defaults.set(encoded, forKey: "DefaultOptions")
        }
    }

    func load() async {
        guard !loaded, !loading else { return }
        loading = true
        defer { loaded = true; loading = false }
        let disk = self.disk
        do {
            let items = try await Task.detached { try disk.load() }.value
            records = items
        } catch { issue = error.localizedDescription }
    }

    func newScan(address: String = "") {
        self.address = address
        options = lastOptions
        selection = .compose
    }

    func startSavedSite(_ site: SavedSite) {
        start(site.target.absoluteString, options: site.options, title: site.name)
    }

    func edit(_ site: SavedSite) {
        address = site.target.absoluteString
        options = site.options
        selection = .compose
    }

    func saveSite(name: String) {
        do {
            let target = try ScanTarget.parse(address)
            let label = name.trimmingCharacters(in: .whitespacesAndNewlines)
            let existing = sites.firstIndex { $0.target == target }
            if let existing {
                sites[existing].name = label.isEmpty ? sites[existing].name : label
                sites[existing].options = options
            } else {
                sites.append(SavedSite(id: UUID(), name: label.isEmpty ? (target.host ?? target.absoluteString) : label,
                                       target: target, options: options))
            }
            persistSites()
            favicons.refresh(target)
        } catch { issue = error.localizedDescription }
    }

    func removeSite(_ site: SavedSite) {
        sites.removeAll { $0.id == site.id }
        if selection == .site(site.id) { selection = .compose }
        persistSites()
    }

    private func persistSites() {
        if let data = try? encodePreference(sites) { defaults.set(data, forKey: "SavedSites") }
    }

    func setSchedule(_ frequency: ScanFrequency?, for site: SavedSite, now: Date = Date()) {
        guard let index = sites.firstIndex(where: { $0.id == site.id }) else { return }
        guard sites[index].schedule?.frequency != frequency else { return }
        sites[index].schedule = frequency.map { ScanSchedule(frequency: $0, nextRun: $0.next(after: now)) }
        persistSites()
        if frequency != nil { requestScheduleNotifications() }
    }

    func setSchedule(_ frequency: ScanFrequency?, for record: ReportRecord) {
        if let site = savedSite(for: record) {
            setSchedule(frequency, for: site)
        } else if let frequency, let target = try? ScanTarget.parse(record.snapshot.target) {
            let site = SavedSite(id: UUID(), name: record.title, target: target,
                                 options: record.metadata.options ?? defaultOptions)
            sites.append(site)
            setSchedule(frequency, for: site)
        }
    }

    private func requestScheduleNotifications() {
        guard Bundle.main.bundleIdentifier == "com.lanntern.site-audit" else { return }
        Task { @MainActor in
            let granted = (try? await UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound])) ?? false
            scheduledNotificationDenied = !granted
        }
    }

    func monitorSchedules() async {
        while !Task.isCancelled {
            runDueScan()
            do { try await Task.sleep(for: .seconds(30)) }
            catch { return }
        }
    }

    func runDueScan(now: Date = Date()) {
        guard loaded, !phase.isBusy, !restartingForUpdate else { return }
        let due = sites.indices.filter { (sites[$0].schedule?.nextRun ?? .distantFuture) <= now }
        guard let index = due.min(by: { (sites[$0].schedule?.nextRun ?? .distantFuture) <
                                        (sites[$1].schedule?.nextRun ?? .distantFuture) }),
              var schedule = sites[index].schedule else { return }
        schedule.lastAttempt = now
        schedule.nextRun = schedule.frequency.advance(due: schedule.nextRun, past: now)
        sites[index].schedule = schedule
        persistSites()
        let site = sites[index]
        start(site.target.absoluteString, options: site.options, title: site.name, scheduledSite: site.id, attempt: now)
    }

    func previous(for record: ReportRecord) -> [ReportRecord] {
        records.filter { $0.id != record.id && $0.snapshot.target == record.snapshot.target &&
            ReportDisk.newestFirst(record, $0) }
    }

    func prepareRetest(_ record: ReportRecord, values: [String]) {
        guard !phase.isBusy, selectedReport?.id == record.id,
              let target = try? ScanTarget.parse(record.snapshot.target),
              (2...21).contains(values.count), let rule = values.first,
              rule.range(of: "^[a-z][a-z0-9_.-]{1,120}$", options: .regularExpression) != nil else { return }
        let urls = values.dropFirst().compactMap { try? ScanTarget.parse($0) }
        guard urls.count == values.count - 1, urls.allSatisfy({
            $0.scheme == target.scheme && $0.host == target.host && $0.port == target.port
        }) else { return }
        // Never import a report's local file paths, credentials or staging permissions.
        let prior = record.metadata.options
        var draft = ScanOptions()
        draft.browser = rule.hasPrefix("browser.") || (prior?.browser ?? false)
        draft.strictQuality = rule.hasPrefix("a11y.") || rule.hasPrefix("performance.") ? true : prior?.strictQuality
        draft.browserScenarios = prior?.browserScenarios
        draft.deliveryHeaders = prior?.deliveryHeaders
        draft.requireIndexable = prior?.requireIndexable ?? false
        draft.focusedRule = rule
        draft.changedRoutes = urls.map(\.absoluteString).joined(separator: "\n")
        address = target.absoluteString
        options = draft
        selection = .compose
    }

    func verifyGroup(_ record: ReportRecord, values: [String],
                     completion: @escaping ([String: String], String) -> Void) {
        guard loaded, !phase.isBusy, !restartingForUpdate, selectedReport?.id == record.id,
              values.count >= 3, values.count <= 250_002,
              let target = try? ScanTarget.parse(record.snapshot.target) else {
            completion([:], "Open the source report and wait for any active scan to finish.")
            return
        }
        let rule = values[1]
        let http = ["page.redirect", "page.fetch"].contains(rule)
        let axe = rule.range(of: "^a11y\\.[a-z0-9-]{1,80}$", options: .regularExpression) != nil
        let browserRule = ["browser.console_error", "browser.console_warning", "browser.exception",
                           "browser.csp", "browser.hydration_mismatch", "browser.http_error"].contains(rule)
        let metric = ["performance.lcp_ms", "performance.blocking_ms",
                      "performance.ttfb_ms", "performance.cls"].contains(rule)
        guard http || axe || browserRule || metric else {
            completion([:], "This rule does not support focused verification.")
            return
        }
        var urls: [String] = []
        var seen = Set<String>()
        for address in values.dropFirst(2) {
            guard address.utf8.count <= 2047, let url = try? ScanTarget.parse(address),
                  url.scheme == target.scheme && url.host == target.host && url.port == target.port else {
                completion([:], "The report contains an unsupported page URL.")
                return
            }
            if seen.insert(url.absoluteString).inserted { urls.append(url.absoluteString) }
        }
        var browserArgs: [String] = []
        if !http {
            guard let browser = configuredBrowser() else {
                completion([:], "Choose Chrome, Edge, or another Chromium browser in Settings.")
                return
            }
            browserArgs = ["--browser", browser.path]
            if axe {
                guard let script = Bundle.main.url(forResource: "axe.min", withExtension: "js") else {
                    completion([:], "The accessibility checker is unavailable.")
                    return
                }
                browserArgs += ["--quality", "--axe-script", script.path]
            }
        }
        scanTarget = target
        estimateSeconds = nil
        updateProgress(ScanProgress(stage: "preparing"))
        run(.scan) { [self] in
            var statuses: [String: String] = [:]
            var note = ""
            defer { completion(statuses, note) }
            do {
                for start in stride(from: 0, to: urls.count, by: 20) {
                    try Task.checkCancellation()
                    let stage = try disk.createWork()
                    defer { try? FileManager.default.removeItem(at: stage) }
                    let output = stage.appendingPathComponent("report.json")
                    let batch = urls[start..<min(start + 20, urls.count)]
                    let routes = batch.flatMap { http ? ["--changed", $0] : ["--browser-url", $0] }
                    try await engine.run([target.absoluteString, "--progress", "--json", output.path,
                                          "--retest", rule] + (http ? ["--changed-only"] : []) + browserArgs + routes,
                                         in: stage, findingsAreSuccess: true) { [weak self] event in
                        self?.updateProgress(event)
                    }
                    let raw = try JSONSerialization.jsonObject(with: Data(contentsOf: output)) as? [String: Any]
                    let diagnostics = raw?["diagnostics"] as? [String: Any]
                    let pages = diagnostics?["retest_pages"] as? [String: String] ?? [:]
                    for address in batch {
                        if let status = pages[address], status == "verified fixed" || status == "still failing" {
                            statuses[address] = status
                        }
                    }
                }
            } catch is CancellationError {
                note = "Verification cancelled."
            } catch {
                note = error.localizedDescription
            }
        }
    }

    var canRunSelectedScan: Bool {
        loaded && !phase.isBusy && !restartingForUpdate &&
            (selectedSite != nil || selectedReport != nil || (try? ScanTarget.parse(address)) != nil)
    }

    func runSelectedScan() {
        guard canRunSelectedScan else { return }
        if let site = selectedSite { startSavedSite(site) }
        else if let record = selectedReport { rescan(record) }
        else { startComposedScan() }
    }

    func startComposedScan() { start(address, options: options, title: nil) }

    func rescan(_ record: ReportRecord) {
        start(record.snapshot.target, options: record.metadata.options ?? defaultOptions, title: record.metadata.title)
    }

    func startWithoutBrowser(_ fallback: BrowserFallback) {
        browserFallback = nil
        var limited = fallback.options
        limited.skipBrowserChecks()
        start(fallback.target, options: limited, title: fallback.title, browserWaived: true)
    }

    private func start(_ text: String, options: ScanOptions, title: String?, scheduledSite: UUID? = nil,
                       attempt: Date? = nil, browserWaived: Bool = false) {
        let scheduled = scheduledSite != nil
        guard loaded, !phase.isBusy, !restartingForUpdate else { return }
        do {
            let target = try ScanTarget.parse(text)
            let profile = try options.scanProfile()
            let profileData = try JSONSerialization.data(withJSONObject: profile)
            var audit: [String] = []
            if options.requiresBrowser {
                guard let browser = configuredBrowser() else {
                    if scheduled { throw AppError.browserMissing }
                    browserFallback = BrowserFallback(target: target.absoluteString, options: options, title: title)
                    return
                }
                audit += ["--browser", browser.path]
            }
            if profile["quality"] as? Bool == true,
               let script = Bundle.main.url(forResource: "axe.min", withExtension: "js") {
                audit += ["--axe-script", script.path]
            }
            let searchConsoleToken: String?
            if options.mode.supportsBrowser && options.liveSearchConsole == true {
                guard let token = try AuditKeychain.token() else { throw AppError.missingToken }
                searchConsoleToken = token
            } else {
                searchConsoleToken = nil
            }
            let usesPageSpeed = profile["pagespeed"] != nil
            let pageSpeedKey = usesPageSpeed ? try AuditKeychain.token(.pageSpeed) : nil
            let cruxKey = profile["crux"] as? Bool == true ? try AuditKeychain.token(.crux) : nil
            let disk = self.disk
            let metadata = ReportMetadata(id: UUID(), created: Date(), title: title, options: options, note: nil)
            let startingSelection = selection
            if !scheduled {
                completedInBackground = nil
                if !browserWaived { self.options = options }
                if !browserWaived, options.focusedRule == nil, let data = try? encodePreference(options) {
                    defaults.set(data, forKey: "LastScanOptions")
                }
            }
            let durations = records.lazy.filter {
                $0.snapshot.target == target.absoluteString && $0.metadata.options == options && $0.snapshot.coverageComplete
            }.compactMap { $0.metadata.durationSeconds }.filter { $0 > 0 && $0 < 86400 }.prefix(7).sorted()
            estimateSeconds = durations.isEmpty ? nil : Int(durations[durations.count / 2])
            scanTarget = target
            updateProgress(ScanProgress(stage: "preparing"))
            let failure: ((Error) -> Void)? = scheduled ? { [weak self] error in
                self?.postNotification("Scheduled scan failed", site: title ?? text, detail: error.localizedDescription)
            } : nil
            run(.scan, onFailure: failure) { [self] in
                let stage = try disk.createWork()
                defer { try? FileManager.default.removeItem(at: stage) }
                let scanProfile = stage.appendingPathComponent("scan-profile.json")
                try profileData.write(to: scanProfile)
                let json = stage.appendingPathComponent("report.json")
                try await engine.run([target.absoluteString, "--progress", "--json", json.path,
                                      "--scan-profile", scanProfile.path,
                                      "--cache-dir", disk.cache.path] + audit, in: stage, findingsAreSuccess: true,
                                     searchConsoleToken: searchConsoleToken, cruxKey: cruxKey, pageSpeedKey: pageSpeedKey,
                                     usesPageSpeed: usesPageSpeed) { [weak self] event in
                    guard let self, self.phase.isScan else { return }
                    self.updateProgress(event)
                }
                updateProgress(ScanProgress(stage: "saving"))
                var completed = metadata
                completed.durationSeconds = Date().timeIntervalSince(metadata.created)
                let record = try await archive(stage, json: json, metadata: completed)
                favicons.refresh(target)
                records.insert(record, at: 0)
                records.sort(by: ReportDisk.newestFirst)
                if !scheduled {
                    if selection == startingSelection {
                        switch selection {
                        case .site, .history: break
                        default:
                            search = ""
                            selection = .report(record.id)
                        }
                    } else {
                        completedInBackground = record.id
                    }
                }
                if let scheduledSite, let attempt, record.snapshot.coverageComplete,
                   let index = sites.firstIndex(where: { $0.id == scheduledSite }),
                   sites[index].schedule?.lastAttempt == attempt {
                    sites[index].schedule?.lastComplete = Date()
                    persistSites()
                }
                notify(record, scheduled: scheduled)
            }
        } catch {
            if scheduled { postNotification("Scheduled scan failed", site: title ?? text, detail: error.localizedDescription) }
            else { issue = error.localizedDescription }
        }
    }

    private func updateProgress(_ event: ScanProgress) {
        progress = event
        lastProgress = Date()
    }

    private func archive(_ stage: URL, json: URL, metadata: ReportMetadata) async throws -> ReportRecord {
        let disk = self.disk
        let candidates = records.map { ($0.siteKey, $0.directory) }
        let worker = Task.detached {
            let snapshot = try ReportSnapshot.read(from: json)
            let key = ReportArchive.siteKey(snapshot.target)
            let peers = candidates.compactMap { $0.0 == key ? $0.1 : nil }
            try ReportArchive.seal(snapshot: snapshot, in: stage, reusing: peers, engine: disk.archiveEngine)
            try? FileManager.default.removeItem(at: stage.appendingPathComponent("execution.log"))
            try disk.write(metadata, to: stage)
            return snapshot
        }
        let snapshot = try await withTaskCancellationHandler { try await worker.value } onCancel: { worker.cancel() }
        try Task.checkCancellation()
        return try disk.publish(stage, metadata: metadata, snapshot: snapshot)
    }

    func acknowledgeCompletion(open: Bool) {
        if open, let id = completedInBackground {
            search = ""
            selection = .report(id)
        }
        completedInBackground = nil
    }

    func cancel() {
        guard case let .busy(job) = phase else { return }
        phase = .stopping(job)
        job.task.cancel()
        engine.stop()
    }

    func cancelAndWait() async {
        let task: Task<Void, Never>
        switch phase {
        case .ready: return
        case let .busy(job): task = job.task; cancel()
        case let .stopping(job): task = job.task
        }
        await task.value
    }

    private func run(_ kind: Kind, onFailure: ((Error) -> Void)? = nil, operation: @escaping @MainActor () async throws -> Void) {
        guard loaded, !phase.isBusy, !restartingForUpdate else { return }
        let id = UUID()
        let task = Task { @MainActor [self] in
            defer { finish(id) }
            do {
                try Task.checkCancellation()
                try await operation()
            } catch is CancellationError {
                // A cancelled operation has no visible result.
            } catch {
                if let onFailure { onFailure(error) }
                else { issue = error.localizedDescription }
            }
        }
        phase = .busy(Job(started: Date(), id: id, kind: kind, task: task))
    }

    private func finish(_ id: UUID) {
        switch phase {
        case let .busy(job), let .stopping(job):
            if job.id == id { phase = .ready; scanTarget = nil }
        case .ready: break
        }
    }

    func importReport(_ file: URL) {
        guard file.isFileURL else { return }
        if !loaded {
            Task { @MainActor in
                await load()
                while !loaded { try? await Task.sleep(for: .milliseconds(40)) }
                importReport(file)
            }
            return
        }
        guard !phase.isBusy else { return }
        let disk = self.disk
        run(.importing) { [self] in
            let stage = try disk.createWork()
            defer { try? FileManager.default.removeItem(at: stage) }
            let json = stage.appendingPathComponent("report.json")
            try await Task.detached {
                let scoped = file.startAccessingSecurityScopedResource()
                defer { if scoped { file.stopAccessingSecurityScopedResource() } }
                _ = try ReportSnapshot.read(from: file)
                try FileManager.default.copyItem(at: file, to: json)
            }.value
            let html = stage.appendingPathComponent("report.html")
            try await engine.run(["report", json.path, "--html", html.path], in: stage, findingsAreSuccess: false)
            try Task.checkCancellation()
            let metadata = ReportMetadata(id: UUID(), created: Date(), title: nil, options: nil, note: nil)
            let record = try await archive(stage, json: json, metadata: metadata)
            records.insert(record, at: 0)
            records.sort(by: ReportDisk.newestFirst)
            search = ""
            selection = .report(record.id)
        }
    }

    func compare(_ record: ReportRecord, with other: ReportRecord) {
        guard previous(for: record).contains(where: { $0.id == other.id }) else {
            issue = AppError.needsPrevious.localizedDescription
            return
        }
        run(.compare) { [self] in
            let stage = try disk.createTemporaryWork()
            var retained = false
            defer { if !retained { try? FileManager.default.removeItem(at: stage) } }
            let html = stage.appendingPathComponent("comparison.html")
            let json = try await restore(record, in: stage, name: "current.json")
            let baseline = try await restore(other, in: stage, name: "baseline.json")
            try await engine.run(["report", json.path, "--baseline", baseline.path, "--html", html.path],
                                 in: stage, findingsAreSuccess: false)
            try Task.checkCancellation()
            try? FileManager.default.removeItem(at: json)
            try? FileManager.default.removeItem(at: baseline)
            guard selectedReport?.id == record.id, previous(for: record).contains(where: { $0.id == other.id }) else { return }
            comparisonWork.append(stage)
            comparison = Comparison(currentID: record.id, previousID: other.id, html: html)
            trimReportWork()
            retained = true
        }
    }

    func removeComparison() {
        if let comparison { dismissedAutomaticComparison.insert(comparison.currentID) }
        comparison = nil
        trimReportWork()
    }

    func updateNote(_ record: ReportRecord, note: String) {
        guard let index = records.firstIndex(where: { $0.id == record.id }) else { return }
        do {
            var metadata = records[index].metadata
            metadata.note = note.isEmpty ? nil : note
            try disk.write(metadata, to: records[index].directory)
            records[index].metadata = metadata
        } catch { issue = error.localizedDescription }
    }

    func moveToTrash(_ record: ReportRecord) {
        guard loaded, !phase.isBusy, !restartingForUpdate else { return }
        do {
            try FileManager.default.trashItem(at: record.directory, resultingItemURL: nil)
            if completedInBackground == record.id { completedInBackground = nil }
            records.removeAll { $0.id == record.id }
            if selection == .report(record.id) ||
                (selection == .history(record.siteKey) && selectedReport == nil) { selection = .compose }
            if comparison?.currentID == record.id || comparison?.previousID == record.id { comparison = nil }
            recentReports.removeAll { $0.id == record.id || $0.baselineID == record.id }
            if displayedReport?.id == record.id { displayedReport = nil }
            trimReportWork()
        } catch { issue = error.localizedDescription }
    }

    @Published private(set) var agentCopyID: UUID?

    func copyAgentReport(_ record: ReportRecord) {
        guard !phase.isBusy else { return }
        agentCopyID = nil
        let baseline = comparison?.currentID == record.id
            ? records.first { $0.id == comparison?.previousID } : nil
        run(.export) { [self] in
            let stage = try disk.createTemporaryWork()
            defer { try? FileManager.default.removeItem(at: stage) }
            let json = try await restore(record, in: stage, name: "current.json")
            let output = stage.appendingPathComponent("findings.txt")
            var arguments = ["report", json.path, "--agent", output.path]
            if let baseline {
                let previous = try await restore(baseline, in: stage, name: "baseline.json")
                arguments += ["--baseline", previous.path]
            }
            try await engine.run(arguments, in: stage, findingsAreSuccess: false)
            let findings = try await Task.detached { try String(contentsOf: output, encoding: .utf8) }.value
            try Task.checkCancellation()
            NSPasteboard.general.clearContents()
            guard NSPasteboard.general.setString(findings, forType: .string) else {
                throw CocoaError(.fileWriteUnknown)
            }
            agentCopyID = record.id
        }
    }

    func prepareExport(_ format: ReportFormat, record: ReportRecord) {
        guard !phase.isBusy, exportCandidate == nil else { return }
        exportFormat = format
        exportName = record.title.replacingOccurrences(of: "/", with: "-") + "-audit"
        let comparison = comparison?.currentID == record.id ? comparison : nil
        let baseline = comparison.flatMap { value in records.first { $0.id == value.previousID } }
        run(.export) { [self] in
            let stage = try disk.createTemporaryWork()
            var retained = false
            defer { if !retained { try? FileManager.default.removeItem(at: stage) } }
            let candidate = stage.appendingPathComponent("export." + (format == .diagnostics ? "json" : format.rawValue))
            switch format {
            case .siteaudit:
                _ = try await restore(record, in: stage, name: candidate.lastPathComponent)
            case .html where comparison != nil:
                if let source = comparison?.html {
                    try await Task.detached { try FileManager.default.copyItem(at: source, to: candidate) }.value
                }
            case .diagnostics:
                let json = try await restore(record, in: stage, name: "current.json")
                try await engine.run(["report", json.path, "--diagnostics", candidate.path],
                                     in: stage, findingsAreSuccess: false)
            case .html, .csv:
                let json = try await restore(record, in: stage, name: "current.json")
                let flag = format == .csv ? "--csv" : "--html"
                var args = ["report", json.path, flag, candidate.path]
                if let baseline {
                    let file = try await restore(baseline, in: stage, name: "baseline.json")
                    args += ["--baseline", file.path]
                }
                try await engine.run(args, in: stage, findingsAreSuccess: false)
            }
            try Task.checkCancellation()
            exportWork = stage
            exportCandidate = candidate
            retained = true
        }
    }

    private func restore(_ record: ReportRecord, in directory: URL, name: String) async throws -> URL {
        let disk = self.disk
        let path = directory.appendingPathComponent(name)
        try await Task.detached { try disk.restore(record, to: path) }.value
        try Task.checkCancellation()
        return path
    }

    @Published private(set) var displayedReport: DisplayedReport?
    struct DisplayedReport {
        let id: UUID
        let content: Result<URL, Error>
    }

    func availableHTML(_ record: ReportRecord) -> URL? {
        guard displayedReport?.id == record.id else { return nil }
        return try? displayedReport?.content.get()
    }

    // Native preview, browser and sharing actions should use the version on screen.
    func visibleHTML(_ record: ReportRecord) -> URL? {
        if let comparison, comparison.currentID == record.id { return comparison.html }
        return availableHTML(record)
    }

    private struct CachedReport {
        let id: UUID
        let baselineID: UUID?
        let html: URL
        let automatic: Comparison?
    }
    private var recentReports: [CachedReport] = []
    private var renderID = UUID()

    private func show(_ report: CachedReport) {
        if let automatic = report.automatic, !dismissedAutomaticComparison.contains(report.id),
           comparison?.currentID != report.id, records.contains(where: { $0.id == automatic.previousID }) {
            comparison = automatic
        }
        displayedReport = DisplayedReport(id: report.id, content: .success(report.html))
        trimReportWork()
    }

    private func trimReportWork() {
        let liveComparison = comparison?.html.deletingLastPathComponent()
        let cached = Set(recentReports.map { $0.html.deletingLastPathComponent() })
        comparisonWork.removeAll { folder in
            guard folder != liveComparison, !cached.contains(folder) else { return false }
            try? FileManager.default.removeItem(at: folder)
            return true
        }
    }

    func display(_ record: ReportRecord) async {
        renderID = UUID()
        let request = renderID
        let earlier: ReportRecord? = record.metadata.options.flatMap { options in
            dismissedAutomaticComparison.contains(record.id) ? nil :
                previous(for: record).first(where: { $0.metadata.options == options })
        }
        if let index = recentReports.firstIndex(where: { $0.id == record.id && $0.baselineID == earlier?.id }) {
            let cached = recentReports.remove(at: index)
            recentReports.insert(cached, at: 0)
            show(cached)
            return
        }
        var stage: URL?
        var retained = false
        defer { if !retained, let stage { try? FileManager.default.removeItem(at: stage) } }
        do {
            let folder = try disk.createTemporaryWork()
            stage = folder
            let renderer = Engine()
            renderer.executableOverride = engine.executableOverride
            let html = folder.appendingPathComponent("report.html")
            let json = try await restore(record, in: folder, name: "current.json")
            try await renderer.run(["report", json.path, "--html", html.path], in: folder, findingsAreSuccess: false)
            var automatic: Comparison?
            if let earlier {
                do {
                    let baseline = try await restore(earlier, in: folder, name: "baseline.json")
                    defer { try? FileManager.default.removeItem(at: baseline) }
                    let changes = folder.appendingPathComponent("changes.html")
                    try await renderer.run(["report", json.path, "--baseline", baseline.path, "--html", changes.path],
                                           in: folder, findingsAreSuccess: false)
                    automatic = Comparison(currentID: record.id, previousID: earlier.id, html: changes)
                } catch is CancellationError {
                    throw CancellationError()
                } catch {
                    // The single scan is still viewable if an earlier report cannot be read.
                }
            }
            try FileManager.default.removeItem(at: json)
            try Task.checkCancellation()
            guard renderID == request, selectedReport?.id == record.id else { return }
            comparisonWork.append(folder)
            retained = true
            let cached = CachedReport(id: record.id, baselineID: earlier?.id, html: html, automatic: automatic)
            recentReports.insert(cached, at: 0)
            if recentReports.count > ScanProfileLimits.reportCacheEntries { recentReports.removeLast() }
            show(cached)
        } catch is CancellationError {
        } catch {
            if !Task.isCancelled, renderID == request, selectedReport?.id == record.id { displayedReport = DisplayedReport(id: record.id, content: .failure(error)) }
        }
    }

    func finishExport() {
        exportCandidate = nil
        if let exportWork { try? FileManager.default.removeItem(at: exportWork) }
        exportWork = nil
    }

    func testBrowser() async throws {
        guard let browser = configuredBrowser() else { throw AppError.browserMissing }
        let directory = try disk.createTemporaryWork()
        defer { try? FileManager.default.removeItem(at: directory) }
        let probe = Engine()
        probe.executableOverride = engine.executableOverride
        try await probe.run(["browser-test", "--browser", browser.path], in: directory, findingsAreSuccess: false)
    }

    struct InstalledBrowser: Identifiable {
        let id: String
        let name: String
        let executable: URL?
    }

    private static let testingBrowserID = "com.google.chrome.for.testing"
    private static let personalBrowserIDs = ["com.google.chrome", "com.microsoft.edgemac",
                                             "com.brave.browser", "org.chromium.chromium"]

    private static func browserBundle(at location: URL) -> (Bundle, URL)? {
        let path = location.standardizedFileURL.resolvingSymlinksInPath()
        let isBundle = path.pathExtension.lowercased() == "app"
        let bundleURL = isBundle ? path : path.deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
        guard bundleURL.pathExtension.lowercased() == "app",
              let bundle = Bundle(url: bundleURL),
              let executable = bundle.executableURL?.standardizedFileURL.resolvingSymlinksInPath(),
              executable.path.hasPrefix(bundleURL.path + "/Contents/MacOS/"),
              (isBundle || executable == path),
              (try? executable.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true,
              FileManager.default.isExecutableFile(atPath: executable.path) else { return nil }
        return (bundle, executable)
    }

    static func testingBrowserExecutable(at location: URL) -> URL? {
        let path = location.standardizedFileURL.resolvingSymlinksInPath()
        if path.lastPathComponent == "chrome-headless-shell",
           !path.pathComponents.contains(where: { $0.lowercased().hasSuffix(".app") }),
           (try? path.resourceValues(forKeys: [.isRegularFileKey]).isRegularFile) == true,
           FileManager.default.isExecutableFile(atPath: path.path) {
            return path
        }
        guard let (bundle, executable) = browserBundle(at: path),
              bundle.bundleIdentifier?.lowercased() == testingBrowserID else { return nil }
        return executable
    }

    private func installedBundleLocations(_ name: String, registered: [URL]) -> [URL] {
        let directories = [URL(fileURLWithPath: "/Applications"), URL.homeDirectory.appendingPathComponent("Applications")]
        return registered + directories.map { $0.appendingPathComponent(name + ".app", isDirectory: true) }
    }

    func installedBrowsers(registered: ((String) -> [URL])? = nil) -> [InstalledBrowser] {
        let browsers = [
            ("Google Chrome for Testing", Self.testingBrowserID),
            ("Google Chrome", "com.google.Chrome"),
            ("Chromium", "org.chromium.Chromium"),
            ("Microsoft Edge", "com.microsoft.edgemac"),
            ("Brave Browser", "com.brave.Browser"),
            ("Safari", "com.apple.Safari"),
        ]
        return browsers.compactMap { name, identifier in
            let matches = registered?(identifier) ?? NSWorkspace.shared.urlsForApplications(withBundleIdentifier: identifier)
            let locations = installedBundleLocations(name, registered: matches)
            if identifier == "com.apple.Safari" {
                guard locations.contains(where: { Bundle(url: $0)?.bundleIdentifier == identifier }) else { return nil }
                return InstalledBrowser(id: identifier, name: name, executable: nil)
            }
            for location in locations {
                if let (bundle, executable) = Self.browserBundle(at: location),
                   bundle.bundleIdentifier?.lowercased() == identifier.lowercased() {
                    return InstalledBrowser(id: identifier, name: name, executable: executable)
                }
            }
            return nil
        }
    }

    var usesPersonalBrowser: Bool {
        guard let browser = configuredBrowser() else { return false }
        return defaults.string(forKey: "ExplicitPersonalBrowserPath") == browser.path
    }

    @discardableResult
    func selectBrowser(_ location: URL?, allowPersonal: Bool = false) -> Bool {
        if let location {
            if let testing = Self.testingBrowserExecutable(at: location) {
                defaults.removeObject(forKey: "ExplicitPersonalBrowserPath")
                defaults.set(testing.path, forKey: "BrowserPath")
            } else if allowPersonal, let (bundle, executable) = Self.browserBundle(at: location),
                      let identifier = bundle.bundleIdentifier?.lowercased(), Self.personalBrowserIDs.contains(identifier) {
                defaults.set(executable.path, forKey: "ExplicitPersonalBrowserPath")
                defaults.set(executable.path, forKey: "BrowserPath")
            } else {
                return false
            }
        } else {
            defaults.removeObject(forKey: "ExplicitPersonalBrowserPath")
            defaults.removeObject(forKey: "BrowserPath")
        }
        objectWillChange.send()
        return true
    }

    func configuredBrowser() -> URL? {
        if let custom = defaults.string(forKey: "BrowserPath"), !custom.isEmpty {
            let location = URL(fileURLWithPath: custom)
            if let browser = Self.testingBrowserExecutable(at: location) { return browser }
            if custom == defaults.string(forKey: "ExplicitPersonalBrowserPath"),
               let (bundle, executable) = Self.browserBundle(at: location), executable.path == custom,
               let identifier = bundle.bundleIdentifier?.lowercased(), Self.personalBrowserIDs.contains(identifier) {
                return executable
            }
            return nil
        }
        let registered = NSWorkspace.shared.urlsForApplications(withBundleIdentifier: Self.testingBrowserID)
        return installedBundleLocations("Google Chrome for Testing", registered: registered)
            .lazy.compactMap { Self.testingBrowserExecutable(at: $0) }.first
    }

    private func notify(_ record: ReportRecord, scheduled: Bool) {
        if scheduled {
            let summary = record.snapshot.summary
            guard summary.errors > 0 || summary.warnings > 0 else { return }
            var parts: [String] = []
            if summary.errors > 0 { parts.append(summary.errors == 1 ? "1 error" : "\(summary.errors) errors") }
            if summary.warnings > 0 { parts.append(summary.warnings == 1 ? "1 warning" : "\(summary.warnings) warnings") }
            if !record.snapshot.coverageComplete { parts.append("limited coverage") }
            postNotification("Scheduled scan needs review", site: record.title,
                             detail: parts.joined(separator: ", "), reportID: record.id)
        } else if defaults.bool(forKey: "NotifyWhenDone"), !NSApp.isActive {
            postNotification("Scan complete", site: record.title, reportID: record.id)
        }
    }

    private func postNotification(_ title: String, site: String, detail: String? = nil, reportID: UUID? = nil) {
        guard Bundle.main.bundleIdentifier == "com.lanntern.site-audit" else { return }
        let message = UNMutableNotificationContent()
        message.title = title
        message.subtitle = site
        message.sound = .default
        if let detail { message.body = detail }
        if let reportID { message.userInfo = ["reportID": reportID.uuidString] }
        let request = UNNotificationRequest(identifier: reportID?.uuidString ?? UUID().uuidString,
                                            content: message, trigger: nil)
        UNUserNotificationCenter.current().add(request, withCompletionHandler: nil)
    }

    func showReport(id: UUID) {
        guard records.contains(where: { $0.id == id }) else { return }
        search = ""
        selection = .report(id)
    }

    deinit {
        for directory in comparisonWork { try? FileManager.default.removeItem(at: directory) }
        if let exportWork { try? FileManager.default.removeItem(at: exportWork) }
    }
}
