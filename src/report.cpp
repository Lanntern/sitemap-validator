#include "audit.hpp"

#include <fstream>
#include <stdexcept>

Value Finding::json() const {
    Value value;
    value["severity"] = severity;
    value["code"] = code;
    value["url"] = url;
    value["message"] = message;
    if (!sitemap.empty()) value["sitemap"] = sitemap;
    if (line) value["line"] = line;
    if (!fix.empty()) value["fix"] = fix;
    if (!evidence.empty()) value["evidence"] = evidence;
    return value;
}

void Report::add(string severity, string code, string url, string message, string sitemap, unsigned line,
                 string fix, Value evidence) {
    findings.push_back({std::move(severity), std::move(code), std::move(url), std::move(message),
                        std::move(sitemap), std::move(fix), line, std::move(evidence)});
}

Value Report::json() const {
    Value result;
    result["schema_version"] = 1;
    result["target"] = target;
    result["audit_profile"] = profile;
    if (!baseline.isNull()) result["baseline"] = baseline;
    if (!source_history.isNull()) result["source_history"] = source_history;
    result["coverage_complete"] = complete;
    result["sitemaps"] = sitemaps;
    result["pages"] = pages;
    result["browser_pages"] = browsers;
    result["crawl_files"] = crawl_files;
    result["findings"] = Value(Json::arrayValue);
    auto& summary = result["summary"];
    summary["unique_page_urls"] = discovered;
    summary["page_check_limit"] = page_limit;
    summary["page_http_checks"] = pages.size();
    summary["browser_checks"] = browsers.size();
    summary["crawl_file_checks"] = crawl_files.size();
    summary["severity_counts"]["info"] = 0;
    summary["severity_counts"]["warning"] = 0;
    summary["severity_counts"]["error"] = 0;
    for (size_t i = 0; i < findings.size(); ++i) {
        const auto& issue = findings[i];
        auto& count = summary["severity_counts"][issue.severity];
        count = count.asUInt() + 1;
        auto item = issue.json();
        if (!baseline.isNull()) item["baseline_status"] = baseline["current_status"][static_cast<Json::ArrayIndex>(i)];
        result["findings"].append(item);
    }
    return result;
}

namespace {
string escape(std::string_view input) {
    string output;
    for (char c : input) {
        switch (c) {
            case '&': output += "&amp;"; break;
            case '<': output += "&lt;"; break;
            case '>': output += "&gt;"; break;
            case '"': output += "&quot;"; break;
            case '\'': output += "&#39;"; break;
            default: output += c;
        }
    }
    return output;
}
}

void write_html(const std::filesystem::path& path, const Report& report) {
    std::ofstream out(path);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out << R"HTML(<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Site Audit</title>
<style>
:root{color-scheme:light dark;font:16px/1.5 system-ui,sans-serif}
body{max-width:76rem;margin:3rem auto;padding:0 1.25rem}
h1{font-size:2.8rem;letter-spacing:-.05em;margin-bottom:0}
h2{margin-top:2rem} code,td,summary{overflow-wrap:anywhere}
table{width:100%;border-collapse:collapse;text-align:left}
th,td{padding:.75rem;border-bottom:1px solid GrayText;vertical-align:top}
th:not(:first-child),td:not(:first-child){text-align:right}
details{padding:.6rem 0;border-bottom:1px solid GrayText}
summary{cursor:pointer} input,select{font:inherit;padding:.45rem;margin:.5rem .5rem .5rem 0;max-width:100%}
pre{white-space:pre-wrap;overflow-wrap:anywhere}
.tag{font-family:monospace;text-transform:uppercase;margin-right:.6rem}
[data-severity=error] .tag{font-weight:bold;text-decoration:underline}
.muted{color:GrayText}
</style>
<main><header><h1>Site Audit</h1><p><code>)HTML"
        << escape(report.target) << "</code></p><p>" << report.discovered << " unique URLs · "
        << report.pages.size() << " HTTP checks · " << report.browsers.size()
        << " browser checks</p><p class=muted>"
        << (report.complete ? "Configured checks completed." : "Coverage was limited. See findings for details.")
        << "</p></header>";
    out << "<h2>Sitemaps</h2><table><thead><tr><th scope=col>URL</th><th scope=col>Entries</th>"
           "<th scope=col>Valid lastmod</th><th scope=col>Missing lastmod</th><th scope=col>HTTP</th></tr></thead><tbody>";
    for (const auto& sitemap : report.sitemaps) {
        out << "<tr><td><code>" << escape(sitemap["url"].asString()) << "</code></td>";
        for (const auto* key : {"entries", "lastmod_valid", "lastmod_missing", "status"}) {
            out << "<td>" << (sitemap.isMember(key) ? sitemap[key].asString() : "—") << "</td>";
        }
        out << "</tr>";
    }
    out << "</tbody></table>";
    if (!report.crawl_files.empty()) {
        out << "<h2>Crawler and agent files</h2><table><thead><tr><th scope=col>URL</th>"
               "<th scope=col>HTTP</th><th scope=col>Bytes</th><th scope=col>Links checked</th></tr></thead><tbody>";
        for (const auto& file : report.crawl_files) {
            out << "<tr><td><code>" << escape(file["url"].asString()) << "</code></td><td>"
                << file["status"].asString() << "</td><td>" << file["bytes"].asString() << "</td><td>"
                << (file.isMember("checked_links") ? file["checked_links"].asString() : "—") << "</td></tr>";
        }
        out << "</tbody></table>";
    }
    if (!report.baseline.isNull()) {
        out << "<h2>Baseline comparison</h2><p>" << report.baseline["new"].size() << " new · "
            << report.baseline["escalated"].size() << " escalated · " << report.baseline["recurring"].size()
            << " recurring · " << report.baseline["fixed"].size() << " fixed · "
            << report.baseline["unverified"].size() << " unverified</p>";
        for (const auto* state : {"fixed", "unverified"}) {
            if (report.baseline[state].empty()) continue;
            out << "<details><summary>" << state << "</summary><ul>";
            for (const auto& finding : report.baseline[state]) {
                out << "<li><code>" << escape(finding["code"].asString()) << "</code> "
                    << escape(finding["url"].asString()) << "</li>";
            }
            out << "</ul></details>";
        }
    }
    out << "<h2>Findings</h2>"
           "<label>Search <input id=search type=search></label>"
           "<label>Severity <select id=severity><option value=''>All</option><option>error</option>"
           "<option>warning</option><option>info</option></select></label>"
           "<p role=status id=count>" << report.findings.size() << " findings</p><section id=findings>";
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "  ";
    for (size_t i = 0; i < report.findings.size(); ++i) {
        const auto& issue = report.findings[i];
        out << "<details data-severity=\"" << escape(issue.severity) << "\"><summary><span class=tag>"
            << escape(issue.severity) << "</span>";
        if (!report.baseline.isNull()) {
            out << "<span class=muted>" << escape(report.baseline["current_status"][static_cast<Json::ArrayIndex>(i)].asString())
                << "</span> ";
        }
        out << escape(issue.message) << "</summary>"
            << "<p><code>" << escape(issue.code) << "</code><br><code>" << escape(issue.url) << "</code></p>";
        if (!issue.sitemap.empty()) out << "<p>Source <code>" << escape(issue.sitemap)
                                        << (issue.line ? ":" + std::to_string(issue.line) : "") << "</code></p>";
        if (!issue.fix.empty()) out << "<p>" << escape(issue.fix) << "</p>";
        if (!issue.evidence.empty()) out << "<pre>" << escape(Json::writeString(writer, issue.evidence)) << "</pre>";
        out << "</details>";
    }
    out << R"HTML(</section></main>
<script>
const search = document.querySelector('#search');
const severity = document.querySelector('#severity');
const rows = [...document.querySelectorAll('#findings details')].map(element => ({
  element, text: element.textContent.toLowerCase(), severity: element.dataset.severity
}));
function filter() {
  const query = search.value.trim().toLowerCase();
  let visible = 0;
  for (const row of rows) {
    row.element.hidden = !row.text.includes(query) || !!severity.value && row.severity !== severity.value;
    if (!row.element.hidden) visible++;
  }
  document.querySelector('#count').textContent = visible + ' of ' + rows.length + ' findings';
}
search.addEventListener('input', filter);
severity.addEventListener('change', filter);
</script>
</html>
)HTML";
    out.close();
}
