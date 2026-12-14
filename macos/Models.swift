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
    var pageBudget = 100
    var extraOrigins = ""
    var sitemapURLs = ""
    var crawlerPaths = ""
    var crawlerAgents = ""
    var llmsURLs = ""
    var previewOrigins = ""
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

    private func appendLines(_ value: String, as flag: String, to result: inout [String]) {
        for line in value.split(whereSeparator: \.isNewline) {
            let item = line.trimmingCharacters(in: .whitespacesAndNewlines)
            if !item.isEmpty { result += [flag, item] }
        }
    }

    func arguments(browserPath: URL?) throws -> [String] {
        var result: [String] = []
        switch mode {
        case .standard: break
        case .deep: result += ["--full"]
        case .sitemap: result += ["--sitemap-only"]
        case .robots: result += ["--only", "robots"]
        case .llms: result += ["--only", "llms"]
        }
        appendLines(extraOrigins, as: "--allow-origin", to: &result)
        if mode == .robots || mode.supportsBrowser { appendLines(crawlerPaths, as: "--robots-path", to: &result) }
        if mode != .sitemap { appendLines(crawlerAgents, as: "--bot", to: &result) }
        if mode == .llms || mode.supportsBrowser { appendLines(llmsURLs, as: "--llms", to: &result) }
        if mode == .sitemap || mode.supportsBrowser { appendLines(sitemapURLs, as: "--sitemap", to: &result) }
        if mode.supportsBrowser {
            appendLines(previewOrigins, as: "--preview-origin", to: &result)
            if browser || strictQuality == true {
                guard let browserPath else { throw AppError.browserMissing }
                result += ["--browser", browserPath.path]
                if strictQuality != true, let count = browserWorkers, count > 1,
                   !ProcessInfo.processInfo.isLowPowerModeEnabled,
                   ProcessInfo.processInfo.thermalState == .nominal {
                    result += ["--browser-jobs", String(min(count, 4))]
                }
            }
            if strictQuality == true {
                if experiments == true { result += ["--experiments"] }
                if let qualityPages { result += ["--quality-pages", String(max(1, min(qualityPages, 20)))] }
                if browserScenarios == true {
                    result += ["--deep", "--repeat", String(max(3, min(qualityRepeats ?? 3, 9)))]
                    if stagingJourneys == true { result += ["--journeys"] }
                    if cruxFieldData == true { result += ["--crux"] }
                    appendLines(webDrivers ?? "", as: "--webdriver", to: &result)
                } else {
                    result += ["--quality"]
                }
                if let copyStyle, !copyStyle.isEmpty { result += ["--copy-style", copyStyle] }
                if let format = qualityDateFormat, !format.isEmpty { result += ["--date-format", format] }
                if let dictionary = typoDictionary, !dictionary.isEmpty { result += ["--typo-dictionary", dictionary] }
            }
            if let pageSpeed, !pageSpeed.isEmpty {
                result += ["--pagespeed", pageSpeed, "--pagespeed-pages", String(max(1, min(pageSpeedPages ?? 1, 20)))]
            }
            if deliveryHeaders == true { result += ["--delivery"] }
            if diagnostics { result += ["--diagnose"] }
            if requireIndexable { result += ["--expect-indexable"] }
            if checkMedia { result += ["--extension-fetches"] }
            if followLinks { result += ["--crawl", String(max(1, min(crawlBudget, 250_000)))] }
            if limitPages { result += ["--max-pages", String(max(1, min(pageBudget, 250_000)))] }
            appendLines(changedRoutes ?? "", as: "--changed", to: &result)
            if let focusedRule, !focusedRule.isEmpty {
                guard let changedRoutes, !changedRoutes.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else {
                    throw AppError.invalidAddress
                }
                result += ["--changed-only", "--retest", focusedRule]
                if browser || strictQuality == true { appendLines(changedRoutes, as: "--browser-url", to: &result) }
            }
            if let sourceMap, !sourceMap.isEmpty {
                result += ["--source-map", sourceMap, "--source-repo",
                           sourceRepository ?? URL(fileURLWithPath: sourceMap).deletingLastPathComponent().path]
                if let changedSince, !changedSince.isEmpty { result += ["--changed-since", changedSince] }
            }
            if liveSearchConsole == true {
                let property = searchConsoleProperty?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
                guard !property.isEmpty else { throw AppError.missingProperty }
                result += ["--gsc-property", property, "--gsc-inspect", String(max(0, min(inspectURLs ?? 0, 200)))]
            } else if let searchConsoleExport, !searchConsoleExport.isEmpty {
                result += ["--gsc-export", searchConsoleExport]
            }
            for (flag, value) in [
                ("--route-manifest", routeManifest),
                ("--compare-site", compareSite), ("--redirect-map", redirectMap), ("--crawler-log", crawlerLog)
            ] {
                if let value, !value.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
                    result += [flag, value]
                }
            }
        }
        return result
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
    case siteaudit, html, csv
    var id: Self { self }
    var title: String {
        switch self {
        case .siteaudit: "Site Audit Report"
        case .html: "HTML Report"
        case .csv: "Findings as CSV"
        }
    }
}

enum AppError: LocalizedError {
    case invalidAddress, invalidReport, engineMissing, browserMissing, needsPrevious, processFailed(String), launchFailed
    case missingProperty, missingToken, invalidToken
    var errorDescription: String? {
        switch self {
        case .invalidAddress: "Enter an HTTP or HTTPS address without a sign-in or fragment."
        case .invalidReport: "This file is not a supported Site Audit report."
        case .engineMissing: "The audit engine is missing from this copy of Site Audit."
        case .browserMissing: "Pick an installed Chromium browser in Settings → General → Browser."
        case .missingProperty: "Enter the Search Console property for this site."
        case .missingToken: "Save a read-only Search Console access token in Settings."
        case .invalidToken: "Check the key or token for missing characters and spaces."
        case .needsPrevious: "Choose an earlier report for the same URL."
        case let .processFailed(message): message
        case .launchFailed: "The audit engine could not be started."
        }
    }
}
