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
                unsigned point = 0;
                if (entity == "amp") point = '&';
                else if (entity == "quot") point = '"';
                else if (entity == "apos") point = 39;
                else if (entity == "lt") point = '<';
                else if (entity == "gt") point = '>';
                else if (entity == "nbsp") point = 160;
                else if (entity == "ndash") point = 8211;
                else if (entity == "mdash") point = 8212;
                else if (entity == "hellip") point = 8230;
                else if (entity == "copy") point = 169;
                else if (entity == "reg") point = 174;
                else if (entity == "eacute") point = 233;
                else if (entity == "aring") point = 229;
                else if (entity == "auml") point = 228;
                else if (entity == "ouml") point = 246;
                else if (entity.starts_with('#')) {
                    entity.remove_prefix(1);
                    int base = 10;
                    if (entity.starts_with('x') || entity.starts_with('X')) {
                        entity.remove_prefix(1);
                        base = 16;
                    }
                    const auto parsed = std::from_chars(entity.data(), entity.data() + entity.size(), point, base);
                    if (parsed.ec != std::errc{} || parsed.ptr != entity.data() + entity.size()) point = 0;
                    else if (!point || point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff)) point = 0xfffd;
                }
                if (point) {
                    const auto append = [&](unsigned byte) { output += static_cast<char>(byte); };
                    if (point < 0x80) append(point);
                    else if (point < 0x800) {
                        append(0xc0 | (point >> 6));
                        append(0x80 | (point & 0x3f));
                    } else {
                        if (point < 0x10000) append(0xe0 | (point >> 12));
                        else {
                            append(0xf0 | (point >> 18));
                            append(0x80 | ((point >> 12) & 0x3f));
                        }
                        append(0x80 | ((point >> 6) & 0x3f));
                        append(0x80 | (point & 0x3f));
                    }
                    i = stop;
                    continue;
                }
            }
        }
        output += input[i];
    }
    return output;
}

bool has_rel(string rel, const string& wanted) {
    std::istringstream input(lower(std::move(rel)));
    string name;
    while (input >> name) if (name == wanted) return true;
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
    string base, title, description;
    std::vector<string> canonicals;
    std::vector<std::pair<string, string>> alternates;
    bool noindex = false, complete = false;
    Value setup;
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

HtmlHead read_head(const Response& response, bool collect_setup = false) {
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
            const auto content = pos;
            auto tag = "</" + name;
            do {
                pos = folded.find(tag, pos);
                if (pos == body.npos) break;
                auto after = pos + tag.size();
                if (after == body.size() || space(body[after]) || body[after] == '>') break;
                pos = after;
            } while (true);
            if (pos == body.npos) break;
            if (name == "title" && !templates && result.title.empty())
                result.title = trim(decode_attribute(body.substr(content, std::min<size_t>(pos - content, 2048))));
            continue;
        }
        if (templates) continue;
        if (name == "base" && result.base.empty() && attrs.contains("href")) result.base = attrs["href"];
        else if (name == "link") {
            if (has_rel(attrs["rel"], "canonical")) result.canonicals.push_back(attrs["href"]);
            if (has_rel(attrs["rel"], "alternate") && !attrs["hreflang"].empty())
                result.alternates.emplace_back(lower(attrs["hreflang"]), attrs["href"]);
            if (collect_setup && result.setup["links"].size() < 60) {
                for (const auto* role : {"icon", "apple-touch-icon", "apple-touch-icon-precomposed", "mask-icon", "manifest"}) {
                    if (!has_rel(attrs["rel"], role)) continue;
                    Value link;
                    link["role"] = role;
                    for (const auto* field : {"href", "type", "sizes", "media", "color"})
                        if (auto match = attrs.find(field); match != attrs.end())
                            link[field] = match->second.substr(0, 2048);
                    result.setup["links"].append(std::move(link));
                }
            }
        }
        else if (name == "meta") {
            auto scope = lower(trim(attrs["name"]));
            if (scope == "description" && result.description.empty())
                result.description = trim(std::string_view(attrs["content"]).substr(0, 2048));
            if ((scope == "robots" || scope == "googlebot") && noindex(attrs["content"], false)) result.noindex = true;
            if (collect_setup) {
                if (scope.empty()) scope = lower(trim(attrs["property"]));
                if (scope.starts_with("og:") || scope.starts_with("twitter:") || scope == "theme-color" ||
                    scope == "description" || scope == "viewport") {
                    auto& metadata = result.setup["metadata"];
                    if (metadata.size() < 32 && !metadata.isMember(scope))
                        metadata[scope] = trim(std::string_view(attrs["content"]).substr(0, 2048));
                }
            }
        }
    }
    result.complete = !response.truncated;
    return result;
}

std::vector<string> header_canonicals(const Response& response, std::vector<std::pair<string, string>>& alternates) {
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
            bool canonical = false, alternate = false, anchor = false;
            string language;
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
                if (name == "rel") {
                    canonical = has_rel(parameter, "canonical");
                    alternate = has_rel(parameter, "alternate");
                }
                if (name == "hreflang") language = lower(parameter);
                if (name == "anchor") anchor = true;
            }
            if (canonical && !anchor) result.emplace_back(uri);
            if (alternate && !anchor && !language.empty()) alternates.emplace_back(language, string(uri));
            if (!raw.empty()) raw.remove_prefix(1);
        }
    }
    return result;
}
}

void check_indexing(const Url& url, const Response& response, const Options& options,
                    const string& sitemap, unsigned line, const std::map<string, string>& alternates, Value& page, Report& report) {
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
        indexing["title"] = head.title;
        indexing["description"] = head.description;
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
    std::vector<std::pair<string, string>> http_alternates;
    inspect(header_canonicals(response, http_alternates), "http_link", response.final_url);
    auto check_alternates = [&](const auto& signals, const string& location, const string& relative_to) {
        for (const auto& [language, raw] : signals) {
            auto expected = alternates.find(language);
            auto target = parse_url(raw, relative_to);
            if (expected == alternates.end() || !target || target->absolute == expected->second) continue;
            Value evidence;
            evidence["hreflang"] = language;
            evidence["surface"] = location;
            evidence["alternate_url"] = target->absolute;
            evidence["sitemap_alternate"] = expected->second;
            finding("warning", "hreflang.surface_conflict", "Sitemap and page metadata disagree on an alternate URL.",
                    "Use the same alternate URL for this language in both places.", evidence);
        }
    };
    check_alternates(http_alternates, "http_link", response.final_url);
    check_alternates(head.alternates, "html_head", base ? base->absolute : response.final_url);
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

Value document_setup_head(const Response& response) {
    auto head = read_head(response, true);
    auto base = head.base.empty() ? std::nullopt : parse_url(head.base, response.final_url);
    head.setup["base_url"] = base ? base->absolute : response.final_url;
    head.setup["head_complete"] = head.complete;
    return head.setup;
}

bool html_response(const Response& response) {
    auto mime = lower(response.header("content-type"));
    auto head = lower(trim(std::string_view(response.body).substr(0, 256)));
    return mime.starts_with("text/html") || mime.starts_with("application/xhtml+xml") ||
           head.starts_with("<!doctype html") || head.starts_with("<html");
}

string classify_payload(const Response& response) {
    if (response.header("cf-mitigated") == "challenge") return "edge_challenge";
    if (!response.error.empty()) return "transport_error";
    if (response.status < 200 || response.status >= 300) return "http_error";
    if (response.body.starts_with("\x1f\x8b")) return "gzip";
    if (html_response(response)) {
        auto body = lower(response.body.substr(0, 16384));
        if (body.find("cf-chl-") != string::npos || body.find("/cdn-cgi/challenge-platform") != string::npos)
            return "edge_challenge";
        return "html";
    }
    auto content = trim(response.body.substr(0, 512));
    if (content.starts_with("\xef\xbb\xbf")) content.erase(0, 3);
    return content.starts_with('<') ? "xml" : content.empty() ? "empty" : "text";
}

std::vector<string> document_links(const Response& response) {
    std::vector<string> targets;
    if (!html_response(response)) return targets;
    auto folded = lower(response.body);
    std::string_view body(response.body);
    auto base = response.final_url;
    bool base_seen = false;
    std::vector<string> hrefs;
    for (size_t pos = 0; (pos = body.find('<', pos)) != body.npos;) {
        if (body.substr(pos).starts_with("<!--")) {
            auto end = body.find("-->", pos + 4);
            if (end == body.npos) break;
            pos = end + 3;
            continue;
        }
        auto start = ++pos;
        while (pos < body.size() && std::isalnum(static_cast<unsigned char>(body[pos]))) ++pos;
        if (pos == start || (pos < body.size() && !space(body[pos]) && body[pos] != '>' && body[pos] != '/')) continue;
        auto name = folded.substr(start, pos - start);
        auto attrs = scan_attributes(body, pos);
        if (pos < body.size() && body[pos] == '>') ++pos;
        if (name == "script" || name == "style" || name == "template" || name == "textarea") {
            auto end = folded.find("</" + name, pos);
            if (end == body.npos) break;
            pos = end + 2 + name.size();
        } else if (name == "base" && !base_seen && attrs.contains("href")) {
            if (auto parsed = parse_url(attrs["href"], base)) base = parsed->absolute;
            base_seen = true;
        } else if (name == "a" && attrs.contains("href") && !attrs["href"].starts_with('#')) {
            hrefs.push_back(trim(attrs["href"]));
        }
    }
    for (const auto& href : hrefs)
        if (auto target = parse_url(href, base)) targets.push_back(target->absolute);
    return targets;
}

void capture_source_text(const Response& response, Value& page) {
    if (!page["indexing"]["html_head_complete"].isBool()) return;
    const std::string_view body(response.body);
    const auto folded = lower(response.body);
    string result;
    size_t pos = 0;
    bool in_body = false;
    bool limited = response.truncated;
    while (pos < body.size()) {
        auto tag = body.find('<', pos);
        if (tag == body.npos) tag = body.size();
        if (in_body && tag > pos) {
            for (char ch : decode_attribute(body.substr(pos, std::min<size_t>(8192, tag - pos)))) {
                if (space(ch)) {
                    if (!result.empty() && result.back() != ' ') result += ' ';
                } else result += ch;
                if (result.size() >= 8192) break;
            }
            if (result.size() >= 8192) { limited = true; break; }
        }
        if (tag == body.size()) break;
        pos = tag + 1;
        if (body.substr(tag).starts_with("<!--")) {
            auto end = body.find("-->", tag + 4);
            if (end == body.npos) break;
            pos = end + 3;
            continue;
        }
        bool closing = pos < body.size() && body[pos] == '/';
        if (closing) ++pos;
        const auto start = pos;
        while (pos < body.size() && (std::isalnum(static_cast<unsigned char>(body[pos])) || body[pos] == '-')) ++pos;
        if (pos == start) continue;
        const auto name = folded.substr(start, pos - start);
        scan_attributes(body, pos);
        if (pos < body.size() && body[pos] == '>') ++pos;
        if (name == "body" || (!closing && (name == "main" || name == "article" || name == "div" ||
                                          name == "p" || name == "h1" || name == "header"))) in_body = !closing;
        if (!closing && (name == "script" || name == "style" || name == "template" || name == "head" ||
                         name == "noscript" || name == "textarea" || name == "svg")) {
            auto end = folded.find("</" + name, pos);
            if (end == body.npos) break;
            pos = end;
        }
        static const std::set<string> blocks{"address","article","aside","blockquote","br","caption","dd",
            "details","div","dl","dt","fieldset","figcaption","figure","footer","form","h1","h2","h3","h4",
            "h5","h6","header","hr","li","main","nav","ol","p","pre","section","summary","table","tbody","td","th","tr","ul"};
        if (in_body && blocks.contains(name) && !result.empty() && result.back() != ' ') result += ' ';
    }
    // A byte cap can cut a UTF-8 code point.
    if (limited && result.size() >= 8192) {
        while (!result.empty() && (static_cast<unsigned char>(result.back()) & 0xc0) == 0x80) result.pop_back();
        if (!result.empty() && static_cast<unsigned char>(result.back()) >= 0xc0) result.pop_back();
    }
    page["source_text"] = trim(result);
    page["source_text_limited"] = limited;
}
