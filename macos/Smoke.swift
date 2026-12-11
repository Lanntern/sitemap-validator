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
        var robots = ScanOptions()
        robots.mode = .robots
        robots.browser = true
        robots.diagnostics = true
        try check(try robots.arguments(browserPath: nil) == ["--only", "robots"],
                  "Mode-specific options must not leak")

        workspace.address = target
        workspace.saveSite(name: "Fixture")
        try check(workspace.sites.count == 1, "Saved site did not persist")
        workspace.startComposedScan()
        try await finish(workspace)
        try check(workspace.records.count == 1, "First scan did not publish")
        workspace.startComposedScan()
        try await finish(workspace)
        let recent = workspace.records[0]
        guard let old = workspace.previous(for: recent).first else { throw SmokeFailure("Previous scan missing") }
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
        workspace.importReport(old.json)
        try await finish(workspace)
        try check(workspace.records.count == 3, "Imported report did not publish")

        workspace.address = target + "slow.xml"
        workspace.startComposedScan()
        try await Task.sleep(for: .milliseconds(100))
        await workspace.cancelAndWait()
        try check(workspace.records.count == 3, "A cancelled scan was published")
        try check(!workspace.phase.isBusy, "Cancelled scan did not release its state")

        let reopened = Workspace(disk: ReportDisk(root: root), defaults: defaults, engineOverride: engine)
        await reopened.load()
        try check(reopened.records.count == 3 && reopened.sites.count == 1, "History or saved site not restored")
        try check(reopened.records.first(where: { $0.id == recent.id })?.metadata.note == "Saved observation",
                  "Report note was not restored")
        print("macOS scan, comparison, CSV export, import, cancellation, and history passed")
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
