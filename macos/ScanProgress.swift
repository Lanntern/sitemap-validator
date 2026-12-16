import Foundation

struct ScanProgress: Equatable, Decodable {
    let stage: String
    var item: String? = nil
    var completed: Int = 0
    var total: Int? = nil

    var message: String? = nil
    var error: ScanFailure? = nil

    var title: String {
        switch stage {
        case "preparing": "Preparing scan"
        case "saving": "Saving scan to history"
        default: message ?? "Scanning"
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

struct ScanFailure: Equatable, Decodable, LocalizedError {
    let code: String
    let detail: String
    let remedy: String

    var errorDescription: String? { detail }
    var recoverySuggestion: String? { remedy }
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
