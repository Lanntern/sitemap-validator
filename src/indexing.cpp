#include "audit.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <sstream>

namespace {
bool space(char ch) {
    return std::isspace(static_cast<unsigned char>(ch));
}

string decode_attribute(std::string_view input) {
    string output;
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '&') {
            auto stop = input.find(';', i + 1);
            if (stop != input.npos && stop - i <= 12) {
                auto entity = input.substr(i + 1, stop - i - 1);
                char ch = 0;
                if (entity == "amp") ch = '&';
                else if (entity == "quot") ch = '"';
                else if (entity == "apos") ch = '\'';
                else if (entity == "lt") ch = '<';
                else if (entity == "gt") ch = '>';
                else if (entity.starts_with('#')) {
                    entity.remove_prefix(1);
                    int base = 10;
                    if (entity.starts_with('x') || entity.starts_with('X')) {
                        entity.remove_prefix(1);
                        base = 16;
                    }
                    unsigned point = 0;
                    auto parsed = std::from_chars(entity.data(), entity.data() + entity.size(), point, base);
                    if (parsed.ec == std::errc{} && parsed.ptr == entity.data() + entity.size() &&
                        point >= 32 && point < 127) ch = static_cast<char>(point);
                }
                if (ch) {
                    output += ch;
                    i = stop;
                    continue;
                }
            }
        }
        output += input[i];
    }
    return output;
}

bool rel_canonical(string rel) {
    std::istringstream input(lower(std::move(rel)));
    string name;
    while (input >> name) if (name == "canonical") return true;
    return false;
}

bool noindex(const string& content, bool agent_prefix) {
    std::istringstream directives(lower(content));
    string word;
    bool applies = true;
    while (std::getline(directives, word, ',')) {
        if (agent_prefix) {
            if (auto colon = word.find(':'); colon != string::npos) {
                auto prefix = trim(std::string_view(word).substr(0, colon));
                if (prefix == "unavailable_after" || prefix.starts_with("max-")) continue;
                applies = prefix == "googlebot";
                word.erase(0, colon + 1);
            }
        }
        word = trim(word);
        if (applies && (word == "noindex" || word == "none")) return true;
    }
    return false;
}

struct HtmlHead {
    string base;
    std::vector<string> canonicals;
    bool noindex = false, complete = false;
};

std::map<string, string> scan_attributes(std::string_view body, size_t& pos) {
    std::map<string, string> attrs;
    while (pos < body.size()) {
        while (pos < body.size() && (space(body[pos]) || body[pos] == '/')) ++pos;
        if (pos == body.size() || body[pos] == '>' || body[pos] == '<') break;
        size_t start = pos++;
        while (pos < body.size() && !space(body[pos]) &&
               std::string_view("/=<>").find(body[pos]) == body.npos) ++pos;
        auto name = lower(string(body.substr(start, pos - start)));
        while (pos < body.size() && space(body[pos])) ++pos;
        string value;
        if (pos < body.size() && body[pos] == '=') {
            ++pos;
            while (pos < body.size() && space(body[pos])) ++pos;
            if (pos == body.size()) break;
            auto quote = body[pos];
            if (quote == '"' || quote == '\'') {
                auto end = body.find(quote, ++pos);
                if (end == body.npos) {
                    pos = body.size();
                    break;
                }
                value = decode_attribute(body.substr(pos, end - pos));
                pos = end + 1;
            } else {
                start = pos;
                while (pos < body.size() && !space(body[pos]) && body[pos] != '>') ++pos;
                value = decode_attribute(body.substr(start, pos - start));
            }
        }
        attrs.try_emplace(std::move(name), std::move(value));
    }
    return attrs;
}

HtmlHead read_head(const Response& response) {
    HtmlHead result;
    std::string_view body(response.body);
    auto folded = lower(response.body);
    size_t pos = 0;
    unsigned templates = 0;
    while ((pos = body.find('<', pos)) != body.npos) {
        if (body.substr(pos).starts_with("<!--")) {
            auto end = body.find("-->", pos + 4);
            if (end == body.npos) break;
            pos = end + 3;
            continue;
        }
        ++pos;
        bool closing = pos < body.size() && body[pos] == '/';
        if (closing) ++pos;
        size_t start = pos;
        while (pos < body.size() && (std::isalnum(static_cast<unsigned char>(body[pos])) || body[pos] == '-')) ++pos;
        if (start == pos || (pos < body.size() && !space(body[pos]) && body[pos] != '>' && body[pos] != '/')) continue;
        auto name = folded.substr(start, pos - start);
        auto attrs = scan_attributes(body, pos);
        if (pos == body.size()) break;
        if (body[pos] == '>') ++pos;
        if ((closing && name == "head" && !templates) || (!closing && !templates && (name == "body" || name == "main" || name == "div" ||
             name == "p" || name == "h1" || name == "header" || name == "nav"))) {
            result.complete = true;
            return result;
        }
        if (name == "template") {
            if (!closing) ++templates;
            else if (templates) --templates;
            continue;
        }
        if (closing) continue;
        if (name == "script" || name == "style" || name == "title" || name == "noscript") {
            auto tag = "</" + name;
            do {
                pos = folded.find(tag, pos);
                if (pos == body.npos) break;
                auto after = pos + tag.size();
                if (after == body.size() || space(body[after]) || body[after] == '>') break;
                pos = after;
            } while (true);
            if (pos == body.npos) break;
            continue;
        }
        if (templates) continue;
        if (name == "base" && result.base.empty() && attrs.contains("href")) result.base = attrs["href"];
        else if (name == "link" && rel_canonical(attrs["rel"])) result.canonicals.push_back(attrs["href"]);
        else if (name == "meta") {
            auto scope = lower(trim(attrs["name"]));
            if ((scope == "robots" || scope == "googlebot") && noindex(attrs["content"], false)) result.noindex = true;
        }
    }
    result.complete = !response.truncated;
    return result;
}

std::vector<string> header_canonicals(const Response& response) {
    std::vector<string> result;
    auto values = response.headers.find("link");
    if (values == response.headers.end()) return result;
    for (const auto& value : values->second) {
        std::string_view raw(value);
        while (!raw.empty()) {
            auto start = raw.find('<');
            auto end = start == raw.npos ? raw.npos : raw.find('>', start + 1);
            if (end == raw.npos) break;
            auto uri = raw.substr(start + 1, end - start - 1);
            raw.remove_prefix(end + 1);
            bool canonical = false, anchor = false;
            while (!raw.empty() && raw.front() != ',') {
                if (raw.front() != ';') {
                    raw.remove_prefix(1);
                    continue;
                }
                raw.remove_prefix(1);
                auto separator = raw.find_first_of("=;,");
                auto name = lower(trim(raw.substr(0, separator)));
                if (separator == raw.npos) { raw = {}; break; }
                char delimiter = raw[separator];
                raw.remove_prefix(separator);
                if (delimiter != '=') continue;
                raw.remove_prefix(1);
                while (!raw.empty() && space(raw.front())) raw.remove_prefix(1);
                string parameter;
                if (raw.starts_with('"')) {
                    raw.remove_prefix(1);
                    while (!raw.empty() && raw.front() != '"') {
                        if (raw.starts_with('\\')) raw.remove_prefix(1);
                        if (!raw.empty()) {
                            parameter += raw.front();
                            raw.remove_prefix(1);
                        }
                    }
                    if (!raw.empty()) raw.remove_prefix(1);
                } else {
                    auto stop = raw.find_first_of(";,");
                    parameter = trim(raw.substr(0, stop));
                    raw.remove_prefix(stop == raw.npos ? raw.size() : stop);
                }
                if (name == "rel") canonical = rel_canonical(parameter);
                if (name == "anchor") anchor = true;
            }
            if (canonical && !anchor) result.emplace_back(uri);
            if (!raw.empty()) raw.remove_prefix(1);
        }
    }
    return result;
}
}

void check_indexing(const Url& url, const Response& response, const Options& options,
                    const string& sitemap, unsigned line, Value& page, Report& report) {
    if (!response.error.empty() || response.status < 200 || response.status >= 300) return;
    auto finding = [&](string severity, string code, string message, string fix, const Value& evidence) {
        report.add(severity, code, url.absolute, message, sitemap, line, fix, evidence);
    };
    bool header_noindex = false;
    if (auto values = response.headers.find("x-robots-tag"); values != response.headers.end()) {
        header_noindex = std::ranges::any_of(values->second, [](const auto& value) { return noindex(value, true); });
    }
    Value indexing;
    indexing["header_noindex"] = header_noindex;
    auto mime = lower(response.header("content-type"));
    auto html = mime.starts_with("text/html") || mime.starts_with("application/xhtml+xml");
    auto head = html ? read_head(response) : HtmlHead{};
    if (html) {
        indexing["html_head_complete"] = head.complete;
        indexing["html_noindex"] = head.noindex;
    }
    indexing["canonicals"] = Value(Json::arrayValue);
    std::set<string> targets;
    auto base = parse_url(head.base, response.final_url);
    auto inspect = [&](const std::vector<string>& candidates, const string& source, const string& relative_to) {
        for (const auto& raw : candidates) {
            Value candidate;
            candidate["source"] = source;
            candidate["declared"] = raw;
            auto target = parse_url(trim(raw), relative_to);
            if (!target || target->fragment) {
                finding("warning", "page.invalid_canonical", "Canonical declaration is empty or invalid.",
                        "Supply one usable canonical URL.", candidate);
            } else {
                candidate["target"] = target->absolute;
                targets.insert(target->absolute);
                if (std::ranges::find(options.preview_origins, target->origin) != options.preview_origins.end())
                    finding("error", "policy.preview_canonical", "Canonical declaration points to a configured preview origin.",
                            "Generate canonical URLs using the public site origin.", candidate);
            }
            indexing["canonicals"].append(candidate);
        }
    };
    inspect(header_canonicals(response), "http_link", response.final_url);
    inspect(head.canonicals, "html_head", base ? base->absolute : response.final_url);
    if (targets.size() > 1)
        finding("warning", "page.canonical_conflict", "This page declares conflicting canonical URLs.",
                "Choose one canonical destination across HTTP and HTML.", indexing);
    else if (!sitemap.empty() && !targets.empty() && *targets.begin() != url.absolute)
        finding("warning", "page.sitemap_canonical_mismatch", "The sitemap URL declares a different canonical destination.",
                "List the canonical URL or correct the canonical declaration.", indexing);
    if (header_noindex)
        finding("warning", "page.header_noindex", "X-Robots-Tag asks Google or all crawlers to exclude this URL.",
                "Align URL inclusion and indexing policy.", indexing);
    if (head.noindex)
        finding("warning", "page.meta_noindex", "The HTML robots meta tag excludes this URL from indexing.",
                "Align URL inclusion and indexing policy.", indexing);
    if (options.expect_indexable && (header_noindex || head.noindex))
        finding("error", "policy.noindex", "An expected public URL carries a noindex directive.",
                "Check whether preview indexing settings reached production.", indexing);
    page["indexing"] = std::move(indexing);
}
