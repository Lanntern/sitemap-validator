import AppKit
import SwiftUI
import WebKit

struct LocalReportView: NSViewRepresentable {
    let url: URL

    func makeCoordinator() -> Coordinator { Coordinator() }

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
        view.navigationDelegate = context.coordinator
        view.allowsBackForwardNavigationGestures = false
        return view
    }

    func updateNSView(_ view: WKWebView, context: Context) {
        let coordinator = context.coordinator
        guard coordinator.file != url else { return }
        coordinator.file = url
        view.loadFileURL(url, allowingReadAccessTo: url)
    }

    static func dismantleNSView(_ view: WKWebView, coordinator: Coordinator) {
        view.stopLoading()
        view.navigationDelegate = nil
    }

    final class Coordinator: NSObject, WKNavigationDelegate {
        var file: URL?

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
