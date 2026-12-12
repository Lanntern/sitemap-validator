import AppKit
import SwiftUI
import WebKit

@MainActor
final class ReportNavigation: ObservableObject {
    weak var browser: WKWebView?
    @Published var ready = false
    @Published var searchable = false

    func jump(toSearch: Bool) {
        guard let browser, ready else { return }
        browser.window?.makeFirstResponder(browser)
        let script = toSearch
            ? "const field = document.getElementById('search'); field.scrollIntoView({block:'center'}); field.select(); field.focus();"
            : "window.scrollTo(0,0); document.activeElement?.blur();"
        browser.evaluateJavaScript("(() => { " + script + " })()", completionHandler: nil)
    }
}

struct ReportReader: View {
    let url: URL
    @StateObject private var navigation = ReportNavigation()
    @AppStorage("reportTextZoom") private var zoom = 100

    var body: some View {
        VStack(spacing: 0) {
            LocalReportView(url: url, navigation: navigation, zoom: max(75, min(175, zoom)))
            Divider()
            HStack(spacing: 12) {
                Button("Overview", systemImage: "arrow.up.to.line") { navigation.jump(toSearch: false) }
                    .keyboardShortcut(.upArrow, modifiers: .command)
                Button("Find Issues", systemImage: "magnifyingglass") { navigation.jump(toSearch: true) }
                    .keyboardShortcut("f")
                    .disabled(!navigation.searchable)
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

    func makeCoordinator() -> Coordinator { Coordinator(navigation) }

    func makeNSView(context: Context) -> WKWebView {
        let configuration = WKWebViewConfiguration()
        configuration.websiteDataStore = .nonPersistent()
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
        guard coordinator.file != url else { return }
        coordinator.file = url
        view.loadFileURL(url, allowingReadAccessTo: url)
    }

    static func dismantleNSView(_ view: WKWebView, coordinator: Coordinator) {
        view.stopLoading()
        view.navigationDelegate = nil
    }

    @MainActor final class Coordinator: NSObject, WKNavigationDelegate {
        var file: URL?
        let controls: ReportNavigation

        init(_ controls: ReportNavigation) { self.controls = controls }

        func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
            guard controls.browser === webView else { return }
            controls.ready = true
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
