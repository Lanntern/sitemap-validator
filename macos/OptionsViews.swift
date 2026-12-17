import AppKit
import SwiftUI
import UniformTypeIdentifiers
import UserNotifications

struct ScanScopePicker: View {
    @Binding var mode: ScanMode

    var body: some View {
        Picker("Scope", selection: $mode) {
            ForEach(ScanMode.allCases) { mode in
                Text(mode.title).tag(mode)
            }
        }
        .help(mode.description)
    }
}

struct AuditOptionsView: View {
    @Binding var options: ScanOptions
    var browserAvailable = false
    var showScope = true
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var advanced = false

    var body: some View {
        Section {
            if showScope { ScanScopePicker(mode: $options.mode) }
            if options.mode.supportsBrowser {
                if let rule = options.focusedRule {
                    LabeledContent("Retest") {
                        Text(rule).font(.body.monospaced())
                        Button("Clear") {
                            options.focusedRule = nil
                            options.changedRoutes = nil
                        }
                    }
                    TextField("Affected pages", text: value($options.changedRoutes), axis: .vertical)
                        .lineLimit(1...5)
                }
                Toggle(ScanProfileLimits.title("browser", "Browser checks"), isOn: $options.browser)
                    .help(browserAvailable ? "Capture live Chromium console and page diagnostics." :
                            "Pick an installed Chromium browser in Settings.")
                Toggle(ScanProfileLimits.title("quality", "Strict page audit"), isOn: Binding(
                    get: { options.strictQuality ?? false },
                    set: { options.strictQuality = $0 ? true : nil }
                ))
                .help("Measure browser performance, inspect cache headers, run axe, and check visible copy.")
                if options.strictQuality == true {
                    Toggle(ScanProfileLimits.title("experiments", "Test optimizations on the first page"), isOn: Binding(
                        get: { options.experiments == true },
                        set: { options.experiments = $0 ? true : nil }
                    ))
                    Text("Up to 90 extra visits in isolated browser sessions. Changes stay local.")
                        .font(.caption).foregroundStyle(.secondary)
                    Toggle(ScanProfileLimits.title("deep", "Test interactions and repeat visits"), isOn: Binding(
                        get: { options.browserScenarios == true },
                        set: { options.browserScenarios = $0 ? true : nil }
                    ))
                    .help("Scroll pages, check keyboard focus and layout, and compare cold and warm visits.")
                    if options.browserScenarios == true {
                        Toggle(ScanProfileLimits.title("journeys", "Test marked staging controls"), isOn: Binding(
                            get: { options.stagingJourneys == true },
                            set: { options.stagingJourneys = $0 ? true : nil }
                        ))
                        .help("Clicks marked controls repeatedly and tests both consent choices in separate sessions. Use a disposable test site.")
                        Picker(ScanProfileLimits.title("repeat", "Cold runs per page"), selection: Binding(
                            get: { max(3, options.qualityRepeats ?? 3) },
                            set: { options.qualityRepeats = $0 }
                        )) {
                            ForEach(ScanProfileLimits.range("repeat", 3...9), id: \.self) { Text(String($0)).tag($0) }
                        }
                    }
                    Picker(ScanProfileLimits.title("date_format", "Date format"), selection: Binding(
                        get: { options.qualityDateFormat ?? "" },
                        set: { options.qualityDateFormat = $0.isEmpty ? nil : $0 }
                    )) {
                        Text("Detect inconsistent formats").tag("")
                        ForEach(["YYYY-MM-DD", "DD/MM/YYYY", "MM/DD/YYYY", "DD.MM.YYYY"], id: \.self) {
                            Text($0).tag($0)
                        }
                    }
                    fileRow("Extra typo dictionary", $options.typoDictionary, types: [.plainText])
                    Text("Only known English misspellings are flagged by default.").font(.caption).foregroundStyle(.secondary)
                    fileRow("Editorial style", $options.copyStyle, types: [.json])
                }
                ForEach(ScanProfileLimits.desktopLimits, id: \.self) { key in
                    switch key {
                    case "max_pages":
                        Toggle("Limit page checks", isOn: $options.limitPages)
                        if options.limitPages {
                            Stepper(value: $options.pageBudget, in: ScanProfileLimits.range("max_pages", 1...250_000)) {
                                LabeledContent(ScanProfileLimits.title("max_pages", "Maximum URL checks"), value: options.pageBudget.formatted())
                            }
                        }
                    case "browser_jobs":
                        if options.browser && options.strictQuality != true {
                            let workers = ScanProfileLimits.number("browser_jobs", 1)
                            let title = ScanProfileLimits.title("browser_jobs", "Browser workers")
                            Stepper("\(title): \(options.browserWorkers ?? workers)", value: Binding(
                                get: { options.browserWorkers ?? workers },
                                set: { options.browserWorkers = $0 == workers ? nil : $0 }
                            ), in: ScanProfileLimits.range("browser_jobs", 1...4))
                            .help("Uses one worker in Low Power Mode or under thermal pressure.")
                        }
                    case "quality_pages":
                        if options.strictQuality == true {
                            let pageDefault = ScanProfileLimits.number("quality_pages", 3)
                            let title = ScanProfileLimits.title("quality_pages", "Pages for strict checks")
                            let pages = Binding(
                                get: { options.qualityPages ?? pageDefault },
                                set: { options.qualityPages = $0 == pageDefault ? nil : $0 }
                            )
                            Stepper("\(title): \(pages.wrappedValue)", value: pages, in: ScanProfileLimits.range("quality_pages", 1...20))
                        }
                    default:
                        EmptyView()
                    }
                }
                if (options.browser || options.strictQuality == true) && !browserAvailable {
                    Text("Select an installed browser in Settings → General.").foregroundStyle(.secondary)
                }
            }
        } header: {
            if showScope { Text("Scan options") }
        }
        Section {
            Button {
                withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.18)) { advanced.toggle() }
            } label: {
                HStack {
                    Text("Advanced")
                    Spacer()
                    Image(systemName: "chevron.right")
                        .foregroundStyle(.secondary)
                        .rotationEffect(.degrees(advanced ? 90 : 0))
                }
                .frame(maxWidth: .infinity, minHeight: 30)
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .accessibilityValue(advanced ? "Expanded" : "Collapsed")
            if advanced {
                if options.mode.supportsBrowser {
                    Picker("Google PageSpeed", selection: Binding(
                        get: { options.pageSpeed ?? "" },
                        set: { options.pageSpeed = $0.isEmpty ? nil : $0 }
                    )) {
                        Text("Off").tag("")
                        Text("Mobile").tag("mobile")
                        Text("Desktop").tag("desktop")
                        Text("Mobile and desktop").tag("both")
                    }
                    if let mode = options.pageSpeed, !mode.isEmpty {
                        let count = max(1, min(20, options.pageSpeedPages ?? 1))
                        Stepper("Page limit: \(count)", value: Binding(
                            get: { count }, set: { options.pageSpeedPages = $0 }
                        ), in: ScanProfileLimits.range("pagespeed_pages", 1...20))
                        let requests = count * (mode == "both" ? 2 : 1)
                        Text("Sends public URLs to Google. API request limit per scan: \(requests). Add a key in Settings → General for frequent scans.")
                            .font(.callout).foregroundStyle(.secondary)
                    }
                    Toggle(ScanProfileLimits.title("delivery", "Audit security and cache headers"), isOn: Binding(
                        get: { options.deliveryHeaders == true },
                        set: { options.deliveryHeaders = $0 ? true : nil }
                    ))
                    Toggle(ScanProfileLimits.title("diagnostics", "Compare fetch and delivery behavior"), isOn: $options.diagnostics)
                    if options.strictQuality == true && options.browserScenarios == true {
                        Toggle("Include Chrome UX Report data", isOn: Binding(
                            get: { options.cruxFieldData == true },
                            set: { options.cruxFieldData = $0 ? true : nil }
                        ))
                        .help("Sends the page address to Google. Save an API key in Settings → General.")
                        TextField("Local WebDriver endpoints", text: Binding(
                            get: { options.webDrivers ?? "" },
                            set: { options.webDrivers = $0.isEmpty ? nil : $0 }
                        ), axis: .vertical)
                        .help("Enter one engine and local endpoint per line, such as safari=http://127.0.0.1:4444.")
                    }
                    Toggle("Flag pages that should be indexable", isOn: $options.requireIndexable)
                    Toggle("Check media URLs from sitemaps", isOn: $options.checkMedia)
                    Toggle("Compare internal links with the sitemap", isOn: $options.followLinks)
                    if options.followLinks {
                        Stepper(value: $options.crawlBudget, in: ScanProfileLimits.range("crawl", 1...250_000)) {
                            LabeledContent("Crawl limit", value: options.crawlBudget.formatted())
                        }
                    }
                    if options.focusedRule == nil && options.verifyRoutes != true {
                        TextField("Changed routes", text: value($options.changedRoutes), axis: .vertical)
                            .lineLimit(1...4)
                    }
                    TextField("Preview origins", text: $options.previewOrigins, axis: .vertical).lineLimit(1...4)
                    fileRow("Source map", $options.sourceMap, types: [.json])
                    fileRow("Source repository", $options.sourceRepository, folders: true)
                    TextField("Changed since Git ref", text: value($options.changedSince))
                    fileRow("Route manifest", $options.routeManifest, types: [.json])
                    TextField("Compare with site", text: value($options.compareSite))
                    fileRow("Redirect map", $options.redirectMap, types: [.json])
                    Toggle("Use live Search Console", isOn: Binding(
                        get: { options.liveSearchConsole == true }, set: { options.liveSearchConsole = $0 }
                    ))
                    if options.liveSearchConsole == true {
                        TextField("Search Console property", text: value($options.searchConsoleProperty))
                        Stepper(value: Binding(get: { options.inspectURLs ?? 0 }, set: { options.inspectURLs = $0 }),
                                in: ScanProfileLimits.range("gsc_inspect", 0...200)) {
                            LabeledContent("URL inspections", value: (options.inspectURLs ?? 0).formatted())
                        }
                    } else {
                        fileRow("Search Console export", $options.searchConsoleExport, types: [.json])
                    }
                    fileRow("Crawler log", $options.crawlerLog, types: [.json])
                }
                if options.mode == .sitemap || options.mode.supportsBrowser {
                    TextField("Sitemap URLs", text: $options.sitemapURLs, axis: .vertical).lineLimit(1...4)
                }
                if options.mode == .robots || options.mode.supportsBrowser {
                    TextField("Robots paths", text: $options.crawlerPaths, axis: .vertical).lineLimit(1...4)
                }
                if options.mode != .sitemap {
                    TextField("Crawler names", text: $options.crawlerAgents, axis: .vertical).lineLimit(1...4)
                }
                if options.mode == .llms || options.mode.supportsBrowser {
                    TextField("LLMs.txt URLs", text: $options.llmsURLs, axis: .vertical).lineLimit(1...4)
                }
                TextField("Allowed origins", text: $options.extraOrigins, axis: .vertical).lineLimit(1...4)
                Text("For lists, enter one value per line.").font(.caption).foregroundStyle(.secondary)
            }
        }
    }

    private func value(_ binding: Binding<String?>) -> Binding<String> {
        Binding(get: { binding.wrappedValue ?? "" }, set: { binding.wrappedValue = $0.isEmpty ? nil : $0 })
    }

    private func fileRow(_ name: String, _ path: Binding<String?>, types: [UTType] = [], folders: Bool = false) -> some View {
        HStack {
            Text(name)
            Spacer()
            if let file = path.wrappedValue {
                Text(URL(fileURLWithPath: file).lastPathComponent)
                    .foregroundStyle(.secondary).lineLimit(1).help(file)
                Button("Clear", systemImage: "xmark.circle") { path.wrappedValue = nil }
                    .labelStyle(.iconOnly)
                    .accessibilityLabel("Clear \(name)")
            }
            Button("Choose…") {
                let panel = NSOpenPanel()
                panel.canChooseDirectories = folders
                panel.canChooseFiles = !folders
                panel.allowedContentTypes = types
                panel.prompt = "Choose"
                panel.message = name
                panel.begin { response in
                    if response == .OK { path.wrappedValue = panel.url?.path }
                }
            }
            .accessibilityLabel("Choose \(name)")
        }
    }
}

private struct APIKeyEditor: View {
    let credential: AuditKeychain.Credential
    @State private var key = ""
    @State private var stored = false
    @State private var failure: String?

    private var trimmed: String { key.trimmingCharacters(in: .whitespacesAndNewlines) }

    var body: some View {
        SecureField(stored ? "Replace API key" : "API key", text: $key)
            .task { update {} }
        HStack {
            Button(stored ? "Replace Key" : "Save in Keychain") {
                update {
                    try AuditKeychain.save(trimmed, for: credential)
                    key = ""
                }
            }
            .disabled(trimmed.isEmpty)
            if stored {
                Button("Remove Key", role: .destructive) {
                    update { try AuditKeychain.remove(credential); key = "" }
                }
            }
        }
        if let failure { Text(failure).foregroundStyle(.red) }
    }

    private func update(_ action: () throws -> Void) {
        do {
            try action()
            stored = try AuditKeychain.exists(credential)
            failure = nil
        } catch { failure = error.localizedDescription }
    }
}

struct ApplicationSettings: View {
    @ObservedObject var workspace: Workspace
    @ObservedObject var updates: AppUpdates
    @AppStorage("BrowserPath") private var browserPath = ""
    @AppStorage("NotifyWhenDone") private var notifications = false
    @State private var defaults: ScanOptions
    @State private var notificationStatus: String?
    @State private var token = ""
    @State private var tokenStored = false
    @State private var tokenStatus: String?
    @State private var requestingNotifications = false
    @State private var browserSelectionError: String?
    @State private var testingBrowser = false
    @State private var browserTestResult: String?

    private var browserTest: some View {
        HStack {
            Button("Test browser") {
                testingBrowser = true
                browserTestResult = nil
                let selected = browserPath
                Task { @MainActor in
                    defer { testingBrowser = false }
                    do {
                        try await workspace.testBrowser()
                        if browserPath == selected { browserTestResult = "Browser ready." }
                    } catch {
                        if browserPath == selected { browserTestResult = error.localizedDescription }
                    }
                }
            }
            .disabled(testingBrowser || workspace.configuredBrowser() == nil)
            if testingBrowser { ProgressView().controlSize(.small).accessibilityLabel("Testing browser") }
            if let browserTestResult { Text(browserTestResult).textSelection(.enabled) }
        }
        .onChange(of: browserPath) { _, _ in browserTestResult = nil }
    }

    init(workspace: Workspace, updates: AppUpdates) {
        self.workspace = workspace
        self.updates = updates
        _defaults = State(initialValue: workspace.defaultOptions)
    }

    var body: some View {
        TabView {
            Form {
                Section("Browser") {
                    let installed = workspace.installedBrowsers()
                    LabeledContent("Browser for scans") {
                        Menu {
                            Button("Automatic (Chrome for Testing)") {
                                workspace.selectBrowser(nil)
                                browserSelectionError = nil
                            }
                            if !installed.isEmpty { Divider() }
                            ForEach(installed) { browser in
                                if let executable = browser.executable {
                                    Button {
                                        browserSelectionError = workspace.selectBrowser(executable, allowPersonal: true) ?
                                            nil : "This browser could not be selected."
                                    } label: {
                                        if browserPath == executable.path {
                                            Label(browser.name, systemImage: "checkmark")
                                        } else {
                                            Text(browser.name)
                                        }
                                    }
                                } else {
                                    Button("Safari (WebDriver only)") {}
                                        .disabled(true)
                                }
                            }
                            Divider()
                            Button("Locate Testing Browser…", action: selectBrowser)
                        } label: {
                            Text(workspace.configuredBrowser()?.lastPathComponent ?? "Choose Browser…")
                        }
                    }
                    browserTest
                    if let browserSelectionError {
                        Text(browserSelectionError).foregroundStyle(.secondary)
                    } else if workspace.usesPersonalBrowser {
                        Text("Scans use a temporary profile. macOS may still show an App Management warning for this browser.")
                            .foregroundStyle(.secondary)
                    } else if workspace.configuredBrowser() == nil && installed.contains(where: { $0.executable != nil }) {
                        Text("Pick an installed browser from the menu.")
                            .foregroundStyle(.secondary)
                    }
                    if installed.contains(where: { $0.id == "com.apple.Safari" }) {
                        Text("Add a local Safari WebDriver under Advanced scan options.")
                            .foregroundStyle(.secondary)
                    }
                    if !installed.contains(where: { $0.executable != nil }),
                       let address = URL(string: "https://googlechromelabs.github.io/chrome-for-testing/") {
                        Link("Download Chrome for Testing", destination: address)
                    }
                }
                Section("Notifications") {
                    Toggle("Notify when a background scan finishes", isOn: Binding(
                        get: { notifications }, set: { enabled in
                            if !enabled { notifications = false; return }
                            requestingNotifications = true
                            Task { @MainActor in
                                defer { requestingNotifications = false }
                                do {
                                    notifications = try await UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound])
                                    notificationStatus = notifications ? nil : "Notifications are disabled in System Settings."
                                } catch { notificationStatus = error.localizedDescription }
                            }
                        }
                    ))
                    .disabled(requestingNotifications)
                    if let notificationStatus { Text(notificationStatus).foregroundStyle(.secondary) }
                }
                Section("Search Console") {
                    SecureField("Read-only access token", text: $token)
                    HStack {
                        Button(tokenStored ? "Replace Token" : "Save in Keychain") {
                            keychainAction { try AuditKeychain.save(token.trimmingCharacters(in: .whitespacesAndNewlines)) }
                            token = ""
                        }
                        .disabled(token.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                        if tokenStored {
                            Button("Remove Token", role: .destructive) { keychainAction { try AuditKeychain.remove() } }
                        }
                    }
                    if let tokenStatus { Text(tokenStatus).foregroundStyle(.secondary) }
                }
                Section("PageSpeed Insights") {
                    APIKeyEditor(credential: .pageSpeed)
                    Link("Get a PageSpeed API key", destination: URL(string: "https://developers.google.com/speed/docs/insights/v5/get-started")!)
                }
                Section("Chrome UX Report") {
                    APIKeyEditor(credential: .crux)
                }
                Section("Reports") {
                    Button("Show Report Folder in Finder", systemImage: "folder") {
                        NSWorkspace.shared.open(workspace.disk.history)
                    }
                }
            }
            .formStyle(.grouped)
            .tabItem { Label("General", systemImage: "gearshape") }
            .task {
                keychainAction {}
            }
            Form {
                let app = Bundle.main.bundleURL
                Section("Installation") {
                    LabeledContent("Running copy", value: app.lastPathComponent)
                    if app.lastPathComponent != "Site Audit.app" {
                        Text("Quit this copy before renaming it to Site Audit.app in Finder. If that name is taken, check which copy you want to keep first.")
                            .font(.callout).foregroundStyle(.secondary)
                    }
                    Button("Show Running Copy in Finder", systemImage: "folder") {
                        NSWorkspace.shared.activateFileViewerSelecting([app])
                    }
                }
                Button(updates.hasSignedChannel ? "Check and Install Updates" : "Check for Updates…") { updates.checkNow() }
                    .disabled(updates.checking)
                if updates.hasSignedChannel {
                    if updates.progress != nil { UpdateProgressRow(updates: updates) }
                    Text("Manual checks install available updates and restart Site Audit when your work finishes.")
                        .font(.callout).foregroundStyle(.secondary)
                    Toggle("Download scheduled updates automatically", isOn: $updates.automaticallyInstall)
                }
                if let version = updates.version {
                    Button("Download Site Audit \(version)…") { updates.openReleases() }
                }
            }
            .formStyle(.grouped)
            .tabItem { Label("Updates", systemImage: "arrow.triangle.2.circlepath") }
            Form {
                AuditOptionsView(options: $defaults, browserAvailable: workspace.configuredBrowser() != nil)
                Button("Restore Defaults") { defaults = ScanOptions() }
            }
            .formStyle(.grouped)
            .onChange(of: defaults) { _, value in workspace.setDefaultOptions(value) }
            .tabItem { Label("Scan Defaults", systemImage: "slider.horizontal.3") }
        }
        .padding(12)
        .frame(width: 520, height: 480)
    }

    private func keychainAction(_ action: () throws -> Void) {
        do {
            try action()
            tokenStored = try AuditKeychain.exists()
            tokenStatus = tokenStored ? "Saved in Keychain." : nil
        } catch { tokenStatus = error.localizedDescription }
    }

    private func selectBrowser() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.application, .unixExecutable]
        panel.canChooseDirectories = false
        panel.prompt = "Choose"
        panel.begin { result in
            guard result == .OK, let url = panel.url else { return }
            browserSelectionError = workspace.selectBrowser(url) ?
                nil : "Choose Chrome for Testing or chrome-headless-shell."
        }
    }
}

struct UpdateProgressRow: View {
    @ObservedObject var updates: AppUpdates

    var body: some View {
        HStack {
            if updates.checking { ProgressView().controlSize(.small) }
            else { Image(systemName: "checkmark.circle.fill").foregroundStyle(.green) }
            Text(updates.progress ?? "").font(.callout)
            Spacer()
            if let cancel = updates.cancel { Button("Cancel", action: cancel) }
        }
        .accessibilityElement(children: .contain)
    }
}
