import Foundation

enum ScanMode: String, Codable, CaseIterable, Identifiable, Sendable {
    case standard, deep, sitemap, robots, llms
    var id: Self { self }

    var title: String {
        switch self {
        case .standard: "Standard"
        case .deep: "Full Site"
        case .sitemap: "Sitemaps Only"
        case .robots: "Robots.txt"
        case .llms: "LLMs.txt"
        }
    }

    var description: String {
        switch self {
        case .standard: "Sitemaps, crawler files, and a sample of listed pages."
        case .deep: "Refresh responses and increase the sitemap, page, and resource limits."
        case .sitemap: "Validate sitemap files without checking their listed pages."
        case .robots: "Inspect crawler directives and test whether paths are allowed."
        case .llms: "Validate the agent index and check its resources."
        }
    }

    var supportsBrowser: Bool { self == .standard || self == .deep }
}

enum ScanProfileLimits {
    private struct Field: Decodable {
        let minimum: Int?
        let maximum: Int?
        let label: String?
        let defaultNumber: Int?

        enum CodingKeys: String, CodingKey {
            case minimum, maximum, label
            case defaultNumber = "default"
        }

        init(from decoder: Decoder) throws {
            let fields = try decoder.container(keyedBy: CodingKeys.self)
            minimum = try fields.decodeIfPresent(Int.self, forKey: .minimum)
            maximum = try fields.decodeIfPresent(Int.self, forKey: .maximum)
            label = try fields.decodeIfPresent(String.self, forKey: .label)
            defaultNumber = try? fields.decode(Int.self, forKey: .defaultNumber)
        }
    }
    private struct Schema: Decodable {
        let schema_version: Int
        let report_cache_entries: Int
        let fields: [String: Field]
        let desktop_limits: [String]?
    }
    private static let schema: Schema? = {
        guard let url = Bundle.main.url(forResource: "scan-profile-schema", withExtension: "json"),
              let data = try? Data(contentsOf: url),
              let schema = try? JSONDecoder().decode(Schema.self, from: data),
              schema.schema_version == 1 else { return nil }
        return schema
    }()

    static var desktopLimits: [String] { schema?.desktop_limits ?? ["max_pages", "browser_jobs", "quality_pages"] }

    static var reportCacheEntries: Int { max(1, schema?.report_cache_entries ?? 4) }

    static func title(_ key: String, _ fallback: String) -> String { schema?.fields[key]?.label ?? fallback }
    static func number(_ key: String, _ fallback: Int) -> Int { schema?.fields[key]?.defaultNumber ?? fallback }

    static func range(_ key: String, _ fallback: ClosedRange<Int>) -> ClosedRange<Int> {
        guard let field = schema?.fields[key], let lo = field.minimum, let hi = field.maximum,
              lo <= hi else { return fallback }
        return max(fallback.lowerBound, lo)...max(fallback.lowerBound, hi)
    }
}

struct ScanOptions: Codable, Equatable, Sendable {
    var mode: ScanMode = .standard
    var browser = false
    var browserWorkers: Int? = nil
    var strictQuality: Bool? = nil
    var experiments: Bool? = nil
    var browserScenarios: Bool? = nil
    var stagingJourneys: Bool? = nil
    var qualityRepeats: Int? = nil
    var qualityPages: Int? = nil
    var cruxFieldData: Bool? = nil
    var pageSpeed: String? = nil
    var pageSpeedPages: Int? = nil
    var copyStyle: String? = nil
    var webDrivers: String? = nil
    var qualityDateFormat: String? = nil
    var typoDictionary: String? = nil
    var deliveryHeaders: Bool? = nil
    var diagnostics = false
    var requireIndexable = false
    var checkMedia = false
    var followLinks = false
    var crawlBudget = 100
    var limitPages = false
    var pageBudget = ScanProfileLimits.number("max_pages", 100)
    var extraOrigins = ""
    var sitemapURLs = ""
    var crawlerPaths = ""
    var crawlerAgents = ""
    var llmsURLs = ""
    var previewOrigins = ""
    var verifyRoutes: Bool?
    var focusedRule: String?
    var changedRoutes: String?
    var sourceMap: String?
    var sourceRepository: String?
    var changedSince: String?
    var routeManifest: String?
    var compareSite: String?
    var redirectMap: String?
    var searchConsoleExport: String?
    var liveSearchConsole: Bool?
    var searchConsoleProperty: String?
    var inspectURLs: Int?
    var crawlerLog: String?

    var requiresBrowser: Bool { mode.supportsBrowser && (browser || strictQuality == true) }

    enum Preset: String {
        case quick = "Quick check", verify = "Verify a fix", full = "Full audit"
        case browser = "Browser checks", quality = "Quality", deep = "Deep", experiments = "Experiments"
    }

    var presetTitle: String {
        if !mode.supportsBrowser { return mode.title }
        if focusedRule != nil { return "Focused retest" }
        if verifyRoutes == true { return Preset.verify.rawValue }
        if mode == .deep { return Preset.full.rawValue }
        if strictQuality == true {
            if experiments == true { return Preset.experiments.rawValue }
            return browserScenarios == true ? Preset.deep.rawValue : Preset.quality.rawValue
        }
        return requiresBrowser ? Preset.browser.rawValue : Preset.quick.rawValue
    }

    mutating func applyPreset(_ preset: Preset) {
        mode = preset == .full ? .deep : .standard
        if preset != .verify && (verifyRoutes == true || focusedRule != nil) { changedRoutes = nil }
        focusedRule = nil
        verifyRoutes = preset == .verify ? true : nil
        browser = preset != .quick
        strictQuality = preset == .quick || preset == .browser ? nil : true
        browserScenarios = preset == .deep || preset == .experiments ? true : nil
        experiments = preset == .experiments ? true : nil
    }

    mutating func skipBrowserChecks() {
        browser = false
        strictQuality = nil
        browserScenarios = nil
        experiments = nil
    }

    var scopeSummary: String {
        switch mode {
        case .sitemap: return "Sitemap files only. No page HTTP or browser checks."
        case .robots: return "Robots.txt only. No page HTTP or browser checks."
        case .llms: return "LLMs.txt and its linked resources. No browser checks."
        default: break
        }
        let budget = limitPages ? pageBudget.clamped(to: ScanProfileLimits.range("max_pages", 1...250_000))
            : (mode == .deep ? 250_000 : ScanProfileLimits.number("max_pages", 100))
        let paths = (changedRoutes ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        if focusedRule != nil {
            if paths.isEmpty { return "Add affected paths, one per line." }
            return requiresBrowser
                ? "Retest the selected rule on the supplied paths. Browser checks enabled."
                : "Retest the selected rule on the supplied paths. No browser checks."
        }
        let targeted = verifyRoutes == true
        var result: String
        if targeted {
            if paths.isEmpty { return "Add affected paths, one per line." }
            result = "HTTP checks on the supplied paths" + (budget < 20 ? " (up to \(budget))" : "") + ". "
        } else {
            result = "Up to \(budget.formatted()) URLs get HTTP checks. "
        }
        if !requiresBrowser { result += "No browser checks." }
        else if targeted { result += "Browser checks on the supplied paths." }
        else {
            let inferred = !(changedSince ?? "").trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            let count = inferred ? 5 : min(5, paths.split(whereSeparator: \.isNewline).filter {
                !$0.trimmingCharacters(in: .whitespaces).isEmpty
            }.count)
            let rendered = strictQuality == true
                ? (qualityPages ?? ScanProfileLimits.number("quality_pages", 3)).clamped(to: ScanProfileLimits.range("quality_pages", 1...20))
                : 2 + count
            result += "Up to \(rendered) URLs get browser checks."
        }
        if let pageSpeed, !pageSpeed.isEmpty { result += " Google PageSpeed is enabled separately." }
        return result
    }

    func scanProfile() throws -> [String: Any] {
        let kinds: [ScanMode: String] = [.deep: "full", .sitemap: "sitemap", .robots: "robots", .llms: "llms"]
        var profile: [String: Any] = ["schema_version": 1, "kind": kinds[mode] ?? "",
                                      "origins": extraOrigins, "diagnostics": diagnostics && mode.supportsBrowser]
        if mode == .sitemap { profile["sitemap_structure_only"] = true }
        if mode == .robots || mode.supportsBrowser { profile["crawler_paths"] = crawlerPaths }
        if mode != .sitemap { profile["bots"] = crawlerAgents }
        if mode == .llms || mode.supportsBrowser { profile["llms"] = llmsURLs }
        if mode == .sitemap || mode.supportsBrowser { profile["sitemaps"] = sitemapURLs }
        guard mode.supportsBrowser else { return profile }

        profile["browser"] = requiresBrowser
        profile["preview_origins"] = previewOrigins
        profile["delivery"] = deliveryHeaders
        profile["indexable"] = requireIndexable
        profile["media"] = checkMedia
        if followLinks { profile["crawl"] = crawlBudget.clamped(to: ScanProfileLimits.range("crawl", 1...250_000)) }
        if limitPages { profile["max_pages"] = pageBudget.clamped(to: ScanProfileLimits.range("max_pages", 1...250_000)) }
        profile["changes"] = changedRoutes
        profile["focused_rule"] = focusedRule
        if verifyRoutes == true {
            let paths = (changedRoutes ?? "").split(whereSeparator: \.isNewline).filter {
                !$0.trimmingCharacters(in: .whitespaces).isEmpty
            }
            guard (1...20).contains(paths.count) else { throw AppError.verifyPaths }
            profile["verify_routes"] = true
        }
        if let sourceMap, !sourceMap.isEmpty {
            profile["source_map"] = sourceMap
            profile["source_repo"] = sourceRepository ?? URL(fileURLWithPath: sourceMap).deletingLastPathComponent().path
            profile["changed_since"] = changedSince
        }
        profile["route_manifest"] = routeManifest
        profile["baseline_site"] = compareSite
        profile["redirect_map"] = redirectMap
        profile["crawler_log"] = crawlerLog
        if liveSearchConsole == true {
            let property = searchConsoleProperty?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            guard !property.isEmpty else { throw AppError.missingProperty }
            profile["gsc_property"] = property
            profile["gsc_inspect"] = (inspectURLs ?? 0).clamped(to: ScanProfileLimits.range("gsc_inspect", 0...200))
        } else {
            profile["gsc_export"] = searchConsoleExport
        }
        if let pageSpeed, !pageSpeed.isEmpty {
            profile["pagespeed"] = pageSpeed
            profile["pagespeed_pages"] = (pageSpeedPages ?? ScanProfileLimits.number("pagespeed_pages", 1)).clamped(to: ScanProfileLimits.range("pagespeed_pages", 1...20))
        }
        if strictQuality == true {
            profile["quality"] = true
            profile["experiments"] = experiments
            profile["deep"] = browserScenarios
            if let qualityPages { profile["quality_pages"] = qualityPages.clamped(to: ScanProfileLimits.range("quality_pages", 1...20)) }
            profile["copy_style"] = copyStyle
            profile["date_format"] = qualityDateFormat
            profile["dictionary"] = typoDictionary
            if browserScenarios == true {
                profile["repeat"] = (qualityRepeats ?? 3).clamped(to: ScanProfileLimits.range("repeat", 3...9))
                profile["journeys"] = stagingJourneys
                profile["crux"] = cruxFieldData
                profile["webdriver"] = webDrivers
            }
        } else if requiresBrowser, let browserWorkers, browserWorkers > 1,
                  !ProcessInfo.processInfo.isLowPowerModeEnabled,
                  ProcessInfo.processInfo.thermalState == .nominal {
            profile["browser_jobs"] = browserWorkers.clamped(to: ScanProfileLimits.range("browser_jobs", 1...4))
        }
        return profile
    }
}

enum ScanFrequency: String, Codable, CaseIterable, Sendable {
    case daily, weekly

    var title: String { self == .daily ? "Daily" : "Weekly" }
    private var days: Int { self == .daily ? 1 : 7 }

    func next(after date: Date, calendar: Calendar = .autoupdatingCurrent) -> Date {
        calendar.date(byAdding: .day, value: days, to: date) ?? date.addingTimeInterval(Double(days * 86400))
    }

    func advance(due: Date, past now: Date, calendar: Calendar = .autoupdatingCurrent) -> Date {
        // Preserve the local time slot. Skip missed runs instead of queuing them.
        let elapsed = max(0, calendar.dateComponents([.day], from: due, to: now).day ?? 0)
        let periods = elapsed / days
        let slot = calendar.date(byAdding: .day, value: periods * days, to: due) ?? due
        let upcoming = next(after: slot, calendar: calendar)
        return upcoming > now ? upcoming : next(after: now, calendar: calendar)
    }
}

struct ScanSchedule: Codable, Equatable, Sendable {
    var frequency: ScanFrequency
    var nextRun: Date
    var lastAttempt: Date?
    var lastComplete: Date?
}

struct SavedSite: Codable, Identifiable, Hashable, Sendable {
    let id: UUID
    var name: String
    var target: URL
    var options: ScanOptions
    var schedule: ScanSchedule? = nil
    static func == (left: Self, right: Self) -> Bool { left.id == right.id }
    func hash(into hasher: inout Hasher) { hasher.combine(id) }
}

enum SidebarSelection: Hashable {
    case compose, site(UUID), history(String), report(UUID)
}

struct ReportMetadata: Codable, Equatable, Sendable {
    let id: UUID
    let created: Date
    let title: String?
    let options: ScanOptions?
    var note: String?
    var durationSeconds: Double? = nil
}

struct ReportSummary: Codable, Equatable, Sendable {
    let uniquePageURLs: Int
    let pageHTTPChecks: Int
    let browserChecks: Int
    let crawlFileChecks: Int
    let severityCounts: [String: Int]
    var worstLCP: Double? = nil

    enum CodingKeys: String, CodingKey {
        case uniquePageURLs = "unique_page_urls"
        case pageHTTPChecks = "page_http_checks"
        case browserChecks = "browser_checks"
        case crawlFileChecks = "crawl_file_checks"
        case worstLCP = "worst_lcp_ms"
        case severityCounts = "severity_counts"
    }

    var errors: Int { severityCounts["error", default: 0] }
    var warnings: Int { severityCounts["warning", default: 0] }
    var info: Int { severityCounts["info", default: 0] }
    var isEmpty: Bool { errors == 0 && warnings == 0 && info == 0 && severityCounts["near_miss", default: 0] == 0 }
}

struct ReportSnapshot: Codable, Equatable, Sendable {
    let schemaVersion: Int
    let target: String
    let coverageComplete: Bool
    let summary: ReportSummary

    enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version", target, coverageComplete = "coverage_complete", summary
    }

    static func read(from file: URL) throws -> Self {
        guard let dataSize = try file.resourceValues(forKeys: [.fileSizeKey]).fileSize,
              dataSize <= 256 * 1024 * 1024 else { throw AppError.invalidReport }
        let value = try JSONDecoder().decode(Self.self, from: Data(contentsOf: file, options: .mappedIfSafe))
        guard value.schemaVersion == 1, (try? ScanTarget.parse(value.target)) != nil,
              value.summary.uniquePageURLs >= 0, value.summary.pageHTTPChecks >= 0,
              value.summary.browserChecks >= 0, value.summary.crawlFileChecks >= 0,
              value.summary.severityCounts.values.allSatisfy({ (0...1_000_000).contains($0) })
        else { throw AppError.invalidReport }
        return value
    }
}

struct ReportRecord: Identifiable, Equatable, Sendable {
    var metadata: ReportMetadata
    let snapshot: ReportSnapshot
    let directory: URL
    var id: UUID { metadata.id }
    var title: String { metadata.title ?? URL(string: snapshot.target)?.host ?? snapshot.target }
    var siteKey: String { ReportArchive.siteKey(snapshot.target) }
}

enum ScanTarget {
    static func parse(_ raw: String) throws -> URL {
        let input = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !input.isEmpty, input.utf8.count < 2048,
              input.unicodeScalars.allSatisfy({ !CharacterSet.whitespacesAndNewlines.contains($0) && !CharacterSet.controlCharacters.contains($0) }),
              !input.contains("\\")
        else { throw AppError.invalidAddress }
        let address = input.contains("://") ? input : "https://" + input
        guard var parts = URLComponents(string: address),
              let scheme = parts.scheme?.lowercased(), ["https", "http"].contains(scheme),
              let host = parts.host, !host.isEmpty, parts.user == nil,
              parts.password == nil, parts.fragment == nil else { throw AppError.invalidAddress }
        parts.scheme = scheme
        parts.host = host.lowercased()
        if (scheme == "https" && parts.port == 443) || (scheme == "http" && parts.port == 80) { parts.port = nil }
        if parts.path.isEmpty { parts.path = "/" }
        guard let normalized = parts.url else { throw AppError.invalidAddress }
        return normalized
    }
}

enum ReportFormat: String, CaseIterable, Identifiable {
    case siteaudit, html, csv, diagnostics
    var id: Self { self }
    var title: String {
        switch self {
        case .siteaudit: "Site Audit Report"
        case .html: "HTML Report"
        case .csv: "Findings as CSV"
        case .diagnostics: "Redacted diagnostics"
        }
    }
}

enum AppError: LocalizedError {
    case invalidAddress, invalidReport, engineMissing, browserMissing, needsPrevious, processFailed(String), launchFailed
    case missingProperty, missingToken, invalidToken, verifyPaths
    var errorDescription: String? {
        switch self {
        case .invalidAddress: "Enter an HTTP or HTTPS address without a sign-in or fragment."
        case .invalidReport: "This file is not a supported Site Audit report."
        case .engineMissing: "The audit engine is missing from this copy of Site Audit."
        case .browserMissing: "Pick an installed Chromium browser in Settings → General → Browser."
        case .missingProperty: "Enter the Search Console property for this site."
        case .missingToken: "Save a read-only Search Console access token in Settings."
        case .verifyPaths: "Enter one to 20 affected paths, one per line."
        case .invalidToken: "Check the key or token for missing characters and spaces."
        case .needsPrevious: "Choose an earlier report for the same URL."
        case let .processFailed(message): message
        case .launchFailed: "The audit engine could not be started."
        }
    }
}

private struct PreferenceEnvelope<Value: Codable>: Codable {
    let schemaVersion: Int
    let value: Value

    enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case value
    }
}

func decodePreference<Value: Codable>(_ type: Value.Type, from data: Data) throws -> Value {
    let decoder = JSONDecoder()
    if let envelope = try? decoder.decode(PreferenceEnvelope<Value>.self, from: data) {
        guard envelope.schemaVersion == 1 else { throw CocoaError(.coderReadCorrupt) }
        return envelope.value
    }
    return try decoder.decode(type, from: data)
}

func encodePreference<Value: Codable>(_ value: Value) throws -> Data {
    try JSONEncoder().encode(PreferenceEnvelope(schemaVersion: 1, value: value))
}

private extension Int {
    func clamped(to range: ClosedRange<Int>) -> Int {
        Swift.max(range.lowerBound, Swift.min(self, range.upperBound))
    }
}
