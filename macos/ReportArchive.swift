import CryptoKit
import Foundation

// The engine owns archive storage. Swift only reads the summary needed to list history.
struct ReportArchive: Decodable {
    let snapshot: ReportSnapshot
    let size: Int
    let chunks: [String]
    let version: Int

    static func open(_ folder: URL) throws -> Self {
        let manifest = folder.appendingPathComponent("archive.json")
        guard let size = try manifest.resourceValues(forKeys: [.fileSizeKey]).fileSize,
              size <= 8 * 1024 * 1024 else { throw AppError.invalidReport }
        let value = try JSONDecoder().decode(Self.self, from: Data(contentsOf: manifest))
        guard [1, 2].contains(value.version), (1...maximumBytes).contains(value.size),
              !value.chunks.isEmpty, (try? ScanTarget.parse(value.snapshot.target)) != nil
        else { throw AppError.invalidReport }
        return value
    }

    static let maximumBytes = 256 * 1024 * 1024

    static let bundledEngine = Bundle.main.bundleURL.appendingPathComponent("Contents/Helpers/site-audit")

    static func seal(snapshot: ReportSnapshot, in folder: URL, reusing previous: [URL], engine: URL) throws {
        let summary = folder.appendingPathComponent("archive-summary.json")
        try JSONEncoder().encode(snapshot).write(to: summary, options: .atomic)
        defer { try? FileManager.default.removeItem(at: summary) }
        try run(["archive", "seal", folder.path, summary.path] + previous.prefix(8).map(\.path), engine: engine)
    }

    static func restore(from folder: URL, to output: URL, engine: URL) throws {
        try run(["archive", "restore", folder.path, output.path], engine: engine)
    }

    private static func run(_ arguments: [String], engine: URL) throws {
        try Task.checkCancellation()
        let process = Process()
        process.executableURL = engine
        process.arguments = arguments
        process.standardOutput = FileHandle.nullDevice
        process.standardError = FileHandle.nullDevice
        process.standardInput = FileHandle.nullDevice
        try process.run()
        while process.isRunning {
            if Task.isCancelled {
                process.terminate()
                process.waitUntilExit()
                throw CancellationError()
            }
            Thread.sleep(forTimeInterval: 0.02)
        }
        process.waitUntilExit()
        guard process.terminationStatus == 0 else { throw AppError.invalidReport }
    }

    static func digest(_ bytes: Data) -> String {
        let hex = Array("0123456789abcdef".utf8)
        return String(decoding: SHA256.hash(data: bytes).flatMap {
            [hex[Int($0 >> 4)], hex[Int($0 & 15)]]
        }, as: UTF8.self)
    }

    static func siteKey(_ target: String) -> String {
        guard var parts = URLComponents(string: target) else { return target }
        parts.path = ""
        parts.query = nil
        parts.fragment = nil
        return parts.url?.absoluteString ?? target
    }
}
