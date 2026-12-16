import AppKit
import Combine
import Foundation
import ImageIO
import UniformTypeIdentifiers

@MainActor
final class FaviconStore: ObservableObject {
    @Published private(set) var images: [String: NSImage] = [:]
    private var requested = Set<String>()
    private let root: URL
    private var queue: [(origin: String, file: URL)] = []
    private var active = 0

    init(root: URL) { self.root = root }

    static func key(_ url: URL) -> String { ReportArchive.siteKey(url.absoluteString) }

    private func cacheFile(_ origin: String) -> URL {
        let name = ReportArchive.digest(Data(origin.utf8))
        return root.appendingPathComponent("ranked-" + name + ".png")
    }

    func load(_ target: URL) {
        let key = Self.key(target)
        guard images[key] == nil else { return }
        let existing = root.appendingPathComponent(ReportArchive.digest(Data(key.utf8)) + ".png")
        if let image = NSImage(contentsOf: cacheFile(key)) ?? NSImage(contentsOf: existing) { images[key] = image }
    }

    func refresh(_ target: URL) {
        load(target)
        let key = Self.key(target)
        guard requested.insert(key).inserted else { return }
        let file = cacheFile(key)
        if let updated = try? file.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate,
           Date().timeIntervalSince(updated) < 7 * 24 * 3600 { return }
        queue.append((key, file))
        drain()
    }

    private func drain() {
        while active < 3, !queue.isEmpty {
            let item = queue.removeFirst()
            active += 1
            Task { @MainActor in
                defer { active -= 1; drain() }
                guard let data = await Task.detached(priority: .utility, operation: { await SiteIcon.fetch(item.origin) }).value,
                      let image = NSImage(data: data) else { return }
                images[item.origin] = image
                try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
                try? data.write(to: item.file, options: .atomic)
            }
        }
    }

}

private enum SiteIcon {
    private final class Redirects: NSObject, URLSessionTaskDelegate, @unchecked Sendable {
        let origin: String
        init(_ origin: String) { self.origin = origin }

        func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                        newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
            let url = request.url
            completionHandler(url.map { ReportArchive.siteKey($0.absoluteString) } == origin &&
                              url?.user == nil && url?.password == nil ? request : nil)
        }
    }

    static func fetch(_ origin: String) async -> Data? {
        guard let root = URL(string: origin + "/") else { return nil }
        let configuration = URLSessionConfiguration.ephemeral
        configuration.httpShouldSetCookies = false
        configuration.httpCookieStorage = nil
        configuration.urlCredentialStorage = nil
        configuration.timeoutIntervalForRequest = 4
        configuration.timeoutIntervalForResource = 8
        let session = URLSession(configuration: configuration, delegate: Redirects(origin), delegateQueue: nil)
        defer { session.invalidateAndCancel() }

        var candidates: [URL] = []
        if let body = await read(root, using: session, limit: 64 * 1024, allowPrefix: true),
           let html = String(data: body, encoding: .utf8) {
            for href in iconLinks(html) {
                guard let url = URL(string: href, relativeTo: root)?.absoluteURL,
                      ReportArchive.siteKey(url.absoluteString) == origin,
                      url.user == nil, url.password == nil, url.fragment == nil,
                      !candidates.contains(url) else { continue }
                candidates.append(url)
                if candidates.count == 6 { break }
            }
        }
        let fallback = root.appendingPathComponent("favicon.ico")
        if !candidates.contains(fallback) { candidates.append(fallback) }
        var best: (image: Data, score: Int)?
        for url in candidates {
            guard !Task.isCancelled,
                  let bytes = await read(url, using: session, limit: 256 * 1024),
                  let icon = thumbnail(bytes), icon.score > (best?.score ?? 0) else { continue }
            best = icon
            if icon.score == 320 { break }
        }
        return best?.image
    }

    private static func read(_ url: URL, using session: URLSession, limit: Int, allowPrefix: Bool = false) async -> Data? {
        do {
            let (stream, response) = try await session.bytes(from: url)
            guard let http = response as? HTTPURLResponse, http.statusCode == 200,
                  allowPrefix || response.expectedContentLength <= Int64(limit) else { return nil }
            var result = Data()
            for try await byte in stream {
                if result.count == limit { return allowPrefix ? result : nil }
                result.append(byte)
            }
            return result
        } catch { return nil }
    }

    private static func iconLinks(_ html: String) -> [String] {
        let linkPattern = /(?i)<link\s+[^>]*>/
        let attrPattern = /(?i)\b(rel|href)\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+))/
        return html.matches(of: linkPattern).compactMap { match in
            var rel = "", href = ""
            for attr in match.output.matches(of: attrPattern) {
                let value = attr.2 ?? attr.3 ?? attr.4 ?? ""
                if attr.1.lowercased() == "rel" { rel = value.lowercased() }
                else { href = String(value).replacingOccurrences(of: "&amp;", with: "&") }
            }
            let roles = rel.split(whereSeparator: \.isWhitespace)
            guard !href.isEmpty, roles.contains("icon") || roles.contains(where: { $0.hasPrefix("apple-touch-icon") })
            else { return nil }
            return href
        }
    }

    private static func thumbnail(_ data: Data) -> (image: Data, score: Int)? {
        let metadata = [kCGImageSourceShouldCache: false] as CFDictionary
        guard let source = CGImageSourceCreateWithData(data as CFData, metadata),
              (1...64).contains(CGImageSourceGetCount(source)) else { return nil }
        var bestIndex = 0, bestScore = 0
        for index in 0..<CGImageSourceGetCount(source) {
            guard let info = CGImageSourceCopyPropertiesAtIndex(source, index, metadata) as? [CFString: Any],
                  let width = info[kCGImagePropertyPixelWidth] as? Int,
                  let height = info[kCGImagePropertyPixelHeight] as? Int,
                  (1...2048).contains(width), (1...2048).contains(height) else { continue }
            let size = min(min(width, height), 64)
            let score = size * 4 + size * min(width, height) / max(width, height)
            if score > bestScore { bestIndex = index; bestScore = score }
        }
        guard bestScore > 0 else { return nil }
        let options: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceThumbnailMaxPixelSize: 64
        ]
        guard let image = CGImageSourceCreateThumbnailAtIndex(source, bestIndex, options as CFDictionary) else { return nil }
        let png = NSMutableData()
        guard let output = CGImageDestinationCreateWithData(png, UTType.png.identifier as CFString, 1, nil) else { return nil }
        CGImageDestinationAddImage(output, image, nil)
        return CGImageDestinationFinalize(output) ? (png as Data, bestScore) : nil
    }
}
