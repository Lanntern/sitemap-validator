#include "audit.hpp"
#include "robots.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace {
constexpr size_t robots_limit = 500 * 1024;
constexpr size_t llms_limit = 1024 * 1024;
struct Line {
    string key, value, original;
    unsigned number;
};

std::vector<Line> robots_lines(const string& body) {
    std::string_view input(body);
    if (input.starts_with("\xef\xbb\xbf")) input.remove_prefix(3);
    std::vector<Line> result;
    unsigned number = 0;
    while (!input.empty()) {
        auto end = input.find_first_of("\r\n");
        auto text = input.substr(0, end);
        if (end == input.npos) input = {};
        else input.remove_prefix(end + (input.substr(end).starts_with("\r\n") ? 2 : 1));
        ++number;
        auto raw = trim(text.substr(0, text.find('#')));
        if (raw.empty()) continue;
        auto colon = raw.find(':');
        auto key = colon == raw.npos ? string() : lower(trim(std::string_view(raw).substr(0, colon)));
        auto value = colon == raw.npos ? string() : trim(std::string_view(raw).substr(colon + 1));
        result.push_back({std::move(key), std::move(value), std::move(raw), number});
    }
    return result;
}

bool valid_utf8(std::string_view text) {
    for (size_t i = 0; i < text.size();) {
        auto lead = static_cast<unsigned char>(text[i++]);
        if (lead < 128) {
            if (lead == 0) return false;
            continue;
        }
        unsigned count = lead >= 0xf0 ? 3 : lead >= 0xe0 ? 2 : 1;
        if (lead < 0xc2 || lead > 0xf4 || i + count > text.size()) return false;
        unsigned point = lead & (0x7f >> (count + 1));
        for (unsigned j = 0; j < count; ++j) {
            auto next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xc0) != 0x80) return false;
            point = (point << 6) | (next & 0x3f);
        }
        if ((count == 2 && point < 0x800) || (count == 3 && point < 0x10000) ||
            (point >= 0xd800 && point <= 0xdfff) || point > 0x10ffff) return false;
    }
    return true;
}

bool html_payload(const Response& response) {
    auto head = lower(trim(std::string_view(response.body).substr(0, 512)));
    if (head.starts_with("\xef\xbb\xbf")) head = trim(std::string_view(head).substr(3));
    while (head.starts_with("<!--")) {
        const auto end = head.find("-->");
        if (end == string::npos) break;
        head = trim(std::string_view(head).substr(end + 3));
    }
    const auto mime = lower(response.header("content-type"));
    return head.starts_with("<!doctype html") || head.starts_with("<html") ||
           head.starts_with("<head") || head.starts_with("<body") ||
           ((mime.starts_with("text/html") || mime.starts_with("application/xhtml+xml")) &&
            head.starts_with('<'));
}

bool successful_file(const Url& url, const Response& response, const string& name, size_t limit,
                     Report& report) {
    auto evidence = response_evidence(response);
    if (response.error.empty() && (response.status == 404 || response.status == 410)) {
        report.add("info", name + ".missing", url.absolute, "Optional /" + name + ".txt was not found.",
                   {}, 0, {}, evidence);
        return false;
    }
    if (!response.error.empty() || response.status != 200) {
        report.complete = false;
        report.add("warning", name + ".fetch", url.absolute, "Expected HTTP 200 to read this file.",
                   {}, 0, "Check the status, redirect and response headers.", evidence);
        return false;
    }
    if (!response.redirects.empty()) report.add("info", name + ".redirect", url.absolute, "The file URL redirects.",
                                               {}, 0, {}, evidence);
    if (response.truncated) {
        report.complete = false;
        report.add("warning", name + ".byte_limit", url.absolute,
                   "File exceeded the " + std::to_string(limit / 1024) + " KiB audit limit.",
                   {}, 0, "Reduce file size so consumers and validators can read the entire file.", evidence);
        return false;
    }
    if (html_payload(response)) {
        report.add("error", name + ".html_fallback", url.absolute, "The endpoint returned an HTML document.",
                   {}, 0, "Check for an SPA fallback, sign-in page, or custom HTTP 200 error page.", evidence);
        return false;
    }
    if (!valid_utf8(response.body)) {
        report.add("error", name + ".invalid_utf8", url.absolute, "The file contains invalid UTF-8 or NUL bytes.",
                   {}, 0, "Serve the file as UTF-8 plain text.", evidence);
        return false;
    }
    auto mime = lower(response.header("content-type"));
    if (!mime.starts_with("text/plain") && (name != "llms" || !mime.starts_with("text/markdown")))
        report.add("warning", name + ".mime", url.absolute, "Unexpected Content-Type for this endpoint.", {}, 0,
                   "Serve a text response with a UTF-8 charset.", evidence);
    return true;
}

struct Link {
    Url url;
    unsigned line;
    string label, reference;
};

bool heading(std::string_view line, size_t level) {
    return line.size() > level && line[level] == ' ' && line.substr(0, level).find_first_not_of('#') == line.npos;
}

std::string_view list_body(std::string_view line) {
    if (line.starts_with("- ") || line.starts_with("* ") || line.starts_with("+ ")) return line.substr(2);
    auto digit = line.find_first_not_of("0123456789");
    if (digit != line.npos && digit > 0 && (line.substr(digit).starts_with(". ") ||
                                          line.substr(digit).starts_with(") "))) return line.substr(digit + 2);
    return {};
}

size_t closing(std::string_view line, size_t index, char open, char close) {
    unsigned depth = 1;
    for (; index < line.size(); ++index) {
        if (line[index] == '\\') ++index;
        else if (line[index] == open) ++depth;
        else if (line[index] == close && --depth == 0) return index;
    }
    return line.npos;
}

std::optional<Link> parse_link(std::string_view item, const string& base, unsigned number) {
    if (!item.starts_with('[')) return std::nullopt;
    auto bracket = closing(item, 1, '[', ']');
    if (bracket == item.npos || bracket == 1 || !item.substr(bracket).starts_with("](")) return std::nullopt;
    auto end = closing(item, bracket + 2, '(', ')');
    if (end == item.npos) return std::nullopt;
    auto destination = trim(item.substr(bracket + 2, end - bracket - 2));
    if (destination.starts_with('<')) {
        auto angle = destination.find('>');
        if (angle == string::npos) return std::nullopt;
        destination = destination.substr(1, angle - 1);
    } else {
        destination = destination.substr(0, destination.find_first_of(" \t"));
    }
    string unescaped;
    for (size_t i = 0; i < destination.size(); ++i) {
        if (destination[i] == '\\' && i + 1 < destination.size() &&
            (destination[i + 1] == '(' || destination[i + 1] == ')')) ++i;
        unescaped += destination[i];
    }
    auto url = parse_url(unescaped, base);
    if (!url) return std::nullopt;
    auto reference = url->absolute;
    if (url->fragment) reference += unescaped.substr(unescaped.find('#'));
    return Link{*url, number, trim(item.substr(1, bracket - 1)), reference};
}
}

std::vector<SitemapDirective> robots_sitemaps(const Response& response) {
    std::vector<SitemapDirective> found;
    if (response.status != 200 || !response.error.empty() || html_payload(response)) return found;
    std::set<string> seen;
    for (const auto& line : robots_lines(response.body)) {
        if (line.key != "sitemap") continue;
        auto url = parse_url(line.value);
        if (url && !url->fragment && seen.insert(url->absolute).second) found.push_back({*url, line.number});
    }
    return found;
}

void audit_robots(const Url& url, const Response& response, const Options& options, Report& report) {
    auto item = response_evidence(response);
    item["type"] = "robots";
    item["url"] = url.absolute;
    item["bytes"] = static_cast<Json::UInt64>(response.body.size());
    item["probes"] = Value(Json::arrayValue);
    if (!successful_file(url, response, "robots", robots_limit, report)) {
        report.crawl_files.append(item);
        return;
    }
    auto emit = [&](string severity, string code, string message, unsigned line, string fix = {}) {
        report.add(severity, "robots." + code, url.absolute, message, url.absolute, line, fix);
    };
    bool seen_agent = false, group_has_rules = false;
    unsigned group_line = 0, rules = 0, sitemap_count = 0;
    std::set<string> agents, sitemaps;
    std::map<string, std::pair<string, unsigned>> patterns;
    for (const auto& line : robots_lines(response.body)) {
        auto key = line.key;
        if (key == "user-agent") {
            if (group_has_rules) {
                patterns.clear();
                agents.clear();
                group_has_rules = false;
                seen_agent = false;
            }
            if (!seen_agent) group_line = line.number;
            if (line.value.empty() || (line.value != "*" && !std::ranges::all_of(line.value, [](unsigned char ch) {
                    return std::isalnum(ch) || ch == '-' || ch == '_';
                }))) {
                emit("warning", "invalid_agent", "User-agent is empty or contains unexpected characters.", line.number);
            } else {
                if (!agents.insert(lower(line.value)).second)
                    emit("info", "duplicate_agent", "User-agent is repeated in this group.", line.number);
                seen_agent = true;
            }
        } else if (key == "allow" || key == "disallow") {
            if (!seen_agent) emit("warning", "ungrouped_rule", "Crawl rule appears before a valid User-agent.", line.number);
            group_has_rules = true;
            if (line.value.empty()) continue;
            if (!line.value.starts_with('/') || line.value.find_first_of(" \t") != string::npos) {
                emit("warning", "invalid_path", "Rule path should start with / and encode literal whitespace.", line.number);
                continue;
            }
            ++rules;
            auto [entry, added] = patterns.emplace(line.value, std::pair{key, line.number});
            if (!added) {
                bool duplicate = entry->second.first == key;
                emit("info", duplicate ? "duplicate_rule" : "conflicting_rule",
                     duplicate ? "Rule repeats line " + std::to_string(entry->second.second) + "."
                               : "Allow and Disallow share the same pattern. Google gives Allow precedence.", line.number);
            }
            if (auto end = line.value.find('$'); end != string::npos && end + 1 != line.value.size())
                emit("info", "misplaced_anchor", "A $ inside a pattern is not an end anchor.", line.number);
            for (size_t i = 0; i < line.value.size(); ++i) {
                if (line.value[i] != '%') continue;
                if (i + 2 >= line.value.size() || !std::isxdigit(static_cast<unsigned char>(line.value[i + 1])) ||
                    !std::isxdigit(static_cast<unsigned char>(line.value[i + 2]))) {
                    emit("info", "invalid_percent_escape", "Rule contains a percent sign without two hex digits.", line.number);
                    break;
                }
                i += 2;
            }
        } else if (key == "sitemap") {
            auto sitemap = parse_url(line.value);
            if (!sitemap || sitemap->fragment) emit("warning", "invalid_sitemap", "Sitemap directive needs an absolute HTTP(S) URL without a fragment.", line.number);
            else if (!sitemaps.insert(sitemap->absolute).second)
                emit("info", "duplicate_sitemap", "Sitemap directive is repeated.", line.number);
            else ++sitemap_count;
        } else if (key == "content-signal" || key == "agentmap") {
            if (line.value.empty()) emit("warning", "empty_extension", "Optional extension directive has no value.", line.number);
            else emit("info", "extension_directive", "Optional extension does not alter core crawl rules: " + key, line.number);
        } else if (key == "crawl-delay" || key == "noindex") {
            emit("info", "google_unsupported_directive", line.key + " has no effect on Googlebot in robots.txt.", line.number);
        } else if (key.empty()) {
            emit("warning", "malformed_line", "Expected a directive name followed by a colon.", line.number);
        } else {
            emit("info", "unknown_directive", "Directive is outside the core robots.txt rules: " + key, line.number);
        }
    }
    if (seen_agent && !group_has_rules) emit("info", "empty_group", "Final User-agent group contains no Allow or Disallow rules.", group_line);
    if (rules == 0) emit("info", "no_effective_path_rules", "No nonempty crawl path rules were found.", 0);
    if (sitemap_count == 0) emit("info", "no_sitemap", "No usable Sitemap directive was found.", 0);
    item["rules"] = rules;
    item["sitemaps"] = sitemap_count;
    auto probes = options.robots_probes;
    if (probes.empty()) probes.push_back("/");
    auto bots = options.bots;
    if (bots.empty()) bots.push_back("Googlebot");
    for (const auto& bot : bots) {
        auto ruleset = crawler_rules(response.body, bot);
        for (const auto& target : probes) {
            auto probe = parse_url(target, url.origin + "/");
            if (!probe || probe->origin != url.origin || probe->fragment)
                throw std::runtime_error("--robots-path must resolve to a URL on the audited origin without a fragment: " + target);
            Value result;
            result["url"] = probe->absolute;
            result["agent"] = bot;
            auto rule = blocking_rule(ruleset, probe->path + (probe->query.empty() ? "" : "?" + probe->query));
            result["allowed"] = !rule;
            if (rule) {
                result["line"] = rule->line;
                result["rule"] = rule->pattern;
                report.add("warning", "robots.probe_disallowed", probe->absolute, "robots.txt disallows this path for " + bot + ".",
                           url.absolute, rule->line, "Check that this matches the intended crawler policy.", result);
            }
            item["probes"].append(result);
        }
    }
    report.crawl_files.append(item);
}

void audit_llms(const Url& url, const Url& root, const Options& options, const std::set<string>& origins,
                const Response& root_robots, Report& report, const HttpCache& cache) {
    auto response = fetch(url, origins, options.timeout, llms_limit, cache);
    auto item = response_evidence(response);
    item["type"] = "llms";
    item["url"] = url.absolute;
    item["bytes"] = static_cast<Json::UInt64>(response.body.size());
    item["links"] = Value(Json::arrayValue);
    if (!successful_file(url, response, "llms", llms_limit, report)) {
        report.crawl_files.append(item);
        return;
    }
    auto issue = [&](string severity, string code, string message, unsigned line, string fix = {}) {
        report.add(severity, "llms." + code, url.absolute, message, url.absolute, line, fix);
    };
    if (response.body.size() > 64 * 1024)
        issue("info", "large_file", "The file exceeds 64 KiB, which uses more agent context.", 0,
              "Keep major links in the index and put detail in linked documents.");
    if (response.body.starts_with("\xef\xbb\xbf")) response.body.erase(0, 3);
    std::istringstream input(response.body);
    string raw, base = response.final_url, section;
    unsigned line = 0, section_line = 0, section_links = 0, headings = 0;
    bool started = false, summary = false, base_declared = false, before_details = true, list_started = false;
    char fence = 0;
    size_t fence_length = 0;
    std::vector<Link> links;
    std::set<string> sections;
    while (std::getline(input, raw)) {
        ++line;
        auto text = trim(raw);
        if (text.empty()) continue;
        if (!started) {
            started = true;
            if (!heading(text, 1)) issue("error", "missing_h1", "The first nonblank line must be the project H1.", line, "Begin with # Project name.");
        }
        if (text.starts_with("```") || text.starts_with("~~~")) {
            size_t length = text.find_first_not_of(text[0]);
            if (length == text.npos) length = text.size();
            if (!fence) {
                fence = text.front();
                fence_length = length;
            } else if (fence == text.front() && length >= fence_length && length == text.size()) {
                fence = 0;
            }
            continue;
        }
        if (fence) continue;
        if (heading(text, 1)) {
            if (++headings > 1) issue("warning", "duplicate_h1", "Only one project H1 is expected.", line);
            if (headings == 1) item["title"] = text.substr(2);
        } else if (text.starts_with("Base URL:")) {
            if (base_declared || !section.empty() || !before_details)
                issue("warning", "base_position", "Base URL belongs once in the top section before detailed notes.", line);
            auto parsed = parse_url(trim(std::string_view(text).substr(9)));
            if (!parsed || parsed->fragment || !parsed->query.empty())
                issue("error", "invalid_base", "Base URL needs an absolute HTTP(S) URL without query or fragment.", line);
            else if (!base_declared && section.empty() && before_details) {
                base = parsed->absolute;
                if (!base.ends_with('/')) base += '/';
            }
            base_declared = true;
        } else if (heading(text, 2)) {
            if (!section.empty() && section_links == 0)
                issue("info", "empty_section", "File-list section has no valid resource links.", section_line);
            section = text.substr(3);
            section_line = line;
            section_links = 0;
            list_started = false;
            if (!sections.insert(lower(section)).second)
                issue("info", "duplicate_section", "This section heading is repeated.", line);
        } else if (section.empty()) {
            if (text.starts_with('>') && before_details && !base_declared) summary = true;
            else before_details = false;
        } else if (auto listed = list_body(text); !listed.empty()) {
            list_started = true;
            auto link = parse_link(listed, base, line);
            if (!link || link->label.empty())
                issue("warning", "invalid_list_link", "File-list item should start with a labelled inline HTTP(S) link.", line,
                      "Use - [Name](guide.md) followed by optional notes.");
            else {
                ++section_links;
                links.push_back(std::move(*link));
            }
        } else if (list_started && !raw.starts_with(' ') && !raw.starts_with('\t')) {
            issue("info", "unexpected_section_content", "Content appears after the resource list started.", line);
        }
    }
    if (!started) issue("error", "missing_h1", "The file is empty and needs a project H1.", 0);
    if (fence) issue("warning", "unclosed_fence", "A code fence does not close before end of file.", line);
    if (!summary) issue("info", "missing_summary", "Optional project summary is missing from the top section.", 0);
    if (!section.empty() && section_links == 0)
        issue("info", "empty_section", "File-list section has no valid resource links.", section_line);
    if (links.empty()) issue("info", "no_links", "No curated resource links were found in H2 sections.", 0);
    std::map<string, unsigned> unique;
    std::map<string, unsigned> checked_destinations;
    unsigned skipped_scope = 0, skipped_budget = 0;
    std::vector<Url> live_targets;
    std::map<string, size_t> live_index;
    for (const auto& link : links) {
        if (origins.contains(link.url.origin) && live_targets.size() < options.max_llms_links &&
            live_index.try_emplace(link.url.absolute, live_targets.size()).second) live_targets.push_back(link.url);
    }
    std::function<void(size_t)> progress;
    if (options.progress && !live_targets.empty()) {
        options.step("llms-links", {}, 0, live_targets.size());
        progress = [&](size_t completed) { options.step("llms-links", {}, completed, live_targets.size()); };
    }
    auto responses = fetch_batch(live_targets, origins, options.timeout, 8 * 1024, options.jobs, true, cache, progress);
    std::map<string, RobotsRules> link_rules;
    if (root_robots.status == 200 && !root_robots.truncated && root_robots.error.empty() && !html_payload(root_robots)) {
        for (const auto& bot : options.bots) link_rules.try_emplace(bot, crawler_rules(root_robots.body, bot));
    }
    std::map<string, size_t> controls;
    std::vector<Url> pending;
    std::vector<std::optional<size_t>> control_for(responses.size());
    // live_targets preserves first appearance, including across duplicate links.
    for (size_t i = 0; i < responses.size(); ++i) {
        const auto& candidate = responses[i];
        if (!candidate.error.empty()) continue;
        if (candidate.status != 200 || candidate.truncated || candidate.body.empty() ||
            (!lower(candidate.header("content-type")).starts_with("text/html") && !html_payload(candidate))) continue;
        auto final = parse_url(candidate.final_url);
        if (!final) continue;
        auto folder = final->path.substr(0, final->path.rfind('/') + 1);
        auto file = std::string_view(final->path).substr(folder.size());
        auto dot = file.rfind('.');
        auto suffix = dot == file.npos ? string() : string(file.substr(dot));
        if (suffix.size() > 12) suffix.clear();
        // One control request per route shape, with a fixed budget per file.
        auto control = final->origin + folder + "site-audit-missing-497da971" + suffix;
        if (control == final->absolute || live_index.contains(control)) continue;
        auto existing = controls.find(control);
        if (existing == controls.end()) {
            if (pending.size() >= 8) continue;
            auto target = parse_url(control);
            if (!target) continue;
            existing = controls.emplace(control, pending.size()).first;
            pending.push_back(std::move(*target));
        }
        control_for[i] = existing->second;
    }
    const auto probes = fetch_batch(pending, origins, options.timeout, 8 * 1024, options.jobs, true, cache);
    auto fallback = [&](size_t i) -> const Response* {
        if (!control_for[i]) return nullptr;
        const auto& candidate = responses[i];
        const auto& missing = probes[*control_for[i]];
        return missing.error.empty() && missing.status == 200 && !missing.truncated &&
               (missing.final_url == candidate.final_url || missing.body == candidate.body) ? &missing : nullptr;
    };
    for (const auto& link : links) {
        auto [seen, added] = unique.emplace(link.reference, link.line);
        if (!added) {
            issue("info", "duplicate_link", "Resource URL already appeared on line " + std::to_string(seen->second) + ".", link.line);
            continue;
        }
        Value entry;
        entry["url"] = link.reference;
        entry["line"] = link.line;
        entry["label"] = link.label;
        if (std::ranges::find(options.preview_origins, link.url.origin) != options.preview_origins.end())
            report.add("warning", "policy.preview_llms_url", link.reference, "Curated link points to a configured preview origin.",
                       url.absolute, link.line, "Publish the public resource URL.");
        if (link.url.origin == root.origin) {
            for (const auto& [bot, rules] : link_rules) {
                if (auto rule = blocking_rule(rules,
                        link.url.path + (link.url.query.empty() ? "" : "?" + link.url.query))) {
                    Value evidence;
                    evidence["agent"] = bot;
                    evidence["robots_line"] = rule->line;
                    evidence["robots_rule"] = rule->pattern;
                    report.add("info", "llms.link_robots_disallowed", link.url.absolute,
                               "A curated resource is disallowed for " + bot + ".", url.absolute, link.line, {}, evidence);
                }
            }
        }
        if (!origins.contains(link.url.origin)) {
            ++skipped_scope;
            entry["checked"] = false;
        } else if (!live_index.contains(link.url.absolute)) {
            ++skipped_budget;
            entry["checked"] = false;
        } else {
            const auto index = live_index.at(link.url.absolute);
            const auto& linked = responses[index];
            entry["checked"] = true;
            entry["response"] = response_evidence(linked);
            if (!linked.error.empty() || linked.status < 200 || linked.status >= 300) {
                report.incomplete_urls.insert(link.url.absolute);
                report.add("warning", "llms.link_fetch", link.url.absolute, "Curated link did not return a successful HTTP response.",
                           url.absolute, link.line, "Fix the destination or update the link to the current resource.", entry["response"]);
            } else {
                if (!linked.redirects.empty()) report.add("info", "llms.link_redirect", link.url.absolute,
                    "Curated link redirects.", url.absolute, link.line, "Link directly to the final URL.", entry["response"]);
                if ((link.url.path.ends_with(".md") || link.url.path.ends_with(".txt")) &&
                     (lower(linked.header("content-type")).starts_with("text/html") || html_payload(linked)))
                    report.add("warning", "llms.link_html_fallback", link.url.absolute, "A text resource returned HTML.",
                               url.absolute, link.line, "Check that the raw Markdown or text route is deployed.", entry["response"]);
                if (auto match = fallback(index)) {
                    Value evidence = entry["response"];
                    evidence["control_response"] = response_evidence(*match);
                    report.add("warning", "llms.link_soft_404", link.url.absolute,
                               "Curated resource returned the same HTML as a missing-route probe.", url.absolute, link.line,
                               "Check deployment and fallback routing for this resource.", evidence);
                }
                auto [other, first] = checked_destinations.emplace(linked.final_url, link.line);
                if (!first && !link.url.fragment) issue("info", "duplicate_destination",
                                  "Another curated link reaches the same final URL from line " + std::to_string(other->second) + ".", link.line);
            }
        }
        item["links"].append(entry);
    }
    if (skipped_budget && options.max_llms_links) {
        report.complete = false;
        issue("info", "link_budget", "The audit skipped " + std::to_string(skipped_budget) + " in-scope links at the configured budget.", 0);
    }
    item["checked_links"] = static_cast<unsigned>(responses.size());
    item["fallback_probes"] = static_cast<unsigned>(probes.size());
    item["out_of_scope_links"] = skipped_scope;
    item["unchecked_at_budget"] = skipped_budget;
    report.crawl_files.append(item);
}
