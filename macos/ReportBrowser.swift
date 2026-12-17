import AppKit
import SwiftUI
import WebKit
import QuickLook

@MainActor
final class ReportNavigation: ObservableObject {
    weak var browser: WKWebView?
    @Published var preview: URL?
    @Published var retest: [String]?
    private var temporaryImage: URL?

    func clearImage() {
        if let temporaryImage { try? FileManager.default.removeItem(at: temporaryImage) }
        temporaryImage = nil
    }

    func showImage(_ raw: String) {
        guard preview == nil, raw.utf8.count <= 250_000, let comma = raw.firstIndex(of: ","),
              ["data:image/jpeg;base64", "data:image/webp;base64", "data:image/png;base64",
               "data:image/gif;base64", "data:image/x-icon;base64"].contains(String(raw[..<comma])),
              let data = Data(base64Encoded: String(raw[raw.index(after: comma)...])),
              let image = NSImage(data: data), image.size.width <= 4096, image.size.height <= 4096,
              let tiff = image.tiffRepresentation else { return }
        clearImage()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString + ".tiff")
        do {
            try tiff.write(to: url, options: .withoutOverwriting)
            temporaryImage = url
            preview = url
        } catch { NSSound.beep() }
    }

    @Published var ready = false
    @Published var searchable = false

    func jump(toSearch: Bool) {
        guard let browser, ready else { return }
        browser.window?.makeFirstResponder(browser)
        let script = toSearch
            ? "window.auditShowView?.('findings'); const field = document.getElementById('search'); if (field) { field.scrollIntoView({block:'center'}); field.select(); field.focus(); }"
            : "window.scrollTo(0,0); document.activeElement?.blur();"
        browser.evaluateJavaScript("(() => { " + script + " })()", completionHandler: nil)
    }
}

struct ReportReader: View {
    let url: URL
    let prepareRetest: ([String]) -> Void
    let verifyGroup: ([String], @escaping ([String: String], String) -> Void) -> Void
    @StateObject private var navigation = ReportNavigation()
    @AppStorage("reportTextZoom") private var zoom = 100

    var body: some View {
        VStack(spacing: 0) {
            LocalReportView(url: url, navigation: navigation, zoom: max(75, min(175, zoom)), verifyGroup: verifyGroup)
                .quickLookPreview($navigation.preview)
                .onChange(of: navigation.retest) { _, value in
                    guard let value else { return }
                    navigation.retest = nil
                    prepareRetest(value)
                }
                .onChange(of: navigation.preview) { _, value in
                    if value == nil { navigation.clearImage() }
                }
                .onDisappear { navigation.clearImage() }
            Divider()
            HStack(spacing: 12) {
                Button("Overview", systemImage: "arrow.up.to.line") { navigation.jump(toSearch: false) }
                    .keyboardShortcut(.upArrow, modifiers: .command)
                Button("Find Issues", systemImage: "magnifyingglass") { navigation.jump(toSearch: true) }
                    .keyboardShortcut("f")
                    .disabled(!navigation.searchable)
                Button("Jump to", systemImage: "command") {
                    navigation.browser?.evaluateJavaScript("window.auditJump?.()", completionHandler: nil)
                }
                .keyboardShortcut("k").disabled(!navigation.ready)
                Spacer()
                ControlGroup {
                    Button("Zoom Out", systemImage: "minus") { zoom -= 25 }
                        .keyboardShortcut("-").disabled(zoom <= 75)
                    Button("\(zoom)%") { zoom = 100 }
                        .keyboardShortcut("0").help("Actual Size")
                    Button("Zoom In", systemImage: "plus") { zoom += 25 }
                        .keyboardShortcut("=").disabled(zoom >= 175)
                }
                .labelStyle(.iconOnly)
                .fixedSize()
            }
            .disabled(!navigation.ready)
            .controlSize(.small)
            .padding(.horizontal, 16).padding(.vertical, 7)
            .background(.bar)
        }
    }
}

struct LocalReportView: NSViewRepresentable {
    let url: URL

    let navigation: ReportNavigation
    let zoom: Int
    let verifyGroup: ([String], @escaping ([String: String], String) -> Void) -> Void

    func makeCoordinator() -> Coordinator { Coordinator(navigation, verifyGroup: verifyGroup) }

    func makeNSView(context: Context) -> WKWebView {
        let configuration = WKWebViewConfiguration()
        configuration.websiteDataStore = .nonPersistent()
        configuration.userContentController.add(context.coordinator, name: "previewImage")
        configuration.userContentController.add(context.coordinator, name: "categoryPrefs")
        configuration.userContentController.add(context.coordinator, name: "prepareRetest")
        configuration.userContentController.add(context.coordinator, name: "prepareGroupRetest")
        configuration.userContentController.addUserScript(WKUserScript(
            source: """
            document.documentElement.dataset.embedded = 'true';
            const style = document.createElement('style');
            style.textContent = 'main > header{display:none}body{margin-top:0;padding-top:0}';
            document.head.append(style);
            """, injectionTime: .atDocumentEnd, forMainFrameOnly: true
        ))
        let view = WKWebView(frame: .zero, configuration: configuration)
        navigation.browser = view
        view.navigationDelegate = context.coordinator
        view.allowsBackForwardNavigationGestures = false
        return view
    }

    func updateNSView(_ view: WKWebView, context: Context) {
        view.pageZoom = CGFloat(zoom) / 100
        let coordinator = context.coordinator
        coordinator.verifyGroup = verifyGroup
        guard coordinator.file != url else { return }
        coordinator.file = url
        view.loadFileURL(url, allowingReadAccessTo: url)
    }

    static func dismantleNSView(_ view: WKWebView, coordinator: Coordinator) {
        view.configuration.userContentController.removeScriptMessageHandler(forName: "previewImage")
        view.configuration.userContentController.removeScriptMessageHandler(forName: "categoryPrefs")
        view.configuration.userContentController.removeScriptMessageHandler(forName: "prepareRetest")
        view.configuration.userContentController.removeScriptMessageHandler(forName: "prepareGroupRetest")
        view.stopLoading()
        view.navigationDelegate = nil
    }

    @MainActor final class Coordinator: NSObject, WKNavigationDelegate, WKScriptMessageHandler {
        func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
            guard message.frameInfo.isMainFrame, message.webView === controls.browser,
                  message.webView?.url?.standardizedFileURL.path == file?.standardizedFileURL.path else { return }
            if message.name == "prepareRetest" {
                controls.retest = message.body as? [String]
                return
            }
            if message.name == "prepareGroupRetest" {
                guard let values = message.body as? [String], let id = values.first,
                      id.range(of: "^finding-[0-9]{1,16}$", options: .regularExpression) != nil else { return }
                let loaded = file
                verifyGroup(values) { [weak self] statuses, note in
                    guard let self, self.file == loaded, self.controls.browser?.url?.standardizedFileURL.path ==
                          loaded?.standardizedFileURL.path else { return }
                    self.controls.browser?.callAsyncJavaScript(
                        "window.auditGroupRetestResult?.(id, results, note)",
                        arguments: ["id": id, "results": statuses, "note": note], in: nil, in: .page,
                        completionHandler: nil)
                }
                return
            }
            if message.name == "categoryPrefs" {
                guard let pair = message.body as? [String], pair.count == 2,
                      pair[0].hasPrefix("audit.filters."), pair[0].utf8.count <= 350,
                      pair[1].utf8.count <= 2048 else { return }
                if pair[1].isEmpty {
                    UserDefaults.standard.removeObject(forKey: pair[0])
                } else {
                    UserDefaults.standard.set(pair[1], forKey: pair[0])
                }
                return
            }
            guard let data = message.body as? String else { return }
            controls.showImage(data)
        }

        var file: URL?
        let controls: ReportNavigation

        var verifyGroup: ([String], @escaping ([String: String], String) -> Void) -> Void

        init(_ controls: ReportNavigation,
             verifyGroup: @escaping ([String], @escaping ([String: String], String) -> Void) -> Void) {
            self.controls = controls
            self.verifyGroup = verifyGroup
        }

        func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
            guard controls.browser === webView else { return }
            controls.ready = true
            let loaded = file
            webView.evaluateJavaScript("typeof preferencesKey === 'string' ? preferencesKey : null") { [weak self, weak webView] value, _ in
                guard let self, self.file == loaded, let key = value as? String,
                      key.hasPrefix("audit.filters."), let saved = UserDefaults.standard.string(forKey: key) else { return }
                webView?.callAsyncJavaScript("window.restoreAuditFilters?.(key, saved)",
                    arguments: ["key": key, "saved": saved], in: nil, in: .page, completionHandler: nil)
            }
            webView.evaluateJavaScript("!!document.getElementById('search')") { [weak self] value, _ in
                self?.controls.searchable = value as? Bool == true
            }
        }

        func webView(
            _ webView: WKWebView, decidePolicyFor navigation: WKNavigationAction,
            decisionHandler: @escaping (WKNavigationActionPolicy) -> Void
        ) {
            guard let target = navigation.request.url else { decisionHandler(.cancel); return }
            if target.isFileURL,
               target.standardizedFileURL.path == file?.standardizedFileURL.path {
                decisionHandler(.allow)
            } else {
                if navigation.navigationType == .linkActivated, ["http", "https"].contains(target.scheme ?? "") {
                    NSWorkspace.shared.open(target)
                }
                decisionHandler(.cancel)
            }
        }
    }
}
