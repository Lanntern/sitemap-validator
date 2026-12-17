import AppKit
import Charts
import QuickLook
import SwiftUI
import UniformTypeIdentifiers
import UserNotifications

extension UTType {
    static let siteAuditReport = UTType(exportedAs: "com.lanntern.site-audit.report", conformingTo: .json)
}

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, UNUserNotificationCenterDelegate {
    weak var workspace: Workspace?
    private var revealWindow: (() -> Void)?
    private var waitingForQuit = false
    private var scheduler: Task<Void, Never>?

    func attach(_ workspace: Workspace, revealWindow: @escaping () -> Void) {
        self.workspace = workspace
        self.revealWindow = revealWindow
        UNUserNotificationCenter.current().delegate = self
        guard scheduler == nil else { return }
        scheduler = Task { @MainActor in
            await workspace.load()
            await workspace.monitorSchedules()
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { false }

    nonisolated func userNotificationCenter(_ center: UNUserNotificationCenter,
                                           willPresent notification: UNNotification) async -> UNNotificationPresentationOptions {
        [.banner, .list, .sound]
    }

    nonisolated func userNotificationCenter(_ center: UNUserNotificationCenter,
                                           didReceive response: UNNotificationResponse) async {
        let id = (response.notification.request.content.userInfo["reportID"] as? String).flatMap(UUID.init(uuidString:))
        if let id {
            await MainActor.run {
                self.workspace?.showReport(id: id)
                self.revealWindow?()
            }
        }
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if waitingForQuit { return .terminateLater }
        scheduler?.cancel()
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
    @Environment(\.openWindow) private var openWindow
    @NSApplicationDelegateAdaptor(AppDelegate.self) private var appDelegate
    @StateObject private var workspace = Workspace()
    @StateObject private var updates = AppUpdates()

    var body: some Scene {
        Window("Site Audit", id: "workspace") {
            WorkspaceView(workspace: workspace)
                .disabled(workspace.restartingForUpdate)
                .safeAreaInset(edge: .top, spacing: 0) {
                    if updates.progress != nil {
                        UpdateProgressRow(updates: updates)
                            .padding(.horizontal, 16).padding(.vertical, 8)
                            .background(.bar)
                    }
                }
                .task {
                    updates.busy = { [weak workspace] in
                        workspace?.phase.isBusy == true || workspace?.exportCandidate != nil
                    }
                    updates.holdForRelaunch = { [weak workspace] in workspace?.restartingForUpdate = $0 }
                    appDelegate.attach(workspace) { openWindow(id: "workspace") }
                }
                .task { await updates.scheduledChecks() }
                .alert("Software Update", isPresented: Binding(
                    get: { updates.message != nil }, set: { if !$0 { updates.message = nil } }
                )) {
                    Button("OK") { updates.message = nil }
                    Button("Open Releases") { updates.openReleases(); updates.message = nil }
                } message: { Text(updates.message ?? "") }
                .onOpenURL { url in
                    if url.isFileURL { workspace.importReport(url) }
                }
        }
        .defaultSize(width: 1080, height: 752)
        .windowResizability(.contentMinSize)
        .commands {
            CommandGroup(after: .appInfo) {
                Button(updates.hasSignedChannel ? "Check and Install Updates" : "Check for Updates…") { updates.checkNow() }
                    .disabled(updates.checking)
                if let version = updates.version {
                    Button("Download Site Audit \(version)…") { updates.openReleases() }
                }
            }
            CommandGroup(replacing: .newItem) {
                Button("New Scan") { workspace.newScan() }
                    .keyboardShortcut("n")
                Button("Import Report…", action: openReport)
                    .keyboardShortcut("o")
                    .disabled(workspace.phase.isBusy)
            }
            CommandMenu("Audit") {
                Button("Run scan") { workspace.runSelectedScan() }
                    .keyboardShortcut("r")
                    .disabled(!workspace.canRunSelectedScan)
                Button("Cancel Operation") { workspace.cancel() }
                    .keyboardShortcut(".", modifiers: .command)
                    .disabled(!workspace.phase.canCancel)
                Divider()
                Button("Quick Look Report") {
                    if let report = workspace.selectedReport { workspace.previewURL = workspace.visibleHTML(report) }
                }
                    .keyboardShortcut("y")
                    .disabled(workspace.selectedReport == nil)
                Button("Reveal Report in Finder") {
                    if let record = workspace.selectedReport {
                        NSWorkspace.shared.activateFileViewerSelecting([record.directory])
                    }
                }
                .keyboardShortcut("f", modifiers: [.command, .shift])
                .disabled(workspace.selectedReport == nil)
            }
        }
        Settings {
            ApplicationSettings(workspace: workspace, updates: updates)
        }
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

private struct ScanPresetMenu: View {
    @ObservedObject var workspace: Workspace
    @State private var naming = false
    @State private var name = ""
    @State private var deleting: String?

    private var names: [String] {
        workspace.presets.keys.sorted { $0.localizedStandardCompare($1) == .orderedAscending }
    }

    private var title: String {
        if let saved = names.first(where: { workspace.presets[$0] == workspace.options }) { return saved }
        return workspace.options.presetTitle
    }

    var body: some View {
        LabeledContent("Preset") {
            Menu {
                Button("Quick check") { workspace.options.applyPreset(.quick) }
                Button("Verify a fix") { workspace.options.applyPreset(.verify) }
                Button("Full audit") { workspace.options.applyPreset(.full) }
                Menu("Advanced") {
                    Button("Browser checks") { workspace.options.applyPreset(.browser) }
                    Button("Quality") { workspace.options.applyPreset(.quality) }
                    Button("Deep") { workspace.options.applyPreset(.deep) }
                    Button("Experiments") { workspace.options.applyPreset(.experiments) }
                }
                Divider()
                Button("Last Scan") { workspace.options = workspace.lastOptions }
                Button("Scan Defaults") { workspace.options = workspace.defaultOptions }
                Divider()
                ForEach(names, id: \.self) { key in
                    Button(key) { if let value = workspace.presets[key] { workspace.options = value } }
                }
                Divider()
                Button("Save as Custom Preset…") { name = ""; naming = true }
                if !names.isEmpty {
                    Menu("Delete Preset") {
                        ForEach(names, id: \.self) { key in
                            Button(key, role: .destructive) { deleting = key }
                        }
                    }
                }
            } label: { Text(title).lineLimit(1) }
            .frame(maxWidth: 240)
        }
        .alert("Save Custom Preset", isPresented: $naming) {
            TextField("Preset name", text: $name)
            Button("Save") { workspace.savePreset(name) }
                .disabled(!workspace.canSavePreset(name))
            Button("Cancel", role: .cancel) {}
        } message: { Text("Choose a unique name. Presets include scan options and file paths, but exclude the website address and API keys.") }
        .confirmationDialog("Delete “\(deleting ?? "")”?", isPresented: Binding(
            get: { deleting != nil }, set: { if !$0 { deleting = nil } }
        ), titleVisibility: .visible) {
            Button("Delete Preset", role: .destructive) {
                if let deleting { workspace.deletePreset(deleting) }
            }
        }
    }
}

struct WorkspaceView: View {
    @ObservedObject var workspace: Workspace
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var expandedHistory = Set<String>()
    @State private var sidebarVisibility: NavigationSplitViewVisibility = .all
    @State private var narrow = false
    @State private var inspector = false
    @State private var saveSite = false
    @State private var showOptions = false
    @State private var siteName = ""
    @State private var removeReport: ReportRecord?
    @FocusState private var focusURL: Bool

    var body: some View {
        NavigationSplitView(columnVisibility: $sidebarVisibility) {
            sidebar
                .navigationSplitViewColumnWidth(min: 200, ideal: 252, max: 380)
        } detail: {
            VStack(spacing: 0) {
                detail.frame(maxWidth: .infinity, maxHeight: .infinity)
                Group {
                    if workspace.phase.isBusy {
                        ScanStatusView(workspace: workspace)
                    } else if workspace.completedInBackground != nil {
                        HStack {
                            Label("Scan complete", systemImage: "checkmark.circle")
                            Spacer()
                            Button("View Report") { workspace.acknowledgeCompletion(open: true) }
                            Button("Dismiss", systemImage: "xmark.circle") {
                                workspace.acknowledgeCompletion(open: false)
                            }
                            .labelStyle(.iconOnly).buttonStyle(.borderless)
                        }
                        .padding(.horizontal, 16).padding(.vertical, 8)
                        .background(.bar)
                    }
                }
                .fixedSize(horizontal: false, vertical: true)
            }
                .frame(minWidth: 355, minHeight: 375)
                .inspector(isPresented: inspectorPresentation(compact: false)) {
                    if let report = workspace.selectedReport {
                        ReportInspector(workspace: workspace, report: report)
                            .id(report.id)
                            .inspectorColumnWidth(min: 228, ideal: 254, max: 320)
                    }
                }
                .sheet(isPresented: inspectorPresentation(compact: true)) {
                    if let report = workspace.selectedReport {
                        VStack(spacing: 0) {
                            ReportInspector(workspace: workspace, report: report)
                                .id(report.id)
                            HStack {
                                Spacer()
                                Button("Done") { inspector = false }.keyboardShortcut(.cancelAction)
                            }
                            .padding(12)
                        }
                        .frame(minWidth: 340, minHeight: 360)
                    }
                }
                .toolbar { toolbar }
        }
        .navigationSplitViewStyle(.balanced)
        .frame(minWidth: 450, minHeight: 430)
        .background {
            GeometryReader { geometry in
                Color.clear.onChange(of: geometry.size.width < 700, initial: true) { _, isNarrow in
                    narrow = isNarrow
                    sidebarVisibility = isNarrow ? .detailOnly : .all
                }
            }
        }
        .onChange(of: workspace.selection) { _, selected in
            if selected == .compose { focusURL = true }
            if narrow, selected != nil { sidebarVisibility = .detailOnly }
            if let report = workspace.selectedReport {
                if case .report = selected { expandedHistory.insert(report.siteKey) }
            } else {
                inspector = false
            }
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
        .alert("Browser checks unavailable", isPresented: Binding(
            get: { workspace.browserFallback != nil }, set: { if !$0 { workspace.browserFallback = nil } }
        ), presenting: workspace.browserFallback) { fallback in
            Button("Continue without browser") { workspace.startWithoutBrowser(fallback) }
            Button("Cancel", role: .cancel) { workspace.browserFallback = nil }
        } message: { _ in
            Text("No Chromium browser is available. You can still run HTTP and crawler-file checks. Rendered text, accessibility, and browser performance will not be checked.")
        }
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

    private func inspectorPresentation(compact: Bool) -> Binding<Bool> {
        Binding {
            inspector && narrow == compact && workspace.selectedReport != nil
        } set: { showing in
            if narrow == compact { inspector = showing }
        }
    }

    private var sidebar: some View {
        let sites = workspace.filteredSites
        let groups = historyGroups
        return List(selection: $workspace.selection) {
            Label("New scan", systemImage: "plus").tag(SidebarSelection.compose)
            if !sites.isEmpty {
                Section("Saved sites") {
                    ForEach(sites) { site in
                        Label {
                            Text(site.name).lineLimit(1)
                        } icon: {
                            SiteBadge(store: workspace.favicons, target: site.target)
                        }
                            .tag(SidebarSelection.site(site.id))
                            .contextMenu {
                                Button("Run scan") { workspace.startSavedSite(site) }
                                    .disabled(workspace.phase.isBusy)
                                Button("Edit Options") { workspace.edit(site) }
                                Divider()
                                Button("Remove Saved Site", role: .destructive) { workspace.removeSite(site) }
                            }
                    }
                }
            }
            if !groups.isEmpty {
                Section("Scan history") {
                    ForEach(groups) { group in
                        let expanded = historyExpansion(group.id)
                        HStack(spacing: 7) {
                            if workspace.search.isEmpty {
                                Button {
                                    expanded.wrappedValue.toggle()
                                } label: {
                                    Image(systemName: expanded.wrappedValue ? "chevron.down" : "chevron.right")
                                        .font(.caption.weight(.semibold))
                                        .frame(width: 14, height: 24)
                                }
                                .buttonStyle(.borderless)
                                .foregroundStyle(.secondary)
                                .help(expanded.wrappedValue ? "Hide scans" : "Show scans")
                                .accessibilityLabel(expanded.wrappedValue ? "Hide scans for \(group.name)" : "Show scans for \(group.name)")
                            }
                            SiteBadge(store: workspace.favicons, target: URL(string: group.id))
                            Text(group.name).lineLimit(1).truncationMode(.middle)
                            Spacer(minLength: 2)
                            Text(group.reports.count, format: .number)
                                .font(.caption.monospacedDigit()).foregroundStyle(.secondary)
                        }
                        .frame(maxWidth: .infinity, minHeight: 28, alignment: .leading)
                        .contentShape(Rectangle())
                        .tag(SidebarSelection.history(group.id))
                        .help(group.name)
                        if expanded.wrappedValue {
                            ForEach(group.reports) { report in
                                historyRow(report).padding(.leading, 17)
                            }
                        }
                    }
                }
            }
        }
        .listStyle(.sidebar)
        .searchable(text: $workspace.search, placement: .sidebar, prompt: "Search reports and sites")
        .navigationTitle("Site Audit")
        .overlay {
            if workspace.loaded && !workspace.search.isEmpty &&
                groups.isEmpty && sites.isEmpty {
                ContentUnavailableView.search(text: workspace.search)
                    .allowsHitTesting(false)
            }
        }
    }

    private struct HistoryGroup: Identifiable {
        let id: String
        let reports: [ReportRecord]
        var name: String { URL(string: id)?.host(percentEncoded: false) ?? id }
    }

    private var historyGroups: [HistoryGroup] {
        let groups = Dictionary(grouping: workspace.filteredRecords, by: \.siteKey)
        return groups.map { HistoryGroup(id: $0.key, reports: $0.value) }.sorted {
            ReportDisk.newestFirst($0.reports[0], $1.reports[0])
        }
    }

    private func historyExpansion(_ origin: String) -> Binding<Bool> {
        Binding {
            expandedHistory.contains(origin) || !workspace.search.isEmpty
        } set: { expanded in
            guard workspace.search.isEmpty else { return }
            withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.18)) {
                if expanded { expandedHistory.insert(origin) }
                else { expandedHistory.remove(origin) }
            }
        }
    }

    private func historyRow(_ report: ReportRecord) -> some View {
        let url = URL(string: report.snapshot.target)
        let path = url?.path ?? "/"
        return VStack(alignment: .leading, spacing: 2) {
            if path != "/" || url?.query != nil {
                Text(path + (url?.query.map { "?" + $0 } ?? "")).lineLimit(1).truncationMode(.middle)
            }
            Text(report.metadata.created, format: .dateTime.year().month(.abbreviated).day().hour().minute())
                .font(.caption).foregroundStyle(.secondary)
        }
        .accessibilityElement(children: .combine)
        .tag(SidebarSelection.report(report.id))
        .contextMenu { reportActions(report) }
    }

    @ViewBuilder private var detail: some View {
        if let report = workspace.selectedReport {
            ReportDetail(workspace: workspace, report: report).id(report.id)
        } else if let site = workspace.selectedSite {
            Form {
                Section {
                    Text(site.target.absoluteString).textSelection(.enabled).font(.title3)
                    LabeledContent("Preset", value: site.options.presetTitle)
                    Text(site.options.scopeSummary).font(.caption).foregroundStyle(.secondary)
                    if let schedule = site.schedule {
                        LabeledContent("Schedule", value: schedule.frequency.title)
                    }
                }
            }
            .formStyle(.grouped)
            .navigationTitle(site.name)
        } else {
            Form {
                Section {
                    TextField("Website URL", text: $workspace.address, prompt: Text("example.com"))
                        .textFieldStyle(.roundedBorder)
                        .focused($focusURL)
                        .onSubmit { workspace.runSelectedScan() }
                        .accessibilityIdentifier("scan-address")
                    if !workspace.address.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && validAddress == nil {
                        Label("Enter a website address such as example.com", systemImage: "info.circle")
                            .font(.caption).foregroundStyle(.secondary)
                    }
                }
                Section {
                    ScanPresetMenu(workspace: workspace)
                    Text(workspace.options.scopeSummary).font(.caption).foregroundStyle(.secondary)
                        .accessibilityIdentifier("scan-scope-summary")
                    if workspace.options.verifyRoutes == true && workspace.options.mode.supportsBrowser && workspace.options.focusedRule == nil {
                        TextField("Affected paths", text: Binding(
                            get: { workspace.options.changedRoutes ?? "" },
                            set: { workspace.options.changedRoutes = $0.isEmpty ? nil : $0 }
                        ), prompt: Text("/docs/page (one per line, up to 20)"), axis: .vertical)
                        .lineLimit(1...5)
                    }
                    Button {
                        withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.18)) { showOptions.toggle() }
                    } label: {
                        Label("Scan options", systemImage: showOptions ? "chevron.down" : "chevron.right")
                    }
                    .buttonStyle(.borderless)
                    .accessibilityValue(showOptions ? "Expanded" : "Collapsed")
                }
                if showOptions {
                    AuditOptionsView(options: $workspace.options, browserAvailable: workspace.configuredBrowser() != nil)
                }
            }
            .onChange(of: workspace.options.focusedRule, initial: true) { _, rule in
                if rule != nil { showOptions = true }
            }
            .formStyle(.grouped)
            .navigationTitle("New scan")
            .onAppear { focusURL = true }
        }
    }

    private var validAddress: URL? { try? ScanTarget.parse(workspace.address) }

    @ToolbarContentBuilder private var toolbar: some ToolbarContent {
        ToolbarItem(placement: .primaryAction) {
            if workspace.phase.isBusy {
                Button(workspace.phase.canCancel ? "Cancel" : "Cancelling…", systemImage: "xmark") {
                    workspace.cancel()
                }
                .labelStyle(.titleAndIcon)
                .disabled(!workspace.phase.canCancel)
                .accessibilityIdentifier("cancel-operation")
            } else {
                Button("Run scan", systemImage: "play.fill") { workspace.runSelectedScan() }
                    .labelStyle(.titleAndIcon)
                    .buttonStyle(.borderedProminent)
                    .disabled(!workspace.canRunSelectedScan)
                    .accessibilityIdentifier("start-scan")
            }
        }
        if let report = workspace.selectedReport {
            ToolbarItem {
                Menu {
                    Button(workspace.comparison?.currentID == report.id ? "Copy changes for AI" : "Copy all findings for AI",
                           systemImage: "doc.on.doc") { workspace.copyAgentReport(report) }
                    Divider()
                    ForEach(ReportFormat.allCases) { format in
                        Button("Export " + format.title + "…") { workspace.prepareExport(format, record: report) }
                    }
                    if let html = workspace.visibleHTML(report) {
                        ShareLink(item: html) { Label("Share HTML Report", systemImage: "square.and.arrow.up") }
                    }
                } label: {
                    Label("Share", systemImage: workspace.agentCopyID == report.id ? "checkmark" : "square.and.arrow.up")
                }
                .help("Share report")
                .disabled(workspace.phase.isBusy)
            }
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
        }
        ToolbarItem {
            Menu {
                if let report = workspace.selectedReport {
                    let site = workspace.savedSite(for: report)
                    ScheduleMenu(schedule: site?.schedule, denied: workspace.scheduledNotificationDenied) {
                        workspace.setSchedule($0, for: report)
                    }
                    if let site {
                        Button("Edit scan options") { workspace.edit(site) }
                    }
                } else if let site = workspace.selectedSite {
                    ScheduleMenu(schedule: site.schedule, denied: workspace.scheduledNotificationDenied) {
                        workspace.setSchedule($0, for: site)
                    }
                    Button("Edit scan options") { workspace.edit(site) }
                } else {
                    let saved = workspace.sites.first { $0.target == validAddress }
                    Button("Save site…") {
                        siteName = saved?.name ?? validAddress?.host ?? ""
                        saveSite = true
                    }
                    if let saved {
                        ScheduleMenu(schedule: saved.schedule, denied: workspace.scheduledNotificationDenied) {
                            workspace.setSchedule($0, for: saved)
                        }
                    }
                }
            } label: { Label("Site", systemImage: "bookmark") }
            .disabled(workspace.selectedReport == nil && workspace.selectedSite == nil && validAddress == nil)
            .help("Save site, edit scan options or manage schedule")
        }
    }

    @ViewBuilder private func reportActions(_ report: ReportRecord) -> some View {
        if let html = workspace.visibleHTML(report) {
            Button("Quick Look", systemImage: "eye") { workspace.previewURL = html }
            Button("Open in Browser", systemImage: "safari") { NSWorkspace.shared.open(html) }
        }
        Button("Reveal in Finder", systemImage: "folder") {
            NSWorkspace.shared.activateFileViewerSelecting([report.directory])
        }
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
        case .diagnostics: panel.allowedContentTypes = [.json]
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

private struct ScanTrends: View {
    let records: [ReportRecord]
    @Environment(\.dismiss) private var dismiss
    @State private var speed = false

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            HStack {
                Text("Scan history").font(.title2.bold())
                Spacer()
                Button("Done") { dismiss() }.keyboardShortcut(.cancelAction)
            }
            Picker("Metric", selection: $speed) {
                Text("Errors and warnings").tag(false)
                Text("Slowest median LCP").tag(true)
            }.pickerStyle(.segmented).labelsHidden()
            let samples = records.filter { $0.snapshot.coverageComplete && (!speed || $0.snapshot.summary.worstLCP != nil) }
            if samples.isEmpty {
                ContentUnavailableView("No complete measurements", systemImage: "chart.xyaxis.line")
            } else {
                Chart(samples) { record in
                    let summary = record.snapshot.summary
                    let value = speed ? (summary.worstLCP ?? 0) : Double(summary.errors + summary.warnings)
                    LineMark(x: .value("Scan", record.metadata.created), y: .value(speed ? "LCP (ms)" : "Issues", value))
                        .symbol(.circle)
                }.frame(height: 154)
            }
            List(records) { record in
                let summary = record.snapshot.summary
                HStack {
                    Text(record.metadata.created.formatted(date: .abbreviated, time: .shortened))
                    if !record.snapshot.coverageComplete { Text("Partial").foregroundStyle(.secondary) }
                    if let note = record.metadata.note { Text(note).lineLimit(1).help(note) }
                    Spacer()
                    if speed {
                        Text(summary.worstLCP.map { $0.formatted(.number.precision(.fractionLength(0))) + " ms" } ?? "—")
                    } else {
                        Text("\(summary.errors) errors, \(summary.warnings) warnings")
                    }
                }.monospacedDigit()
            }
        }.padding(20).frame(width: 540, height: 480)
    }
}

struct ReportDetail: View {
    @ObservedObject var workspace: Workspace
    let report: ReportRecord
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var showTrends = false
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
                    scanActions
                }
                VStack(alignment: .leading, spacing: 8) {
                    overview
                    scanActions
                }
            }
            .padding(.horizontal, 16).padding(.vertical, 8)
            Divider()
            if let html = workspace.visibleHTML(report) {
                ReportReader(url: html, prepareRetest: { workspace.prepareRetest(report, values: $0) },
                             verifyGroup: { values, completion in
                                 workspace.verifyGroup(report, values: values, completion: completion)
                             })
                    .id(html)
                    .transition(.opacity)
            } else if let result = workspace.displayedReport, result.id == report.id,
                      case let .failure(error) = result.content {
                ContentUnavailableView("Couldn’t open report", systemImage: "exclamationmark.triangle",
                                       description: Text(error.localizedDescription))
            } else {
                ProgressView("Opening report").frame(maxWidth: .infinity, maxHeight: .infinity)
            }
        }
        .animation(reduceMotion ? nil : .easeInOut(duration: 0.2), value: activeComparison?.html)
        .navigationTitle(report.title)
        .task(id: report.id) { await workspace.display(report) }
        .sheet(isPresented: $showTrends) {
            ScanTrends(records: workspace.records.filter {
                $0.snapshot.target == report.snapshot.target && $0.metadata.options == report.metadata.options
            })
        }
        .sheet(isPresented: $compareSheet) {
            let history = workspace.previous(for: report)
            let selected = history.first { $0.id == previousID }
            VStack(alignment: .leading, spacing: 16) {
                Text("Compare Reports").font(.title2.bold())
                Picker("Earlier scan", selection: $previousID) {
                    Text("Choose a scan").tag(UUID?.none)
                    ForEach(history) { earlier in
                        Text(earlier.metadata.created.formatted(date: .abbreviated, time: .standard))
                            .tag(Optional(earlier.id))
                    }
                }
                HStack {
                    Spacer()
                    Button("Cancel") { compareSheet = false }.keyboardShortcut(.cancelAction)
                    Button("Compare") {
                        if let earlier = selected {
                            compareSheet = false
                            workspace.compare(report, with: earlier)
                        }
                    }
                    .buttonStyle(.borderedProminent)
                    .keyboardShortcut(.defaultAction)
                    .disabled(selected == nil)
                }
            }
            .padding(22)
            .frame(width: 415)
        }
    }

    private var scanActions: some View {
        HStack(spacing: 8) {
            Button("Scan history", systemImage: "chart.xyaxis.line") { showTrends = true }
                .labelStyle(.iconOnly).buttonStyle(.borderless).help("Trends for the same scan settings")
            compareButton.buttonStyle(.borderless).fixedSize()

        }
    }

    private var overview: some View {
        let summary = report.snapshot.summary
        let route = URL(string: report.snapshot.target)?.path ?? ""
        return VStack(alignment: .leading, spacing: 4) {
            HStack(spacing: 6) {
                if activeComparison != nil {
                    Image(systemName: "rectangle.split.2x1").accessibilityLabel("Comparison")
                }
                Text(report.metadata.created.formatted(date: .abbreviated, time: .shortened))
                    .font(.headline)
                if !route.isEmpty && route != "/" {
                    Text(route).foregroundStyle(.secondary).lineLimit(1).truncationMode(.middle)
                }
            }
            HStack(spacing: 12) {
                if !report.snapshot.coverageComplete {
                    Label("Limited coverage", systemImage: "exclamationmark.triangle")
                        .foregroundStyle(.orange)
                        .help("Review skipped pages and timeouts in Findings.")
                } else if summary.isEmpty {
                    Label("No findings", systemImage: "checkmark.circle")
                }
            }
            .font(.caption)
            .foregroundStyle(.secondary)
        }
        .help(report.snapshot.target)
        .contextMenu {
            Button("Copy URL") {
                NSPasteboard.general.clearContents()
                NSPasteboard.general.setString(report.snapshot.target, forType: .string)
            }
        }
    }

    private var compareButton: some View {
        Group {
            if activeComparison != nil {
                Button("Exit Comparison", systemImage: "arrow.uturn.backward") { workspace.removeComparison() }
            } else {
                let history = workspace.previous(for: report)
                Menu {
                    Button("Choose Earlier Scan…") {
                        previousID = history.first?.id
                        compareSheet = true
                    }
                } label: {
                    Label("Compare", systemImage: "rectangle.split.2x1")
                } primaryAction: {
                    if let previous = history.first { workspace.compare(report, with: previous) }
                }
                .disabled(workspace.phase.isBusy || history.isEmpty)
                .help("Compare with the previous scan. Use the menu to choose another.")
            }
        }
    }
}

private struct ScheduleMenu: View {
    let schedule: ScanSchedule?
    let denied: Bool
    let choose: (ScanFrequency?) -> Void

    var body: some View {
        Menu {
            Button("Off") { choose(nil) }
            ForEach(ScanFrequency.allCases, id: \.self) { frequency in
                Button {
                    choose(frequency)
                } label: {
                    if schedule?.frequency == frequency { Label(frequency.title, systemImage: "checkmark") }
                    else { Text(frequency.title) }
                }
            }
            Divider()
            if let schedule {
                if let complete = schedule.lastComplete {
                    Text("Last complete scan \(complete.formatted(date: .abbreviated, time: .shortened))")
                }
                Text("Next: \(schedule.nextRun.formatted(date: .abbreviated, time: .shortened))")
            }
            Text("Runs while Site Audit is open.")
            if denied { Text("Allow notifications in System Settings to receive alerts.") }
        } label: {
            Label(schedule?.frequency.title ?? "Schedule", systemImage: "calendar")
        }
        .help("Run daily or weekly while Site Audit is open. Alerts flag errors, warnings, and failed scans.")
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

private struct SiteBadge: View {
    @ObservedObject var store: FaviconStore
    let target: URL?

    var body: some View {
        Group {
            if let target, let icon = store.images[FaviconStore.key(target)] {
                Image(nsImage: icon).resizable().scaledToFit()
            } else {
                Image(systemName: "globe").foregroundStyle(.secondary)
            }
        }
        .frame(width: 16, height: 16)
        .accessibilityHidden(true)
        .task(id: target) { if let target { store.refresh(target) } }
    }
}

private struct ScanStatusView: View {
    @ObservedObject var workspace: Workspace

    var body: some View {
        let progress = workspace.progress
        let scanning = workspace.phase.isScan
        let title = scanning ? progress.title : (workspace.phase.activity ?? "")
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 10) {
                Text(title).font(.callout.weight(.semibold))
                if scanning, let host = workspace.scanTarget?.host {
                    Text(host).foregroundStyle(.secondary).lineLimit(1)
                }
                Spacer(minLength: 8)
                if let started = workspace.phase.started {
                    TimelineView(.periodic(from: started, by: 1)) { context in
                        let elapsed = max(0, Int(context.date.timeIntervalSince(started)))
                        if scanning, let expected = workspace.estimateSeconds, expected > elapsed {
                            Text("About \(max(1, (expected - elapsed + 59) / 60)) min left")
                                .font(.caption).foregroundStyle(.secondary)
                        }
                        Text(Duration.seconds(elapsed).formatted(.time(pattern: .minuteSecond)))
                            .font(.caption.monospacedDigit())
                            .foregroundStyle(.secondary)
                            .accessibilityLabel("Elapsed time")
                    }
                }
            }
            if scanning, let total = progress.total, total > 0 {
                ProgressView(value: Double(min(max(progress.completed, 0), total)), total: Double(total))
                    .accessibilityLabel(title)
                Text("\(progress.completed.formatted()) of \(total.formatted()) checked")
                    .font(.caption.monospacedDigit()).foregroundStyle(.secondary)
            } else {
                ProgressView().progressViewStyle(.linear).accessibilityLabel(title)
                if scanning && progress.completed > 0 {
                    Text("\(progress.completed.formatted()) checked")
                        .font(.caption.monospacedDigit()).foregroundStyle(.secondary)
                }
            }
            if scanning, let item = progress.detail {
                Text(item).font(.caption).foregroundStyle(.secondary)
                    .lineLimit(1).truncationMode(.middle).help(item)
            }
            if scanning {
                TimelineView(.periodic(from: workspace.lastProgress, by: 1)) { context in
                    let quiet = Int(context.date.timeIntervalSince(workspace.lastProgress))
                    if quiet >= 5 {
                        Text("No progress update for \(Duration.seconds(quiet).formatted(.time(pattern: .minuteSecond)))")
                            .font(.caption.monospacedDigit()).foregroundStyle(.secondary)
                    }
                }
            }
        }
        .padding(.horizontal, 16).padding(.vertical, 10)
        .background(.bar)
        .overlay(alignment: .top) { Divider() }
        .accessibilityElement(children: .contain)
    }
}
