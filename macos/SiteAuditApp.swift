import AppKit
import QuickLook
import SwiftUI
import UniformTypeIdentifiers

extension UTType {
    static let siteAuditReport = UTType(exportedAs: "com.lanntern.site-audit.report", conformingTo: .json)
}

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    weak var workspace: Workspace?
    private var waitingForQuit = false

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if waitingForQuit { return .terminateLater }
        guard let workspace, workspace.phase.isBusy else { return .terminateNow }
        waitingForQuit = true
        Task { @MainActor in
            await workspace.cancelAndWait()
            sender.reply(toApplicationShouldTerminate: true)
        }
        return .terminateLater
    }
}

@main
struct SiteAuditApplication: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate
    @StateObject private var workspace = Workspace()

    var body: some Scene {
        Window("Site Audit", id: "workspace") {
            WorkspaceView(workspace: workspace)
                .task {
                    appDelegate.workspace = workspace
                    await workspace.load()
                }
                .onOpenURL { url in
                    if url.isFileURL { workspace.importReport(url) }
                }
        }
        .defaultSize(width: 1080, height: 752)
        .windowResizability(.contentMinSize)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button("New Scan") { workspace.newScan() }
                    .keyboardShortcut("n")
                Button("Import Report…", action: openReport)
                    .keyboardShortcut("o")
                    .disabled(workspace.phase.isBusy)
            }
            CommandMenu("Audit") {
                Button("Run Scan") { runCurrent() }
                    .keyboardShortcut("r")
                    .disabled(workspace.phase.isBusy)
                Button("Cancel Operation") { workspace.cancel() }
                    .keyboardShortcut(".", modifiers: .command)
                    .disabled(!workspace.phase.canCancel)
                Divider()
                Button("Quick Look Report") { workspace.previewURL = workspace.selectedReport?.html }
                    .keyboardShortcut("y")
                    .disabled(workspace.selectedReport == nil)
                Menu("Export Report") {
                    ForEach(ReportFormat.allCases) { format in
                        Button(format.title + "…") {
                            if let record = workspace.selectedReport { workspace.prepareExport(format, record: record) }
                        }
                    }
                }
                .disabled(workspace.selectedReport == nil || workspace.phase.isBusy)
                Button("Reveal Report in Finder") {
                    if let record = workspace.selectedReport {
                        NSWorkspace.shared.activateFileViewerSelecting([record.directory])
                    }
                }
                .keyboardShortcut("f", modifiers: [.command, .shift])
                .disabled(workspace.selectedReport == nil)
            }
        }
        Settings { ApplicationSettings(workspace: workspace) }
    }

    private func runCurrent() {
        if let site = workspace.selectedSite { workspace.startSavedSite(site) }
        else if let record = workspace.selectedReport { workspace.rescan(record) }
        else { workspace.startComposedScan() }
    }

    private func openReport() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.siteAuditReport, .json]
        panel.canChooseDirectories = false
        panel.begin { response in
            if response == .OK, let url = panel.url { workspace.importReport(url) }
        }
    }
}

struct WorkspaceView: View {
    @ObservedObject var workspace: Workspace
    @State private var inspector = false
    @State private var saveSite = false
    @State private var siteName = ""
    @State private var removeReport: ReportRecord?
    @FocusState private var focusURL: Bool

    var body: some View {
        NavigationSplitView {
            sidebar
                .navigationSplitViewColumnWidth(min: 190, ideal: 222, max: 310)
        } detail: {
            detail
                .frame(minWidth: 450, minHeight: 440)
                .inspector(isPresented: $inspector) {
                    if let report = workspace.selectedReport {
                        ReportInspector(workspace: workspace, report: report)
                            .id(report.id)
                            .inspectorColumnWidth(min: 228, ideal: 254, max: 320)
                    } else {
                        ContentUnavailableView("No report selected", systemImage: "doc.text.magnifyingglass")
                    }
                }
                .toolbar { toolbar }
        }
        .frame(minWidth: 740, minHeight: 480)
        .onChange(of: workspace.selection) { _, selected in
            if selected == .compose { focusURL = true }
            if workspace.selectedReport == nil { inspector = false }
        }
        .quickLookPreview($workspace.previewURL)
        .onChange(of: workspace.exportCandidate) { _, candidate in
            if let candidate { export(candidate) }
        }
        .dropDestination(for: URL.self) { urls, _ in
            guard let url = urls.first, !workspace.phase.isBusy else { return false }
            if url.isFileURL { workspace.importReport(url); return true }
            guard (try? ScanTarget.parse(url.absoluteString)) != nil else { return false }
            workspace.newScan(address: url.absoluteString)
            return true
        }
        .alert("Site Audit", isPresented: Binding(
            get: { workspace.issue != nil }, set: { if !$0 { workspace.issue = nil } }
        )) {
            Button("OK") { workspace.issue = nil }
        } message: { Text(workspace.issue ?? "") }
        .alert("Save Site", isPresented: $saveSite) {
            TextField("Name", text: $siteName)
            Button("Save") { workspace.saveSite(name: siteName) }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("Save this address and its scan options.")
        }
        .confirmationDialog("Move Report to Trash?", isPresented: Binding(
            get: { removeReport != nil }, set: { if !$0 { removeReport = nil } }
        ), titleVisibility: .visible) {
            Button("Move to Trash", role: .destructive) {
                if let removeReport { workspace.moveToTrash(removeReport) }
                removeReport = nil
            }
        } message: {
            if let removeReport { Text(removeReport.title) }
        }
    }

    private var sidebar: some View {
        List(selection: $workspace.selection) {
            Label("New Scan", systemImage: "plus.circle").tag(SidebarSelection.compose)
            if !workspace.filteredSites.isEmpty {
                Section("Saved Sites") {
                    ForEach(workspace.filteredSites) { site in
                        Label(site.name, systemImage: "bookmark")
                            .tag(SidebarSelection.site(site.id))
                            .contextMenu {
                                Button("Scan") { workspace.startSavedSite(site) }
                                    .disabled(workspace.phase.isBusy)
                                Button("Edit Options") { workspace.edit(site) }
                                Divider()
                                Button("Remove Saved Site", role: .destructive) { workspace.removeSite(site) }
                            }
                    }
                }
            }
            if !workspace.filteredRecords.isEmpty {
                Section("History") {
                    ForEach(workspace.filteredRecords) { report in
                        Label {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(report.title).lineLimit(1)
                                Text(report.metadata.created, format: .dateTime.month(.abbreviated).day().hour().minute())
                                    .font(.caption).foregroundStyle(.secondary)
                            }
                        } icon: {
                            Image(systemName: "doc.text.magnifyingglass")
                        }
                        .accessibilityElement(children: .combine)
                        .tag(SidebarSelection.report(report.id))
                        .contextMenu { reportActions(report) }
                    }
                }
            }
        }
        .listStyle(.sidebar)
        .searchable(text: $workspace.search, placement: .sidebar, prompt: "Search reports and sites")
        .navigationTitle("Site Audit")
        .safeAreaInset(edge: .bottom, spacing: 0) {
            if let activity = workspace.phase.activity {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    Text(activity).font(.caption).foregroundStyle(.secondary)
                    Spacer(minLength: 0)
                    Button("Cancel", systemImage: "xmark.circle") { workspace.cancel() }
                        .labelStyle(.iconOnly)
                        .buttonStyle(.borderless)
                        .disabled(!workspace.phase.canCancel)
                }
                .padding(.horizontal, 12).padding(.vertical, 8)
                .background(.bar)
                .accessibilityElement(children: .contain)
                .accessibilityLabel(activity)
            }
        }
    }

    @ViewBuilder private var detail: some View {
        if let report = workspace.selectedReport {
            ReportDetail(workspace: workspace, report: report).id(report.id)
        } else if let site = workspace.selectedSite {
            Form {
                Section {
                    Text(site.target.absoluteString).textSelection(.enabled).font(.title3)
                    LabeledContent("Scope", value: site.options.mode.title)
                    Button("Scan", systemImage: "play.fill") { workspace.startSelectedSite() }
                        .buttonStyle(.borderedProminent)
                        .disabled(workspace.phase.isBusy)
                    Button("Edit Scan Options") { workspace.edit(site) }
                }
            }
            .formStyle(.grouped)
            .navigationTitle(site.name)
        } else {
            Form {
                Section {
                    HStack(alignment: .center, spacing: 10) {
                        TextField("Website URL", text: $workspace.address, prompt: Text("example.com"))
                            .textFieldStyle(.roundedBorder)
                            .focused($focusURL)
                            .onSubmit { workspace.startComposedScan() }
                            .accessibilityIdentifier("scan-address")
                        Button("Scan", systemImage: "play.fill") { workspace.startComposedScan() }
                            .buttonStyle(.borderedProminent)
                            .disabled(workspace.phase.isBusy || workspace.address.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                            .accessibilityIdentifier("start-scan")
                    }
                    if workspace.address.isEmpty {
                        Button("Paste URL", systemImage: "clipboard") {
                            if let value = NSPasteboard.general.string(forType: .string) { workspace.address = value }
                        }
                        .buttonStyle(.borderless)
                    }
                }
                AuditOptionsView(options: $workspace.options, browserAvailable: workspace.configuredBrowser() != nil)
            }
            .formStyle(.grouped)
            .navigationTitle("New Scan")
            .onAppear { focusURL = true }
        }
    }

    @ToolbarContentBuilder private var toolbar: some ToolbarContent {
        ToolbarItem {
            Button("New Scan", systemImage: "plus") {
                workspace.newScan()
                focusURL = true
            }
            .help("New Scan")
        }
        if let report = workspace.selectedReport {
            ToolbarItem {
                Menu {
                    reportActions(report)
                } label: { Label("Report Actions", systemImage: "ellipsis.circle") }
                .help("Report Actions")
            }
            ToolbarItem {
                Button("Inspector", systemImage: "sidebar.right") { inspector.toggle() }
                    .help("Show or Hide Inspector")
            }
        } else if workspace.selection == .compose {
            ToolbarItem {
                Button("Save Site", systemImage: "bookmark") {
                    siteName = (try? ScanTarget.parse(workspace.address))?.host ?? ""
                    saveSite = true
                }
                .disabled((try? ScanTarget.parse(workspace.address)) == nil)
                .help("Save Site and Scan Options")
            }
        }
    }

    @ViewBuilder private func reportActions(_ report: ReportRecord) -> some View {
        Button("Scan Again", systemImage: "arrow.clockwise") { workspace.rescan(report) }
            .disabled(workspace.phase.isBusy)
        Button("Quick Look", systemImage: "eye") { workspace.previewURL = report.html }
        Button("Open in Browser", systemImage: "safari") { NSWorkspace.shared.open(report.html) }
        Button("Reveal in Finder", systemImage: "folder") {
            NSWorkspace.shared.activateFileViewerSelecting([report.directory])
        }
        Menu("Export") {
            ForEach(ReportFormat.allCases) { format in
                Button(format.title + "…") { workspace.prepareExport(format, record: report) }
            }
        }
        .disabled(workspace.phase.isBusy)
        ShareLink(item: report.html) { Label("Share Report", systemImage: "square.and.arrow.up") }
        Divider()
        Button(role: .destructive) { removeReport = report } label: {
            Label("Move to Trash…", systemImage: "trash")
        }
        .disabled(workspace.phase.isBusy)
    }

    private func export(_ input: URL) {
        let panel = NSSavePanel()
        panel.nameFieldStringValue = workspace.exportName
        switch workspace.exportFormat {
        case .html: panel.allowedContentTypes = [.html]
        case .csv: panel.allowedContentTypes = [.commaSeparatedText]
        case .siteaudit: panel.allowedContentTypes = [.siteAuditReport]
        }
        panel.begin { response in
            guard response == .OK, let destination = panel.url else { workspace.finishExport(); return }
            Task { @MainActor in
                defer { workspace.finishExport() }
                do {
                    try await Task.detached {
                        let data = try Data(contentsOf: input, options: .mappedIfSafe)
                        let scoped = destination.startAccessingSecurityScopedResource()
                        defer { if scoped { destination.stopAccessingSecurityScopedResource() } }
                        try data.write(to: destination, options: .atomic)
                    }.value
                } catch { workspace.issue = error.localizedDescription }
            }
        }
    }
}

struct ReportDetail: View {
    @ObservedObject var workspace: Workspace
    let report: ReportRecord
    @State private var compareSheet = false
    @State private var previousID: UUID?

    private var activeComparison: Workspace.Comparison? {
        guard workspace.comparison?.currentID == report.id else { return nil }
        return workspace.comparison
    }

    var body: some View {
        VStack(spacing: 0) {
            ViewThatFits(in: .horizontal) {
                HStack(alignment: .center) {
                    overview
                    Spacer(minLength: 10)
                    compareButton
                }
                VStack(alignment: .leading, spacing: 8) {
                    overview
                    compareButton
                }
            }
            .padding(.horizontal, 20).padding(.vertical, 12)
            Divider()
            LocalReportView(url: activeComparison?.html ?? report.html)
        }
        .navigationTitle(report.title)
        .sheet(isPresented: $compareSheet) {
            VStack(alignment: .leading, spacing: 16) {
                Text("Compare Reports").font(.title2.bold())
                Picker("Earlier scan", selection: $previousID) {
                    Text("Choose a scan").tag(UUID?.none)
                    ForEach(workspace.previous(for: report)) { earlier in
                        Text(earlier.metadata.created.formatted(date: .abbreviated, time: .standard))
                            .tag(Optional(earlier.id))
                    }
                }
                HStack {
                    Spacer()
                    Button("Cancel") { compareSheet = false }.keyboardShortcut(.cancelAction)
                    Button("Compare") {
                        if let earlier = workspace.previous(for: report).first(where: { $0.id == previousID }) {
                            compareSheet = false
                            workspace.compare(report, with: earlier)
                        }
                    }
                    .buttonStyle(.borderedProminent)
                    .keyboardShortcut(.defaultAction)
                    .disabled(!workspace.previous(for: report).contains(where: { $0.id == previousID }))
                }
            }
            .padding(22)
            .frame(width: 415)
        }
    }

    private var overview: some View {
        VStack(alignment: .leading, spacing: 5) {
            Text(report.snapshot.target).font(.callout).textSelection(.enabled).lineLimit(1)
            HStack(spacing: 12) {
                Label("\(report.snapshot.summary.errors) errors", systemImage: "xmark.octagon")
                Label("\(report.snapshot.summary.warnings) warnings", systemImage: "exclamationmark.triangle")
                if !report.snapshot.coverageComplete { Text("Limited coverage") }
            }
            .font(.caption)
            .foregroundStyle(.secondary)
        }
    }

    private var compareButton: some View {
        Group {
            if activeComparison != nil {
                Button("Show Current Scan", systemImage: "arrow.uturn.backward") { workspace.removeComparison() }
            } else {
                Button("Compare…", systemImage: "rectangle.split.2x1") {
                    previousID = workspace.previous(for: report).first?.id
                    compareSheet = true
                }
                .disabled(workspace.phase.isBusy || workspace.previous(for: report).isEmpty)
                .help("Compare with an earlier scan of this address.")
            }
        }
    }
}

struct ReportInspector: View {
    @ObservedObject var workspace: Workspace
    let report: ReportRecord
    @State private var note: String

    init(workspace: Workspace, report: ReportRecord) {
        self.workspace = workspace
        self.report = report
        _note = State(initialValue: report.metadata.note ?? "")
    }

    var body: some View {
        Form {
            Section("Details") {
                LabeledContent("Scanned", value: report.metadata.created.formatted(date: .abbreviated, time: .shortened))
                LabeledContent("Sitemap URLs", value: report.snapshot.summary.uniquePageURLs.formatted())
                LabeledContent("HTTP checks", value: report.snapshot.summary.pageHTTPChecks.formatted())
                LabeledContent("Browser checks", value: report.snapshot.summary.browserChecks.formatted())
                if let options = report.metadata.options { LabeledContent("Scope", value: options.mode.title) }
            }
            Section("Notes") {
                TextEditor(text: $note)
                    .frame(minHeight: 108)
                    .accessibilityLabel("Report notes")
                Button("Save Note") {
                    workspace.updateNote(report, note: note.trimmingCharacters(in: .whitespacesAndNewlines))
                }
                .disabled(note.trimmingCharacters(in: .whitespacesAndNewlines) == (report.metadata.note ?? ""))
            }
        }
        .formStyle(.grouped)
        .padding(.vertical, 4)
    }
}
