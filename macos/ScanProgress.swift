import Foundation

struct ScanProgress: Equatable, Decodable {
    let stage: String
    var item: String? = nil
    var completed: Int = 0
    var total: Int? = nil

    var title: String {
        switch stage {
        case "preparing": "Preparing scan"
        case "source": "Reading source history"
        case "robots": "Checking robots.txt"
        case "llms": "Checking llms.txt"
        case "llms-links": "Checking llms.txt links"
        case "discovery": "Finding sitemaps"
        case "sitemaps": "Reading sitemaps"
        case "alternates": "Checking alternate URLs"
        case "page-policy": "Reading page crawl rules"
        case "pages": "Checking pages"
        case "browser-start": "Starting browser"
        case "experiment": "Testing optimizations"
        case "quality": "Measuring page quality"
        case "accessibility": "Running axe accessibility rules"
        case "retired": "Checking previous build assets"
        case "journeys": "Testing marked staging controls"
        case "experience": "Checking images, controls and text spacing"
        case "controls": "Timing interactions"
        case "slow-controls": "Timing interactions on a slow device"
        case "review": "Checking rendered content"
        case "warm-timings": "Measuring warm visits"
        case "fallbacks": "Testing API failures"
        case "scroll": "Checking layout while scrolling"
        case "keyboard": "Checking keyboard focus"
        case "interactions": "Testing page controls"
        case "layout": "Checking themes and narrow layouts"
        case "pagespeed": "Running Google PageSpeed"
        case "app-offline": "Checking offline app launch"
        case "site-setup": "Checking icons, sharing and app setup"
        case "frontend": "Checking CSS and design tokens"
        case "coverage": "Checking script and stylesheet use"
        case "navigation": "Testing back navigation"
        case "repeats": "Repeating cold browser measurements"
        case "warm-cache": "Checking repeat-visit caching"
        case "cross-browser": "Checking the additional browser"
        case "site-graph": "Checking internal links and indexing signals"
        case "browser": "Checking browser console"
        case "delivery": "Checking delivery variants"
        case "reachability": "Checking internal links"
        case "migration": "Checking migration and redirects"
        case "evidence": "Checking search and crawler evidence"
        case "media": "Checking sitemap media"
        case "writing": "Writing report"
        case "saving": "Saving scan to history"
        default: "Scanning"
        }
    }

    var detail: String? {
        guard let item else { return nil }
        if stage == "experiment" { return "\(item) (\(completed + 1) of \(total ?? 0))" }
        if stage == "pagespeed" { return item }
        guard let url = URL(string: item), let host = url.host else { return nil }
        return host + url.path
    }
}

// Read the engine's append-only stream off disk without mixing it with stdout.
struct ScanEventReader {
    private var offset: UInt64 = 0
    private var partial = Data()

    mutating func latest(from log: FileHandle) -> ScanProgress? {
        do {
            try log.seek(toOffset: offset)
            guard let bytes = try log.read(upToCount: 128 * 1024), !bytes.isEmpty else { return nil }
            offset += UInt64(bytes.count)
            partial.append(bytes)
            guard let newline = partial.lastIndex(of: 10) else {
                if partial.count > 16 * 1024 { partial.removeAll() }
                return nil
            }
            let events = partial[...newline].split(separator: 10)
            let decoder = JSONDecoder()
            let event = events.reversed().lazy.compactMap { try? decoder.decode(ScanProgress.self, from: Data($0)) }.first
            partial = Data(partial[partial.index(after: newline)...])
            return event
        } catch { return nil }
    }
}
