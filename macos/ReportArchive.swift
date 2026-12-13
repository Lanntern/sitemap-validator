import CryptoKit
import Darwin
import Foundation

// Each scan owns its hard links. Trashing or restoring one scan cannot break another.
struct ReportArchive: Codable {
    static let maximumBytes = 256 * 1024 * 1024
    let snapshot: ReportSnapshot
    let size: Int
    let chunks: [String]
    var version = 1
    var contentDigest: String? = nil

    static func open(_ folder: URL) throws -> Self {
        let manifest = folder.appendingPathComponent("archive.json")
        guard let size = try manifest.resourceValues(forKeys: [.fileSizeKey]).fileSize,
              size <= 8 * 1024 * 1024 else { throw AppError.invalidReport }
        let value = try JSONDecoder().decode(Self.self, from: Data(contentsOf: manifest))
        guard value.version == 1, (1...maximumBytes).contains(value.size),
              !value.chunks.isEmpty, (try? ScanTarget.parse(value.snapshot.target)) != nil
        else { throw AppError.invalidReport }
        return value
    }

    static func digest(_ bytes: Data) -> String {
        let hex = Array("0123456789abcdef".utf8)
        return String(decoding: SHA256.hash(data: bytes).flatMap {
            [hex[Int($0 >> 4)], hex[Int($0 & 15)]]
        }, as: UTF8.self)
    }

    private static func chunkFolder(_ folder: URL) -> URL {
        folder.appendingPathComponent("Chunks", isDirectory: true)
    }

    // Reset on JSON property boundaries. Within each property use content-defined
    // boundaries so an inserted row does not shift every subsequent chunk.
    private static func ranges(_ data: Data, _ body: (Range<Int>) throws -> Void) throws {
        let table = (0..<256).map { value -> UInt64 in
            var bits = UInt64(value) &+ 0x9e3779b97f4a7c15
            bits = (bits ^ (bits >> 30)) &* 0xbf58476d1ce4e5b9
            bits = (bits ^ (bits >> 27)) &* 0x94d049bb133111eb
            return bits ^ (bits >> 31)
        }
        try data.withUnsafeBytes { bytes in
            var cuts = 0
            var start = 0
            var hash: UInt64 = 0
            for index in 0..<bytes.count {
                let byte = bytes[index]
                hash = (hash << 1) &+ table[Int(byte)]
                let end = index + 1
                let property = byte == 10 && end + 2 < bytes.count &&
                    bytes[end] == 32 && bytes[end + 1] == 32 && bytes[end + 2] == 34
                let length = end - start
                // Keep ordinary chunk boundaries stable. After 32k cuts a
                // 4 KiB floor bounds even a 256 MiB report to 98,305 entries.
                let dense = cuts >= 32768
                if length == 64 * 1024 || ((!dense || length >= 4096) &&
                    (property || (length >= 2048 && (hash & 8191) == 0))) {
                    cuts += 1
                    try body(start..<end)
                    start = end
                    hash = 0
                }
            }
            if start < bytes.count { try body(start..<bytes.count) }
        }
    }

    static func seal(_ json: URL, snapshot: ReportSnapshot, in folder: URL, reusing scans: [URL]) throws {
        let bytes = try Data(contentsOf: json, options: .mappedIfSafe)
        guard (1...maximumBytes).contains(bytes.count) else { throw AppError.invalidReport }
        let store = chunkFolder(folder)
        let fm = FileManager.default
        try fm.createDirectory(at: store, withIntermediateDirectories: false)
        var committed = false
        defer { if !committed { try? fm.removeItem(at: store) } }
        let candidates = scans.map(chunkFolder)
        var added = Set<String>()
        var chunks: [String] = []
        try ranges(bytes) { range in
            try Task.checkCancellation()
            let part = bytes[range]
            let key = digest(part)
            chunks.append(key)
            guard added.insert(key).inserted else { return }
            let destination = store.appendingPathComponent(key)
            for candidate in candidates {
                let source = candidate.appendingPathComponent(key)
                if Darwin.link(source.path, destination.path) == 0 {
                    let info = try destination.resourceValues(forKeys: [.isRegularFileKey, .isSymbolicLinkKey, .fileSizeKey])
                    if info.isRegularFile == true, info.isSymbolicLink != true, info.fileSize == part.count,
                       let stored = try? Data(contentsOf: destination), stored == part { return }
                    try fm.removeItem(at: destination)
                }
            }
            try part.write(to: destination, options: .withoutOverwriting)
        }
        let archive = Self(snapshot: snapshot, size: bytes.count, chunks: chunks, contentDigest: digest(bytes))
        let manifest = try JSONEncoder().encode(archive)
        guard manifest.count <= 8 * 1024 * 1024 else { throw AppError.invalidReport }
        try manifest.write(to: folder.appendingPathComponent("archive.json"), options: .atomic)
        committed = true
    }

    func restore(from folder: URL, to output: URL) throws {
        let store = Self.chunkFolder(folder)
        guard FileManager.default.createFile(atPath: output.path, contents: nil) else { throw AppError.invalidReport }
        let handle = try FileHandle(forWritingTo: output)
        defer { try? handle.close() }
        var hash = SHA256()
        var written = 0
        var buffer = Data()
        buffer.reserveCapacity(256 * 1024)
        for key in chunks {
            guard key.utf8.count == 64,
                  key.utf8.allSatisfy({ (48...57).contains($0) || (97...102).contains($0) })
            else { throw AppError.invalidReport }
            let url = store.appendingPathComponent(key)
            let values = try url.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey, .isSymbolicLinkKey])
            guard values.isRegularFile == true, values.isSymbolicLink != true,
                  let length = values.fileSize, (1...(64 * 1024)).contains(length), length <= size - written
            else { throw AppError.invalidReport }
            let bytes = try Data(contentsOf: url)
            guard bytes.count == length, Self.digest(bytes) == key else { throw AppError.invalidReport }
            if contentDigest != nil { hash.update(data: bytes) }
            buffer.append(bytes)
            if buffer.count >= 256 * 1024 {
                try handle.write(contentsOf: buffer)
                buffer.removeAll(keepingCapacity: true)
            }
            written += bytes.count
        }
        if let contentDigest {
            let actual = hash.finalize().map { String(format: "%02x", $0) }.joined()
            guard actual == contentDigest else { throw AppError.invalidReport }
        }
        guard written == size else { throw AppError.invalidReport }
        if !buffer.isEmpty { try handle.write(contentsOf: buffer) }
        try handle.close()
    }

    static func siteKey(_ target: String) -> String {
        guard var parts = URLComponents(string: target) else { return target }
        parts.path = ""
        parts.query = nil
        parts.fragment = nil
        return parts.url?.absoluteString ?? target
    }
}
