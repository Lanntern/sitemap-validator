#!/usr/bin/env python3
"""Compare exported HTML and actual Chromium startup on deterministic large reports."""

import argparse
import json
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile

from playwright.sync_api import sync_playwright
from workloads import MEASURE


def fixture(count, nodes, links):
    urls = [f"https://bench.example/docs/product/install-guides/sample-topic-{i:04d}"
            for i in range(count)]
    findings, pages = [], []
    for i, url in enumerate(urls):
        finding = dict(url=url, code="a11y.color-contrast", severity="warning",
                       message=f"Text contrast below target: document {i:04d}")
        if nodes:
            finding["evidence"] = {"nodes": [
                dict(html=f'<a class="muted" href="/docs/{i}/{n}">Example link {n}</a>',
                     selector=f"main > nav > a:nth-child({n + 1})",
                     contrast_ratio=3.67, expected_ratio=4.5,
                     failure_summary="Fix any of the following: text has insufficient color contrast")
                for n in range(nodes)]}
        findings.append(finding)
        pages.append(dict(url=url, status=200, outlinks=[
            urls[(i + k + 1) % count] for k in range(links)]))
    return dict(schema_version=1, target="https://bench.example/", coverage_complete=True,
                summary=dict(unique_page_urls=count, page_check_limit=count),
                pages=pages, findings=findings)


def medians(samples):
    return {key: statistics.median(sample[key] for sample in samples) for key in samples[0]}


def render_metrics(browser, path):
    with browser.new_context() as context:
        page = context.new_page()
        errors = []
        page.on("pageerror", lambda error: errors.append(str(error)))
        session = context.new_cdp_session(page)
        session.send("Performance.enable")
        page.goto(path.as_uri())
        dcl = page.evaluate("performance.getEntriesByType('navigation')[0].domContentLoadedEventEnd")
        def sample():
            return {m["name"]: m["value"] for m in session.send("Performance.getMetrics")["metrics"]}

        metrics = sample()
        first_finding = page.locator("#findings > details, #finding-rows button[data-finding]")
        if first_finding.count() != 40:
            raise RuntimeError("Findings did not render the first page")
        search = page.evaluate("""() => {
            const start = performance.now();
            window.auditFindingMatches('not-a-real-rule-text', 40);
            return performance.now() - start;
        }""")
        search_metrics = sample()
        # DCL records opening on the Overview. Measure separately the work
        # moved to entering Pages, including its initial visible row render.
        pages_start = page.evaluate("""() => {
            const start = performance.now();
            window.auditShowView('pages');
            return start;
        }""")
        rows = page.locator("#page-rows tr")
        rows.first.wait_for(state="visible")
        pages_elapsed = page.evaluate("(start) => performance.now() - start", pages_start)
        pages_metrics = sample()
        rows.first.get_by_role("button").click()
        page.get_by_role("button", name="Links", exact=True).click()
        links_metrics = sample()
        if errors:
            raise RuntimeError(str(errors))
        return dict(startup_ms=dcl, renderer_task_ms=1000 * metrics["TaskDuration"],
                    dom_nodes=metrics["Nodes"], js_heap_bytes=metrics["JSHeapUsedSize"],
                    first_no_match_search_ms=search, first_pages_visible_ms=pages_elapsed,
                    sampled_peak_js_heap_bytes=max(checkpoint["JSHeapUsedSize"] for checkpoint in
                        (metrics, search_metrics, pages_metrics, links_metrics)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("before", "after", "chrome"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--repeats", type=int, default=7)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    binaries = {"before": args.before.resolve(), "after": args.after.resolve()}
    results = {}
    with tempfile.TemporaryDirectory() as temp, sync_playwright() as pw:
        directory = Path(temp)
        browser = pw.chromium.launch(executable_path=str(args.chrome.resolve()))
        for case, values in {"evidence": (600, 48, 0), "explorer": (3000, 0, 80)}.items():
            source = directory / "input.json"
            source.write_text(json.dumps(fixture(*values)), encoding="utf-8")
            files = {tag: directory / f"{tag}.html" for tag in binaries}
            cli = {tag: [] for tag in binaries}
            renderer = {tag: [] for tag in binaries}
            for run in range(args.repeats):
                for tag in (binaries if run % 2 else reversed(binaries)):
                    cli[tag].append(json.loads(subprocess.check_output([
                        sys.executable, "-c", MEASURE, binaries[tag], "report",
                        source, "--html", files[tag]], text=True)))
            for run in range(args.repeats + 1):
                for tag in (binaries if run % 2 else reversed(binaries)):
                    sample = render_metrics(browser, files[tag])
                    if run:
                        renderer[tag].append(sample)
            results[case] = {
                tag: dict(html_bytes=files[tag].stat().st_size, cli=medians(cli[tag]),
                          chromium=medians(renderer[tag])) for tag in binaries}
        browser.close()
    print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
