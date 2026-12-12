#include "audit.hpp"
#include "win_process.hpp"
#ifndef _WIN32
#include <unistd.h>
#endif
#include <cstdint>
#include <cstdlib>
#include <cctype>

#include <fstream>
#include <stdexcept>
#include <utility>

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

bool is_asset_cache_finding(std::string_view code) {
    return code == "cache.asset_not_fresh" || code == "cache.asset_short_ttl" ||
           code == "cache.long_ttl_unversioned" || code == "cache.versioned_without_immutable" || code == "cache.high_cardinality_vary";
}

void Report::coalesce_cache_findings() {
    using Key = std::pair<string, string>;
    struct AssetFinding {
        size_t index;
        std::set<string> pages;
    };
    std::map<Key, AssetFinding> assets;
    std::vector<Finding> unique;
    unique.reserve(findings.size());
    for (auto& issue : findings) {
        if (!is_asset_cache_finding(issue.code)) {
            unique.push_back(std::move(issue));
            continue;
        }
        auto [entry, added] = assets.try_emplace({issue.code, issue.url}, AssetFinding{unique.size(), {}});
        if (issue.evidence.isObject()) {
            const auto& pages = std::as_const(issue.evidence)["observed_on"];
            if (pages.isArray()) for (const auto& page : pages) {
                if (page.isString()) entry->second.pages.insert(page.asString());
            }
        }
        if (added) {
            unique.push_back(std::move(issue));
        } else {
            auto& first = unique[entry->second.index];
            if (issue.severity == "error" && first.severity != "error") first = std::move(issue);
        }
    }

    // Earlier reports retained the page URL only in their per-page asset observations.
    for (const auto& page : browsers) {
        if (!page.isObject() || !page["requested_url"].isString() || !page["quality"].isObject()) continue;
        const auto& cache = page["quality"]["cache"];
        if (!cache.isObject() || !cache["assets"].isArray()) continue;
        for (const auto& asset : cache["assets"]) if (asset.isObject() && asset["finding"].isString() && asset["url"].isString()) {
            auto match = assets.find({asset["finding"].asString(), asset["url"].asString()});
            if (match != assets.end()) match->second.pages.insert(page["requested_url"].asString());
        }
    }
    for (const auto& [key, entry] : assets) {
        if (entry.pages.empty()) continue;
        auto& evidence = unique[entry.index].evidence;
        if (!evidence.isObject()) evidence = Value(Json::objectValue);
        evidence["observed_on"] = Value(Json::arrayValue);
        for (const auto& page : entry.pages) evidence["observed_on"].append(page);
    }
    findings = std::move(unique);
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
    if (!diagnostics.isNull()) result["diagnostics"] = diagnostics;
    if (!inventory.empty()) result["sitemap_inventory"] = inventory;
    if (!incomplete_urls.empty()) {
        result["unverified_urls"] = Value(Json::arrayValue);
        for (const auto& url : incomplete_urls) result["unverified_urls"].append(url);
    }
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
std::string_view severity_label(std::string_view severity) {
    if (severity == "error") return "Error";
    if (severity == "warning") return "Warning";
    return severity == "info" ? "Info" : severity;
}

std::string_view next_step(const Finding& issue) {
    if (!issue.fix.empty()) return issue.fix;
    std::string_view code = issue.code;
    if (code == "browser.exception" || code.starts_with("browser.console_"))
        return "Open the page with DevTools, reproduce the message, then inspect the first application frame in the stack trace.";
    if (code.starts_with("browser."))
        return "Reopen the affected URL and inspect the Console and Network tabs. Check the failed request or browser output below before changing the site.";
    if (code.starts_with("sitemap.") || code.starts_with("url."))
        return "Open the sitemap or its generator, check the source entry below, then regenerate the file and rerun the sitemap check.";
    if (code.starts_with("robots.") || code.starts_with("policy."))
        return "Confirm whether this URL should be crawlable and indexable. Check robots.txt, the page's robots meta tag, and the X-Robots-Tag response header.";
    if (code.starts_with("llms."))
        return "Open the published llms.txt and check the matching link or heading. Correct the source file and rerun the llms.txt scan.";
    if (code.starts_with("lastmod."))
        return "Check the page's last meaningful content change and compare it with the date emitted by the sitemap generator.";
    if (code.starts_with("page.") || code.starts_with("fetch."))
        return "Check the HTTP status, redirect destination, and response headers for the affected URL. Fix the route or update the sitemap to point to its final URL.";
    if (code.starts_with("audit."))
        return "Review the scan scope and limits. Increase coverage and rerun if you need to verify more URLs.";
    if (issue.severity == "info") return "Review this observation if it affects the scan you intended to run.";
    return "Check the affected URL and the available evidence, then rerun the same scan after making a change.";
}

string visible_address(std::string_view url, const string& origin) {
    if (!origin.empty() && (url.starts_with("https://") || url.starts_with("http://"))) {
        const auto parsed = parse_url(string(url));
        if (parsed && parsed->origin == origin) return parsed->absolute.substr(origin.size());
    }
    return string(url);
}

void report_url(std::ostream& out, std::string_view url, const string& origin = {}) {
    const auto text = visible_address(url, origin);
    if (url.starts_with("https://") || url.starts_with("http://"))
        out << "<a rel=noreferrer href=\"" << escape(url) << "\"><code>" << escape(text) << "</code></a>";
    else out << "<code>" << escape(text) << "</code>";
}

string evidence_label(const string& key) {
    static const std::map<string, string> labels{
        {"attempted", "URLs checked"}, {"crawl_complete", "Crawl status"}, {"expected_urls", "URLs expected"},
        {"reached_urls", "URLs reached"}, {"remaining", "URLs remaining"}, {"url", "URL"},
        {"help_url", "Rule guidance"}, {"id", "Rule"}, {"html", "Element HTML"}, {"nodes", "Affected elements"},
        {"observed_on", "Observed on"}, {"resource_url", "Resource URL"}, {"source_url", "Source URL"},
        {"freshness_seconds", "Freshness lifetime"}, {"remaining_freshness_seconds", "Freshness remaining"},
        {"scenario", "Scenario"}, {"before_jpeg", "Before scrolling"}, {"after_jpeg", "After scrolling"},
        {"screenshot_jpeg", "Screenshot"}, {"destination", "Destination"}, {"post_load_cls", "Post-load CLS"},
        {"status", "Status"}, {"etag", "ETag"}, {"cache-control", "Cache-Control"}, {"selector", "Element selector"}
    };
    if (auto match = labels.find(key); match != labels.end()) return match->second;
    string label;
    size_t i = 0;
    while (i < key.size()) {
        auto end = key.find_first_of("_-", i);
        const auto word = key.substr(i, end == string::npos ? end : end - i);
        if (!word.empty()) {
            if (!label.empty()) label += ' ';
            if (word == "url" || word == "urls" || word == "http" || word == "xml" ||
                word == "csp" || word == "ttl" || word == "html" || word == "ip" || word == "wcag") {
                for (unsigned char ch : word) label += static_cast<char>(std::toupper(ch));
                if (word == "urls") label.back() = 's';
            } else {
                label += word;
            }
        }
        if (end == string::npos) break;
        i = end + 1;
    }
    if (!label.empty()) label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
    return label;
}

void readable_evidence(std::ostream& out, const Value& value, const string& origin,
                       std::string_view key = {}, unsigned depth = 0) {
    if (depth >= 12) { out << "More detail in the portable report"; return; }
    if (value.isObject()) {
        out << "<dl class=evidence-fields>";
        for (const auto& name : value.getMemberNames()) {
            const auto& child = value[name];
            if (child.isNull() || ((child.isArray() || child.isObject()) && child.empty()) ||
                (child.isString() && child.asString().empty())) continue;
            out << "<dt>" << escape(evidence_label(name)) << "</dt><dd>";
            readable_evidence(out, child, origin, name, depth + 1);
            out << "</dd>";
        }
        out << "</dl>";
    } else if (value.isArray()) {
        if (value.empty()) { out << "None"; return; }
        out << "<ul class=evidence-items>";
        for (const auto& child : value) {
            out << "<li>";
            readable_evidence(out, child, origin, key, depth + 1);
            out << "</li>";
        }
        out << "</ul>";
    } else if (value.isBool()) {
        if (key == "crawl_complete") out << (value.asBool() ? "Complete" : "Incomplete");
        else out << (value.asBool() ? "Yes" : "No");
    } else if (value.isString()) {
        const auto raw = value.asString();
        if (key.ends_with("_jpeg")) {
            if (raw.size() <= 180'000 && raw.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") == string::npos)
                out << "<img loading=lazy alt=\"" << escape(evidence_label(string(key)))
                    << "\" style=\"max-width:100%;height:auto\" src=\"data:image/jpeg;base64," << raw << "\">";
        } else if (raw.starts_with("https://") || raw.starts_with("http://")) report_url(out, raw, origin);
        else if (key == "html" || raw.find('\n') != string::npos) out << "<pre>" << escape(raw) << "</pre>";
        else out << escape(raw);
    } else if (value.isNumeric()) {
        out << value.asString();
        if (key.ends_with("_seconds")) out << " s";
        if (key.ends_with("_ms")) out << " ms";
    } else {
        out << "Unavailable";
    }
}

}

void write_html(const std::filesystem::path& path, const Report& report) {
    const auto target = parse_url(report.target);
    const auto origin = target ? target->origin : string();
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
.table-scroll{overflow:auto}
.filters{display:flex;flex-wrap:wrap;gap:.45rem;align-items:end}
.filters label{min-width:0}
.filters input,.filters select{box-sizing:border-box;max-width:min(100%,36rem)}
.rule-list{display:flex;flex-wrap:wrap;gap:.4rem;padding:0;list-style:none}
.rule-list button{font:inherit;text-align:left;overflow-wrap:anywhere}
[hidden]{display:none!important}
@media (max-width:38rem){body{margin:1rem auto;padding:0 .8rem}h1{font-size:2rem}th,td{padding:.45rem}}
th,td{padding:.75rem;border-bottom:1px solid GrayText;vertical-align:top}
th:not(:first-child),td:not(:first-child){text-align:right}
details{padding:.6rem 0;border-bottom:1px solid GrayText}
summary{cursor:pointer} input,select{font:inherit;padding:.45rem;margin:.5rem .5rem .5rem 0;max-width:100%}
pre{white-space:pre-wrap;overflow-wrap:anywhere}
.tag{font-family:monospace;text-transform:uppercase;margin-right:.6rem}
[data-severity=error] .tag{font-weight:bold;text-decoration:underline}
.muted{color:GrayText}
.finding-meta{display:grid;grid-template-columns:max-content minmax(0,1fr);gap:.3rem .8rem}
.finding-meta dt{font-weight:600}.finding-meta dd{margin:0;overflow-wrap:anywhere}
.evidence{margin:.5rem 0 0;padding:.4rem 0;border:0}
.evidence-fields{display:grid;grid-template-columns:fit-content(14rem) minmax(0,1fr);gap:.25rem .75rem;margin:.5rem 0}
.evidence-fields dt{font-weight:600;overflow-wrap:anywhere}
.evidence-fields dd{margin:0;min-width:0;overflow-wrap:anywhere}
.evidence-fields dd pre{margin:0}
.evidence-items{margin:.3rem 0;padding-left:1.2rem}
@media (max-width:38rem){.evidence-fields{grid-template-columns:minmax(0,1fr)}.evidence-fields dd{margin-bottom:.35rem}}
:target{scroll-margin-block:1rem}

</style>
<main><header><h1>Site Audit</h1><p><code>)HTML"
        << escape(report.target) << "</code></p><p>" << report.discovered << " unique URLs · "
        << report.pages.size() << " HTTP checks · " << report.browsers.size()
        << " browser checks</p><p class=muted>"
        << (report.complete ? "Configured checks completed." : "Coverage was limited. See findings for details.")
        << "</p>";
    if (!report.findings.empty()) {
        std::map<string, unsigned> counts;
        for (const auto& issue : report.findings) ++counts[issue.severity];
        out << "<nav aria-label=\"Finding counts\">";
        for (const auto* severity : {"error", "warning", "info"}) {
            if (!counts.contains(severity)) continue;
            out << "<a href=\"#all-findings\" data-severity-link=\"" << severity << "\">"
                << counts[severity] << " " << severity_label(severity) << (counts[severity] == 1 ? "" : "s") << "</a> ";
        }
        out << "</nav>";
    }
    out << "</header>";
    if (report.findings.empty() && report.baseline.isNull())
        out << "<p role=status>No findings in the checks that ran.</p>";
    if (!report.baseline.isNull()) {
        out << "<section aria-labelledby=changes><h2 id=changes>New and worsened findings</h2>";
        const auto& statuses = report.baseline["current_status"];
        std::vector<size_t> actionable;
        for (size_t i = 0; i < report.findings.size(); ++i) {
            const auto& status = statuses[static_cast<Json::ArrayIndex>(i)];
            if (status == "new" || status == "escalated") actionable.push_back(i);
        }
        if (actionable.empty()) {
            const auto& delta = report.baseline["inventory"];
            const bool inventory_changed = delta.isObject() &&
                (!delta["added"].empty() || !delta["absent"].empty() || delta["date_changes"].asUInt() != 0);
            if (report.baseline["comparable_scope"].asBool() && report.baseline["fixed"].empty() &&
                report.baseline["unverified"].empty() && !inventory_changed) {
                out << "<p>No changes in the findings checked.";
                if (report.findings.empty()) out << " No findings.";
                out << "</p>";
            } else {
                out << "<p>No new or worsened findings in the checks that ran.</p>";
            }
        } else {
            out << "<p>" << actionable.size() << " findings</p><ul>";
            for (auto i : actionable) {
                const auto& issue = report.findings[i];
                out << "<li><a href=\"#finding-" << i << "\">" << escape(issue.message) << "</a>"
                    << " <span class=muted>" << escape(issue.severity) << "</span>"
                    << "<br><code>" << escape(visible_address(issue.url, origin)) << "</code></li>";
            }
            out << "</ul>";
        }
        if (!report.findings.empty()) out << "<p><a href=\"#all-findings\">All findings</a></p>";
        out << "</section>";
    }
    bool quality_visible = false;
    for (const auto& page : report.browsers) {
        const auto& quality = page["quality"];
        if (!quality.isObject()) continue;
        if (!quality_visible) {
            out << "<h2>Strict page audit</h2><p class=muted>Cold browser navigation. Scores use strict local budgets. "
                   "Automated accessibility results can require manual review.</p>";
            quality_visible = true;
        }
        out << "<section><h3>";
        report_url(out, page["requested_url"].asString(), origin);
        out << "</h3><dl class=finding-meta>";
        for (const auto& [key, label] : std::map<string,string>{
            {"lab", "Lab performance"}, {"cache", "Asset caching"}, {"accessibility", "Automated accessibility"}}) {
            const auto& score = quality[key]["score"];
            out << "<dt>" << label << "</dt><dd>";
            if (score.isNumeric()) out << score.asInt() << "/100";
            else out << "Insufficient measurements";
            out << "</dd>";
        }
        for (const auto& [key, label] : std::map<string,string>{{"lcp_ms", "LCP"}, {"cls", "CLS"},
                {"ttfb_ms", "TTFB"}, {"blocking_ms", "Observed blocking"}}) {
            const auto& metric = quality["lab"][key];
            if (metric.isNumeric()) out << "<dt>" << label << "</dt><dd>" << metric.asDouble()
                                        << (key == "cls" ? "" : " ms") << "</dd>";
        }
        out << "</dl>";
        const auto& deep = page["deep"];
        if (deep.isObject()) {
            const auto& viewport = deep["viewport"];
            out << "<p class=muted>" << escape(page["browser"].asString()) << " · "
                << viewport["width"].asUInt() << " × " << viewport["height"].asUInt()
                << " CSS pixels · " << escape(deep["network_profile"].asString()) << "</p>";
            const std::pair<const char*, const char*> labels[] = {
                {"scroll", "Scrolling and late layout shifts"}, {"keyboard", "Keyboard focus"},
                {"interactions", "Menu, search and filter interactions"}, {"layout", "Reflow and themes"},
                {"accessibility", "Initial axe accessibility checks"}, {"coverage", "CSS, JavaScript and preloads in tested states"},
                {"navigation", "Back navigation"}, {"repeats", "Repeated cold measurements"}, {"warm-cache", "Warm cache revisit"}
            };
            for (const auto& [key, label] : labels) {
                const auto& step = deep["observations"][key];
                out << "<details><summary>" << label << " · "
                    << escape(step["status"].isString() ? step["status"].asString() : "not run") << "</summary>";
                if (step.isObject()) {
                    auto detail = step;
                    detail.removeMember("status");
                    detail.removeMember("before_jpeg");
                    detail.removeMember("after_jpeg");
                    detail.removeMember("screenshot_jpeg");
                    const auto& cache = std::as_const(detail)["assets"];
                    if (cache.isArray()) {
                        out << "<p>" << detail["observed_transfer_bytes"].asUInt64() << " bytes transferred across sampled assets.</p>"
                               "<div class=table-scroll><table><thead><tr><th>Asset</th><th>Warm delivery</th>"
                               "<th>Warm bytes</th><th>Cold CDN status</th></tr></thead><tbody>";
                        for (const auto& asset : cache) {
                            out << "<tr><td>";
                            report_url(out, asset["url"].asString(), origin);
                            out << "</td><td>" << escape(asset["delivery"].asString()) << "</td><td>"
                                << (asset["transfer_bytes"].isNumeric() ? asset["transfer_bytes"].asString() : "Unobserved")
                                << "</td><td>" << escape(asset["cdn_cache"].asString()) << "</td></tr>";
                        }
                        out << "</tbody></table></div>";
                    } else if (!detail.empty()) readable_evidence(out, detail, origin);
                }
                out << "</details>";
            }
            const auto& field = deep["field"];
            if (field.isObject()) {
                out << "<details><summary>CrUX field data · " << escape(field["scope"].asString()) << "</summary>";
                readable_evidence(out, field, origin);
                out << "</details>";
            }
        }
        const auto& assets = quality["cache"]["assets"];
        if (!assets.empty()) {
            out << "<details><summary>Asset cache policy (" << assets.size() << ")</summary>"
                   "<div class=table-scroll><table><thead><tr><th>Asset</th><th>Cache-Control</th><th>TTL</th></tr></thead><tbody>";
            for (const auto& asset : assets) {
                out << "<tr><td>";
                report_url(out, asset["url"].asString(), origin);
                out << "</td><td><code>" << escape(asset["headers"]["cache-control"].asString())
                    << "</code></td><td>";
                if (asset["freshness_seconds"].isNumeric()) out << asset["freshness_seconds"].asUInt() << " s";
                else out << "Unspecified";
                out << "</td></tr>";
            }
            out << "</tbody></table></div></details>";
        }
        out << "</section>";
    }
    out << "<h2>Sitemaps</h2><div class=table-scroll><table><thead><tr><th scope=col>URL</th><th scope=col>Entries</th>"
           "<th scope=col>Valid lastmod</th><th scope=col>Missing lastmod</th><th scope=col>HTTP</th><th scope=col>Parent</th></tr></thead><tbody>";
    for (const auto& sitemap : report.sitemaps) {
        out << "<tr><td>";
        report_url(out, sitemap["url"].asString(), origin);
        out << "</td>";
        for (const auto* key : {"entries", "lastmod_valid", "lastmod_missing", "status"}) {
            out << "<td>" << (sitemap.isMember(key) ? escape(sitemap[key].asString()) : "—") << "</td>";
        }
        out << "<td><code>" << escape(visible_address(sitemap["discovered_from"].asString(), origin)) << "</code></td></tr>";
    }
    out << "</tbody></table></div>";
    if (!report.crawl_files.empty()) {
        out << "<h2>Crawler and agent files</h2><div class=table-scroll><table><thead><tr><th scope=col>URL</th>"
               "<th scope=col>HTTP</th><th scope=col>Bytes</th><th scope=col>Links checked</th></tr></thead><tbody>";
        for (const auto& file : report.crawl_files) {
            out << "<tr><td>";
            report_url(out, file["url"].asString(), origin);
            out << "</td><td>" << escape(file["status"].asString()) << "</td><td>" << escape(file["bytes"].asString()) << "</td><td>"
                << (file.isMember("checked_links") ? escape(file["checked_links"].asString()) : "—") << "</td></tr>";
        }
        out << "</tbody></table></div>";
    }
    if (!report.diagnostics.isNull()) {
        out << "<h2>Diagnostics</h2>";
        const std::map<string, string> labels{{"fetch_probes", "Fetch observations"}, {"discovery", "Link crawl"},
            {"migration", "Site comparison"}, {"search_console", "Search Console"}, {"crawler_log", "Crawler logs"},
            {"extension_assets", "Media checks"}};
        for (const auto& [key, label] : labels) {
            if (!report.diagnostics.isMember(key)) continue;
            out << "<details><summary>" << label << "</summary>";
            readable_evidence(out, report.diagnostics[key], origin);
            out << "</details>";
        }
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
                    << escape(visible_address(finding["url"].asString(), origin)) << "</li>";
            }
            out << "</ul></details>";
        }
        if (report.baseline["inventory"].isObject()) {
            const auto& delta = report.baseline["inventory"];
            out << "<details><summary>Sitemap URL changes</summary><p>" << delta["added"].size()
                << " added · " << delta["absent"].size() << " absent from current inventory · "
                << delta["date_changes"].asUInt() << " changed dates</p><ul>";
            for (const auto* status : {"added", "absent"}) for (const auto& row : delta[status])
                out << "<li>" << status << " <code>" << escape(visible_address(row["url"].asString(), origin)) << "</code></li>";
            out << "</ul></details>";
        }
    }
    if (report.findings.empty()) {
        out << "</main></html>";
        return;
    }
    std::map<string, unsigned> counts;
    for (const auto& issue : report.findings) ++counts[issue.code];
    out << "<h2 id=all-findings>Findings</h2><details><summary>What the severity labels mean</summary>"
           "<p><strong>Error</strong> usually needs a fix or investigation first. "
           "<strong>Warning</strong> needs review against the site's intended behavior. "
           "<strong>Info</strong> records an observation or scan limit.</p></details><div class=filters>"
           "<label>Search <input id=search type=search></label>"
           "<label>Severity <select id=severity><option value=''>All</option><option>error</option>"
           "<option>warning</option><option>info</option></select></label>"
           "<label>Rule <select id=rule><option value=''>All</option>";
    for (const auto& [code, total] : counts)
        out << "<option value=\"" << escape(code) << "\">" << escape(code) << " (" << total << ")</option>";
    out << "</select></label></div>";
    if (!counts.empty()) {
        out << "<details><summary>Counts by rule</summary><ul class=rule-list id=rule-counts>";
        for (const auto& [code, total] : counts)
            out << "<li><button type=button data-rule=\"" << escape(code) << "\">" << escape(code)
                << " · " << total << "</button></li>";
        out << "</ul></details>";
    }
    out << "<p role=status id=count>" << report.findings.size() << " findings</p><section id=findings>";
    for (size_t i = 0; i < report.findings.size(); ++i) {
        const auto& issue = report.findings[i];
        out << "<details id=finding-" << i << " data-severity=\"" << escape(issue.severity) << "\" data-rule=\"" << escape(issue.code)
            << "\"><summary><span class=tag>"
            << escape(severity_label(issue.severity)) << "</span>";
        if (!report.baseline.isNull()) {
            out << "<span class=muted>" << escape(report.baseline["current_status"][static_cast<Json::ArrayIndex>(i)].asString())
                << "</span> ";
        }
        out << escape(issue.message) << "</summary><dl class=finding-meta><dt>Affected URL</dt><dd>";
        report_url(out, issue.url, origin);
        out << "</dd><dt>Rule</dt><dd><code>" << escape(issue.code) << "</code></dd>";
        if (!issue.sitemap.empty()) {
            out << "<dt>Source</dt><dd>";
            report_url(out, issue.sitemap, origin);
            if (issue.line) out << " · Line " << issue.line;
            out << "</dd>";
        }
        const bool cache_pages = is_asset_cache_finding(issue.code) && issue.evidence.isObject() &&
                                 issue.evidence["observed_on"].isArray();
        if (cache_pages) {
            const auto& pages = issue.evidence["observed_on"];
            if (!pages.empty()) {
                out << "<dt>Observed on</dt><dd>";
                for (Json::ArrayIndex page = 0; page < pages.size(); ++page) {
                    if (page) out << ", ";
                    report_url(out, pages[page].asString(), origin);
                }
                out << "</dd>";
            }
        }
        out << "</dl><p><strong>What to do</strong><br>" << escape(next_step(issue)) << "</p>";
        if (issue.code.starts_with("a11y.") && issue.evidence.isObject() && issue.evidence["help_url"].isString()) {
            out << "<p>Rule guidance ";
            report_url(out, issue.evidence["help_url"].asString());
            out << "</p>";
        }
        auto evidence = issue.evidence;
        if (cache_pages) {
            evidence.removeMember("observed_on");
            evidence.removeMember("url");
            evidence.removeMember("finding");
        }
        if (!evidence.empty()) {
            out << "<details class=evidence><summary>Technical evidence</summary>";
            readable_evidence(out, evidence, origin);
            out << "</details>";
        }
        out << "</details>";
    }
    out << R"HTML(</section></main>
<script>
const search = document.querySelector('#search');
const severity = document.querySelector('#severity');
const rule = document.querySelector('#rule');
const rows = [...document.querySelectorAll('#findings > details')].map(element => ({
  element, text: element.textContent.toLowerCase(), severity: element.dataset.severity, rule: element.dataset.rule
}));
function restore() {
  const values = new URLSearchParams(location.hash.slice(1));
  search.value = values.get('q') || '';
  severity.value = values.get('severity') || '';
  rule.value = values.get('rule') || '';
  if (severity.selectedIndex < 0) severity.selectedIndex = 0;
  if (rule.selectedIndex < 0) rule.selectedIndex = 0;
}
function filter(save = true) {
  const query = search.value.trim().toLowerCase();
  let visible = 0;
  for (const row of rows) {
    row.element.hidden = !row.text.includes(query) || (!!severity.value && row.severity !== severity.value) ||
      (!!rule.value && row.rule !== rule.value);
    if (!row.element.hidden) visible++;
  }
  document.querySelector('#count').textContent = visible + ' of ' + rows.length + ' findings';
  if (save) {
    const values = new URLSearchParams();
    if (search.value) values.set('q', search.value);
    if (severity.value) values.set('severity', severity.value);
    if (rule.value) values.set('rule', rule.value);
    try { history.replaceState(null, '', values.size ? '#' + values.toString() : location.pathname); }
    catch { /* Local file URL policies vary. Filtering remains usable. */ }
  }
}
restore();
filter(false);
function reveal() {
  const match = /^#(finding-\d+|all-findings)$/.exec(location.hash);
  if (!match) return;
  const target = document.getElementById(match[1]);
  if (!target) return;
  if (target.tagName === 'DETAILS') {
    target.open = true;
    const evidence = target.querySelector('.evidence');
    if (evidence) evidence.open = true;
    target.querySelector('summary').focus();
  }
  target.scrollIntoView();
}
reveal();
window.addEventListener('hashchange', () => { restore(); filter(false); reveal(); });
search.addEventListener('input', () => filter());
severity.addEventListener('change', () => filter());
rule.addEventListener('change', () => filter());
document.querySelector('#rule-counts')?.addEventListener('click', event => {
  const value = event.target.closest('button')?.dataset.rule;
  if (value) { rule.value = value; filter(); }
});
document.querySelectorAll('[data-severity-link]').forEach(link => link.addEventListener('click', event => {
    event.preventDefault();
    search.value = '';
    rule.value = '';
    severity.value = link.dataset.severityLink;
    filter();
    document.getElementById('all-findings').scrollIntoView();
}));
</script>
</html>
)HTML";
    out.close();
}

void write_csv(const std::filesystem::path& path, const Report& report, const string& rule) {
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out << "severity,code,url,source,line,message,fix\r\n";
    auto cell = [&](std::string_view input) {
        out << '"';
        // Prevent spreadsheet formula evaluation on untrusted report strings.
        const auto start = input.find_first_not_of(" \t\r\n");
        if (start != input.npos && std::string_view("=+-@").find(input[start]) != input.npos) out << '\'';
        for (char ch : input) {
            if (ch == '"') out << '"';
            out << ch;
        }
        out << '"';
    };
    for (const auto& issue : report.findings) {
        if (!rule.empty() && issue.code != rule) continue;
        cell(issue.severity); out << ','; cell(issue.code); out << ','; cell(issue.url); out << ',';
        cell(issue.sitemap); out << ','; cell(issue.line ? std::to_string(issue.line) : ""); out << ',';
        cell(issue.message); out << ','; cell(issue.fix); out << "\r\n";
    }
    out.close();
}

string body_fingerprint(std::string_view input) {
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char ch : input) {
        hash ^= ch;
        hash *= 1099511628211ull;
    }
    return std::to_string(input.size()) + ":" + std::to_string(hash);
}

void write_json_atomic(const std::filesystem::path& path, const Value& value) {
    auto parent = path.parent_path();
    if (parent.empty()) parent = ".";
#ifdef _WIN32
    auto temporary = win::temporary_directory(parent);
#else
    auto pattern = (parent / ".site-audit-XXXXXX").string();
    auto created = mkdtemp(pattern.data());
    if (!created) throw std::runtime_error("Cannot create report staging directory");
    auto temporary = std::filesystem::path(created);
#endif
    struct Remove {
        std::filesystem::path path;
        ~Remove() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } staging{temporary};
    auto file = temporary / "data";
    std::ofstream out(file, std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    out << Json::writeString(writer, value);
    out.close();
#ifdef _WIN32
    if (!MoveFileExW(file.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        win::fail("Cannot publish checkpoint");
#else
    std::filesystem::rename(file, path);
#endif
}

Report report_from_json(const Value& value) {
    if (!value.isObject() || !value["schema_version"].isInt() || value["schema_version"].asInt() != 1 ||
        !value["target"].isString() || !value["summary"].isObject() ||
        !value["findings"].isArray() || !value["coverage_complete"].isBool())
        throw std::runtime_error("Expected a complete schema v1 Site Audit report");
    Report report;
    report.target = value["target"].asString();
    report.profile = value["audit_profile"];
    report.complete = value["coverage_complete"].asBool();
    report.discovered = value["summary"]["unique_page_urls"].asUInt();
    report.page_limit = value["summary"]["page_check_limit"].asUInt();
    report.pages = value["pages"];
    report.sitemaps = value["sitemaps"];
    report.browsers = value["browser_pages"];
    report.crawl_files = value["crawl_files"];
    report.source_history = value["source_history"];
    report.inventory = value["sitemap_inventory"];
    report.diagnostics = value["diagnostics"];
    for (const auto& finding : value["findings"]) {
        if (!finding.isObject() || !finding["severity"].isString() || !finding["code"].isString() ||
            !finding["url"].isString() || !finding["message"].isString())
            throw std::runtime_error("Invalid finding in the report");
        auto severity = finding["severity"].asString();
        if (severity != "info" && severity != "warning" && severity != "error")
            throw std::runtime_error("Invalid finding severity in the report");
        report.add(finding["severity"].asString(), finding["code"].asString(), finding["url"].asString(),
                   finding["message"].asString(), finding["sitemap"].asString(), finding["line"].asUInt(),
                   finding["fix"].asString(), finding["evidence"]);
    }
    for (const auto& url : value["unverified_urls"]) report.incomplete_urls.insert(url.asString());
    report.coalesce_cache_findings();
    return report;
}
