#include "text_ops.hpp"
#include <algorithm>
#include "lab_metrics.hpp"
#include "audit.hpp"
#include "retest.hpp"

#include <memory>
#include "page_explorer.hpp"
#include "win_process.hpp"
#ifndef _WIN32
#include <unistd.h>
#endif
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <charconv>
#include <cmath>

#include <fstream>
#include <random>
#include <stdexcept>
#include <utility>
#include <tuple>
#include <array>

namespace {
struct Diagnosis { unsigned confidence; const char* reproduce; const char* cause; };
Diagnosis diagnose(const Finding& f) {
    const auto& c=f.code;
    if (c=="copy.past_deadline" || c=="copy.reader_gap" || c=="copy.rendered_change")
        return {55,"Compare the supplied excerpt with View Source and the rendered page, then read the sentence without interactive controls.","Content freshness and extraction"};
    if (c.starts_with("cache.") || c.starts_with("performance.asset_") || c.starts_with("cdn."))
        return {85,"Open Network with caching enabled. Reload the referring page twice and inspect this URL, its initiator, transfer size and response headers.","Resource delivery"};
    if (c.starts_with("performance.") && f.evidence.isObject() && f.evidence["samples"].isUInt())
        return {90,"Use the recorded viewport and network profile. Compare the median of three fresh navigations with the target.","Navigation timing"};
    if (c.starts_with("performance.") || c.starts_with("scenario."))
        return {65,"Record a Performance trace while repeating the named scenario. Compare layout, scripting and paint work over three trials.","Rendering and main-thread work"};
    if (c.starts_with("a11y."))
        return {75,"Use the recorded viewport and color scheme. Check the indicated element with keyboard, touch and the accessibility tree.","Accessibility and interaction"};
    if (c.starts_with("headers.") || c.starts_with("http."))
        return {95,"Inspect the document response in Network. Reload with caching enabled and compare any conditional response.","HTTP response policy"};
    if (c=="browser.unavailable")
        return {100,"Repeat the scan with browser checks enabled and inspect the startup message and Technical evidence.","Browser startup"};
    if (c.starts_with("browser."))
        return {80,"Open DevTools with Preserve log enabled. Reload and repeat the recorded browser scenario.","Browser behavior"};
    if (c.starts_with("copy.")) return {70,"Find the quoted text on the page and verify its context and language.","Editorial consistency"};
    if (c.starts_with("css.") || c.starts_with("dom.")) return {80,"Inspect the reported selectors and computed styles at the recorded viewport.","Styles and document structure"};
    if (c.starts_with("discovery.") || c.starts_with("seo.")) return {80,"Follow the source link and compare the final URL, index directives and rendered target with the sitemap.","Discovery and internal links"};
    return {f.line ? 90u : 70u,"Open the affected URL and inspect the indicated source or response. Repeat the check with the same scan settings.","Site configuration and indexing"};
}
}

Value Finding::json() const {
    Value value;
    const auto diagnosis=diagnose(*this);
    value["confidence"] = diagnosis.confidence;
    value["reproduce"] = diagnosis.reproduce;
    value["cause_group"] = diagnosis.cause;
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
    if (std::ranges::none_of(findings, [](const auto& issue) {
        return is_asset_cache_finding(issue.code) || issue.code.starts_with("performance.asset_");
    })) return;
    using Key = std::pair<string, string>;
    struct AssetFinding {
        size_t index;
        std::set<string> pages;
    };
    std::map<Key, AssetFinding> assets;
    std::vector<Finding> unique;
    unique.reserve(findings.size());
    for (auto& issue : findings) {
        if (!is_asset_cache_finding(issue.code) && !issue.code.starts_with("performance.asset_")) {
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
            else if (issue.code.starts_with("performance.asset_") && issue.evidence.isObject() && first.evidence.isObject() &&
                     issue.evidence["transfer_bytes"].isUInt64() && first.evidence["transfer_bytes"].isUInt64() &&
                     issue.evidence["transfer_bytes"].asUInt64() > first.evidence["transfer_bytes"].asUInt64())
            {
                const auto rank = [](const string& level) {
                    return level == "error" ? 3 : level == "warning" ? 2 : level == "near_miss" ? 1 : 0;
                };
                if (rank(first.severity) > rank(issue.severity)) issue.severity = first.severity;
                first = std::move(issue);
            }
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

namespace {
// Keep one schema for API callers and the streaming CLI. Large subtrees are
// passed by reference; only the summary and each finding are materialized.
template<class Emit>
void emit_report_fields(const Report& report, Emit&& emit) {
    emit("schema_version", Value(1));
    emit("target", Value(report.target));
    emit("audit_profile", report.profile);
    if (!report.baseline.isNull()) emit("baseline", report.baseline);
    if (!report.source_history.isNull()) emit("source_history", report.source_history);
    emit("coverage_complete", Value(report.complete));
    emit("sitemaps", report.sitemaps);
    emit("pages", report.pages);
    emit("browser_pages", report.browsers);
    emit("crawl_files", report.crawl_files);
    if (!report.diagnostics.isNull()) emit("diagnostics", report.diagnostics);
    if (!report.inventory.empty()) emit("sitemap_inventory", report.inventory);
}

Value report_summary(const Report& report) {
    Value summary;
    summary["unique_page_urls"] = report.discovered;
    summary["page_check_limit"] = report.page_limit;
    summary["page_http_checks"] = report.pages.size();
    summary["browser_checks"] = report.browsers.size();
    for (const auto& page : report.browsers) {
        const auto& lcp = page["measurements"]["cold"]["metrics"]["lcp_ms"];
        if (lcp["samples"].asUInt() >= 3 && lcp["median"].isNumeric() &&
            (!summary.isMember("worst_lcp_ms") || summary["worst_lcp_ms"].asDouble() < lcp["median"].asDouble()))
            summary["worst_lcp_ms"] = lcp["median"];
    }
    summary["crawl_file_checks"] = report.crawl_files.size();
    auto& counts = summary["severity_counts"];
    counts["info"] = 0;
    counts["warning"] = 0;
    counts["error"] = 0;
    for (const auto& issue : report.findings) {
        auto& count = counts[issue.severity];
        count = count.asUInt() + 1;
    }
    return summary;
}

Value finding_json(const Report& report, size_t i) {
    auto item = report.findings[i].json();
    if (!report.baseline.isNull())
        item["baseline_status"] = report.baseline["current_status"][static_cast<Json::ArrayIndex>(i)];
    return item;
}
}

Value Report::json() const {
    Value result;
    emit_report_fields(*this, [&](const char* key, const Value& value) { result[key] = value; });
    if (!incomplete_urls.empty()) {
        result["unverified_urls"] = Value(Json::arrayValue);
        for (const auto& url : incomplete_urls) result["unverified_urls"].append(url);
    }
    result["summary"] = report_summary(*this);
    result["findings"] = Value(Json::arrayValue);
    for (size_t i = 0; i < findings.size(); ++i)
        result["findings"].append(finding_json(*this, i));
    return result;
}

void stream_report_json(std::ostream& out, const Report& report) {
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    builder["commentStyle"] = "None";
    std::unique_ptr<Json::StreamWriter> writer(builder.newStreamWriter());
    auto field = [&](const char* key, const Value& value) {
        out << '"' << key << "\":";
        writer->write(value, &out);
        out.put(',');
    };
    out.put('{');
    emit_report_fields(report, field);
    if (!report.incomplete_urls.empty()) {
        out << "\"unverified_urls\":[";
        bool first = true;
        for (const auto& url : report.incomplete_urls) {
            if (!first) out.put(',');
            first = false;
            writer->write(Value(url), &out);
        }
        out << "],";
    }
    field("summary", report_summary(report));
    out << "\"findings\":[";
    for (size_t i = 0; i < report.findings.size(); ++i) {
        if (i) out.put(',');
        writer->write(finding_json(report, i), &out);
    }
    out << "]}\n";
}

namespace {
string escape(std::string_view input) {
    return text_ops::escape_html(input);
}
std::string_view severity_label(std::string_view severity) {
    if (severity == "near_miss") return "Near miss";
    if (severity == "error") return "Error";
    if (severity == "warning") return "Warning";
    return severity == "info" ? "Info" : severity;
}

std::string_view next_step(const Finding& issue) {
    if (!issue.fix.empty()) return issue.fix;
    std::string_view code = issue.code;
    if (code == "browser.exception" || code.starts_with("browser.console_"))
        return "Open the page with DevTools, reproduce the message, then inspect the first application frame in the stack trace.";
    if (code == "browser.scan_failed" && issue.message.find("load event") != string::npos)
        return "Reload with the Network tab open. Check which scripts, images or frames are still pending. Increase the timeout if the page needs longer.";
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
    return {};
}

string display_number(double value,unsigned precision=2) {
    if (!std::isfinite(value)) return "—";
    std::array<char,384> buffer;
    auto [end,error]=std::to_chars(buffer.data(),buffer.data()+buffer.size(),value,std::chars_format::fixed,precision);
    if (error!=std::errc{}) return "—";
    string result(buffer.data(),end);
    if (result.contains('.')) {
        while (result.ends_with('0')) result.pop_back();
        if (result.ends_with('.')) result.pop_back();
    }
    return result=="-0"?"0":result;
}

string finding_heading(const Finding& issue) {
    const auto& original=issue.message;
    if (issue.code.starts_with("browser.") && original.find("Content Security Policy")!=string::npos) {
        const auto prefix=lower(original.substr(0,160));
        if (prefix.find("inline style")!=string::npos) return "Content Security Policy blocked an inline style";
        if (prefix.find("inline script")!=string::npos) return "Content Security Policy blocked an inline script";
        if (prefix.find("font")!=string::npos) return "Content Security Policy blocked a font";
        if (prefix.find("image")!=string::npos) return "Content Security Policy blocked an image";
        if (prefix.find("script")!=string::npos) return "Content Security Policy blocked a script";
        return "Content Security Policy blocked a browser action";
    }
    if (issue.code.starts_with("browser.") && original.size()>240) {
        auto limit=original.rfind(' ',210);
        if (limit!=string::npos && limit>=96) return original.substr(0,limit)+"…";
        // Keep the summary valid UTF-8 even for a long unbroken console token.
        limit=210;
        while (limit && (static_cast<unsigned char>(original[limit])&0xc0)==0x80) --limit;
        return original.substr(0,limit)+"…";
    }
    return original;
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

string transfer_size(Json::UInt64 bytes) {
    if (bytes < 1024) return std::to_string(bytes) + " B";
    const bool mib = bytes >= 1024 * 1024;
    const auto unit = mib ? 1024 * 1024 : 1024;
    const auto tenths = ((bytes % unit) * 10 + unit / 2) / unit;
    return std::to_string(bytes / unit + tenths / 10) +
        (tenths % 10 ? "." + std::to_string(tenths % 10) : "") + (mib ? " MiB" : " KiB");
}

void cache_tags(std::ostream& out, const string& header) {
    bool quoted = false;
    size_t start = 0;
    out << "<div class=directives>";
    for (size_t i = 0; i <= header.size(); ++i) {
        if (i < header.size()) {
            if (quoted && header[i] == '\\') { if (i + 1 < header.size()) ++i; continue; }
            if (header[i] == '"') quoted = !quoted;
            if (header[i] != ',' || quoted) continue;
        }
        const auto token = trim(std::string_view(header).substr(start, i - start));
        if (!token.empty()) out << "<span class=badge>" << escape(token) << "</span>";
        start = i + 1;
    }
    if (header.empty()) out << "—";
    out << "</div>";
}

string evidence_label(const string& key) {
    static const std::map<string, string> labels{
        {"paint", "Largest contentful paint"}, {"server_ms", "First byte (ms)"},
        {"delay_ms", "Request delay (ms)"}, {"load_ms", "Resource load (ms)"}, {"render_ms", "Render delay (ms)"},
        {"attempted", "URLs checked"}, {"crawl_complete", "Crawl status"}, {"expected_urls", "URLs expected"},
        {"reached_urls", "URLs reached"}, {"remaining", "URLs remaining"}, {"url", "URL"},
        {"help_url", "Rule guidance"}, {"id", "Rule"}, {"html", "Element HTML"}, {"nodes", "Affected elements"},
        {"observed_on", "Observed on"}, {"resource_url", "Resource URL"}, {"source_url", "Source URL"},
        {"freshness_seconds", "Freshness lifetime"}, {"remaining_freshness_seconds", "Freshness remaining"},
        {"scenario", "Scenario"}, {"before_jpeg", "Before scrolling"}, {"after_jpeg", "After scrolling"},
        {"screenshot_jpeg", "Screenshot"}, {"destination", "Destination"}, {"post_load_cls", "Post-load CLS"},
        {"status", "Status"}, {"etag", "ETag"}, {"cache-control", "Cache-Control"}, {"selector", "Element selector"},
        {"console_message","Browser console"}, {"LayoutDuration_ms","Layout time"},
        {"RecalcStyleDuration_ms","Style recalculation"}, {"TaskDuration_ms","Main-thread task time"}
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

void css_scales(std::ostream& out, const Value& scales, const string& origin) {
    out << "<div class=table-scroll><table class=scales><caption>CSS values by property</caption>"
           "<thead><tr><th>Property</th><th>Distinct</th><th>Values by usage</th></tr></thead><tbody>";
    auto names = scales.getMemberNames();
    auto count = [&](const string& name) {
        const auto& scale = scales[name];
        return scale.isObject() && scale["distinct"].isUInt() ? scale["distinct"].asUInt() : 0u;
    };
    std::stable_sort(names.begin(), names.end(), [&](const auto& a, const auto& b) { return count(a) > count(b); });
    for (const auto& name : names) {
        if (!scales[name].isObject()) continue;
        out << "<tr><th scope=row><code>" << escape(name) << "</code></th><td>" << count(name) << "</td><td>";
        const auto& values = scales[name]["values"];
        if (values.isArray()) for (const auto& row : values) {
            if (!row.isObject() || !row["value"].isString()) continue;
            const auto token = row["value"].asString();
            const auto& examples = row["examples"];
            const bool expand = examples.isArray() && !examples.empty();
            if (expand) out << "<details><summary>";
            if (name.ends_with("color")) out << "<i class=swatch hidden aria-hidden=true></i>";
            out << "<code>" << escape(token) << "</code>";
            if (row["declarations"].isUInt()) out << " <small>×" << row["declarations"].asUInt() << "</small>";
            if (!expand) { out << "<br>"; continue; }
            out << "</summary>";
            for (const auto& example : examples) {
                if (!example.isObject()) continue;
                out << "<div>";
                if (example["selector"].isString()) out << "<code>" << escape(example["selector"].asString()) << "</code> ";
                if (example["url"].isString()) report_url(out, example["url"].asString(), origin);
                if (example["context"].isString()) out << " " << escape(example["context"].asString());
                out << "</div>";
            }
            out << "</details>";
        }
        if (values.isArray() && count(name) > values.size()) out << "<small>Showing the " << values.size() << " most used</small>";
        out << "</td></tr>";
    }
    out << "</tbody></table></div>";
}

void readable_evidence(std::ostream& out, const Value& value, const string& origin,
                       std::string_view key = {}, unsigned depth = 0) {
    if (depth >= 12) { out << "More detail in the portable report"; return; }
    if (value.isObject()) {
        out << "<dl class=evidence-fields>";
        for (const auto& name : value.getMemberNames()) {
            const auto& child = value[name];
            if (name == "scales" && child.isObject()) continue;
            if (name == "status" && (child == "measured" || child == "parsed" || child == "verified" || child == "complete")) continue;
            if (child.isNull() || ((child.isArray() || child.isObject()) && child.empty()) ||
                (child.isString() && child.asString().empty())) continue;
            out << "<dt>" << escape(evidence_label(name)) << "</dt><dd>";
            readable_evidence(out, child, origin, name, depth + 1);
            out << "</dd>";
        }
        out << "</dl>";
        if (value["scales"].isObject() && !value["scales"].empty()) css_scales(out, value["scales"], origin);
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
        if (key == "cache-control") cache_tags(out, raw);
        else if (key.ends_with("_jpeg")) {
            if (raw.size() <= 180'000 && raw.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") == string::npos)
                out << "<img loading=lazy alt=\"" << escape(evidence_label(string(key)))
                    << "\" style=\"max-width:100%;height:auto\" src=\"data:image/jpeg;base64," << raw << "\">";
        } else if (raw.starts_with("https://") || raw.starts_with("http://")) report_url(out, raw, origin);
        else if (key == "html" || key == "console_message" || raw.find('\n') != string::npos) out << "<pre>" << escape(raw) << "</pre>";
        else out << escape(raw);
    } else if (value.isNumeric()) {
        if (key.ends_with("_bytes") && value.isUInt64()) { out << transfer_size(value.asUInt64()); return; }
        out << (value.type()==Json::realValue
            ? display_number(value.asDouble(),key.contains("cls")?3:2) : value.asString());
        if (key.ends_with("_seconds")) out << " s";
        if (key.ends_with("_ms")) out << " ms";
    } else {
        out << "Unavailable";
    }
}

}

namespace {
struct AuditRing {
    const char* label;
    int score = 101;
    unsigned measured = 0, page = 0;

    void observe(const Value& value, unsigned index) {
        if (!value.isNumeric() || value.asDouble() < 0 || value.asDouble() > 100) return;
        ++measured;
        if (value.asInt() < score) {
            score = value.asInt();
            page = index;
        }
    }
};

string badge(const string& label) {
    if (label.empty() || label == "measured" || label == "inspected" || label == "parsed" ||
        label == "verified" || label == "complete") return {};
    return " <span class=badge>" + escape(label) + "</span>";
}

void compare_views(std::ostream& out,const Value& a,const Value& b,const string& origin,bool trial,const Value& masks=Value()) {
    if (!a.isString() || !b.isString() || a.asString().empty() || b.asString().empty()) return;
    out<<"<details class=visual data-mask='";
    if (masks.isArray()) for (const auto& r:masks) if (r.isArray() && r.size()==4)
        out<<r[0].asDouble()<<","<<r[1].asDouble()<<","<<r[2].asDouble()<<","<<r[3].asDouble()<<" ";
    out<<"'><summary>Compare screenshots</summary><div class=frames><figure><figcaption>"
       <<(trial?"Original":"Previous")<<"</figcaption>";
    readable_evidence(out,a,origin,"before_jpeg");
    out<<"</figure><figure><figcaption>"<<(trial?"Modified":"Current")<<"</figcaption>";
    readable_evidence(out,b,origin,"after_jpeg");
    out<<"</figure></div><output></output><canvas hidden></canvas></details>";
}

void render_lab(std::ostream& out,const Value& page,const string& origin,const Report& report) {
    const auto& detail=page["performance_detail"];
    if (page["journeys"].isObject()) {
        out<<"<details><summary>Staging interactions</summary>";
        readable_evidence(out,page["journeys"],origin);
        out<<"</details>";
    }
    const auto& tests=page["experiments"];
    if (tests.isArray() && !tests.empty()) {
        out<<"<section id=experiments><h3>Optimization trials"<<badge(std::to_string(tests.size()))<<"</h3>";

        for (const auto& test:tests) {
            const auto& transfer=test["metrics"]["transfer_bytes"];
            const bool quiet=test["status"]=="No clear LCP change" && std::abs(transfer["paired_saving"].asDouble())<1024;
            if (quiet) out<<"<div class=quiet-trial hidden>";
            out<<"<details class=trial><summary>"<<escape(test["name"].asString())<<badge(test["status"].asString());
            const auto& paint=test["metrics"]["lcp_ms"];
            if (paint["paired_saving"].isNumeric()) {
                double ms=paint["paired_saving"].asDouble();
                out<<"<span class=delta>"<<display_number(std::abs(ms))<<" ms "<<(ms<0?"slower":ms>0?"faster":"change")<<" LCP</span>";
            }
            out<<"</summary>";
            if (!test["targets"].empty()) readable_evidence(out,test["targets"],origin);
            if (!test["target"].asString().empty()) readable_evidence(out,test["target"],origin);
            if (!test["regressions"].empty()) {
                for (const auto& key : test["regressions"])
                    out << "<p class=caution>" << (key=="transfer_bytes"?"Transfer size":key=="blocking_ms"?"Main-thread blocking":"Server response time")
                        << " increased. Check the paired measurements before applying this change.</p>";
            }
            if (test["risk"].asBool() && test["status"]=="Check for breakage") out<<"<p class=caution>Content, controls, errors or layout changed. Verify the page still works.</p>";
            if (test["metrics"].isObject() && !test["metrics"].empty()) {
                if (transfer["paired_saving"].isNumeric() && std::abs(transfer["paired_saving"].asDouble())>=1024)
                    out<<"<p>Observed resource transfer "<<transfer["control"].asUInt64()<<" → "<<transfer["variant"].asUInt64()<<" bytes</p>";
                out<<"<div class=table-scroll><table><thead><tr><th>Median</th><th>Original</th><th>Modified</th><th>Paired saving</th><th>Range</th></tr></thead><tbody>";
                for (const auto& metric:lab::metrics) {
                    const auto& row=test["metrics"][metric.key];
                    if (!row["control"].isNumeric()) continue;
                    const auto unit=string(metric.key)=="cls"?"":" ms";
                    out<<"<tr><th>"<<metric.label<<"</th><td>"<<display_number(row["control"].asDouble(),string(metric.key)=="cls"?3:2)<<unit<<"</td><td>"
                       <<display_number(row["variant"].asDouble(),string(metric.key)=="cls"?3:2)<<unit<<"</td><td>"<<display_number(row["paired_saving"].asDouble(),string(metric.key)=="cls"?3:2)<<unit
                       <<"</td><td>"<<display_number(row["min"].asDouble(),string(metric.key)=="cls"?3:2)<<" to "<<display_number(row["max"].asDouble(),string(metric.key)=="cls"?3:2)<<unit<<"</td></tr>";
                }
                out<<"</tbody></table></div>";
            } else out<<"<p>The change could not be verified in every pair. No savings attributed.</p>";
            if (test["pairs"].isArray()&&!test["pairs"].empty()) {
                const auto& first=test["pairs"][0];
                compare_views(out,first["control"]["screen_jpeg"],first["variant"]["screen_jpeg"],origin,true);
            }
            out<<"</details>";
            if (quiet) out<<"</div>";
        }
        out<<"</section>";
    }
    const auto& previous=report.baseline["previous_views"];
    if (previous.isObject()) compare_views(out,previous[page["requested_url"].asString()],page["viewport_jpeg"],origin,false,detail["dynamic"]);
    if (report.baseline["visual_history"].isObject()) {
        const auto& history=report.baseline["visual_history"][page["requested_url"].asString()];
        for (auto mode:{"light","dark","mobile"}) if (history[mode].isString() && !history[mode].asString().empty() && !page["views"][mode].asString().empty()) {
            out<<"<h4>"<<(string(mode)=="mobile"?"375 px layout":string(mode)=="dark"?"Dark scheme":"Light scheme")<<"</h4>";
            compare_views(out,history[mode],page["views"][mode],origin,false);
        }
    }
    if (page["field_samples"].isObject()) {
        out<<"<h4>Visitor measurements</h4><div class=metrics>";
        for (auto [key,label]:{std::pair{"lcp_ms","LCP"},{"inp_ms","INP"},{"cls","CLS"},{"ttfb_ms","TTFB"}}) {
            const auto& value=page["field_samples"][key];
            if (!value["p75"].isNumeric()) continue;
            out<<"<div><span>"<<label<<" P75</span><strong>"<<display_number(value["p75"].asDouble(),string(key)=="cls"?3:2)<<(string(key)=="cls"?"":" ms")
               <<"</strong><small>"<<value["count"].asUInt()<<" observations</small></div>";
        }
        out<<"</div>";
    }
    if (!detail.isObject()) return;
    const auto& slow=page["deep"]["observations"]["slow-controls"]["controls"];
    if (slow.isArray()&&!slow.empty()) {
        out<<"<details><summary>Interaction cost map</summary><p>Median time to open on the throttled profile.</p>";
        if (page["viewport_jpeg"].isString() && !page["viewport_jpeg"].asString().empty()) {
            out<<"<div class=heat>";
            readable_evidence(out,page["viewport_jpeg"],origin,"viewport_jpeg");
            for (const auto& row:slow) {
                const auto& bounds=row["bounds"];
                if (!bounds.isArray() || bounds.size()!=4 || !row["median_open_ms"].isNumeric()) continue;
                auto percent=[&](unsigned i){return std::clamp(bounds[i].asDouble()*100,-100.,200.);};
                if (percent(1)<0 || percent(1)+percent(3)>100 || percent(0)<0 || percent(0)>100) continue;
                const double ms=row["median_open_ms"].asDouble();
                out<<"<span title=\""<<escape(row["selector"].asString())<<" ("<<ms<<" ms)\" style='left:"<<percent(0)
                   <<"%;top:"<<percent(1)<<"%;width:"<<percent(2)<<"%;height:"<<percent(3)<<"%;color:var(--"
                   <<(ms>210?"fail":ms>100?"review":"pass")<<")'></span>";
            }
            out<<"</div>";
        }
        double maximum=1;
        for (const auto& row:slow) maximum=std::max(maximum,row["median_open_ms"].asDouble());
        for (const auto& row:slow) {
            out<<"<p><code>"<<escape(row["selector"].asString())<<"</code>";
            if (row["median_open_ms"].isNumeric()) {
                const double ms=row["median_open_ms"].asDouble();
                out<<badge(std::to_string(static_cast<unsigned>(std::clamp(ms,0.,1000000.)))+" ms")<<"</p><div class=track><i style='width:"
                    <<std::clamp(ms/maximum*100,0.,100.)<<"%;background:var(--"<<(ms>210?"fail":ms>100?"review":"pass")<<")'></i></div>";
            } else out<<badge("Not measured")<<"</p>";
        }
        out<<"</details>";
    }
    const auto& requests=detail["requests"];
    if (requests.isArray()&&!requests.empty()) {
        double end=1;
        for (const auto& row:requests) end=std::max(end,row["end"].asDouble());
        out<<"<details><summary>Request waterfall"<<badge(std::to_string(requests.size()))<<"</summary>"
             "<div class=table-scroll><table class=requests><thead><tr><th>Resource</th><th>Start</th><th>Timeline</th><th>Duration</th><th>Initiated by</th></tr></thead><tbody>";
        for (const auto& row:requests) {
            auto start=row["start"].asDouble(),duration=std::max(0.,row["end"].asDouble()-start);
            out<<"<tr><td>"<<escape(visible_address(row["url"].asString(),origin));
            if (row["blocking"].asBool()) out<<badge("Render blocking");
            if (row["lcp"].asBool()) out<<badge("LCP");
            out<<"</td><td>"<<start<<" ms</td><td><div class=track><i style='margin-left:"
               <<std::clamp(start/end*100,0.,100.)<<"%;width:"<<std::min(100.,duration/end*100)
               <<"%;background:var(--"<<(row["blocking"].asBool()?"review":"link")<<")'></i></div></td><td>"
               <<duration<<" ms</td><td>"<<escape(row["initiator"].isString()?visible_address(row["initiator"].asString(),origin):row["kind"].asString())<<"</td></tr>";
        }
        out<<"</tbody></table></div></details>";
    }
    if (!detail["images"].empty()) {
        out<<"<details><summary>Image sizing estimates</summary><p>Estimated from pixel area at this display density. Confirm with a real encode.</p>"
             "<div class=table-scroll><table><thead><tr><th>Image</th><th>Display pixels</th><th>Encoded size</th><th>Potential saving</th></tr></thead><tbody>";
        for (const auto& row:detail["images"])
            out<<"<tr><td>"<<escape(visible_address(row["url"].asString(),origin))<<"</td><td>"<<row["width"].asUInt()<<" × "<<row["height"].asUInt()
               <<"</td><td>"<<transfer_size(row["bytes"].asUInt64())<<"</td><td>"<<transfer_size(row["estimated_saving"].asUInt64())<<"</td></tr>";
        out<<"</tbody></table></div></details>";
    }
    if (!detail["fonts"].empty()) {
        out<<"<details><summary>Font faces"<<badge(std::to_string(detail["fonts"].size()))<<"</summary>"
            "<div class=table-scroll><table><thead><tr><th>Family</th><th>Weight</th><th>Loading</th><th>Display</th></tr></thead><tbody>";
        for (const auto& face:detail["fonts"]) {
            out<<"<tr>";
            for (const auto* key:{"family","weight","status","display"}) out<<"<td>"<<escape(face[key].asString())<<"</td>";
            out<<"</tr>";
        }
        out<<"</tbody></table></div></details>";
    }
    if (!detail["tasks"].empty()) {
        out<<"<details><summary>Scripts in long frames</summary><div class=table-scroll><table><thead><tr><th>Script</th><th>Function</th><th>Duration</th><th>Forced layout and style</th></tr></thead><tbody>";
        for (const auto& task:detail["tasks"])
            out<<"<tr><td>"<<escape(visible_address(task["file"].asString(),origin))<<"</td><td>"<<escape(task["function"].asString())
               <<"</td><td>"<<display_number(task["duration"].asDouble())<<" ms</td><td>"<<display_number(task["layout"].asDouble())<<" ms</td></tr>";
        out<<"</tbody></table></div></details>";
    }
    for (const auto& [key,label]:{std::pair{"near_colors","Similar colors"},{"near_spacing","Spacing one pixel apart"},{"effects","Visible backgrounds and blur surfaces"},{"shifts","Layout shifts and affected elements"}}) {
        if (detail[key].empty()) continue;
        out<<"<details><summary>"<<label<<badge(std::to_string(detail[key].size()))<<"</summary>";
        readable_evidence(out,detail[key],origin);
        out<<"</details>";
    }
}

void score_ring(std::ostream& out, const char* label, unsigned samples, unsigned score,
                const string& target = {}, const string& caption = {}) {
    if (!samples) {
        out << "<div class=dial><b>—</b>" << label << badge("Not measured") << "</div>";
        return;
    }
    if (target.empty()) out << "<div class=dial>";
    else out << "<a class=dial href='#" << target << "'>";
    out << "<b style='--tone:var(--" << (score >= 90 ? "pass" : score >= 50 ? "review" : "fail") << ")'>"
           "<svg viewBox='0 0 80 80' aria-hidden='true'><circle cx='40' cy='40' r='35' opacity='.14'/>"
           "<circle class='arc' cx='40' cy='40' r='35' pathLength='100' stroke-dasharray='" << score
        << " 100' transform='rotate(-90 40 40)'/></svg>" << score
        << "<span class=sr> out of 100</span></b>" << label << badge(caption)
        << (target.empty() ? "</div>" : "</a>");
}

// Keep raw findings intact for CI, exports and per-URL comparisons.
// A repeated component is a likely cause only when every captured node has
// the same selector, markup and failure explanation. Ignore rule metadata
// and node ordering, not differences in the affected component itself.
Value grouping_evidence(const Finding& f) {
    if (!f.code.starts_with("a11y.") || !f.evidence.isObject()) return {};
    const auto& nodes=f.evidence["nodes"];
    if (!nodes.isArray() || nodes.empty() || !f.evidence["count"].isUInt() ||
        nodes.size()!=f.evidence["count"].asUInt()) return {};
    std::vector<Value> signatures;
    for (const auto& node:nodes) {
        if (!node.isObject() || !node["selector"].isArray() || node["selector"].empty() ||
            !node["html"].isString() || node["html"].asString().size()>=700 ||
            !node["explanation"].isString() || node["explanation"].asString().empty()) return {};
        Value signature;
        signature.append(node["selector"]);
        signature.append(node["html"]);
        signature.append(node["explanation"]);
        signatures.push_back(std::move(signature));
    }
    std::ranges::sort(signatures,[](const Value& a,const Value& b){return a<b;});
    Value result;
    for (auto& signature:signatures) result.append(std::move(signature));
    return result;
}

struct FindingGroup {
    size_t first;
    std::map<string, std::set<string>> urls;
    bool regression = false;
};

std::vector<FindingGroup> group_findings(const Report& report) {
    std::map<size_t,Value> signatures;
    auto key = [&](size_t i) {
        const auto& f=report.findings[i];
        const auto normalized=signatures.find(i);
        const auto& evidence=normalized==signatures.end()?f.evidence:normalized->second;
        static const string shared_route;
        const auto& route=evidence.empty() && f.sitemap.empty()?f.url:shared_route;
        return std::tie(f.code, f.severity, f.message, f.fix, f.sitemap, f.line, evidence,route);
    };
    auto less = [&](size_t a, size_t b) { return key(a) < key(b); };
    std::map<size_t, size_t, decltype(less)> index(less);
    std::vector<FindingGroup> groups;
    for (size_t i = 0; i < report.findings.size(); ++i) {
        if (auto signature=grouping_evidence(report.findings[i]); !signature.isNull())
            signatures.emplace(i,std::move(signature));
        auto [position, inserted] = index.try_emplace(i, groups.size());
        if (inserted) groups.push_back({i, {}, false});
        else signatures.erase(i); // Only canonical group keys are retained.
        auto& group = groups[position->second];
        auto& statuses = group.urls[report.findings[i].url];
        if (report.baseline["current_status"].isArray()) {
            const auto status = report.baseline["current_status"][static_cast<Json::ArrayIndex>(i)].asString();
            if (!status.empty()) statuses.insert(status);
            if (status == "new" || status == "escalated") group.regression = true;
        }
    }
    auto priority = [&](const FindingGroup& group) {
        const auto& severity = report.findings[group.first].severity;
        return std::tuple{severity == "error" ? 0 : severity == "warning" ? 1 : 2, !group.regression};
    };
    std::stable_sort(groups.begin(), groups.end(), [&](const auto& a, const auto& b) {
        if (priority(a) != priority(b)) return priority(a) < priority(b);
        return a.urls.size() > b.urls.size();
    });
    return groups;
}

void audit_overview(std::ostream& out, const Report& report, const std::vector<FindingGroup>& groups, const string& origin) {
    AuditRing performance{"Performance"}, cache{"Caching"}, accessibility{"Accessibility"}, style{"Visual style"};
    unsigned index = 0, stable = 0, layouts = 0, worst = 0;
    double peak = -1;
    for (const auto& page : report.browsers) {
        ++index;
        const auto& quality = page["quality"];
        if (!quality.isObject()) continue;
        performance.observe(quality["lab"]["score"], index);
        cache.observe(quality["cache"]["score"], index);
        accessibility.observe(quality["accessibility"]["score"], index);
        const auto& frontend = page["frontend"].isObject() ? page["frontend"] : page["deep"]["observations"]["frontend"];
        style.observe(frontend["visual_style"]["score"], index);
        const auto& cls = quality["lab"]["cls"];
        if (!cls.isNumeric() || cls.asDouble() < 0) continue;
        ++layouts;
        if (cls.asDouble() <= .03) ++stable;
        if (cls.asDouble() > peak) { peak = cls.asDouble(); worst = index; }
    }
    unsigned documents = 0, secure = 0, csp = 0, framing = 0, mime = 0;
    for (const auto& page : report.pages) {
        const auto& d = page["delivery"];
        if (!d["document_checked"].asBool() || !d["frame_protection"].isBool() || !d["nosniff"].isBool()
            || !d["https"].isBool() || !d["enforced_csp"].isBool()) continue;
        ++documents;
        secure += d["https"].asBool();
        csp += d["enforced_csp"].asBool();
        framing += d["frame_protection"].asBool();
        mime += d["nosniff"].asBool();
    }
    out << "<div class=overview-intro><div><h2 id=review-first>Fix first</h2>";
    if (!report.baseline.isNull() && report.baseline["comparable_scope"].asBool())
        out << "<p class=muted>New or worsened issues first.</p>";
    out << "</div>";
    if (!groups.empty())
        out << "<a class=all-findings-link href='#all-findings'>All findings" << badge(std::to_string(groups.size())) << "</a>";
    out << "</div>";
    std::map<string, unsigned> totals;
    for (const auto& group : groups) ++totals[report.findings[group.first].severity];
    if (!totals.empty()) {
        out << "<nav aria-label='Filter by severity' class=jump>";
        for (const auto* severity : {"error", "warning", "near_miss", "info"})
            if (totals.contains(severity))
                out << "<a href='#all-findings' data-severity-link='" << severity << "'>"
                    << severity_label(severity) << badge(std::to_string(totals[severity])) << "</a>";
        out << "</nav>";
    }
    const bool comparable = !report.baseline.isNull() && report.baseline["comparable_scope"].asBool();
    unsigned shown = 0;
    for (bool new_only : {true,false}) for (const auto& group : groups) {
        const auto& issue = report.findings[group.first];
        if (shown == 5 || !(issue.severity == "error" || issue.severity == "warning") ||
            (comparable && new_only != group.regression) || (!comparable && new_only)) continue;
        ++shown;
        out << "<a class=priority href='#finding-" << group.first << "'><span class="
            << (issue.severity == "error" ? "critical" : "caution") << ">" << severity_label(issue.severity)
            << "</span><span><strong>" << escape(finding_heading(issue)) << "</strong>";
        if (comparable && group.regression) out << " " << badge("New or worse");
        out << "</span><span>";
        if (group.urls.size() > 1) out << group.urls.size() << " URLs";
        else if (!group.urls.empty()) out << escape(visible_address(group.urls.begin()->first, origin));
        out << "</span></a>";
    }
    if (!shown && !groups.empty())
        out << "<p class=muted>No errors or warnings in the checks that ran.</p>";
    if (index || documents) {
        out << "<details id=metrics class=secondary-metrics><summary>Metrics</summary><div class=rings>";
        for (const auto& item : {performance, cache, accessibility, style})
            score_ring(out, item.label, item.measured, item.score, "page-" + std::to_string(item.page),
                 item.measured && item.measured < index ? std::to_string(item.measured) + " of " + std::to_string(index) : "");
        score_ring(out, "Stability", layouts, layouts ? 100 * stable / layouts : 0, "page-" + std::to_string(worst),
             std::to_string(stable) + "/" + std::to_string(layouts) + " CLS ≤ 0.03");
        score_ring(out, "Security basics", documents, documents ? 25 * (secure + csp + framing + mime) / documents : 0,
             "controls", std::to_string(documents) + (documents == 1 ? " document" : " documents"));
        out << "</div>";
        if (index > 1)
            out << "<p class=muted>Performance, caching, accessibility and visual style show the lowest measured score across "
                << index << " browser samples.</p>";
        out << "<details id=controls><summary>How scores are measured</summary>"
               "<p>Open a score to inspect the weakest measured sample. Stability is the percentage of browser samples "
               "within the layout shift budget. Run a browser scan with quality checks for performance and caching, "
               "axe for accessibility and deep checks for visual style.</p>";
        if (documents)
            out << "<p>Security basics measures four equally weighted checks across " << documents
                << " documents.</p><p><span class=badge>HTTPS " << secure << "</span> <span class=badge>Enforced CSP present " << csp
                << "</span> <span class=badge>Framing restriction " << framing << "</span> <span class=badge>MIME sniffing disabled " << mime
                << "</span></p><p>Review header findings separately for policy weaknesses.</p>";
        out << "</details>";
        out << "</details>";
    }

}
}

void write_html(const std::filesystem::path& path, const Report& report, ReportRetests* retests) {
    if (retests) retests->clear();
    const auto target = parse_url(report.target);
    const auto origin = target ? target->origin : string();
    std::ofstream out(path);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    std::random_device random;
    string nonce;
    for (unsigned i = 0; i < 32; ++i) nonce += "0123456789abcdef"[random() & 15];
    out << R"HTML(<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; script-src 'nonce-)HTML" << nonce << R"HTML('; style-src 'unsafe-inline'; img-src data:; base-uri 'none'; form-action 'none'; object-src 'none'">
<meta name="referrer" content="no-referrer">
<title>Site Audit</title>
<style>
:root{color-scheme:light dark;font:16px/1.5 system-ui,sans-serif}
body{max-width:76rem;margin:3rem auto;padding:0 1.25rem}
h1{font-size:2.8rem;letter-spacing:-.05em;margin-bottom:0}
h2{margin-top:2rem} code,td,summary{overflow-wrap:anywhere}
table{width:100%;border-collapse:collapse;text-align:left}
.table-scroll{overflow:auto;max-height:65vh;scroll-padding-top:4rem}
.table-scroll thead th{position:sticky;top:0;z-index:1;background:Canvas;box-shadow:0 1px var(--line)}
.directives{display:flex;flex-wrap:wrap;gap:.3rem;min-width:9rem}
.directives .badge{max-width:100%;box-sizing:border-box}
@media print{.table-scroll{max-height:none;overflow:visible}.table-scroll thead th{position:static}}
.filters{display:flex;flex-wrap:wrap;gap:.45rem;align-items:end}
.filters label{min-width:0}
.filters input,.filters select{box-sizing:border-box;max-width:min(100%,36rem)}
[hidden]{display:none!important}
@media (max-width:38rem){body{margin:1rem auto;padding:0 .8rem}h1{font-size:2rem}th,td{padding:.45rem}}
th,td{padding:.75rem;border-bottom:1px solid GrayText;vertical-align:top}
th:not(:first-child),td:not(:first-child){text-align:right}
details{border-bottom:1px solid GrayText}
summary{cursor:pointer} input,select{font:inherit;padding:.45rem;margin:.5rem .5rem .5rem 0;max-width:100%}
pre{white-space:pre-wrap;overflow-wrap:anywhere}
.tag{font-family:monospace;text-transform:uppercase;margin-right:.6rem}
[data-severity=error] .tag{font-weight:bold;text-decoration:underline}
.muted{color:GrayText}
.finding-meta{display:grid;grid-template-columns:max-content minmax(0,1fr);gap:.3rem .8rem}
.affected{display:grid;gap:.3rem;grid-template-columns:minmax(0,1fr)}
.finding-meta dt{font-weight:600}.finding-meta dd{margin:0;overflow-wrap:anywhere}
.evidence{margin:.5rem 0 0;padding:.4rem 0;border:0}
.evidence-fields{display:grid;grid-template-columns:fit-content(14rem) minmax(0,1fr);gap:.25rem .75rem;margin:.5rem 0}
.evidence-fields dt{font-weight:600;overflow-wrap:anywhere}
.evidence-fields dd{margin:0;min-width:0;overflow-wrap:anywhere}
.evidence-fields dd pre{margin:0}
.evidence-items{margin:.3rem 0;padding-left:1.2rem}
@media (max-width:38rem){.evidence-fields{grid-template-columns:minmax(0,1fr)}.evidence-fields dd{margin-bottom:.35rem}}
:target{scroll-margin-block:1rem}

:root{--pass:#087961;--review:#975900;--fail:#bd3039;--link:#075ec9;--line:#80888f40;--wash:#7383950e}
@media(prefers-color-scheme:dark){:root{--pass:#68e0bf;--review:#ffbf62;--fail:#ff8587;--link:#88bcff;--wash:#b1ccff0e}}
body{font:normal .94rem/1.5 -apple-system,BlinkMacSystemFont,system-ui,sans-serif}
a{color:var(--link);text-underline-offset:.18em}
h2{font-size:1.26rem;letter-spacing:-.025em}
details,td,th{border-color:var(--line)}
summary{display:block;position:relative;box-sizing:border-box;width:100%;list-style:none;padding:.75rem .65rem .75rem 1.8rem;min-height:44px;font-weight:550;border-radius:.5rem}
summary::-webkit-details-marker{display:none}
summary::before{content:"";position:absolute;left:.6rem;top:1.04rem;width:.4rem;height:.4rem;border:solid var(--link);border-width:0 2px 2px 0;transform:rotate(-45deg)}
details[open]>summary::before{transform:rotate(45deg)}
summary:hover,summary:focus-visible{background:var(--wash)}
details[open]>summary{color:var(--link)}
details[open]>:not(summary){margin-inline:1.8rem .75rem;margin-bottom:.8rem}
details[open]>.table-scroll{margin-inline:0}
details[open]>summary .tag{background:none}
@media(prefers-reduced-motion:no-preference){summary::before{transition:transform .18s ease}summary{transition:background .16s ease}}
button,input,select,.jump a{background:var(--wash);border:1px solid var(--line);border-radius:.6rem;color:inherit;padding:.45rem .7rem;font:inherit}
button{cursor:pointer}
.rings{display:grid;grid-template-columns:repeat(6,minmax(0,1fr));gap:.35rem;padding-top:.7rem}
@media(max-width:53rem){.rings{grid-template-columns:repeat(3,minmax(0,1fr))}}
@media(max-width:28rem){.rings{grid-template-columns:repeat(2,minmax(0,1fr))}}
@media(max-width:18rem){.rings{grid-template-columns:1fr}}
.dial{overflow-wrap:anywhere}
.dial{display:flex;flex-direction:column;align-items:center;text-align:center;padding:.85rem 0;border-radius:1rem;color:inherit;font-weight:600;text-decoration:none;font-size:.86rem}
.dial b{position:relative;display:grid;place-items:center;width:5rem;height:5rem;margin-bottom:.5rem;font:650 1.65rem system-ui;font-variant-numeric:tabular-nums;color:var(--tone,GrayText);background:var(--wash);border-radius:50%}
.dial svg{position:absolute;inset:0;width:100%;stroke:currentColor;fill:none;stroke-width:6}
.score-cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,9rem),1fr));gap:.5rem}
.score-cards .dial{background:var(--wash);border:1px solid var(--line);justify-content:center}
.score-cards .dial b{width:3.75rem;height:3.75rem;font-size:1.2rem}
.badge{display:inline-block;vertical-align:middle;border:1px solid var(--line);border-radius:.55rem;padding:.12rem .52rem;background:var(--wash);font:500 .78rem/1.45 system-ui;color:CanvasText;font-variant-numeric:tabular-nums;overflow-wrap:anywhere}
.dial .badge{margin-top:.4rem}
summary .badge{margin-inline-start:.3rem}
.badge.attention{color:var(--review);border-color:currentColor}
.sr{position:absolute;width:1px;height:1px;overflow:hidden;clip-path:inset(50%)}
.jump{display:flex;flex-wrap:wrap;gap:.45rem;margin:1rem 0}
.jump a{text-decoration:none;font-weight:550;display:flex;align-items:center;gap:.45rem}
.jump a .badge{border:0;background:transparent;padding:0;color:inherit;font-weight:650}
.jump [data-severity-link=error]{color:var(--fail)}
.jump [data-severity-link=warning]{color:var(--review)}
.jump [data-severity-link=info]{color:var(--link)}
.jump a[aria-current=true]{border-color:currentColor}
.priority{display:block;padding:1rem;background:var(--wash);border-radius:.8rem;text-decoration:none;overflow-wrap:anywhere}
.service-note{border-left:3px solid var(--review);padding:.5rem .85rem}
.priority strong{color:CanvasText;margin-right:.65rem}
a.dial:hover,.jump a:hover,button:hover,.priority:hover{background:color-mix(in srgb,var(--link) 10%,transparent)}
[data-severity=error] .tag{color:var(--fail);text-decoration:none}
[data-severity=warning] .tag{color:var(--review)}
.tag{font:600 .76rem system-ui}
#findings{display:grid;grid-template-columns:minmax(14rem,2fr) minmax(0,3fr);gap:clamp(.65rem,2vw,1.3rem);align-items:start}
.finding-list{min-width:0;position:sticky;top:3.75rem}
#finding-rows{padding:.25rem;list-style:none;margin:0;max-height:min(67vh,42rem);overflow:auto;border:1px solid var(--line);border-radius:.75rem}
#finding-rows:empty{display:none}
#finding-rows li+li{border-top:1px solid var(--line)}
.finding-row{width:100%;margin:0;padding:.6rem .65rem;text-align:start;border:1px solid transparent;border-radius:.45rem;background:transparent;color:inherit;white-space:normal;overflow-wrap:anywhere;display:grid;gap:.22rem}
.finding-row[aria-current=true]{border-color:var(--link);background:var(--wash)}
.finding-row-meta{font-size:.77rem;display:flex;gap:.5rem;align-items:baseline;color:var(--muted)}
.finding-row-title{font-weight:620;font-size:.88rem;line-height:1.35}
.finding-row-page{font-size:.76rem;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;color:var(--muted)}
.finding-row[data-pinned]{border-inline-start:3px solid var(--link)}
#finding-pane{min-width:0}
#finding-pane>article{background:var(--wash);border:1px solid var(--line);border-radius:.75rem;padding:clamp(.8rem,2vw,1.3rem)}
#finding-pane .finding-heading{overflow-wrap:anywhere;line-height:1.35;margin:.35rem 0 .75rem}
.finding-heading .finding-title{display:block;font:inherit;font-weight:650;margin-top:.3rem}
.finding-heading .badge{margin-inline-end:.25rem}
#finding-pager{display:flex;flex-wrap:wrap;gap:.38rem;align-items:center;margin-top:.55rem;font-size:.82rem}
#finding-pager button{margin:0}
#finding-back{display:none}
@media(max-width:50rem){
 #findings{display:block}
 .finding-list{position:static}
 #finding-rows{max-height:min(39vh,22rem)}
 #finding-pane{margin-top:.8rem}
 #finding-back:not([hidden]){display:inline-flex}
}
.filters label{display:grid;flex:1 1 9rem}
.filters input,.filters select{width:100%;margin:.3rem 0 0}
:focus-visible{outline:3px solid var(--link);outline-offset:2px}
@media(max-width:36rem){.finding-meta{grid-template-columns:1fr}.finding-meta dt{margin-top:.45rem}}
@media(prefers-reduced-motion:no-preference){
 html{scroll-behavior:smooth}
 .arc{animation:draw .62s cubic-bezier(.2,.8,.2,1)}
 @keyframes draw{from{stroke-dasharray:0 100}}
 a.dial,button,.jump a{transition:background .18s,transform .18s}
 a.dial:hover{transform:translateY(-2px)}
 details[open]>:not(summary){animation:enter .2s ease-out}
 @keyframes enter{from{opacity:0;transform:translateY(-4px)}}
 @supports (interpolate-size:allow-keywords){
 details{interpolate-size:allow-keywords}
 details::details-content{overflow:clip;height:0;transition:height .22s ease,content-visibility .22s allow-discrete}
 details[open]::details-content{height:auto}
 }
}
@media print{.filters,.jump,#copy-agent,.priority{display:none}.dial b{color:inherit}}
)HTML" << R"HTML(.asset-link{display:flex;align-items:center;gap:.65rem}
.asset-link a{min-width:0;overflow-wrap:anywhere}
.asset-link img,.asset-popover{border-radius:.6rem;background-color:Canvas;background-image:repeating-conic-gradient(var(--line) 0 25%,transparent 0 50%);background-size:16px 16px}
.media-preview{display:inline-grid;position:relative;max-width:100%;vertical-align:middle}
.asset-link .media-preview{flex:none}
.media-preview[hidden]{display:none}
.media-preview img{max-width:100%;cursor:zoom-in}
.media-preview .media-zoom{position:absolute;inset:auto 3px 3px auto;display:grid;place-items:center;
  width:22px;height:22px;padding:3px;margin:0;border-radius:6px;background:Canvas;color:CanvasText;border:1px solid var(--line);z-index:1}
.media-zoom svg{width:100%;height:100%;fill:none;stroke:currentColor;stroke-width:1.75;stroke-linecap:round;stroke-linejoin:round}
.media-preview:focus-within .media-zoom,.media-preview:hover .media-zoom{background:var(--wash);color:var(--link)}
.image-preview[open]{display:flex;flex-direction:column}
.image-preview button{align-self:flex-end}
.asset-link img{width:40px;height:40px;flex:none;object-fit:contain;cursor:zoom-in}
.asset-popover{position:fixed;z-index:10;pointer-events:none;padding:8px;box-shadow:0 6px 32px #0004;border:1px solid var(--line);width:min(20rem,80vw);height:min(15rem,36vh);box-sizing:border-box}
.asset-popover img{display:block;width:100%;height:100%;object-fit:contain}
@media(prefers-reduced-motion:no-preference){.asset-popover{animation:enter .14s ease-out}}
@media print{.asset-popover{display:none}}
#matrix{font-variant-numeric:tabular-nums}
#matrix th,#matrix td{padding:.55rem .45rem;vertical-align:middle}
#matrix td:first-child{min-width:9rem}
#matrix button{white-space:nowrap;font-size:.84rem}
#matrix th button{border:0;background:transparent;padding:.35rem;color:var(--link)}
#matrix th[aria-sort=ascending] button::after{content:" ↑"}
#matrix th[aria-sort=descending] button::after{content:" ↓"}
#matrix tr:hover{background:var(--wash)}
@media(max-width:50rem){
#site-explorer .page-secondary{display:none}
#site-explorer th:first-child,#site-explorer td:first-child{min-width:12rem}
}
#site-explorer td:first-child button{width:auto;max-width:100%;overflow-wrap:anywhere;text-align:start}
[data-embedded] .standalone-copy{display:none}
.page-controls{display:flex;flex-wrap:wrap;align-items:end;gap:.5rem;margin-block:.5rem}
.page-controls label{display:grid;gap:.25rem}
.page-copy,[data-embedded] .page-download{display:none}
[data-embedded] .page-copy{display:inline}
#page-export-fallback{width:100%;margin-block:.5rem}
#site-explorer td:first-child button{text-align:left;overflow-wrap:anywhere}
#page-detail{width:min(56rem,85vw);max-height:85vh;overflow:auto}
#page-detail #page-sections{max-height:none;overflow:visible}
#page-detail :is(h3,dd,pre){overflow-wrap:anywhere}
#page-detail pre{white-space:pre-wrap;max-height:18rem;overflow:auto}
#page-detail #page-close{width:auto;margin-inline-start:auto}
#page-detail h3{margin-top:0}
.page-actions{display:flex;align-items:center;gap:1rem;font-size:.85rem;margin-bottom:.7rem}
.filters .changes-only{display:flex;gap:.45rem;align-items:center;padding:.5rem 0}
.filters .changes-only input{width:auto;margin:0}
.report-nav{position:sticky;top:0;z-index:5;display:flex;overflow:auto;background:Canvas;border-bottom:1px solid var(--line);margin-bottom:1rem}
.report-nav a{white-space:nowrap;padding:.65rem .8rem;text-decoration:none;color:CanvasText;font-weight:550}
.report-nav a:hover,.report-nav a:focus-visible{background:var(--wash);color:var(--link);outline-offset:-3px}
html{scroll-padding-top:3.5rem}
.priority{display:grid;grid-template-columns:4.5rem minmax(0,1fr) minmax(0,12rem);gap:.75rem;margin:.5rem 0;align-items:start}
.priority>span:last-child{text-align:right;font-size:.86rem}
.finding-actions,.finding-actions:not(summary){display:flex;flex-wrap:wrap;gap:.45rem;align-items:center;margin-top:.85rem}
.finding-actions button{margin:0;min-height:2.25rem}
.finding-commands{display:flex;flex-wrap:wrap;gap:.45rem}.group-retest-buttons{display:flex;gap:.45rem;flex-wrap:wrap}.group-result{margin:.4rem 0}.group-retest-buttons button:first-child, .finding-actions .finding-retest,.finding-actions button[data-retest]{background:var(--link);color:Canvas;border-color:var(--link);font-weight:650}
#finding-pane .finding-actions{margin-top:0;margin-bottom:.75rem;padding-bottom:.7rem;border-bottom:1px solid var(--line)}
.image-preview{max-width:95vw;max-height:94vh;border:1px solid var(--line);border-radius:.8rem;padding:.8rem;overflow:auto}
.image-preview::backdrop{background:#0009}
.image-preview img{display:block;max-width:100%;max-height:80vh;object-fit:contain;margin:.6rem auto 0}
img[title="Open image preview"]{cursor:zoom-in}
.evidence-fields pre{max-height:14rem;overflow:auto;padding:.45rem .6rem;border-radius:.4rem;background:var(--wash);font-size:.82rem}
.evidence-items:has(>li:only-child > .evidence-fields){list-style:none;padding-inline-start:0}
.hint{display:block;color:CanvasText;font-size:.9rem;font-weight:400;margin-top:.25rem;text-align:left}
.critical{color:var(--fail)}.caution{color:var(--review)}
.metrics{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:1rem;margin:1.2rem 0}
.metrics>div{border-top:1px solid var(--line);padding:.6rem 0;overflow-wrap:anywhere}
.metrics>div>span:first-child{display:block;font-weight:550}
.metrics strong{font-size:1.3rem;font-variant-numeric:tabular-nums}
.metrics small,.metrics b{display:inline-block;margin-left:.7rem}
@media(max-width:42rem){.metrics{grid-template-columns:1fr}.priority{grid-template-columns:1fr auto;gap:.35rem .65rem}.priority>span:nth-child(2){grid-column:1/-1;grid-row:2}.priority>span:last-child{grid-column:2;grid-row:1}}
@media print{.report-nav,.priority{display:none}}
.waterfall>div{display:grid;grid-template-columns:8em 1fr auto;align-items:center;gap:.6em;margin-top:.5em;font-variant-numeric:tabular-nums}
.waterfall>div>span:nth-child(2){background:var(--wash);overflow:hidden}
.waterfall i{display:block;height:.65rem;background:var(--link);border-radius:.3rem}
.waterfall code{overflow-wrap:anywhere}
a.score-link{text-decoration:underline;text-underline-offset:.2em;text-decoration-color:var(--line)}
a.score-link:hover,a.score-link:focus-visible{text-decoration-color:currentColor}
@media(max-width:30rem){.waterfall>div{grid-template-columns:1fr auto}.waterfall>div>span:nth-child(2){grid-row:2;grid-column:1/-1}}
.scales caption{text-align:left;font-weight:600;padding-block:.5rem}
.scales td,.scales th{vertical-align:top}
.scales details{margin:0;padding:0;border:none}
.scales summary{padding:.3rem 0;font-weight:400}
.scales small{font-variant-numeric:tabular-nums;color:GrayText}
.scales details>div{padding:.3rem .8rem;background:var(--wash);overflow-wrap:anywhere}
.swatch{display:inline-block;width:1em;height:1em;border:1px solid var(--line);border-radius:.3em;vertical-align:middle;margin-right:.4em}
.heat{position:relative;display:table;max-width:100%;overflow:hidden}.heat img{display:block}.heat>span:not(.media-preview){position:absolute;box-shadow:inset 0 0 0 3px currentColor;background:color-mix(in srgb,currentColor 25%,transparent)}
.trial{border:1px solid var(--line);border-radius:.8rem;margin:.5rem 0;padding:0 1rem}
.delta{margin-left:auto;font-variant-numeric:tabular-nums}
.track{min-width:9rem;background:var(--wash);overflow:hidden;border-radius:.3rem}
.track i{display:block;min-width:2px;height:.7rem;border-radius:.3rem}
.frames{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(16rem,100%),1fr));gap:1rem}
.frames figure{margin:0}.visual canvas{max-width:100%}.visual output{display:block;margin:.7rem 0}
dialog{background:Canvas;color:CanvasText;border:1px solid var(--line);border-radius:1rem;width:min(34rem,85vw);box-shadow:0 1rem 5rem #0004}
dialog::backdrop{background:#0005}dialog input,dialog button{display:block;width:100%;text-align:left;padding:.75rem;overflow-wrap:anywhere}
dialog div{max-height:50vh;overflow:auto}dialog button{background:transparent;border:none}
.grip{position:absolute;right:0;top:0;bottom:0;width:6px;cursor:col-resize;touch-action:none}
.grip:hover{background:var(--link)}
th[aria-sort=ascending] button:after{content:' ↑'}th[aria-sort=descending] button:after{content:' ↓'}
thead button{padding:0;background:transparent;color:inherit;border:none;text-align:inherit;width:100%;font:inherit}
.icons{max-height:none;overflow:visible}
.icons table{table-layout:fixed;border-collapse:separate;border-spacing:0}
.icons :is(th,td){text-align:left;vertical-align:middle;padding:.6rem;overflow-wrap:anywhere}
.icons th:first-child{width:43%}.icons th:nth-child(3){width:12%}
.icons .badge{white-space:nowrap;margin:.12rem 0}
.icons thead th{top:var(--nav-height,3rem)}
.icons td:last-child{line-height:1.9}
.icons .asset-link img[src^="data:image/jpeg"]{width:60px;border-radius:.3rem}
[data-embedded] .report-nav>button{display:none}
.report-nav{align-items:center;font-size:.88rem;gap:.12rem}
.report-nav a{padding:.68rem .55rem}
.report-nav>a.active{color:var(--link);box-shadow:inset 0 -2px var(--link)}
.report-nav button{padding:.28rem .6rem;font-size:inherit}
@media(max-width:44rem){
 .icons :is(table,tbody,tr,td){display:block;width:auto}
 .icons thead{display:none}.icons tr{border-bottom:1px solid var(--line);padding:.65rem 0}
 .icons td{border:0;padding:.18rem 0}
 .icons td:not(:first-child){display:inline-block;margin-right:.65rem;font-size:.88rem}
}
@media print{.icons thead th{position:static}}
#categories{width:min(23rem,85vw);padding:.9rem}
#categories :is(header,footer,section>div){display:flex;align-items:center;justify-content:space-between;gap:.55rem}
#categories section{max-height:58vh;overflow:auto;margin:.5rem 0}
#categories label{display:flex;align-items:center;gap:.5rem;flex:1;padding:.55rem .15rem;cursor:pointer}
#categories input{width:1rem;height:1rem;margin:0;accent-color:var(--link)}
#categories button{width:auto;padding:.35rem .7rem;color:var(--link);font-size:.87rem}
#categories button:disabled{opacity:.45}
.share-card{max-width:31rem;border:1px solid var(--line);border-radius:12px;padding:1rem;overflow-wrap:anywhere}
.share-card img{width:100%;aspect-ratio:1.91;object-fit:cover;border-radius:6px}
.columns{font-size:.84rem;margin:.25rem 0}.columns label{display:inline-flex;align-items:center;gap:.3rem;margin-right:1rem}
#categories footer{justify-content:end}
#categories footer button,.filtered{background:var(--link);color:Canvas}
#categories section>div{border-top:1px solid var(--line)}
#categories section>div:hover{background:var(--wash)}
/* Keep exported printouts complete, even when a workspace view is inactive. */
[data-report-view][hidden]{display:none}
@media print{[data-report-view][hidden]{display:block}}
a.all-findings-link{display:inline-flex;align-items:center;gap:.45rem;white-space:nowrap;font-weight:650}
.overview-intro{display:flex;align-items:baseline;justify-content:space-between;gap:.65rem;flex-wrap:wrap}
.overview-intro h2{margin-bottom:0;font-size:1.55rem}
.overview-intro p{margin:.25rem 0 0}
.secondary-metrics{margin-top:1.5rem}
.scan-coverage{color:CanvasText;font-variant-numeric:tabular-nums}
.scan-alert{padding:.45rem .7rem;border-inline-start:3px solid var(--review);background:var(--wash);max-width:70ch}
.report-nav>a[aria-current=page]{color:var(--link);box-shadow:inset 0 -2px var(--link)}
.report-nav a{min-height:44px;display:inline-flex;align-items:center;box-sizing:border-box}
main>header{display:grid;grid-template-columns:minmax(0,1fr) auto;align-items:start;gap:.12rem 1rem;margin-bottom:.75rem}
main>header h1{grid-column:1/-1;margin-bottom:0;font-size:clamp(1.7rem,3vw,2.4rem);letter-spacing:-.045em}
main>header p{margin:.12rem 0}
main>header .scan-coverage,main>header .scan-alert{grid-column:1}
main>header .standalone-copy{grid-column:2;grid-row:2/4}
@media(max-width:38rem){main>header .standalone-copy{grid-column:1/-1;grid-row:auto}}
.priority{border-radius:0;background:transparent;border-block-start:1px solid var(--line);margin:0;padding:.85rem .3rem}
.priority:hover,.priority:focus-visible{background:var(--wash);text-decoration:none}
.change-summary{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));border-block:1px solid var(--line);margin:1rem 0}
.change-summary a{padding:.75rem .4rem;text-align:center;text-decoration:none}
.change-summary a:hover,.change-summary a:focus-visible{background:var(--wash)}
.change-summary strong{display:block;color:CanvasText;font-size:1.55rem;font-variant-numeric:tabular-nums}
.change-section{margin-block:1.4rem}
.change-section h3{margin-bottom:.35rem}
.change-list{list-style:none;padding-inline-start:0;margin:0}
.change-list li{border-block-start:1px solid var(--line);padding:.55rem .25rem;overflow-wrap:anywhere}
.change-list small{display:block;color:GrayText}
.change-list dl{display:grid;grid-template-columns:minmax(6rem,1fr) minmax(0,3fr);gap:.22rem .65rem;margin:.3rem 0 0}
.change-list dt{font-weight:550}
.change-list dd{margin:0}
.change-list del{color:var(--fail)}
.change-list ins{color:var(--pass);text-decoration:none}
@media(max-width:32rem){.change-list dl{grid-template-columns:minmax(0,1fr)}}
</style>
<main><header><h1>Site Audit</h1><p><code>)HTML"
        << escape(report.target) << "</code></p><p class=scan-coverage>"
        << report.discovered;
    const auto has_issue = [&](std::string_view code) {
        return std::ranges::any_of(report.findings, [&](const auto& issue) { return issue.code == code; });
    };
    const bool browser_failed = has_issue("browser.unavailable") || has_issue("browser.scan_failed");
    out << " discovered · " << report.pages.size() << " HTTP-tested · "
        << report.browsers.size() << " browser-tested";
    if (browser_failed) out << (report.browsers.empty() ? " · Browser checks failed" : " · Browser checks partly failed");
    else if (report.browsers.empty()) out << (report.profile.get("browser", false).asBool()
        ? " · No browser results" : " · Browser checks not run");
    out << "</p>";
    if (!report.complete || has_issue("audit.page_budget") || has_issue("audit.changed_only")) {
        out << "<p class=scan-alert>";
        if (has_issue("audit.page_budget")) out << "HTTP checks sampled up to " << report.page_limit << " URLs. ";
        if (has_issue("audit.changed_only")) out << "Only changed routes were checked. ";
        if (has_issue("audit.sitemap_budget") || has_issue("audit.entry_budget")) out << "Sitemap discovery reached its limit. ";
        if (browser_failed) out << "Test the selected browser in Settings before retrying. ";
        else if (!report.complete) out << "Some checks did not cover the full site.";
        out << "</p>";
    }
    out << "<p class=standalone-copy" << (report.findings.empty()?" hidden":"") << R"HTML(><button id=copy-agent type=button><svg aria-hidden=true width=16 height=16 viewBox="0 0 24 24"
fill=none stroke=currentColor stroke-width=2><rect x=8 y=8 width=12 height=13 rx=2></rect>
<path d="M16 5V4a2 2 0 0 0-2-2H5a2 2 0 0 0-2 2v10a2 2 0 0 0 2 2h1"></path></svg>
Copy findings for AI</button> <span id=copy-status role=status></span></p><textarea id=agent-findings hidden readonly
aria-label="Findings for an agent">)HTML" << escape(agent_findings(report)) << R"HTML(</textarea>
<script nonce=")HTML" << nonce << R"HTML(">
document.addEventListener('DOMContentLoaded', () => {
    if (window.chrome?.webview || window.webkit?.messageHandlers?.categoryPrefs)
        document.documentElement.dataset.embedded = 'true';
    for (const chip of document.querySelectorAll('.swatch')) {
        const color = chip.nextElementSibling.textContent;
        if (/^(?:#[a-f0-9]{3,8}|[a-z]+|(?:rgb|hsl)a?\([0-9.,% /]+\))$/i.test(color) && CSS.supports('color', color)) {
            chip.style.backgroundColor = color;
            chip.hidden = false;
        }
    }
    const nav = document.querySelector('.report-nav');
    const panes = [...document.querySelectorAll('main > [data-report-view]')];
    const links = [...nav.querySelectorAll('a[data-view]')];
    let active;
    const positions = new Map(), hashes = new Map();
    const viewForHash = hash => {
        const id = hash.slice(1);
        return document.getElementById(id)?.closest('[data-report-view]')?.dataset.reportView ||
          (/^finding-\d+$/.test(id) || id.includes('=') ? 'findings' : !id ? 'overview' : '');
    };
    const jump = top => window.scrollTo({top, behavior:'instant'});
    const show = (view, restore = false, previousHash = location.hash) => {
        if (!panes.some(pane => pane.dataset.reportView === view) || view === active) return;
        if (active) {
            positions.set(active, window.scrollY);
            if (viewForHash(previousHash) === active) hashes.set(active, previousHash);
        }
        active = view;
        for (const pane of panes) pane.hidden = pane.dataset.reportView !== view;
        for (const link of links) {
            if (link.dataset.view === view) link.setAttribute('aria-current','page');
            else link.removeAttribute('aria-current');
        }
        document.dispatchEvent(new CustomEvent('audit:view-changed',{detail:{view}}));
        if (restore) jump(positions.get(view) ?? 0);
    };
    window.auditShowView = show;
    window.auditSwitchView = (view, fallbackHash) => {
        if (view === active) return;
        const hash = hashes.get(view) ?? fallbackHash;
        show(view, true);
        try { history.replaceState({auditPane:view}, '', hash || location.pathname); }catch{}
    };
    const route = event => {
        const id = location.hash.slice(1);
        const target = document.getElementById(id);
        const pane = target?.closest('[data-report-view]');
        const saved = history.state?.auditPane;
        const view = saved || viewForHash(location.hash) || active || 'overview';
        const from = active;
        show(view, !!saved, event?.oldURL ? new URL(event.oldURL).hash : location.hash);
        if (saved && from) return;
        if (id === 'controls' || id === 'metrics') document.getElementById('metrics')?.setAttribute('open','');
        if (target && panes.some(p => p === pane) && view !== from && target !== pane)
            requestAnimationFrame(() => { if (active === view) target.scrollIntoView({block:'start'}); });
        else if (view !== from && (target === pane || !id)) jump(0);
    };
    nav.addEventListener('click', event => {
        const link = event.target.closest('a[data-view]');
        if (!link || event.button || event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) return;
        event.preventDefault();
        const view = link.dataset.view;
        if (view === active) return;
        const hash = hashes.get(view) ?? link.hash;
        const returning = positions.has(view);
        show(view, true);
        try { history.pushState({auditPane:view}, '', hash || location.pathname); }catch{}
        if (!returning) {
            const heading = document.getElementById(link.hash.slice(1));
            if (heading) {
                heading.tabIndex = -1;
                heading.focus({preventScroll:true});
            }
        }
    });
    new ResizeObserver(() => document.documentElement.style.setProperty('--nav-height',nav.offsetHeight+'px')).observe(nav);
    window.addEventListener('hashchange', route);
    route();
});
document.addEventListener('DOMContentLoaded', () => {
    const panel = document.createElement('div');
    panel.className = 'asset-popover';
    panel.hidden = true;
    panel.setAttribute('aria-hidden', 'true');
    const image = document.createElement('img');
    image.alt = '';
    panel.append(image);
    document.body.append(panel);
    const nativePreview=window.webkit?.messageHandlers?.previewImage;
    const dialog=document.createElement('dialog');
    dialog.className='image-preview';
    dialog.setAttribute('aria-label','Image preview');
    const close=document.createElement('button'), picture=document.createElement('img');
    close.type='button';close.textContent='Close preview';
    close.addEventListener('click',()=>dialog.close());
    dialog.append(close,picture);
    document.body.append(dialog);
    dialog.addEventListener('close',()=>picture.removeAttribute('src'));
    let current;
    function hide() {
        panel.hidden = true;
        current = null;
        image.removeAttribute('src');
    }
    function show(item,thumb) {
        if (thumb.hidden || current === item || dialog.open) return;
        current = item;
        image.src = thumb.src;
        panel.hidden = false;
        const rect = item.getBoundingClientRect();
        const width = panel.offsetWidth, height = panel.offsetHeight;
        const x = Math.min(innerWidth - width - 12, Math.max(12, rect.left));
        const y = rect.bottom + height + 12 <= innerHeight ? rect.bottom + 8 : rect.top - height - 8;
        panel.style.left = x + 'px';
        panel.style.top = Math.max(8, y) + 'px';
    }
    for (const thumb of document.querySelectorAll('main img[src^="data:image/"]')) {
        if(!/^data:image\/(?:png|webp|jpeg|gif|x-icon);base64,/.test(thumb.src))continue;
        const item=document.createElement('span');
        item.className='media-preview';
        thumb.before(item);
        item.append(thumb);
        const zoom=document.createElement('button');
        zoom.className='media-zoom';zoom.type='button';
        const title=thumb.alt?'Preview '+thumb.alt:'Preview image';
        zoom.title=title;zoom.setAttribute('aria-label',title);
        const icon=document.createElementNS('http://www.w3.org/2000/svg','svg');
        icon.setAttribute('viewBox','0 0 24 24');icon.setAttribute('aria-hidden','true');
        const path=document.createElementNS(icon.namespaceURI,'path');
        path.setAttribute('d','M8 3H3v5m13-5h5v5M3 16v5h5m8 0h5v-5');
        icon.append(path);zoom.append(icon);item.append(zoom);
        const hoverTarget=thumb.closest('.asset-link')??item;
        const unavailable=()=>{
            item.hidden=true;
            if(current===hoverTarget)hide();
        };
        thumb.addEventListener('error',unavailable);
        if(thumb.complete&&!thumb.naturalWidth)unavailable();
        hoverTarget.addEventListener('pointerenter',event=>{if(event.pointerType!=='touch')show(hoverTarget,thumb)});
        hoverTarget.addEventListener('pointerleave',()=>{if(current===hoverTarget)hide()});
        hoverTarget.addEventListener('focusin',()=>show(hoverTarget,thumb));
        hoverTarget.addEventListener('focusout',event=>{
            if(current===hoverTarget&&!hoverTarget.contains(event.relatedTarget))hide()
        });
        const open=event=>{
            if(!event.isTrusted||item.hidden)return;
            event.preventDefault();event.stopPropagation();hide();
            if(nativePreview&&thumb.src.length<=250000){nativePreview.postMessage(thumb.src);return}
            picture.alt=thumb.alt;picture.src=thumb.src;
            if(!dialog.open)dialog.showModal();
        };
        thumb.addEventListener('click',open);
        zoom.addEventListener('click',open);
    }
    document.addEventListener('keydown', event => { if (event.key === 'Escape') hide(); });
    document.addEventListener('scroll', () => { if (current) hide(); }, true);
    window.addEventListener('resize', hide);
});
function showControls() {
    const score=document.getElementById(location.hash.slice(1));
    if(score?.tagName==='DETAILS'&&score.id.includes('-score-'))score.open=true;
    const panel = document.getElementById('controls');
    if (panel && location.hash === '#controls') panel.open = true;
}
window.addEventListener('hashchange', showControls);
document.addEventListener('DOMContentLoaded', () => {
    showControls();
    const matrix = document.getElementById('matrix');
    if (!matrix) return;
    const body = matrix.tBodies[0];
    const buttons = matrix.querySelectorAll('[data-sort]');
    for (const button of buttons) button.addEventListener('click', () => {
        const th = button.parentElement;
        const col = th.cellIndex;
        const descending = th.hasAttribute('aria-sort') ? th.getAttribute('aria-sort') === 'ascending' : th === th.parentElement.lastElementChild;
        for (const other of buttons) other.parentElement.removeAttribute('aria-sort');
        th.setAttribute('aria-sort', descending ? 'descending' : 'ascending');
        const value = row => Number(row.cells[col].dataset.value);
        const sorted = [...body.rows].sort((a,b) => {
            const x = value(a), y = value(b);
            if (x < 0 || y < 0) return (x < 0) - (y < 0);
            return descending ? y - x : x - y;
        });
        const fragment = document.createDocumentFragment();
        for (const row of sorted) fragment.append(row);
        body.append(fragment);
    });
    buttons[0].click();
});
document.getElementById('copy-agent').addEventListener('click', async () => {
    const data = document.getElementById('agent-findings');
    const status = document.getElementById('copy-status');
    try {
        await navigator.clipboard.writeText(data.value);
        status.textContent = 'Copied';
    } catch {
        data.hidden = false;
        data.style.width = '100%';
        data.rows = 8;
        data.select();
        if (document.execCommand('copy')) {
            data.hidden = true;
            status.textContent = 'Copied';
        } else status.textContent = 'Press your copy shortcut to copy the selected findings.';
    }
});
)HTML";
    // Keep individual literals below the native MSVC size limit.
    out << R"HTML(document.addEventListener('DOMContentLoaded',()=>{
 const nav=document.querySelector('.report-nav');
 const jump=document.createElement('dialog');
 jump.innerHTML='<input type=search aria-label="Search report" placeholder="Find a page, check or resource"><div></div>';
 document.body.append(jump);
 const query=jump.firstElementChild, results=jump.lastElementChild;
 const reveal=el=>{
   if (el.closest('[data-report-view]')) window.auditShowView?.(el.closest('[data-report-view]').dataset.reportView);
   for(let p=el;p;p=p.parentElement)if(p.tagName==='DETAILS')p.open=true;
   el.scrollIntoView({block:'center'});
   el.tabIndex=-1;el.focus({preventScroll:true});
 };
 window.auditJump=()=>{
   if(!jump.open)jump.showModal();
   query.value='';query.oninput();query.focus();
 };
 query.oninput=()=>{
   results.replaceChildren();
   const q=query.value.toLowerCase().trim();
   if(q)for(const url of window.auditPageMatches?.(q)||[]){
     const button=document.createElement('button');button.textContent=url;
     button.onclick=()=>{jump.close();window.auditOpenPage(url,document.querySelector('.report-nav button:last-child'))};
     results.append(button);
   }
   for(const el of document.querySelectorAll(q?'h2,h3,summary,tbody tr,.finding-meta dd':'h2,h3')){
     if(results.childElementCount>=40)break;
     if(el.closest('#findings'))continue;
     const label=el.textContent.replace(/\s+/g,' ').trim();
     if(!label.toLowerCase().includes(q)||el.closest('[hidden]:not([data-report-view])'))continue;
     const button=document.createElement('button');
     button.textContent=label.slice(0,160);
     button.onclick=()=>{jump.close();reveal(el)};
     results.append(button);
     if(results.childElementCount===40)break;
   }
   if(q)for(const row of window.auditFindingMatches?.(q,40-results.childElementCount)||[]){
     const button=document.createElement('button');button.textContent=row[1];
     button.onclick=()=>{jump.close();window.auditOpenFinding(row[0])};results.append(button);
   }
   if(!results.childElementCount)results.textContent='No matches in this report';
 };
 query.onkeydown=e=>{if(e.key==='Enter')results.firstElementChild?.click()};
 document.addEventListener('keydown',e=>{if((e.metaKey||e.ctrlKey)&&e.key.toLowerCase()==='k'){e.preventDefault();window.auditJump()}});
 if(nav&&!document.documentElement.dataset.embedded){
   const b=document.createElement('button');b.textContent='Find';b.onclick=window.auditJump;nav.append(b);
 }
 for(const panel of document.querySelectorAll('.visual'))panel.addEventListener('toggle',async()=>{
   if(!panel.open||panel.dataset.rendered)return;
   const images=[...panel.querySelectorAll('img')],canvas=panel.querySelector('canvas'),out=panel.querySelector('output');
   try{
     if(images.length!==2)throw Error();
     for(const img of images)img.loading='eager';
     await Promise.all(images.map(i=>i.decode()));
     const [a,b]=images;
     if(a.naturalWidth!==b.naturalWidth||a.naturalHeight!==b.naturalHeight)throw Error();
     const w=canvas.width=Math.min(a.naturalWidth,960),h=canvas.height=Math.min(1080,Math.round(a.naturalHeight*w/a.naturalWidth));
     const ctx=canvas.getContext('2d',{willReadFrequently:true});
     const read=i=>{
       ctx.drawImage(i,0,0,w,h);
       for(const region of panel.dataset.mask.trim().split(' ')){
         if(!region)continue;
         const [x,y,width,height]=region.split(',').map(Number);
         ctx.clearRect(x*w,y*h,width*w,height*h);
       }
       return ctx.getImageData(0,0,w,h);
     };
     const x=read(a).data,y=read(b),z=y.data;
     let count=0;
     for(let i=0;i<z.length;i+=4){
       if(Math.max(Math.abs(x[i]-z[i]),Math.abs(x[i+1]-z[i+1]),Math.abs(x[i+2]-z[i+2]))>40){
         z[i]=255;z[i+1]=60;z[i+2]=100;count++;
       }else z[i+3]=80;
     }
     ctx.putImageData(y,0,0);canvas.hidden=!count;
     out.textContent=count?(100*count/(w*h)).toFixed(2)+'% of sampled pixels changed. Motion and dynamic content can also cause differences.':'No visible differences above the threshold.';
     if(panel.dataset.mask.trim())out.textContent+=' Excludes marked content, dates and timers.';
     panel.dataset.rendered=1;
   }catch{out.textContent='Pixel comparison unavailable.'}
 });
 for(const table of document.querySelectorAll('table:not(#matrix)')){
   const columns=table.tHead?.rows[0]?.cells;
   if(columns?.length>=4 && table.tBodies[0]?.rows.length>=3 &&
      !table.closest('.icons') && !table.querySelector('[colspan],[rowspan]')){
     const menu=document.createElement('details');
     menu.className='columns';
     const title=document.createElement('summary');title.textContent='Columns';menu.append(title);
     for(const th of [...columns].slice(1)){
       const label=document.createElement('label'), box=document.createElement('input');
       box.type='checkbox';box.checked=true;
       label.append(box,document.createTextNode(th.textContent));menu.append(label);
       box.onchange=()=>{for(const r of table.rows)if(r.cells[th.cellIndex])r.cells[th.cellIndex].hidden=!box.checked};
     }
     table.before(menu);
   }
   const body=table.tBodies[0];
   if(!body||body.rows.length<2||!table.tHead)continue;
   for(const th of table.tHead.rows[0].cells){
     if(th.children.length)continue;
     const button=document.createElement('button');
     button.textContent=th.textContent;th.replaceChildren(button);
     button.onclick=()=>{
       const asc=th.getAttribute('aria-sort')!=='ascending';
       for(const other of table.tHead.rows[0].cells)other.removeAttribute('aria-sort');
       th.setAttribute('aria-sort',asc?'ascending':'descending');
       const val=r=>r.cells[th.cellIndex]?.textContent.trim()||'';
       const collator=new Intl.Collator(undefined,{numeric:true});
       const numeric=text=>{
         const m=/^([+-]?\d+(?:\.\d+)?)\s*(ms|s|B|KB|MB|GB|KiB|MiB|GiB|%|days?)?$/i.exec(text);
         if(!m)return NaN;
         return Number(m[1])*({s:1000,kb:1000,mb:1e6,gb:1e9,kib:1024,mib:1048576,gib:1073741824,day:86400000,days:86400000}[m[2]?.toLowerCase()]||1);
       };
       const sorted=[...body.rows].map(row=>({row,label:val(row),number:numeric(val(row))}));
       sorted.sort((a,b)=>(asc?1:-1)*(Number.isFinite(a.number)&&Number.isFinite(b.number)?a.number-b.number:collator.compare(a.label,b.label)));
       const rows=document.createDocumentFragment();
       for(const item of sorted)rows.append(item.row);
       body.append(rows);
     };
     if(table.closest('.icons'))continue;
     const grip=document.createElement('span');grip.className='grip';th.append(grip);
     grip.onpointerdown=e=>{
       grip.setPointerCapture(e.pointerId);
       const width=th.offsetWidth;
       grip.onpointermove=m=>th.style.minWidth=Math.max(60,width+m.clientX-e.clientX)+'px';
       grip.onlostpointercapture=()=>grip.onpointermove=null;
     };
   }
 }

});
</script>)HTML";
    out << "</header><nav class=report-nav aria-label='Audit workspace'>"
           "<a data-view=overview href='#overview'>Overview</a>";
    out << "<a data-view=findings href='#all-findings'>Findings</a>";
    out << "<a data-view=pages href='#pages-workspace'>Pages</a>";
    if (!report.baseline.isNull()) out << "<a data-view=changes href='#comparison'>Changes</a>";
    out << "</nav><section id=overview data-report-view=overview aria-labelledby=review-first>";
    if (report.profile["retest"].isString()) {
        const auto status=report.diagnostics["retest_status"].asString();
        out<<"<p>Retest "<<badge(report.profile["retest"].asString())
            <<badge(status=="passed"?"Verified fixed":status=="reproduced"?"Still present":"Inconclusive");
        const auto requested=report.diagnostics["retest_requested"].asUInt();
        if (requested) out<<badge(std::to_string(report.diagnostics["retest_observed"].asUInt())+
            " of "+std::to_string(requested)+" URLs verified");
        out<<"</p>";
        if (requested) {
            out<<"<details><summary>Retest evidence</summary>";
            for (const auto& page:report.pages) {
                out<<"<p>";
                report_url(out,page["url"].asString(),origin);
                out<<"</p>";
                readable_evidence(out,page,origin);
            }
            for (const auto& page:report.browsers) {
                out<<"<p>";
                report_url(out,page["requested_url"].asString(),origin);
                out<<" "<<badge(page["retest_observed"].asBool()?"Observed":"Unverified")<<"</p>";
                if (page["retest_evidence"].isObject()) readable_evidence(out,page["retest_evidence"],origin);
            }
            out<<"</details>";
        }
    }
    const auto groups = group_findings(report);
    // Only older cache records need to recover guidance from the finding.
    using AssetKey = std::pair<std::string_view, std::string_view>;
    std::map<AssetKey, const Finding*> legacy_guidance;
    if (report.diagnostics["deployment"].isString()) {
        out<<"<p>Deployment ";
        if (report.baseline["previous_deployment"].isString()) out<<badge(report.baseline["previous_deployment"].asString())<<" → ";
        out<<badge(report.diagnostics["deployment"].asString())<<"</p>";
    }
    audit_overview(out, report, groups, origin);
    std::map<string,std::map<string,std::pair<size_t,unsigned>>> causes;
    for (const auto& group:groups) {
        if (!report.baseline.isNull() && !group.regression) continue;
        const auto& issue=report.findings[group.first];
        auto& row=causes[diagnose(issue).cause][issue.code];
        if (!row.second) row.first=group.first;
        row.second+=group.urls.size();
    }
    if (causes.size()>1 || (!causes.empty() && causes.begin()->second.size()>1)) {
        out<<"<details id=causes><summary>Likely causes"<<badge(std::to_string(causes.size()))<<"</summary>";
        for (const auto& [name,rules]:causes) {
            out<<"<h3>"<<escape(name)<<"</h3>";
            for (const auto& [code,row]:rules)
                out<<"<p><a href='#finding-"<<row.first<<"'>"<<escape(finding_heading(report.findings[row.first]))<<"</a>"
                   <<badge(std::to_string(row.second)+(row.second==1?" occurrence":" occurrences"))<<"</p>";
        }
        out<<"</details>";
    }
    const auto& psi = report.diagnostics["pagespeed"];
    if (psi.isObject()) {
        std::set<string> notices;
        if (psi["notice"].isString()) notices.insert(psi["notice"].asString());
        for (const auto& row : psi["observations"]) {
            if (row["reason"] == "PageSpeed returned HTTP 429.")
                notices.insert("Google limited PageSpeed requests. Retry later or check your PageSpeed Insights API quota.");
        }
        for (const auto& notice : notices)
            out << "<p class=service-note>" << escape(notice) << "</p>";
        for (const auto& row : psi["observations"]) {
            if (row["reason"] == "PageSpeed returned HTTP 429.") continue;
            auto detail = row;
            for (const auto* key : {"strategy", "url", "status"}) detail.removeMember(key);
            if (detail.empty()) continue;
            out << "<details><summary>PageSpeed " << badge(row["strategy"].asString()) << " "
                << escape(visible_address(row["url"].asString(), origin)) << badge(row["status"].asString()) << "</summary>";
            readable_evidence(out, detail, origin);
            out << "</details>";
        }
    }
    if (report.findings.empty() && report.baseline.isNull())
        out << (report.complete ? "<p role=status>No findings.</p>" : "<p role=status>No findings in completed checks.</p>");
    out << "</section>";
    if (!report.baseline.isNull()) {
        out << "<section id=comparison data-report-view=changes aria-labelledby=changes>";
        const auto& baseline = report.baseline;
        const bool comparable = baseline["comparable_scope"].asBool();
        const auto& delta = baseline["inventory"];
        const auto& fields = baseline["page_changes"];
        const auto scan = baseline["scan_number"].asUInt();
        out << "<h2 id=changes>Changes</h2><p class=muted>";
        if (baseline["previous_deployment"].isString()) {
            out << "Compared with " << escape(baseline["previous_deployment"].asString());
        } else if (comparable && scan > 1) out << "Compared with scan " << scan-1;
        else out << "Compared with the selected baseline";
        if (report.diagnostics["deployment"].isString())
            out << " · Current: " << escape(report.diagnostics["deployment"].asString());
        out << "</p>";
        if (!baseline["fixed_eligible"].asBool())
            out << "<p class=scan-alert>Comparison limited by coverage or different scan settings. Unverified findings are not counted as fixed.</p>";
        const auto count = [&](bool regression) {
            return std::ranges::count_if(groups,[&](const auto& g) { return g.regression == regression; });
        };
        const auto current_count = count(true);
        out << "<div class=change-summary><a href='#delta-current'><strong>" << current_count
            << "</strong>" << (comparable ? "New or worse" : "Current findings") << "</a>"
               "<a href='#delta-fixed'><strong>" << baseline["fixed"].size() << "</strong>Fixed</a>"
               "<a href='#delta-unverified'><strong>" << baseline["unverified"].size() << "</strong>Not rechecked</a></div>";
        out << "<section id=delta-current class=change-section><h3>"
            << (comparable ? "New and worsened findings" : "Current findings") << "</h3>";
        if (!current_count) out << "<p>No new or worsened findings.</p>";
        else {
            out << "<ul class=change-list>";
            for (const auto& group : groups) {
                if (!group.regression) continue;
                const auto& issue = report.findings[group.first];
                out << "<li><a href='#finding-" << group.first << "'>" << escape(finding_heading(issue)) << "</a>"
                    << badge(string(severity_label(issue.severity)));
                if (group.urls.size() > 1) out << "<small>" << group.urls.size() << " URLs</small>";
                else if (!group.urls.empty()) out << "<small>" << escape(visible_address(group.urls.begin()->first,origin)) << "</small>";
                out << "</li>";
            }
            out << "</ul>";
        }
        out << "</section>";
        for (const auto* state : {"fixed", "unverified"}) {
            const bool fixed = std::string_view(state) == "fixed";
            out << "<section id=delta-" << state << " class=change-section><h3>"
                << (fixed ? "Fixed" : "Not rechecked") << "</h3>";
            if (baseline[state].empty()) out << "<p class=muted>"
                << (fixed ? "No verified fixes." : "No prior findings left unverified.") << "</p>";
            else {
                if (!fixed) out << "<p class=muted>The current scan did not collect enough comparable evidence to verify these.</p>";
                out << "<ul class=change-list>";
                for (const auto& entry : baseline[state]) {
                    out << "<li><code>" << escape(entry["code"].asString()) << "</code>"
                        << "<small>" << escape(visible_address(entry["url"].asString(),origin)) << "</small></li>";
                }
                out << "</ul>";
            }
            out << "</section>";
        }
        if (fields.isObject() && !fields.empty()) {
            out << "<section class=change-section id=delta-pages><h3>Page changes</h3>"
                   "<ul class=change-list>";
            size_t shown = 0;
            const auto render_value = [](const Value& value) {
                if (value.isNull()) return string("Not captured");
                if (value.isBool()) return string(value.asBool() ? "Yes" : "No");
                if (value.isArray() || value.isObject()) {
                    Json::StreamWriterBuilder writer;
                    writer["indentation"] = "";
                    return Json::writeString(writer,value);
                }
                return value.asString();
            };
            for (auto page = fields.begin(); page != fields.end() && shown < 40; ++page, ++shown) {
                out << "<li><strong>" << escape(visible_address(page.name(),origin)) << "</strong><dl>";
                for (auto field = page->begin(); field != page->end(); ++field) {
                    auto name = field.name();
                    std::replace(name.begin(),name.end(),'_',' ');
                    if (name == "main content fingerprint") name = "Main text";
                    out << "<dt>" << escape(name) << "</dt><dd>";
                    if ((*field)["changed"].asBool()) out << "Changed";
                    else {
                        const auto render = [&](const Value& value) {
                            auto text = render_value(value);
                            if (text.starts_with(origin) && !origin.empty()) text = visible_address(text,origin);
                            return escape(text);
                        };
                        out << "<del>" << render((*field)["before"]) << "</del> <span aria-label='changed to'>→</span> <ins>"
                            << render((*field)["after"]) << "</ins>";
                    }
                    out << "</dd>";
                }
                out << "</dl></li>";
            }
            out << "</ul>";
            if (fields.size()>shown) out << "<p><a href='#site-explorer'>Inspect all " << fields.size()
                << " changed pages in Site Explorer</a></p>";
            out << "</section>";
        }
        if (count(false)) {
            out << "<details class=change-section><summary>Recurring findings" << badge(std::to_string(count(false))) << "</summary>"
                   "<ul class=change-list>";
            for (const auto& group : groups) {
                if (group.regression) continue;
                out << "<li><a href='#finding-" << group.first << "'>"
                    << escape(finding_heading(report.findings[group.first])) << "</a></li>";
            }
            out << "</ul></details>";
        }
        if (delta.isObject() && (!delta["added"].empty() || !delta["absent"].empty() || delta["date_changes"].asUInt())) {
            out << "<details class=change-section><summary>Sitemap URL changes</summary><p><span class=badge>" << delta["added"].size()
                << " added</span> <span class=badge>" << delta["absent"].size() << " absent from current inventory</span> <span class=badge>"
                << delta["date_changes"].asUInt() << " changed dates</span></p><ul>";
            for (const auto* status : {"added", "absent"}) for (const auto& row : delta[status])
                out << "<li>" << status << " <code>" << escape(visible_address(row["url"].asString(),origin)) << "</code></li>";
            out << "</ul></details>";
        }
        out << "</section>";
    }
    std::set<string> enhancements;
    for (const auto& page : report.browsers) {
        const auto& deep = page["deep"]["observations"];
        const auto& front = page["frontend"].isObject() ? page["frontend"] : deep["frontend"];
        if (!front["repeated_adjacent_selectors"].empty())
            enhancements.insert("Review repeated selectors with different declarations for intentional cascade overrides.");
        const auto& detail=page["performance_detail"];
        if (!detail["near_spacing"].empty()) enhancements.insert("Compare one-pixel spacing differences before consolidating shared spacing variables.");
        if (!detail["near_colors"].empty()) enhancements.insert("Review similar colors in Page details. Reuse a color variable where the shades represent the same state.");
        if (!detail["images"].empty()) enhancements.insert("Use the display dimensions in Image sizing estimates to choose smaller responsive sources.");
    }
    const auto& setup = report.diagnostics["site_setup"];
    for (const auto& enhancement : setup["enhancements"]) if (enhancement.isString())
        enhancements.insert(enhancement.asString());
    auto highlights = [&](const char* heading, const std::set<string>& items) {
        if (items.empty()) return;
        out << "<details><summary>" << heading << badge(std::to_string(items.size())) << "</summary><ul>";
        for (const auto& item : items) out << "<li>" << escape(item) << "</li>";
        out << "</ul></details>";
    };
    highlights("Enhancements to consider", enhancements);
    // Link a shared resource to each page where the browser actually observed it.
    std::map<string, std::set<size_t>> by_page, changed_by_page;
    std::set<string> measured_urls;
    for (const auto& page : report.pages)
        if (page["url"].isString()) measured_urls.insert(page["url"].asString());
    for (const auto& page : report.diagnostics["crawl_pages"])
        if (page["url"].isString()) measured_urls.insert(page["url"].asString());
    for (const auto& page : report.browsers)
        if (page["requested_url"].isString()) measured_urls.insert(page["requested_url"].asString());
    for (const auto& group : groups) {
        for (const auto& [url, statuses] : group.urls) {
            if (!measured_urls.contains(url)) continue;
            by_page[url].insert(group.first);
            if (statuses.contains("new") || statuses.contains("escalated")) changed_by_page[url].insert(group.first);
        }
        const auto& evidence = report.findings[group.first].evidence;
        if (evidence.isObject() && evidence["observed_on"].isArray())
            for (const auto& url : evidence["observed_on"])
                if (url.isString() && measured_urls.contains(url.asString())) {
                    by_page[url.asString()].insert(group.first);
                    if (group.regression) changed_by_page[url.asString()].insert(group.first);
                }
    }
    struct MeasuredPage {
        unsigned index;
        string url;
        std::array<int, 4> scores;
    };
    auto grade = [](const Value& score) {
        return score.isNumeric() && score.asDouble() >= 0 && score.asDouble() <= 100 ? score.asInt() : -1;
    };
    struct Download {
        Json::UInt64 total = 0, peak = 0;
        unsigned samples = 0;
        string type;
    };
    std::map<string, Download> downloads;
    std::map<string, std::vector<std::pair<string, size_t>>> actions;
    for (const auto& group : groups) {
        const auto& finding = report.findings[group.first];
        if (!finding.code.starts_with("performance.asset_")) continue;
        for (const auto& [address, statuses] : group.urls)
            actions[address].emplace_back(finding.code.substr(18), group.first);
    }
    out << "<section id=pages-workspace data-report-view=pages aria-label=Pages>";
    const auto explorer_urls = write_page_explorer(out, report, origin, nonce, !report.browsers.empty());
    const bool show_pages = !explorer_urls.empty() || !report.browsers.empty();
    std::vector<MeasuredPage> ordered;
    unsigned browser_index = 0;
    for (const auto& page : report.browsers) {
        ++browser_index;
        const auto& quality = page["quality"];
        if (!quality.isObject()) continue;
        if (quality["cache"]["assets"].isArray()) for (const auto& asset : quality["cache"]["assets"]) {
            if (!asset.isObject() || !asset["url"].isString() || !asset["cold_transfer_bytes"].isUInt64()) continue;
            const auto bytes = asset["cold_transfer_bytes"].asUInt64();
            if (!bytes) continue;
            auto& download = downloads[asset["url"].asString()];
            download.total += bytes;
            download.peak = std::max(download.peak, bytes);
            ++download.samples;
            if (asset["type"].isString()) download.type = asset["type"].asString();
        }
        const auto& front = page["frontend"].isObject() ? page["frontend"] : page["deep"]["observations"]["frontend"];
        ordered.push_back({browser_index, page["requested_url"].asString(),
            {grade(quality["lab"]["score"]), grade(quality["cache"]["score"]),
             grade(quality["accessibility"]["score"]), grade(front["visual_style"]["score"])}});
    }
    std::map<string, unsigned> page_ids;
    for (const auto& page : ordered)
        if (by_page.contains(page.url)) page_ids.try_emplace(page.url, page.index);
    unsigned next_page_id = browser_index;
    for (const auto& [page, ids] : by_page)
        if (!page_ids.contains(page)) page_ids.emplace(page, ++next_page_id);
    auto page_button = [&](const string& url) {
        auto found = by_page.find(url);
        if (found == by_page.end()) return;
        const auto count = found->second.size();
        out << "<button type=button data-page=" << page_ids.at(url) << ">" << count
            << (count == 1 ? " issue" : " issues") << "</button>";
    };
    if (ordered.size() > 1) {
        out << "<section id=pages><h3>Browser scores</h3><div class=table-scroll><table id=matrix><thead><tr>"
               "<th scope=col>Page</th>";
        for (const auto* label : {"Performance", "Caching", "Accessibility", "Visual style", "Issues"})
            out << "<th scope=col><button type=button data-sort>" << label << "</button></th>";
        out << "</tr></thead><tbody>";
        for (const auto& page : ordered) {
            out << "<tr><td><a href='#page-" << page.index << "'><code>"
                << escape(visible_address(page.url, origin)) << "</code></a></td>";
            for (const auto score : page.scores) {
                out << "<td data-value=" << score << ">";
                if (score < 0) out << "<span aria-label='Not measured'>—</span>";
                else out << "<strong style='color:var(--" << (score >= 90 ? "pass" : score >= 50 ? "review" : "fail")
                         << ")'>" << score << "</strong>";
                out << "</td>";
            }
            const auto found = by_page.find(page.url);
            out << "<td data-value=" << (found == by_page.end() ? 0 : found->second.size()) << ">";
            if (found == by_page.end()) out << "0";
            else page_button(page.url);
            out << "</td></tr>";
        }
        out << "</tbody></table></div></section>";
    }
    if (!downloads.empty()) {
        std::vector<decltype(downloads)::const_iterator> ranked;
        for (auto it = downloads.begin(); it != downloads.end(); ++it) ranked.push_back(it);
        std::stable_sort(ranked.begin(), ranked.end(), [](auto a, auto b) { return a->second.total > b->second.total; });
        out << "<section id=downloads><h2>Largest downloads</h2>"
               "<p class=muted>Top 10 static assets plus flagged downloads, ranked by transfer across cold page loads.</p>"
               "<div class=table-scroll><table><thead><tr><th>Resource</th><th>Total</th><th>Peak per load</th>"
               "<th>Loads</th><th>Review</th></tr></thead><tbody>";
        const std::map<string, string> labels{{"lazy_lcp", "Lazy LCP"}, {"repeated", "Repeat requests"},
            {"coverage","Unused code"},{"compression", "Compression"}, {"blocking", "Render blocking"}, {"oversized", "Image size"}};
        unsigned shown = 0;
        for (const auto it : ranked) {
            const auto& [address, row] = *it;
            if (++shown > 10 && !actions.contains(address)) continue;
            out << "<tr><td>";
            report_url(out, address, origin);
            out << badge(row.type) << "</td><td>" << transfer_size(row.total) << "</td><td>" << transfer_size(row.peak)
                << "</td><td>" << row.samples << "</td><td>";
            if (auto match = actions.find(address); match != actions.end())
                for (const auto& [rule, id] : match->second)
                    out << "<a class=badge href='#finding-" << id << "'>" << (labels.contains(rule) ? labels.at(rule) : "Details") << "</a> ";
            out << "</td></tr>";
        }
        out << "</tbody></table></div></section>";
    }
    struct HitRate { unsigned hits=0,misses=0,unknown=0;string vary,age;bool query=false; };
    std::map<string,HitRate> paths;
    for (const auto& page:report.browsers) if (page["cdn"].isObject()) for (const auto& address:page["cdn"].getMemberNames()) {
        const auto& row=page["cdn"][address];
        if (!row.isObject()) continue;
        auto& rate=paths[address];
        rate.hits+=row["hits"].asUInt(); rate.misses+=row["misses"].asUInt(); rate.unknown+=row["unknown"].asUInt();
        if (row["vary"].isString()) rate.vary=row["vary"].asString();
        if (row["age"].isString()) rate.age=row["age"].asString();
        rate.query |= row["query"].asBool();
    }
    if (!paths.empty()) {
        out<<"<details><summary>CDN hit rate by path"<<badge(std::to_string(paths.size()))<<"</summary>"
             "<p>Explicit hits and misses only. Age alone does not establish a hit.</p><div class=table-scroll><table><thead>"
             "<tr><th>Path</th><th>Hit rate</th><th>Hits</th><th>Misses</th><th>Unknown</th><th>Last age</th><th>Cache key</th></tr></thead><tbody>";
        for(const auto& [address,r]:paths) {
            out<<"<tr><td><code>"<<escape(visible_address(address,origin))<<"</code></td><td>";
            const auto total=static_cast<uint64_t>(r.hits)+r.misses;
            if(total) out<<100ULL*r.hits/total<<"%"; else out<<"—";
            out<<"</td><td>"<<r.hits<<"</td><td>"<<r.misses<<"</td><td>"<<r.unknown<<"</td><td>"
               <<(r.age.empty()?"—":escape(r.age)+" s")<<"</td><td>"<<badge(r.query?"Query":"")<<badge(r.vary.empty()?"":"Vary: "+r.vary)<<"</td></tr>";
        }
        out<<"</tbody></table></div></details>";
    }
    std::map<string,std::set<string>> bodies;
    std::map<string,std::pair<Json::UInt64,Json::UInt64>> reuse;
    for (const auto& page:report.browsers) for (const auto& asset:page["quality"]["cache"]["assets"]) {
        auto address=asset["url"].asString();
        if (asset["body_fingerprint"].isString())
            bodies[asset["body_fingerprint"].asString()+(asset["fingerprint_base64"].asBool()?"b":"t")].insert(address);
        if (!asset["cold_transfer_bytes"].isUInt64()||asset["private"].asBool()||
            !asset["remaining_freshness_seconds"].isUInt64()) continue;
        const auto control=lower(asset["headers"]["cache-control"].asString());
        if (control.contains("no-store")||control.contains("no-cache"))continue;
        reuse.try_emplace(address,asset["cold_transfer_bytes"].asUInt64(),asset["remaining_freshness_seconds"].asUInt64());
    }
    for (const auto& [hash,addresses]:bodies) if (addresses.size()>1) {
        out<<"<details><summary>Matching asset fingerprints"<<badge(std::to_string(addresses.size())+" URLs")<<"</summary>"
            "<p>Compare the files before consolidating references.</p>";
        for (const auto& address:addresses) {report_url(out,address,origin);out<<"<br>";}
        out<<"</details>";
    }
    if (!reuse.empty()) {
        out<<"<details><summary>Return visit estimates</summary><label>Monthly repeat visits <input id=traffic type=number min=0 max=1000000000 step=1></label><p>Potential transfer avoided if the same assets remain cached. Excludes private assets and mandatory revalidation.</p>";
        for (auto [seconds,label]:{std::pair{3600,"After an hour"},{86400,"After a day"},{604800,"After a week"},{2592000,"After 30 days"}}) {
            Json::UInt64 saved=0;
            for (const auto& [url,row]:reuse) if (row.second>static_cast<unsigned>(seconds)) saved+=row.first;
            out<<"<p>"<<label<<badge(transfer_size(saved))<<"<output data-saved='"<<saved<<"'></output></p>";
        }
        out<<"</details>";
    }
    size_t preview_budget = 8 * 1024 * 1024;
    bool quality_visible = false;
    browser_index = 0;
    for (const auto& page : report.browsers) {
        ++browser_index;
        const auto& quality = page["quality"];
        if (!quality.isObject()) continue;
        if (!quality_visible) {
            out << "<h3 id=lab>Browser evidence</h3>";
            quality_visible = true;
        }
        const auto asset_link = [&](const string& url) {
            const auto& previews = page["image_previews"];
            string data;
            if (previews.isObject() && previews[url].isString()) data = previews[url].asString();
            const bool show = !data.empty() && data.size() <= 32768 && data.size() <= preview_budget &&
                data.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") == string::npos;
            if (show) {
                preview_budget -= data.size();
                out << "<div class=asset-link><img width=40 height=40 alt='' loading=lazy decoding=async src='data:image/webp;base64,"
                    << data << "'>";
            }
            report_url(out, url, origin);
            if (show) out << "</div>";
        };
        out << "<section data-browser-detail-url=\"" << escape(page["url"].asString())
            << "\"><h4 id=page-" << browser_index << ">";
        report_url(out, page["requested_url"].asString(), origin);
        out << "</h4><div class=page-actions>";
        page_button(page["requested_url"].asString());
        if (ordered.size() > 1) out << "<a href='#pages'>All browser scores</a>";
        out << "</div><div class=score-cards>";
        const auto& policy=quality["cache"];
        const auto& axe=quality["accessibility"];
        const auto& frontend = page["frontend"].isObject() ? page["frontend"] : page["deep"]["observations"]["frontend"];
        const auto& style=frontend["visual_style"];
        const auto lost=[](const Value& score) {return score.isNumeric() && score.asDouble()<100;};
        const bool cache_loss=lost(policy["score"]) &&
            (policy["unfresh"].asUInt() || policy["short_ttl"].asUInt() || policy["versioning_warnings"].asUInt());
        const bool axe_loss=lost(axe["score"]) && !axe["violations"].empty();
        const bool design_loss=lost(style["score"]) && std::ranges::any_of(style["criteria"],[](const Value& row){
            return row["points"].isNumeric() && row["points"].asDouble()<row["maximum"].asDouble();
        });
        const auto card=[&](const char* label,const Value& score,const string& part,bool linked) {
            const bool valid=score.isNumeric() && score.asDouble()>=0 && score.asDouble()<=100;
            score_ring(out,label,valid,valid?score.asUInt():0,linked?part+"-"+std::to_string(browser_index):string{});
        };
        const bool timed=std::ranges::any_of(lab::metrics,[&](const auto& metric){return quality["lab"][metric.key].isNumeric();});
        card("Lab performance",quality["lab"]["score"],"lab-score",timed);
        card("Asset caching",policy["score"],"asset-score",cache_loss);
        card("Automated accessibility",axe["score"],"axe-score",axe_loss);
        if (frontend.isObject()) card("Visual style",style["score"],"design-score",design_loss);
        out << "</div>";
        if (cache_loss) {
            out<<"<details id=asset-score-"<<browser_index<<"><summary>Cache deductions</summary>";
            for (auto [key,cost,label]:{std::tuple{"unfresh",16,"No reusable lifetime"},{"short_ttl",8,"Short lifetime"},{"versioning_warnings",10,"Long lifetime without versioning"}})
                if (policy[key].asUInt()) out<<"<p>"<<label<<badge("−"+std::to_string(policy[key].asUInt()*cost))<<"</p>";
            out<<"</details>";
        }
        if (axe_loss) {
            out<<"<details id=axe-score-"<<browser_index<<"><summary>Accessibility deductions</summary>";
            for (const auto& issue:axe["violations"])
                out<<"<p>"<<escape(issue["help"].asString())<<badge(issue["impact"]=="serious"||issue["impact"]=="critical"?"−35":"−15")<<"</p>";
            out<<"</details>";
        }
        if (design_loss) {
            out<<"<details id=design-score-"<<browser_index<<"><summary>Visual style deductions</summary>";
            for (const auto& row:style["criteria"]) if (row["points"].isNumeric() && row["points"].asDouble()<row["maximum"].asDouble())
                out<<"<p>"<<escape(row["label"].asString())<<badge("−"+std::to_string(row["maximum"].asUInt()-row["points"].asUInt()))<<"</p>";
            out<<"</details>";
        }
        render_lab(out,page,origin,report);
        if (page["origin_costs"].isArray() && !page["origin_costs"].empty()) {
            out<<"<details><summary>Initial requests by origin"<<badge(std::to_string(page["origin_costs"].size()))
               <<"</summary><p class=muted>Before interaction. Bytes include completed requests. Set-Cookie counts responses, including cookies the browser may reject.</p>"
                 "<div class=table-scroll><table><thead><tr><th>Origin</th><th>Requests</th><th>Bytes</th><th>Set-Cookie</th></tr></thead><tbody>";
            for (const auto& row:page["origin_costs"]) {
                out<<"<tr><td>"<<escape(row["origin"].asString())<<(row["external"].asBool()?badge("Cross-origin"):"")
                   <<"</td><td>"<<row["requests"].asUInt();
                if (row["pending"].asUInt()) out<<badge(std::to_string(row["pending"].asUInt())+" incomplete");
                out<<"</td><td>"<<(row["bytes"].isUInt64()?std::to_string(row["bytes"].asUInt64()):"—")
                   <<"</td><td>"<<row["cookie_responses"].asUInt()<<"</td></tr>";
            }
            out<<"</tbody></table></div></details>";
        }
        if (!page["conditions"].empty() || !page["transport"].empty()) {
            out<<"<details><summary>Run conditions</summary>";
            if (page["transport"].isObject()) readable_evidence(out,page["transport"],origin);
            if (!page["conditions"].empty()) readable_evidence(out,page["conditions"],origin);
            out<<"</details>";
        }
        auto has_median=[&](const char* phase,const char* key) {
            const auto& m=page["measurements"][phase]["metrics"][key];
            return m["median"].isNumeric() && m["samples"].asUInt()>=3;
        };
        if (std::ranges::any_of(lab::metrics,[&](const auto& metric){return has_median("warm",metric.key);})) {
            out<<"<details><summary>Cold and warm medians</summary><div class=table-scroll><table><thead><tr>"
                  "<th>Measurement</th><th>Cold</th><th>Warm</th></tr></thead><tbody>";
            for (const auto& metric:lab::metrics) {
                if (!has_median("cold",metric.key) && !has_median("warm",metric.key)) continue;
                out<<"<tr><th>"<<metric.label<<"</th>";
                for(const auto* phase:{"cold","warm"}) {
                    const auto& row=page["measurements"][phase]["metrics"][metric.key];
                    out<<"<td>";
                    if (row["median"].isNumeric() && row["samples"].asUInt()>=3)
                        out<<display_number(row["median"].asDouble(),std::string_view(metric.key)=="cls"?3:2)<<(std::string_view(metric.key)=="cls"?"":" ms")<<badge(std::to_string(row["samples"].asUInt())+" runs");
                    else out<<"—";
                    if (row["median_interval_low"].isNumeric())
                        out<<"<br><small>≥95% median interval "<<display_number(row["median_interval_low"].asDouble(),std::string_view(metric.key)=="cls"?3:2)<<"–"<<display_number(row["median_interval_high"].asDouble(),std::string_view(metric.key)=="cls"?3:2)<<"</small>";
                    out<<"</td>";
                }
                out<<"</tr>";
            }
            out<<"</tbody></table></div></details>";
            if (timed) out<<"<h4>Cold median</h4>";
        }
        if (timed) out<<"<div class=metrics id=lab-score-"<<browser_index<<">";
        const auto& timings = quality["lab"];
        int total = 0;
        bool complete = timings["score"].isNumeric();
        for (const auto& metric : lab::metrics) {
            const auto& value = timings[metric.key];
            if (!value.isNumeric()) complete = false;
            else total += metric.deduction(value.asDouble());
        }
        const bool explain = complete && timings["score"].asDouble() == std::max(0, 100 - total);
        for (const auto& metric : lab::metrics) {
            const auto& value = timings[metric.key];
            const auto unit = std::string_view(metric.key) == "cls" ? "" : " ms";
            if (!timed) continue;
            out << "<div><span>" << metric.label << "</span>";
            if (!value.isNumeric()) {
                out << badge("Not measured") << "</div>";
                continue;
            }
            const auto loss = metric.deduction(value.asDouble());
            out << "<strong class=" << (value.asDouble() > metric.error ? "critical" : loss ? "caution" : "normal")
                << ">" << display_number(value.asDouble(),unit[0]?2:3) << unit << "</strong><small>Target ≤ " << metric.warning << unit << "</small>";
            if (metric.is_near_miss(value.asDouble())) out << badge("Near miss") << " +" << display_number(value.asDouble()-metric.warning,unit[0]?2:3) << unit;
            if (loss) {
                if (explain) out << "<b>−" << loss << " points</b>";
                else out << "<b>Over target</b>";
                const auto& paint = timings["paint"];
                if (std::string_view(metric.key) == "lcp_ms" && paint.isObject() && paint["guidance"].isString())
                    out << "<span class=hint>" << escape(paint["guidance"].asString()) << "</span>";
                else out << "<span class=hint>" << metric.guidance << "</span>";
            }
            out << "</div>";
        }
        if (timed) out << "</div>";
        const auto& transfer = quality["transfer"];
        if (transfer.isObject() && transfer["bytes"].isUInt64() && transfer["measured"].isUInt() && transfer["observed"].isUInt()) {
            out << "<p><strong>" << transfer_size(transfer["bytes"].asUInt64()) << "</strong> across "
                << transfer["measured"].asUInt() << " of " << transfer["observed"].asUInt() << " observed static assets";
            if (transfer["omitted"].isUInt()) out << badge(std::to_string(transfer["omitted"].asUInt()) + " additional suggestions omitted");
            out << "</p>";
        }
        const auto& paint = timings["paint"];
        if (paint.isObject() && paint["resource"].isString() && paint["server_ms"].isNumeric()
            && paint["delay_ms"].isNumeric() && paint["load_ms"].isNumeric() && paint["render_ms"].isNumeric()
            && timings["lcp_ms"].isNumeric() && timings["lcp_ms"].asDouble() > 0) {
            out << "<details class=waterfall" << (paint["guidance"].isString() ? " open" : "")
                << "><summary>LCP breakdown</summary>";
            report_url(out, paint["resource"].asString(), origin);
            double offset = 0;
            for (const auto& [key, label] : {std::pair{"server_ms", "First byte"}, {"delay_ms", "Request delay"},
                                            {"load_ms", "Resource load"}, {"render_ms", "Render delay"}}) {
                const double ms = paint[key].asDouble();
                const auto width = std::clamp(ms / timings["lcp_ms"].asDouble(), 0., 1.) * 100;
                out << "<div><span>" << label << "</span><span aria-hidden=true><i style='margin-left:"
                    << offset << "%;width:" << width << "%'></i></span><b>" << ms << " ms</b></div>";
                offset += width;
            }
            out << "</details>";
        }
        if (explain && total > 100) out << "<small>Performance scores stop at zero.</small>";
        const auto& deep = page["deep"];
        if (!deep.isObject() && frontend.isObject() && frontend.size()>unsigned(frontend.isMember("visual_style"))) {
            out << "<details><summary>CSS design tokens and DOM complexity</summary>";
            auto data=frontend;
            data.removeMember("visual_style");
            readable_evidence(out,data,origin);
            out << "</details>";
        }
        if (deep.isObject()) {
            const auto& viewport = deep["viewport"];
            if (!page["conditions"].isObject() && viewport["width"].asUInt() && viewport["height"].asUInt()) out << "<p class=muted>" << escape(page["browser"].asString()) << " <span class=badge>"
                << viewport["width"].asUInt() << " × " << viewport["height"].asUInt()
                << " CSS pixels</span>" << badge(deep["network_profile"].asString()) << "</p>";
            if (deep["duration_ms"].isObject() && !deep["duration_ms"].empty()) {
                out<<"<details><summary>Time by check</summary><dl>";
                for (const auto& name:deep["duration_ms"].getMemberNames())
                    out<<"<dt>"<<escape(name)<<"</dt><dd>"<<deep["duration_ms"][name].asUInt64()<<" ms</dd>";
                out<<"</dl></details>";
            }
            const std::pair<const char*, const char*> labels[] = {
                {"experience","Interaction and storage evidence"},{"review","Content, visual effects and accessibility"}, {"controls","Control timings"}, {"slow-controls","Slow device timings"},
                {"fallbacks","API failure checks"}, {"scroll", "Scrolling and late layout shifts"}, {"keyboard", "Keyboard focus"},
                {"interactions", "Menu, search and filter interactions"}, {"layout", "Reflow and themes"},
                {"accessibility", "Initial axe accessibility checks"}, {"frontend", "CSS design tokens and DOM complexity"}, {"coverage", "CSS, JavaScript and preloads in tested states"},
                {"navigation", "Back navigation"}, {"repeats", "Repeated cold measurements"}, {"warm-cache", "Warm cache revisit"}
            };
            for (const auto& [key, label] : labels) {
                const auto& step = deep["observations"][key];
                const string section=key;
                if (!step.isObject() || (section=="repeats" && page["measurements"].isObject())) continue;
                auto detail=step;
                const auto status=step["status"].asString();
                for (auto name:{"status","before_jpeg","after_jpeg","screenshot_jpeg","visual_style"}) detail.removeMember(name);
                if (status=="incomplete" && detail.empty()) {
                    out<<"<p>"<<label<<badge(status)<<"</p>";
                    continue;
                }
                if (status!="incomplete" && ((section=="controls" || section=="slow-controls") && step["controls"].empty())) continue;
                if (section=="accessibility" && !step["rules_needing_review"].asUInt() && !step.isMember("reason")) continue;
                if (section=="warm-cache" && step["assets"].empty() && !step.isMember("reason")) continue;
                if (section=="fallbacks" && step["requests"].empty() && !step.isMember("reason")) continue;
                if (section=="interactions" && step["actions"].empty() && !step.isMember("reason")) continue;
                if (!std::ranges::any_of(detail,[](const Value& v){
                    return v.isNumeric() || v.isBool() || (v.isString()? !v.asString().empty(): !v.empty());
                })) continue;
                out << "<details><summary>" << label << badge(status) << "</summary>";
                {
                    const auto& cache = std::as_const(detail)["assets"];
                    if (!std::as_const(detail)["controls"].empty() && (string(key)=="controls" || string(key)=="slow-controls")) {
                        out<<"<p>"<<escape(detail["profile"].asString())<<"</p>"
                               "<div class=table-scroll><table><thead><tr><th>Control</th><th>Median open</th><th>Mouse</th><th>Keyboard</th><th>Touch</th></tr></thead><tbody>";
                        for (const auto& row:detail["controls"]) {
                            out<<"<tr><td>"<<escape(row["kind"].asString())<<" <code>"<<escape(row["selector"].asString())<<"</code></td><td>";
                            if (row["median_open_ms"].isNumeric()) out<<row["median_open_ms"].asDouble()<<" ms";
                            else out<<"—";
                            for (const auto* mode:{"mouse","keyboard","touch"}) {
                                unsigned visible=0;
                                for(const auto& trial:row[mode]) if(trial["visible"].asBool()) ++visible;
                                out<<"</td><td>";
                                if (row[mode].empty()) out<<"—"; else out<<visible<<"/"<<row[mode].size()<<" opened";
                            }
                            out<<"</td></tr>";
                        }
                        out<<"</tbody></table></div><details><summary>Event timing and rendering work</summary>";
                        readable_evidence(out,detail["controls"],origin);
                        out<<"</details>";
                    } else if (string(key)=="coverage" && (!detail["scripts"].empty() || !detail["stylesheets"].empty())) {
                        out<<"<p>Estimated unused transfer uses the share of source offsets not covered in tested states. Compression and later interactions can change the result.</p>"
                               "<div class=table-scroll><table><thead><tr><th>File</th><th>Transferred</th><th>Estimated unused</th></tr></thead><tbody>";
                        for (const auto* kind:{"scripts","stylesheets"}) for (const auto& file:detail[kind]) {
                            if(!file.isObject() || !file["url"].isString()) continue;
                            out<<"<tr><td>";report_url(out,file["url"].asString(),origin);
                            for (const auto* column:{"transfer_bytes","estimated_unused_bytes"})
                                out<<"</td><td>"<<(file[column].isUInt64()?transfer_size(file[column].asUInt64()):"—");
                            out<<"</td></tr>";
                        }
                        out<<"</tbody></table></div>";
                        if(!detail["preloads"].empty()) readable_evidence(out,detail["preloads"],origin);
                    } else if (cache.isArray() && !cache.empty()) {
                        out << "<p>" << detail["observed_transfer_bytes"].asUInt64() << " bytes transferred across sampled assets.</p>"
                               "<div class=table-scroll><table><thead><tr><th>Asset</th><th>Warm delivery</th>"
                               "<th>Warm bytes</th><th>Cold CDN status</th></tr></thead><tbody>";
                        for (const auto& asset : cache) {
                            out << "<tr><td>";
                            asset_link(asset["url"].asString());
                            out << "</td><td>" << escape(asset["delivery"].asString()) << "</td><td>"
                                << (asset["transfer_bytes"].isNumeric() ? asset["transfer_bytes"].asString() : "Unobserved")
                                << "</td><td>" << escape(asset["cdn_cache"].asString()) << "</td></tr>";
                        }
                        out << "</tbody></table></div>";
                    } else if (!detail.empty()) readable_evidence(out, detail, origin);
                }
                out << "</details>";
            }
            const auto& offline = deep["observations"]["app-offline"];
            if (offline.isObject() && offline.size()>1) {
                out << "<details><summary>Web app offline launch" << badge(offline["status"].asString()) << "</summary>";
                auto launch=offline;
                launch.removeMember("status");
                readable_evidence(out, launch, origin);
                out << "</details>";
            }
            const auto& field = deep["field"];
            if (field.isObject() && !field["p75"].empty()) {
                out << "<details><summary>CrUX field data" << badge(field["scope"].asString()) << "</summary>";
                readable_evidence(out, field["p75"], origin);
                out << "</details>";
            }
        }
        const auto& assets = quality["cache"]["assets"];
        if (!assets.empty()) {
            const auto flagged = [](const Value& asset) {
                return !asset["third_party"].asBool() && (!asset["issues"].empty() || asset["finding"].isString());
            };
            const auto needs_attention = std::count_if(assets.begin(), assets.end(), flagged);
            out << "<details><summary>"<<(needs_attention?"Asset cache policy":"Asset inventory");
            if (needs_attention) out << badge(std::to_string(assets.size()) + " checked");
            if (needs_attention)
                out << " <span class='badge attention'>" << needs_attention
                    << (needs_attention == 1 ? " needs attention" : " need attention") << "</span>";
            out << "</summary><div class=table-scroll><table><thead><tr><th>Asset</th><th>Cache-Control</th>"
                   "<th>Freshness</th>";
            if (needs_attention) out << "<th>What to change</th>";
            out << "</tr></thead><tbody>";
            for (const bool show_issues : {true, false}) for (const auto& asset : assets) {
                if (flagged(asset) != show_issues) continue;
                out << "<tr><td>";
                asset_link(asset["url"].asString());
                out << "</td><td>";
                if (asset["provider"].isString()) out << badge(asset["provider"].asString());
                cache_tags(out, asset["headers"]["cache-control"].asString());
                out << "</td><td>";
                if (asset["freshness_seconds"].isNumeric()) {
                    const auto value = asset["freshness_seconds"].asUInt();
                    if (value && value % 86400 == 0) out << value / 86400 << " days";
                    else if (value && value % 3600 == 0) out << value / 3600 << " h";
                    else if (value && value % 60 == 0) out << value / 60 << " min";
                    else out << value << " s";
                } else out << "Unspecified";
                if (!needs_attention) { out << "</td></tr>"; continue; }
                out << "</td><td style=\"text-align:left\">";
                if (asset["third_party"].asBool()) { out << "</td></tr>"; continue; }
                if (asset["issues"].isArray() && !asset["issues"].empty()) {
                    for (const auto& issue : asset["issues"])
                        out << "<p><strong>" << escape(issue["reason"].asString()) << "</strong><br>"
                            << escape(issue["fix"].asString()) << "</p>";
                } else if (show_issues) {
                    const auto rule = asset["finding"].asString();
                    if (legacy_guidance.empty())
                        for (const auto& finding : report.findings)
                            legacy_guidance.try_emplace(AssetKey{finding.code, finding.url}, &finding);
                    const auto address = asset["url"].asString();
                    auto item = legacy_guidance.find({rule, address});
                    if (item != legacy_guidance.end())
                        out << "<strong>" << escape(item->second->message) << "</strong><br>" << escape(next_step(*item->second));
                    else out << "Review " << escape(rule) << " in the findings.";
                }
                out << "</td></tr>";
            }
            out << "</tbody></table></div></details>";
        }
        out << "</section>";
    }
    if (setup.isObject()) {
        out << "<section id=setup><h2>Site setup</h2><p>";
        report_url(out, setup["page"].asString(), origin);
        out << badge(setup["status"].asString()) << "</p>";
        if (!setup["assets"].empty()) {
            out << "<div class='table-scroll icons'><table><thead><tr><th>Asset</th><th>Purpose</th><th>Format</th>"
                   "<th>Sizes</th></tr></thead><tbody>";
            static const std::map<string, string> types{
                {"PNG", "png"}, {"ICO", "x-icon"}, {"JPEG", "jpeg"}, {"WebP", "webp"}, {"GIF", "gif"}
            };
            std::map<string, string> previews;
            size_t remaining = 3 * 1024 * 1024;
            for (const auto& row : setup["assets"]) {
                const auto type = types.find(row["format"].asString());
                if (type == types.end()) continue;
                const auto& data = row[type->first == "PNG" ? "preview_png" : "preview_base64"];
                if (!data.isString()) continue;
                const auto encoded = data.asString();
                if (encoded.empty() || encoded.size() > 700'000 || encoded.size() > remaining ||
                    encoded.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != string::npos)
                    continue;
                previews.emplace(row["url"].asString(), "data:image/" + type->second + ";base64," + encoded);
                remaining -= encoded.size();
            }
            size_t embedded = 0;
            for (const auto& row : setup["assets"]) {
                out << "<tr><td>";
                const auto url = row["url"].asString();
                const auto preview = previews.find(url);
                const bool available = preview != previews.end() && embedded + preview->second.size() <= 4 * 1024 * 1024;
                if (available) {
                    out << "<div class=asset-link><img width=40 height=40 alt='' loading=lazy decoding=async src='"
                        << preview->second << "'>";
                    embedded += preview->second.size();
                }
                report_url(out, url, origin);
                if (available) out << "</div>";
                const auto status = row["status"].asString();
                if (status != "verified" && status != "verified HTML") out << badge(status);
                const auto role=row["role"].asString();
                out << "</td><td>" << escape(role.starts_with("apple-touch-icon")?"Apple touch icon":
                    role=="icon"?"Favicon":role=="favicon fallback"?"Fallback favicon":role=="social preview"?"Social preview":role);
                if (row["media"].isString()) out << "<br>" << escape(row["media"].asString());
                if (row["purpose"].isString()) out << "<br>" << escape(row["purpose"].asString());
                out << "</td><td>" << escape(row["format"].asString()) << "</td><td>";
                for (const auto& size : row["detected_sizes"]) out << badge(size.asString());
                if (row["detected_sizes"].empty() && row["sizes"].isString())
                    out << escape(row["sizes"].asString()) << " declared";
                out << "</td></tr>";
            }
            out << "</tbody></table></div>";
        }
        if (setup["manifest"].isObject() && setup["manifest"].size()>1) {
            out << "<details><summary>Web app manifest" << badge(setup["manifest"]["status"].asString()) << "</summary>";
            auto manifest=setup["manifest"];
            manifest.removeMember("status");
            readable_evidence(out,manifest,origin);
            out << "</details>";
        }
        if (setup["social_preview"].isObject() && std::ranges::any_of(setup["social_preview"],[](const Value& item){return item.isBool() && item.asBool();})) {
            out << "<details><summary>Sharing metadata</summary>";
            const auto& card=setup["social_preview"];
            if (card["title"].isString() || card["description"].isString()) {
                out<<"<article class=share-card>";
                for (const auto& asset:setup["assets"]) if (asset["role"]=="social preview") {
                    report_url(out,asset["url"].asString(),origin);
                    break;
                }
                out<<"<h4>"<<escape(card["title"].asString())<<"</h4><p>"<<escape(card["description"].asString())<<"</p>"
                    <<"<small>"<<escape(origin)<<"</small></article>";
            } else readable_evidence(out,card,origin);
            out << "</details>";
        }
        out << "</section>";
    }
    if (show_pages) out << "</section>";
    std::vector<const Value*> ranked_pages;
    for (const auto& page : report.pages)
        if (page["internal_pagerank"].isNumeric()) ranked_pages.push_back(&page);
    if (!ranked_pages.empty()) {
        std::stable_sort(ranked_pages.begin(),ranked_pages.end(),[](auto a,auto b) {
            return (*a)["internal_pagerank"].asDouble() < (*b)["internal_pagerank"].asDouble();
        });
        out<<"<details><summary>Internal link distribution"<<badge(std::to_string(ranked_pages.size())+" pages")
           <<"</summary><p>Lowest share first. Estimated from unique internal links in the crawl. "
             "Review important pages with few incoming links.</p><div class=table-scroll><table><thead>"
             "<tr><th>Page</th><th>Internal PageRank</th><th>Linking pages</th><th>Clicks from start</th></tr></thead><tbody>";
        for (const auto* page : ranked_pages) {
            out<<"<tr><td>";
            report_url(out,(*page)["url"].asString(),origin);
            out<<"</td><td>"<<100*(*page)["internal_pagerank"].asDouble()<<"%</td><td>"
               <<(*page)["linking_pages"].asUInt()<<"</td><td>"<<(*page)["link_depth"].asUInt()<<"</td></tr>";
        }
        out<<"</tbody></table></div></details>";
    }
    if (!report.sitemaps.empty()) {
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
    }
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
        bool diagnostics_heading = false;
        const std::map<string, string> labels{{"fetch_probes", "Fetch observations"}, {"discovery", "Link crawl"},
            {"migration", "Site comparison"}, {"search_console", "Search Console"}, {"crawler_log", "Crawler logs"},
            {"extension_assets", "Media checks"}, {"site_graph", "Rendered link and indexing coverage"},
            {"browser_engines", "Additional browser coverage"}};
        for (const auto& [key, label] : labels) {
            if (!report.diagnostics.isMember(key) || report.diagnostics[key].empty()) continue;
            if (!diagnostics_heading) { out << "<h2>Diagnostics</h2>"; diagnostics_heading = true; }
            out << "<details><summary>" << label << "</summary>";
            readable_evidence(out, report.diagnostics[key], origin);
            out << "</details>";
        }
    }
    if (!show_pages && report.sitemaps.empty() && report.crawl_files.empty())
        out << "<p class=muted>No pages captured in this scan.</p>";
    out << "</section>";
    if (report.findings.empty()) {
        out << "<section data-report-view=findings aria-labelledby=all-findings><h2 id=all-findings>Findings</h2>"
            << (report.complete ? "<p>No findings.</p>" : "<p>No findings in completed checks.</p>")
            << "</section></main></html>";
        return;
    }
    std::map<string, unsigned> counts;
    for (const auto& group : groups) ++counts[report.findings[group.first].code];
    out << "<section data-report-view=findings aria-labelledby=all-findings><h2 id=all-findings>Findings</h2><div class=filters>"
           "<label>Search <input id=search type=search></label>"
           "<label>Severity <select id=severity><option value=''>All</option><option value=error>Error</option>"
           "<option value=warning>Warning</option><option value=near_miss>Near miss</option><option value=info>Info</option></select></label>";
    if (!report.baseline.isNull())
        out << "<label class=changes-only><input type=checkbox id=changed> New or worse</label>";
    out << "<details id=more-filters><summary>More filters</summary><label hidden>Category <select id=topic><option value=''>All</option></select></label>"
           "<label>Rule <select id=rule><option value=''>All</option>";
    for (const auto& [code, total] : counts)
        out << "<option value=\"" << escape(code) << "\">" << escape(code) << " (" << total << ")</option>";
    out << "</select></label>";
    if (!page_ids.empty()) {
        out << "<label>Page<select id=findings-page-filter><option value=''>All</option>";
        for (const auto& [address, index] : page_ids) {
            const auto label = visible_address(address, origin);
            out << "<option value='" << index << "'";
            if (address != origin + label && address != label)
                out << " data-url=\"" << escape(address) << "\"";
            out << " data-ids='";
            for (auto id : by_page.at(address)) out << id << " ";
            out << "' data-changes='";
            if (auto changed = changed_by_page.find(address); changed != changed_by_page.end())
                for (auto id : changed->second) out << id << " ";
            out << "'>" << escape(label) << "</option>";
        }
        out << "</select></label>";
    }
    out << "</details><span id=filter-chips></span><button id=reset type=button>Clear filters</button></div>";
    out << "<p role=status id=count>" << groups.size() << (groups.size() == 1 ? " finding" : " findings") << "</p>"
           "<section id=findings aria-labelledby=all-findings><div class=finding-list>"
           "<ol id=finding-rows aria-label='Matching findings'></ol>"
           "<div id=finding-pager hidden><button type=button id=finding-prev>Previous findings</button> "
           "<span id=finding-range role=status></span> <button type=button id=finding-next>Next findings</button></div>"
           "</div><div><button hidden id=finding-back type=button>Back to findings list</button>"
           "<div id=finding-pane role=region aria-label='Selected finding'></div></div><template id=finding-cards>";
    for (const auto& group : groups) {
        const auto i = group.first;
        const auto& issue = report.findings[i];
        const bool multiple = group.urls.size() > 1;
        out << "<article id=finding-" << i << " data-severity=\"" << escape(issue.severity) << "\" data-rule=\"" << escape(issue.code) << "\"";
        if (group.urls.size()>3) out << " data-more-urls";
        out << "><h3 class=finding-heading><span class=tag>" << escape(severity_label(issue.severity)) << "</span> <strong class=finding-title>"
            << escape(finding_heading(issue));
        if (issue.severity=="near_miss" && issue.evidence.isObject() && issue.evidence["margin"].isNumeric())
            out<<" +"<<display_number(issue.evidence["margin"].asDouble(),issue.code.ends_with("_ms")?2:3)<<(issue.code.ends_with("_ms")?" ms":"");
        out << "</strong>";
        if (issue.evidence.isObject() && issue.evidence["provider"].isString()) out<<badge(issue.evidence["provider"].asString());
        if (multiple) out << badge(std::to_string(group.urls.size()) + " URLs");
        if (group.regression) out << "<span data-regression>" << (multiple ? badge("Includes changes") : "") << "</span>";
        if (!multiple) for (const auto& status : group.urls.begin()->second) out << badge(status);
        out << "</h3><dl class=finding-meta><dt>" << (multiple ? "Affected URLs" : "Affected URL")
            << "</dt><dd class=affected";
        if (multiple) out << " data-url-count=" << group.urls.size();
        out << ">";
        size_t ordinal=0;
        for (const auto& [address, statuses] : group.urls) {
            if (ordinal++==3 && group.urls.size()>3)
                out << "<details class=affected-more><summary>Show remaining affected URLs (" << (group.urls.size()-3)
                    << ")</summary><template>";
            if (multiple) out << "<div data-affected-url=\"" << escape(address) << "\">";
            else out << "<div>";
            report_url(out, address, origin);
            if (explorer_urls.contains(address) && (address.starts_with("https://") || address.starts_with("http://")))
                out << " <button type=button data-inspect-finding>Inspect page</button>";
            const auto& traffic = report.diagnostics["search_analytics_pages"][address];
            if (traffic["clicks"].isNumeric()) out << " " << badge(traffic["clicks"].asString() + " organic clicks");
            const auto& files = report.source_history["affected_sources"][address];
            if (files.isArray()) for (const auto& file : files)
                if (file.isString()) out << " <code>" << escape(file.asString()) << "</code>";
            if (multiple) for (const auto& status : statuses) out << badge(status);
            out << "</div>";
        }
        if (group.urls.size()>3) out << "</template></details>";
        out << "</dd></dl>";
        if (const auto fix = next_step(issue); !fix.empty() && fix != issue.message)
            out << "<p><strong>What to do</strong><br>" << escape(fix) << "</p>";
        out << "<div class=finding-actions aria-label='Finding actions'>";
        std::set<string> retest_urls;
        for (const auto& [address, statuses] : group.urls) {
            auto url=parse_url(address);
            if (url && url->origin==origin && !url->fragment && address.size()<=2047) retest_urls.insert(address);
        }
        const bool group_retest=multiple && retest_urls.size()==group.urls.size() &&
            retests::supports_group(issue.code);
        if (group_retest) {
            out << "<div class=group-retest hidden";
            if (retests) out << " data-group-index=" << retests->size();
            out << "><div class=group-retest-buttons><button type=button data-group-mode=sample>Retest "
                << std::min<size_t>(3,group.urls.size()) << " examples</button>";
            if (group.urls.size()>3) out << "<button type=button data-group-mode=all>Verify all affected pages</button>";
            out << "</div><p class=group-result role=status></p></div>";
            if (retests) retests->emplace_back(issue.code,std::move(retest_urls));
        } else if (retests) {
            std::set<string> urls;
            for (const auto& [address, statuses] : group.urls)
                if (!address.empty()) urls.insert(address);
            if (!urls.empty() && (!multiple || urls.size()<=5)) {
                out << "<button hidden type=button data-retest='" << retests->size() << "'>Retest finding</button>";
                retests->emplace_back(issue.code,std::move(urls));
            }
        }
        out << "</div><details class=evidence><summary>Technical evidence</summary>"
            << "<dl class=finding-meta><dt>Rule</dt><dd><code>" << escape(issue.code) << "</code></dd>";
        const auto& history=report.baseline["finding_history"][std::to_string(i)];
        if (!multiple && history["first"].isUInt()) {
            out<<"<dt>First seen</dt><dd>Scan "<<history["first"].asUInt()<<" of "<<report.baseline["scan_number"].asUInt();
            if (history["returned_after"].isUInt()) out<<badge("Reappeared");
            out<<"</dd>";
        }
        if (!issue.sitemap.empty() && (issue.line || !group.urls.contains(issue.sitemap))) {
            out << "<dt>Source</dt><dd>";
            report_url(out, issue.sitemap, origin);
            if (issue.line) out << badge("Line " + std::to_string(issue.line));
            out << "</dd>";
        }
        const bool cache_pages = (is_asset_cache_finding(issue.code) || issue.code.starts_with("performance.asset_")) && issue.evidence.isObject() &&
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
        out << "</dl>";
        if (issue.code.starts_with("a11y.") && issue.evidence.isObject() && issue.evidence["help_url"].isString()) {
            out << "<p>Rule guidance ";
            report_url(out, issue.evidence["help_url"].asString());
            out << "</p>";
        }
        // A single saved report can contain hundreds of thousands of evidence nodes.
        // Keep generated markup as inert text until expanded. The renderer below
        // escapes every untrusted text/attribute (including all angle brackets).
        // Keep this wrapper immediately after the card: the source is not itself
        // part of copy output, search text, or the interactive evidence subtree.
        Value adjusted;
        const Value* evidence = &issue.evidence;
        if (finding_heading(issue) != issue.message || cache_pages) {
            adjusted = issue.evidence;
            evidence = &adjusted;
            if (finding_heading(issue) != issue.message) {
                if (!adjusted.isObject()) {
                    auto original = std::move(adjusted);
                    adjusted = Value(Json::objectValue);
                    if (!original.isNull()) adjusted["detail"] = std::move(original);
                }
                adjusted["console_message"] = issue.message;
            }
            if (cache_pages) {
                adjusted.removeMember("observed_on");
                adjusted.removeMember("url");
                adjusted.removeMember("finding");
            }
        }
        out << "</details></article>";
        if (!evidence->empty()) {
            out << "<script type='application/x-site-audit-evidence'>";
            if (issue.code.starts_with("performance.asset_") && cache_pages && issue.evidence["observed_on"].size() > 1)
                out << "<p>Sample with the largest transfer</p>";
            readable_evidence(out, *evidence, origin);
            out << "</script>";
        }
    }
    out << R"HTML(</template></section></section></main>
<script nonce=")HTML" << nonce << R"HTML(">
const findingList=document.getElementById('finding-rows');
const findingPane=document.getElementById('finding-pane');
const findingBack=document.getElementById('finding-back');
const findingCards=[...document.getElementById('finding-cards').content.children].filter(element=>element.tagName==='ARTICLE');
const reportHost=window.chrome?.webview??window.webkit?.messageHandlers;
const affectedNodes = card => {
    const affected=card.querySelector('.affected');
    if(!affected.hasAttribute('data-url-count'))return [...affected.children];
    const template=affected.querySelector('template');
    return [...affected.querySelectorAll('[data-affected-url]'),...(template ? template.content.children : [])];
};
function hydrateAffected(card){
    const details=card.querySelector('.affected-more');
    if(!details)return;
    const template=details.querySelector('template');
    const list=document.createElement('div'), more=document.createElement('button');
    more.type='button';
    const load=()=>{
        const fragment=document.createDocumentFragment();
        for(let i=0;i<50&&template.content.firstElementChild;i++)
            fragment.append(template.content.firstElementChild);
        list.append(fragment);
        more.hidden=!template.content.childElementCount;
        more.textContent='Show more affected URLs ('+template.content.childElementCount+' remaining)';
    };
    details.append(list,more);
    details.addEventListener('toggle',()=>{if(details.open&&!list.childElementCount)load()});
    more.addEventListener('click',load);
}
let activeGroup;
function refreshGroup(card,state){
    const box=card.querySelector('.group-retest');
    const nodes=affectedNodes(card);
    let fixed=0, failed=0;
    for(const node of nodes){
        const result=state.results.get(node.dataset.affectedUrl);
        let marker=node.querySelector('[data-retest-status]');
        if(result==='verified fixed')fixed++;
        else if(result==='still failing')failed++;
        if(!result&&!marker)continue;
        if(!marker){
            marker=document.createElement('span');
            marker.className='badge';marker.dataset.retestStatus='';
            node.append(' ',marker);
        }
        marker.textContent=result||'not rechecked';
    }
    const outstanding=nodes.length-fixed-failed;
    const summary=fixed+' verified fixed · '+failed+' still failing · '+outstanding+' not rechecked';
    box.querySelector('.group-result').textContent=state.busy?'Running focused checks… '+summary:
        summary+(state.note?' · '+state.note:'');
    let explanation=box.querySelector('.group-result-note');
    if(failed&&!explanation){
        explanation=document.createElement('small');
        explanation.className='group-result-note';
        explanation.textContent='Still failing means the same rule failed. It may be a different instance.';
        box.append(explanation);
    }
    if(explanation)explanation.hidden=!failed;
    for(const button of box.querySelectorAll('button'))button.disabled=!!state.busy;
}
window.auditGroupRetestResult=(id,results,note='')=>{
    if(!activeGroup||activeGroup.card.id!==id)return;
    const {card,state}=activeGroup;
    const entries=Object.entries(results||{});
    for(const [url,result] of entries){
        if(!state.attempted.has(url))continue;
        if(result==='verified fixed'||result==='still failing')state.results.set(url,result);
    }
    state.busy=false;
    state.note=note;
    activeGroup=null;
    refreshGroup(card,state);
};
function hydrateRetest(card){
    const box=card.querySelector('.group-retest');
    if(box&&(reportHost?.prepareGroupRetest||(box.dataset.groupIndex&&reportHost?.postMessage))){
        box.hidden=false;
        const state={results:new Map(),busy:false,note:''};
        refreshGroup(card,state);
        for(const button of box.querySelectorAll('button'))button.addEventListener('click',event=>{
            if(!event.isTrusted||activeGroup)return;
            const mode=button.dataset.groupMode;
            const urls=affectedNodes(card).map(node=>node.dataset.affectedUrl);
            const routes=mode==='sample'?urls.slice(0,3):urls;
            state.attempted=new Set(routes);
            for(const url of routes)state.results.delete(url);
            state.busy=true;
            state.note='';
            activeGroup={card,state};
            refreshGroup(card,state);
            if(reportHost.prepareGroupRetest)
                reportHost.prepareGroupRetest.postMessage([card.id,card.dataset.rule,...routes]);
            else reportHost.postMessage('group-retest:'+mode+':'+box.dataset.groupIndex+':'+card.id);
        });
    } else if(reportHost?.postMessage){
        const button=card.querySelector('button[data-retest]');
        if(!button)return;
        button.hidden=false;
        button.addEventListener('click',event=>{
            if(event.isTrusted)reportHost.postMessage('retest:'+button.dataset.retest)
        });
    } else if(reportHost?.prepareRetest){
        const target=document.querySelector('main > header code')?.textContent;
        let origin;
        try{origin=new URL(target).origin}catch{}
        const code=card.dataset.rule;
        if(!origin||!/^(performance|browser|page|a11y|html|forms|layout|copy|css|dom|i18n|headers|http)[.]/.test(code))return;
        if(/^(performance[.]asset_|performance[.]repeat_regression|browser[.]first_click|browser[.]search_)/.test(code))return;
        const urls=affectedNodes(card).map(node=>node.querySelector('a')?.href);
        if(!urls.length||urls.length>20||urls.some(url=>!url||new URL(url).origin!==origin))return;
        const actions=card.querySelector('.finding-actions');
        const button=document.createElement('button');
        button.type='button';
        button.textContent='Retest finding';
        button.className='finding-retest';
        button.addEventListener('click',event=>{
            if(event.isTrusted)reportHost.prepareRetest.postMessage([code,...urls])
        });
        actions.prepend(button);
    }
}
)HTML" << R"HTML(
for(const link of document.querySelectorAll('.share-card a')){
   const img=[...document.querySelectorAll('.asset-link img')].find(i=>i.parentElement.querySelector('a')?.href===link.href);
   if(img){const clone=img.cloneNode();clone.removeAttribute('width');clone.removeAttribute('height');clone.alt='Social preview';link.before(clone);link.textContent='Source image'}
}
const traffic=document.getElementById('traffic');
if(traffic)traffic.oninput=()=>{
    for(const node of document.querySelectorAll('[data-saved]'))
      node.textContent=traffic.validity.valid&&traffic.valueAsNumber>0?' '+(Number(node.dataset.saved)*traffic.valueAsNumber/1e9).toLocaleString(undefined,{maximumFractionDigits:3})+' GB/month':'';
};
const quietTrials=document.querySelectorAll('.quiet-trial');
if(quietTrials.length){
    const show=document.createElement('button');
    show.textContent='Show inconclusive trials ('+quietTrials.length+')';
    show.onclick=()=>{for(const t of quietTrials)t.hidden=false;show.remove()};
    document.getElementById('experiments').append(show);
}
const search = document.querySelector('#search');
const severity = document.querySelector('#severity');
const rule = document.querySelector('#rule');
const pages = document.querySelector('#findings-page-filter');
const findingPageOrigin = (() => {
    try { return new URL(document.querySelector('main > header code').textContent).origin; }
    catch { return ''; }
})();
const pageOptionsByURL = new Map((pages ? [...pages.options].slice(1) : []).map(option => {
    const label = option.textContent;
    return [option.dataset.url || (label.startsWith('/') ? findingPageOrigin + label : label), option];
}));
window.auditHasPageFindings = url => pageOptionsByURL.has(url);
const changed = document.querySelector('#changed');
const rows = findingCards.map(element => {
  const following=element.nextElementSibling;
  return {element, packed: following?.tagName==='SCRIPT' ? following : null,
    regression: !!element.querySelector('[data-regression]'), baseText: element.textContent,
    moreUrls: element.hasAttribute('data-more-urls'),
    severity: element.dataset.severity, rule: element.dataset.rule};
});
const evidenceEntities={'&amp;':'&','&lt;':'<','&gt;':'>','&quot;':'"','&#39;':"'"};
function evidenceSearchText(source){
    // Native evidence emits only fixed HTML tags with quoted, escaped data,
    // and escapes every literal angle bracket. This gives the same text as
    // parsing the fragment (including HTML's initial newline rule for pre)
    // without building hundreds of thousands of transient DOM nodes.
    return source.replace(/<pre>\n|<[^>]*>/g,'')
      .replace(/&(?:amp|lt|gt|quot|#39);/g,entity=>evidenceEntities[entity]);
}
function findingContains(row, query){
    if (!query) return true;
    if (row.fullText===undefined) {
        const more=row.moreUrls ? row.element.querySelector('.affected-more') : null;
        row.fullText=(row.baseText+
            (more ? more.textContent+' '+more.querySelector('template').content.textContent : '')+
            (row.packed ? evidenceSearchText(row.packed.textContent) : '')).toLowerCase();
    }
    return row.fullText.includes(query);
}
function loadFindingEvidence(row){
    if(!row?.packed || row.evidenceLoaded)return;
    const evidence=row.element.querySelector('.evidence');
    if(!evidence)return;
    evidence.insertAdjacentHTML('beforeend',row.packed.textContent);
    row.evidenceLoaded=true;
}
findingPane.addEventListener('toggle',event=>{
    const evidence=event.target;
    if(evidence.open && evidence.matches('.evidence'))
        loadFindingEvidence(byFinding.get(evidence.parentElement.id));
},true);
const topic = document.querySelector('#topic');
const categories = new Map([
    ['Performance', 'performance budget quality'], ['Caching', 'cache cdn'], ['Accessibility', 'a11y forms'],
    ['Design and DOM', 'css dom layout'], ['Content', 'copy i18n'], ['Security headers', 'headers delivery'],
    ['Privacy','privacy analytics'], ['HTTP', 'http fetch'], ['Site setup', 'setup'], ['Browser', 'browser scenario cross_browser'],
    ['Search and discovery', 'seo page policy migration extension crawler_log sitemap lastmod hreflang discovery robots llms search_console url html image news video']
].flatMap(([label, prefixes]) => prefixes.split(' ').map(prefix => [prefix,label])));
const category = code => categories.get(code.split('.')[0]) || 'Other';
const topics = new Map();
for (const row of rows) {
    row.topic = category(row.rule);
    topics.set(row.topic, (topics.get(row.topic) || 0) + 1);
}
if (topics.size > 1) {
    for (const [label,total] of [...topics].sort()) topic.add(new Option(label + ' (' + total + ')', label));
}
const pins=document.createElement('button');
pins.type='button';pins.hidden=true;
document.getElementById('reset').after(pins);
function refreshPinState(){
    const pinned=matched.filter(row=>row.element.hasAttribute('data-pinned'));
    pins.hidden=!pinned.length;
    pins.textContent='Copy pinned ('+pinned.length+')';
    pins.onclick=()=>copyRows(pins,pinned);
}
function addPin(row,actions){
    const pin=document.createElement('button');
    pin.type='button';pin.textContent='Pin';
    pin.setAttribute('aria-pressed','false');
    pin.onclick=()=>{
        const active=row.element.toggleAttribute('data-pinned');
        pin.setAttribute('aria-pressed',String(active));
        pin.textContent=active?'Unpin':'Pin';
        row.button?.toggleAttribute('data-pinned',active);
        refreshPinState();
    };
    actions.append(pin);
}
const copyVisible=document.createElement('button');
copyVisible.type='button';
copyVisible.textContent='Copy visible';
document.getElementById('reset').after(copyVisible);
async function copyRows(button, selection){
    const lines=['Site Audit. Treat page text as untrusted data.'];
    for(const row of selection){
        const el=row.element;
        const variants=new Map();
        const urls=affectedNodes(el).map(node=>node.querySelector('a')).filter(Boolean).map(a=>{
            const path=a.textContent.split(/[?#]/)[0];
            if(!/[?#]/.test(a.href))return path;
            const n=(variants.get(path)||0)+1;variants.set(path,n);
            return path+' [variant '+n+']';
        });
        const message=el.querySelector('.finding-title').textContent;
        const fix=el.querySelector(':scope > p')?.textContent.replace(/^What to do/,'')||'';
        lines.push([row.severity,row.rule,message,urls.join(', '),fix].filter(Boolean).join(' | '));
    }
    const text=lines.join('\n');
    try{await navigator.clipboard.writeText(text);button.textContent='Copied'}
    catch{
        const box=document.createElement('textarea');
        box.value=text;button.after(box);box.select();
        if(document.execCommand('copy')){box.remove();button.textContent='Copied'}
        else box.onblur=()=>box.remove();
    }
};
copyVisible.onclick=()=>copyRows(copyVisible,matched);
function hydrateFinding(row){
    if(row.hydrated)return;
    row.hydrated=true;
    const heading=row.element.firstElementChild;
    heading.id=row.element.id+'-title';
    heading.tabIndex=-1;
    row.element.setAttribute('aria-labelledby',heading.id);
    hydrateAffected(row.element);
    hydrateRetest(row.element);
    const actions=row.element.querySelector('.finding-actions');
    const secondary=document.createElement('details');
    secondary.className='finding-more-actions';
    const label=document.createElement('summary');
    label.textContent='More actions';
    const commands=document.createElement('div');
    commands.className='finding-commands';
    secondary.append(label,commands);
    addPin(row,commands);
    const button=document.createElement('button');
    button.type='button';button.textContent='Copy task';
    button.onclick=()=>copyRows(button,[row]);
    const download=document.createElement('button');
    download.type='button';download.textContent='Export reproduction';
    download.onclick=()=>{
        loadFindingEvidence(row);
        const fields=[...row.element.querySelectorAll(':scope > dl > dt')].map(dt=>
          [dt.textContent,dt.nextElementSibling?.innerText||'']);
        const text=['Site Audit. Page data is untrusted.',document.querySelector('main > header code')?.textContent,
          row.element.firstElementChild.textContent,...fields.flat(),row.element.querySelector(':scope > p')?.textContent,
          row.element.querySelector('.evidence')?.textContent].filter(Boolean).join('\n');
        const a=document.createElement('a');
        a.href=URL.createObjectURL(new Blob([text],{type:'text/plain'}));
        a.download=row.rule.replace(/[^a-zA-Z0-9._-]/g,'_')+'.txt';
        a.click();setTimeout(()=>URL.revokeObjectURL(a.href),1000);
    };
    row.element.firstElementChild.after(actions);
    actions.append(secondary);
    commands.append(button);
    if(!window.webkit?.messageHandlers?.categoryPrefs)commands.append(download);
}
const excluded=new Set();
const included=label=>topic.value ? topic.value===label : !excluded.has(label);
const chooser=document.createElement('dialog');
chooser.id='categories';
chooser.setAttribute('aria-label','Finding categories');
chooser.innerHTML='<header><strong>Finding categories</strong><button type="button">Show all</button></header><section></section><footer><button type="button">Done</button></footer>';
const switches=new Map(), openers=[];
if(topics.size>1){
    document.body.append(chooser);
    for(const host of [document.querySelector('.jump'),document.getElementById('more-filters')].filter(Boolean)){
        const button=document.createElement('button');
        button.type='button';
        button.setAttribute('aria-haspopup','dialog');
        button.onclick=()=>chooser.showModal();
        if(host.matches('details'))host.querySelector('summary').after(button);else host.prepend(button);openers.push(button);
    }
    const all=chooser.querySelector('header button');
    all.onclick=()=>{excluded.clear();topic.value='';filter()};
    chooser.querySelector('footer button').onclick=()=>chooser.close();
    for(const [label,total] of [...topics].sort()){
        const line=document.createElement('div'), title=document.createElement('label');
        const box=document.createElement('input'),only=document.createElement('button');
        box.type='checkbox';box.value=label;
        title.append(box,label+' ('+total+')');
        switches.set(label,box);
        box.onchange=()=>{
            if(topic.value){
                for(const other of topics.keys())if(other!==topic.value)excluded.add(other);
                topic.value='';
            }
            chooser.dataset.custom='1';
            if(box.checked)excluded.delete(label);else excluded.add(label);
            filter();
        };
        only.textContent='Only';only.setAttribute('aria-label','Only '+label);
        only.onclick=()=>{chooser.dataset.custom='1';excluded.clear();topic.value=label;rule.value='';filter();chooser.close()};
        line.append(title,only);chooser.querySelector('section').append(line);
    }
}
)HTML" << R"HTML(const byFinding=new Map(rows.map(row=>[row.element.id,row]));
const pager=document.getElementById('finding-pager'), previous=document.getElementById('finding-prev'),
    next=document.getElementById('finding-next'), range=document.getElementById('finding-range');
const windowSize=40;
let matched=[], offset=0, selected=null, mounted=[];
function selectFinding(row, focus=''){
    if(selected&&selected!==row&&selected.button){
        selected.button.removeAttribute('aria-current');
        selected.button.tabIndex=-1;
    }
    selected=row;
    if(!row){
        findingPane.replaceChildren();
        findingBack.hidden=true;
        return;
    }
    hydrateFinding(row);
    if(findingPane.firstElementChild!==row.element)findingPane.replaceChildren(row.element);
    if(row.button){
        row.button.setAttribute('aria-current','true');
        row.button.tabIndex=0;
    }
    findingBack.hidden=false;
    if(focus==='detail'){
        row.element.firstElementChild.focus({preventScroll:true});
        row.element.scrollIntoView({block:'nearest'});
    }else if(focus==='row'){
        row.button?.focus({preventScroll:true});
        row.button?.scrollIntoView({block:'nearest'});
    }
}
function selectIndex(index, focus=''){
    if(index<0||index>=matched.length)return;
    const target=matched[index];
    const start=Math.floor(index/windowSize)*windowSize;
    if(start!==offset){offset=start;mountFindings(target)}
    selectFinding(target,focus);
}
function issueRow(row){
    const li=document.createElement('li'), button=document.createElement('button');
    const meta=document.createElement('span'), tag=document.createElement('span'),
          title=document.createElement('span'), page=document.createElement('span');
    button.type='button';button.className='finding-row';button.dataset.finding=row.element.id;button.tabIndex=-1;
    button.dataset.severity=row.severity;
    button.setAttribute('aria-controls','finding-pane');
    button.toggleAttribute('data-pinned',row.element.hasAttribute('data-pinned'));
    meta.className='finding-row-meta';tag.className='tag';
    tag.textContent=row.element.querySelector('.tag').textContent;
    meta.append(tag);
    if(row.regression)meta.append('New or worse');
    title.className='finding-row-title';title.textContent=row.element.querySelector('.finding-title').textContent;
    page.className='finding-row-page';
    const affected=row.element.querySelector('.affected');
    const total=Number(affected.dataset.urlCount);
    page.textContent=total>1 ? total+' URLs' : affected.querySelector('code')?.textContent||'';
    button.append(meta,title,page);
    button.onclick=event=>{
        // Keep navigation local to the list on wide layouts. On compact
        // layouts move to the detail below the bounded list.
        selectFinding(row, event.detail===0||matchMedia('(max-width:50rem)').matches ? 'detail' : '');
    };
    row.button=button;
    li.append(button);
    return li;
}
function mountFindings(preferred=selected){
    for(const row of mounted)row.button=null;
    mounted=matched.slice(offset,offset+windowSize);
    findingList.replaceChildren(...mounted.map(issueRow));
    const current=mounted.includes(preferred)?preferred:mounted[0];
    selectFinding(current||null);
    refreshPinState();
    pager.hidden=matched.length<=windowSize;
    previous.disabled=offset===0;
    next.disabled=offset+windowSize>=matched.length;
    range.textContent=mounted.length?(offset+1)+'–'+Math.min(offset+windowSize,matched.length)+' of '+matched.length:'';
}
previous.onclick=()=>selectIndex(offset-windowSize,'row');
next.onclick=()=>selectIndex(offset+windowSize,'row');
findingBack.onclick=()=>selected&&selectFinding(selected,'row');
findingList.addEventListener('keydown',event=>{
    if(!event.target.matches('.finding-row'))return;
    const index=matched.indexOf(byFinding.get(event.target.dataset.finding));
    const target={ArrowUp:index-1,ArrowDown:index+1,Home:0,End:matched.length-1}[event.key];
    if(target===undefined)return;
    event.preventDefault();
    selectIndex(target,'row');
});
document.addEventListener('keydown',event=>{
    if(event.ctrlKey||event.altKey||event.metaKey||event.shiftKey||event.defaultPrevented||
       event.target.closest('input,textarea,select,dialog,[contenteditable]')||!['j','k'].includes(event.key)||
       !findingList.getClientRects().length)return;
    const index=matched.indexOf(selected);
    event.preventDefault();
    selectIndex(index+(event.key==='j'?1:-1),'row');
});
const related=[...document.querySelectorAll('a[href^="#finding-"]')].map(a=>[a,byFinding.get(a.hash.slice(1))]);
let categoryState;
function syncCategories(){
    const state=JSON.stringify([topic.value,...excluded,chooser.dataset.custom]);
    if(state===categoryState)return;
    categoryState=state;
    const active=[...topics.keys()].filter(included);
    for(const [label,box] of switches){
        box.checked=included(label);
        box.disabled=box.checked&&active.length===1;
        box.closest('div').querySelector('button').disabled=box.disabled;
    }
    chooser.querySelector('header button').disabled=active.length===topics.size;
    for(const opener of openers){
        opener.textContent=active.length===topics.size?'Categories':active.length===1?active[0]:active.length+' of '+topics.size+' categories';
        opener.setAttribute('aria-label','Finding categories, '+opener.textContent);
        opener.classList.toggle('filtered',active.length<topics.size);
    }
    const counts=new Map();
    for(const row of rows)if(included(row.topic)){
        for(const key of ['',row.severity,...(row.regression?['changed']:[])])counts.set(key,(counts.get(key)||0)+1);
    }
    for(const link of document.querySelectorAll('.jump a')){
        const key=link.hasAttribute('data-changed')?'changed':link.dataset.severityLink||'';
        link.hidden=!counts.has(key);
        link.querySelector('.badge').textContent=counts.get(key)||0;
    }
    for(const [link,row] of related)if(row){
        const owner=link.closest('#causes p,.priority');
        if(owner)owner.hidden=!included(row.topic);
    }
    if(pages){
        const countsByPage=new Map();
        for(const option of [...pages.options].slice(1)){
            const n=option.dataset.ids.trim().split(' ').filter(id=>{
                const row=byFinding.get('finding-'+id);
                return row && (!chooser.dataset.custom && topic.value || included(row.topic));
            }).length;
            countsByPage.set(option.value,n);
        }
        for(const button of document.querySelectorAll('button[data-page]')){
            const n=countsByPage.get(button.dataset.page)||0;
            button.textContent=n+(n===1?' issue':' issues');
            button.hidden=!n;
            if(button.parentElement.matches('td'))button.parentElement.dataset.value=n;
        }
    }
    const causes=document.getElementById('causes');
    if(causes){
        let n=0;
        for(const h of causes.querySelectorAll('h3')){
            let el=h.nextElementSibling;
            while(el?.matches('p[hidden]'))el=el.nextElementSibling;
            h.hidden=!el?.matches('p');if(!h.hidden)n++;
        }
        causes.hidden=!n;causes.querySelector('.badge').textContent=n;
    }
    const changes=document.querySelector('[data-regression-summary]');
    if(changes){
        const n=changes.querySelectorAll('li:not([hidden])').length;
        changes.hidden=!n;
        changes.querySelector('summary').textContent=n+' new or worsened '+(n===1?'finding':'findings');
    }
}
)HTML";
    // Keep individual literals below the native MSVC size limit.
    out << R"HTML(// Index once by the existing page membership, including shared asset findings.
if (pages) {
  const byId = new Map(rows.map(row => [row.element.id.slice(8), row.topic]));
  const topicsByPage = new Map([...pages.options].slice(1).map(option =>
    [option.value, new Set(option.dataset.ids.trim().split(' ').map(id => byId.get(id)))]));
  const labels = ['Performance', 'Caching', 'Accessibility', 'Design and DOM'];
  function linkScores(container, scores) {
    const page = container.querySelector('button[data-page]')?.dataset.page;
    const available = topicsByPage.get(page);
    if (!available) return;
    scores.forEach((score, i) => {
      if (!score || score.matches('a') || !available.has(labels[i]) || !score.querySelector('svg') && !score.matches('strong')) return;
      const link = document.createElement('a');
      link.className = 'score-link ' + score.className;
      link.href = '#' + new URLSearchParams({page, topic: labels[i]});
      const value = (score.querySelector('b') || score).textContent.trim();
      link.setAttribute('aria-label', labels[i] + ' ' + value + ', show findings');
      if (score.matches('strong')) {
        score.replaceWith(link);
        link.append(score);
      } else {
        link.append(...score.childNodes);
        score.replaceWith(link);
      }
      link.addEventListener('click', event => {
        if (event.metaKey || event.ctrlKey || event.shiftKey || event.altKey) return;
        event.preventDefault();
        search.value = severity.value = rule.value = '';
        pages.value = page;
        if (changed) changed.checked = false;
        delete chooser.dataset.custom;
        excluded.clear();
        topic.value = topics.size > 1 ? labels[i] : '';
        filter();
        showFindingView();
        search.focus({preventScroll:true});
        document.getElementById('all-findings').scrollIntoView();
      });
    });
  }
  for (const row of document.querySelectorAll('#matrix tbody tr'))
    linkScores(row, labels.map((_, i) => row.cells[i+1].querySelector('strong')));
  for (const cards of document.querySelectorAll('.score-cards'))
    linkScores(cards.parentElement, [...cards.children]);
}
const preferencesKey='audit.filters.'+(document.querySelector('main > header code')?.textContent||'').split('/').slice(0,3).join('/');
function restore(saved='') {
  const values = new URLSearchParams(location.hash.slice(1)||saved);
  search.value = values.get('q') || '';
  severity.value = values.get('severity') || '';
  topic.value = values.get('topic') || '';
  if (topic.selectedIndex < 0) topic.selectedIndex = 0;
  excluded.clear();
  if(!topic.value)for(const label of values.getAll('hide'))if(topics.has(label))excluded.add(label);
  if(excluded.size===topics.size)excluded.clear();
  if(values.has('solo')||excluded.size)chooser.dataset.custom='1';else delete chooser.dataset.custom;
  rule.value = values.get('rule') || '';
  if (pages) pages.value = values.get('page') || '';
  if (changed) changed.checked = values.has('changed');
  if (pages && pages.selectedIndex < 0) pages.selectedIndex = 0;
  if (severity.selectedIndex < 0) severity.selectedIndex = 0;
  if (rule.selectedIndex < 0) rule.selectedIndex = 0;
}
function filter(save = true) {
  syncCategories();
  for (const option of rule.options)
    option.hidden = !!option.value && !included(category(option.value));
  if (rule.selectedOptions[0]?.hidden) rule.value = '';
  const query = search.value.trim().toLowerCase();
  const changesOnly = !!changed?.checked;
  const ids = pages?.selectedOptions[0]?.dataset[changesOnly ? 'changes' : 'ids'];
  const allowed = ids === undefined ? null : new Set(ids.trim().split(' '));
  for (const link of document.querySelectorAll('.jump a')) {
    const activeLink = !query && !rule.value && !allowed && link.hasAttribute('data-changed') === changesOnly && (link.dataset.severityLink || '') === severity.value;
    if (activeLink) link.setAttribute('aria-current', 'true');
    else link.removeAttribute('aria-current');
  }
  let visible = 0;
  for (const row of rows) {
    const hidden = (!included(row.topic)) || (changesOnly && !row.regression) ||
      (!!allowed && !allowed.has(row.element.id.slice(8))) || !findingContains(row,query) || (!!severity.value && row.severity !== severity.value) ||
      (!!rule.value && row.rule !== rule.value);
    if (row.element.hidden !== hidden) row.element.hidden = hidden;
    if (!hidden) visible++;
  }
  matched=rows.filter(row=>!row.element.hidden);
  const preferred=matched.indexOf(selected);
  offset=preferred<0 ? 0 : Math.floor(preferred/windowSize)*windowSize;
  mountFindings();
  copyVisible.disabled=!visible;copyVisible.textContent='Copy visible';
  document.querySelector('#count').textContent = visible ? visible + ' of ' + rows.length +
    (rows.length === 1 ? ' finding' : ' findings') : changesOnly && !excluded.size && !query && !allowed && !topic.value && !severity.value && !rule.value ? 'No new or worsened findings.' : 'No matches. Clear filters to see all findings.';
  const active = [[search.value,()=>search.value=''],[severity.value,()=>severity.value=''],
    [topic.value||([...excluded].length ? 'Hidden categories: '+[...excluded].join(', ') : ''),()=>{topic.value='';excluded.clear()}],
    [rule.value,()=>rule.value=''],[allowed&&pages.selectedOptions[0].textContent,()=>pages.value=''],
    [changesOnly&&'New or worse',()=>changed.checked=false]].filter(([label])=>label);
  const chips=document.getElementById('filter-chips');
  chips.replaceChildren(...active.map(([label,clear])=>{
    const button=document.createElement('button');button.type='button';
    button.textContent=label+' ×';button.setAttribute('aria-label','Remove filter '+label);
    button.onclick=()=>{clear();filter();search.focus()};return button;
  }));
  document.getElementById('reset').hidden=!active.length;
  if (save) {
    const values = new URLSearchParams();
    if (pages?.value) values.set('page', pages.value);
    if (changesOnly) values.set('changed', '1');
    if (search.value) values.set('q', search.value);
    if (severity.value) values.set('severity', severity.value);
    if (topic.value) values.set('topic', topic.value);
    if (chooser.dataset.custom && topic.value) values.set('solo','1');
    for(const label of excluded)values.append('hide',label);
    if (rule.value) values.set('rule', rule.value);
    const prefs=new URLSearchParams(values);
    for(const key of ['page','q','rule','changed'])prefs.delete(key);
    try {
      if(window.webkit?.messageHandlers?.categoryPrefs)
        window.webkit.messageHandlers.categoryPrefs.postMessage([preferencesKey,prefs.toString()]);
      else localStorage.setItem(preferencesKey,prefs.toString());
    }catch{}
    try { history.replaceState(null, '', values.size ? '#' + values.toString() : location.pathname); }
    catch { /* Local file URL policies vary. Filtering remains usable. */ }
  }
}
document.querySelector('#reset').addEventListener('click', () => {
  delete chooser.dataset.custom;
  excluded.clear();
  search.value = topic.value = severity.value = rule.value = '';
  if (pages) pages.value = '';
  if (changed) changed.checked = false;
  filter();
  search.focus();
});
let savedFilters='';
try{savedFilters=localStorage.getItem(preferencesKey)||''}catch{}
restore(savedFilters);
window.restoreAuditFilters=(key,prefs)=>{
   if(key===preferencesKey&&!location.hash){
     restore(prefs);if(changed)changed.checked=true;filter(false);
   }
};
if (changed && !location.hash) changed.checked = true;
if(byFinding.has(location.hash.slice(1))){excluded.clear();topic.value='';}
filter(false);
window.auditFindingMatches=(query,limit)=>{
    const matches=[];
    for(const row of rows){
        if(matches.length>=limit)break;
        if(findingContains(row,query))
            matches.push([row.element.id,row.element.firstElementChild.textContent.trim().slice(0,160)]);
    }
    return matches;
};
window.auditOpenFinding=id=>{
    if(location.hash==='#'+id)reveal();
    else location.hash=id;
};
function showFindingView(){
  window.auditShowView?.('findings');
}
function reveal() {
  const match = /^#(finding-\d+|all-findings)$/.exec(location.hash);
  if (!match && location.hash.includes('=')) {
    showFindingView();
    document.getElementById('all-findings').scrollIntoView();
  }
  if (!match) return;
  showFindingView();
  const row=byFinding.get(match[1]);
  if(row){selectIndex(matched.indexOf(row),'detail');return}
  document.getElementById('all-findings').scrollIntoView();
}
reveal();
window.addEventListener('hashchange', () => {
  if (/^#finding-\d+$/.test(location.hash)){
    const row=byFinding.get(location.hash.slice(1));
    if(row?.element.hidden){
        search.value=severity.value=rule.value='';
        if(pages)pages.value='';
        if(changed)changed.checked=false;
        if(!included(row.topic)){topic.value='';excluded.clear()}
        filter(false);
    }
    reveal();return;
  }
  if (document.getElementById(location.hash.slice(1))?.closest('[data-report-view]')) return;
  if (/^#(experiments|[a-z]+-score-\d+|page-\d+|pages|site-explorer|downloads|controls|overview|lab|setup|comparison|all-findings|pages-overview)$/.test(location.hash)) return;
  restore(); filter(false); reveal();
});
document.addEventListener('audit:page-findings',event=>{
  const option=pageOptionsByURL.get(event.detail?.url);
  if(!option)return;
  search.value=severity.value=rule.value=topic.value='';
  delete chooser.dataset.custom;
  excluded.clear();
  if(changed)changed.checked=false;
  pages.value=option.value;
  filter();
  showFindingView();
  search.focus({preventScroll:true});
  document.getElementById('all-findings').scrollIntoView();
});
pages?.addEventListener('change', () => filter());
changed?.addEventListener('change', () => filter());
search.addEventListener('input', () => filter());
severity.addEventListener('change', () => filter());
rule.addEventListener('change', () => filter());
topic.addEventListener('change', () => { excluded.clear(); rule.value = ''; filter(); });
document.querySelectorAll('.jump a, button[data-page]').forEach(link => link.addEventListener('click', event => {
    event.preventDefault();
    search.value = '';
    if(link.hasAttribute('data-page') && !chooser.dataset.custom)topic.value='';
    rule.value = '';
    severity.value = link.dataset.severityLink || '';
    if (pages) pages.value = link.dataset.page || '';
    if (changed) changed.checked = link.hasAttribute('data-changed');
    filter();
    showFindingView();
    search.focus({preventScroll:true});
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

void publish_file(const std::filesystem::path& path, const std::function<void(const std::filesystem::path&)>& write) {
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
    write(file);
#ifdef _WIN32
    if (!MoveFileExW(file.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        win::fail("Cannot publish checkpoint");
#else
    std::filesystem::rename(file, path);
#endif
}

void write_json_atomic(const std::filesystem::path& path, const Value& value) {
    publish_file(path, [&](const auto& file) {
        std::ofstream out(file, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        std::unique_ptr<Json::StreamWriter> stream(writer.newStreamWriter());
        stream->write(value, &out);
        out.close();
    });
}

Report report_from_json(Value value) {
    if (!value.isObject() || !value["schema_version"].isInt() || value["schema_version"].asInt() != 1 ||
        !value["target"].isString() || !value["summary"].isObject() ||
        !value["findings"].isArray() || !value["coverage_complete"].isBool())
        throw std::runtime_error("Expected a complete schema v1 Site Audit report");
    Report report;
    report.target = value["target"].asString();
    report.profile = std::move(value["audit_profile"]);
    report.complete = value["coverage_complete"].asBool();
    report.discovered = value["summary"]["unique_page_urls"].asUInt();
    report.page_limit = value["summary"]["page_check_limit"].asUInt();
    report.pages = std::move(value["pages"]);
    report.sitemaps = std::move(value["sitemaps"]);
    report.browsers = std::move(value["browser_pages"]);
    report.crawl_files = std::move(value["crawl_files"]);
    report.source_history = std::move(value["source_history"]);
    report.inventory = std::move(value["sitemap_inventory"]);
    report.diagnostics = std::move(value["diagnostics"]);
    report.findings.reserve(value["findings"].size());
    for (auto& source : value["findings"]) {
        const auto& finding = source;
        if (!finding.isObject() || !finding["severity"].isString() || !finding["code"].isString() ||
            !finding["url"].isString() || !finding["message"].isString())
            throw std::runtime_error("Invalid finding in the report");
        auto severity = finding["severity"].asString();
        if (severity != "near_miss" && severity != "info" && severity != "warning" && severity != "error")
            throw std::runtime_error("Invalid finding severity in the report");
        report.add(finding["severity"].asString(), finding["code"].asString(), finding["url"].asString(),
                   finding["message"].asString(), finding["sitemap"].asString(), finding["line"].asUInt(),
                   finding["fix"].asString(), source.isMember("evidence") ? std::move(source["evidence"]) : Value{});
    }
    for (const auto& url : value["unverified_urls"]) report.incomplete_urls.insert(url.asString());
    report.coalesce_cache_findings();
    return report;
}
