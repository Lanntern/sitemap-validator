#include "lab_metrics.hpp"
#include "audit.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <ctime>
#include <chrono>
#include <fstream>
#include <regex>

#ifdef __APPLE__
Value macos_spelling(std::string_view text, const string& language, const std::set<string>& ignored);
#endif

namespace {
constexpr unsigned day = 86400;
constexpr unsigned year = 365 * day;

string read(const Value& object, const char* key) {
    return object[key].isString() ? object[key].asString() : string();
}

std::optional<unsigned> seconds(std::string_view text) {
    auto number = trim(text);
    if (number.size() > 2 && number.front() == '"' && number.back() == '"')
        number = number.substr(1, number.size() - 2);
    unsigned value = 0;
    const auto parsed = std::from_chars(number.data(), number.data() + number.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size()) return std::nullopt;
    return value;
}

struct Policy {
    std::optional<unsigned> age, shared_age;
    bool revalidate = false, store = true, immutable = false, private_cache = false;
};

Policy policy(const Value& headers) {
    Policy result;
    const auto directives = lower(read(headers, "cache-control"));
    bool seen_max_age = false, seen_shared_age = false;
    size_t i = 0;
    while (i < directives.size()) {
        auto end = directives.find(',', i);
        const auto part = std::string_view(directives).substr(i, end == string::npos ? end : end - i);
        const auto eq = part.find('=');
        const auto key = trim(part.substr(0, eq));
        if (key == "no-cache") result.revalidate = true;
        if (key == "no-store") result.store = false;
        if (key == "immutable") result.immutable = true;
        if (key == "private") result.private_cache = true;
        if (key == "s-maxage") {
            result.shared_age = seen_shared_age || eq == string::npos ? std::nullopt : seconds(part.substr(eq + 1));
            seen_shared_age = true;
        }
        if (key == "max-age") {
            result.age = seen_max_age || eq == string::npos ? std::nullopt : seconds(part.substr(eq + 1));
            seen_max_age = true;
        }
        if (end == string::npos) break;
        i = end + 1;
    }
    if (!seen_max_age) {
        const auto expires = curl_getdate(read(headers, "expires").c_str(), nullptr);
        auto date = curl_getdate(read(headers, "date").c_str(), nullptr);
        if (date == -1) date = std::time(nullptr);
        if (expires != -1) result.age = static_cast<unsigned>(std::clamp(std::difftime(expires, date), 0.0, double(year * 100)));
    }
    if (trim(read(headers, "vary")) == "*") result.revalidate = true;
    return result;
}

string location(const string& address) {
    const auto parsed = parse_url(address);
    if (!parsed) return {};
    return parsed->path.substr(parsed->path.rfind('/') + 1);
}

// Rank by observed network cost, never by speculative time or byte savings.
string provider(const string& address, const string& origin) {
    auto parsed = parse_url(address);
    if (!parsed) return {};
    if (parsed->origin == "https://static.cloudflareinsights.com" ||
        parsed->path.starts_with("/cdn-cgi/")) return "CDN managed";
    return parsed->origin != origin ? "Other origin" : "";
}

void transfer_checks(const Url& page, const string& origin, const Value& assets, Value& result, Report& report) {
    std::vector<const Value*> ranked;
    Json::UInt64 total = 0;
    for (const auto& asset : assets) {
        if (!asset["cold_transfer_bytes"].isUInt64()) continue;
        total += asset["cold_transfer_bytes"].asUInt64();
        ranked.push_back(&asset);
    }
    if (ranked.empty()) return;
    auto bytes = [](const Value* a) { return (*a)["cold_transfer_bytes"].asUInt64(); };
    std::stable_sort(ranked.begin(), ranked.end(), [&](auto a, auto b) { return bytes(a) > bytes(b); });
    result["bytes"] = total;
    result["measured"] = static_cast<unsigned>(ranked.size());
    result["observed"] = assets.size();
    unsigned emitted = 0;
    for (const auto* item : ranked) {
        const auto& asset = *item;
        const auto size = bytes(item);
        const auto type = read(asset, "type");
        const auto& hint = asset["timing_hint"];
        const auto& headers = asset["headers"];
        const auto encoding = lower(trim(read(headers, "content-encoding")));
        const auto mime = lower(read(headers, "content-type"));
        const bool script = type == "Script", css = type == "Stylesheet";
        const bool text = (script && (mime.contains("javascript") || mime.contains("ecmascript"))) ||
                          (css && mime.starts_with("text/css")) || mime.starts_with("image/svg+xml");
        const auto address = read(asset, "url");
        auto flag = [&](const char* rule, const char* message, const char* fix, Value evidence = {}) {
            if (emitted++ >= 40) return;
            evidence["transfer_bytes"] = size;
            evidence["observed_on"].append(page.absolute);
            const auto owner = provider(address, origin);
            if (!owner.empty()) evidence["provider"] = owner;
            report.add(owner.empty() && string(rule)!="blocking" ? "warning" : "info", string("performance.asset_") + rule, address, message, {}, 0,
                       owner.empty() ? fix : "Provider managed by default. If you control this asset, review its delivery configuration.", evidence);
        };
        if (hint["lazy_lcp"].asBool())
            flag("lazy_lcp", "The largest paint image uses lazy loading.",
                 "Remove loading=lazy from this image. Expose its URL in the initial HTML and consider fetchpriority=high.");
        if (asset["network_requests"].asUInt() > 1) {
            Value evidence;
            evidence["requests"] = asset["network_requests"];
            flag("repeated", "The same URL transferred more than once during initial load.",
                 "Check duplicate imports, preload credentials, request destinations and response variation before removing requests.", evidence);
        }
        if (text && size >= 16 * 1024 && (encoding.empty() || encoding == "identity") && asset["network_requests"].asUInt() == 1)
            flag("compression", "A text asset transferred without compression.",
                 "Enable Brotli or gzip for this MIME type at the origin or CDN. Verify Content-Encoding and Vary: Accept-Encoding.");
        if ((script || css) && hint["blocking_ms"].isNumeric() && hint["blocking_ms"].asDouble() >= 100) {
            Value evidence;
            evidence["request_duration_ms"] = hint["blocking_ms"];
            flag("blocking", "A render-blocking request took at least 100 ms.",
                 script ? "Use defer for ordered scripts that can wait for HTML parsing. Check dependencies before using async."
                        : "Keep first-view styles critical. Split unrelated rules by route or media query and check for unstyled content.", evidence);
        }
        if (type == "Image" && mime.starts_with("image/") && !mime.starts_with("image/svg") &&
            size >= 50 * 1024 && hint["ratio"].isNumeric() && hint["ratio"].asDouble() >= 2 && !hint["uncertain"].asBool()) {
            Value evidence;
            evidence["source_pixels"] = hint["intrinsic"];
            evidence["display_pixels"] = hint["display"];
            flag("oversized", "This raster image is at least twice the displayed dimensions.",
                 "Generate smaller variants and set srcset and sizes for this layout. Keep the original for zoom or larger screens.", evidence);
        }
    }
    if (emitted > 40) result["omitted"] = emitted - 40;
}

int cache_checks(const Url& page, const string& final_origin, const Value& assets, Value& result, Report& report) {
    static const std::regex version(R"((?:^|[._-])(?:[0-9a-f]{8,}|[0-9]+\.[0-9]+\.[0-9]+|v[0-9]+)(?:[._-]|$))", std::regex::icase);
    static const std::regex build_hash(R"(-([A-Za-z0-9_-]{8,16})\.[A-Za-z0-9]+$)");
    unsigned missed = 0, short_lived = 0, mutable_long = 0, emitted = 0;
    result["assets"] = Value(Json::arrayValue);
    constexpr auto safe_cache =
        "For assets shared by all visitors, put a content hash or release version in the filename, "
        "update references on deploy, and use Cache-Control: public, max-age=31536000, immutable. "
        "Keep personalized responses private and HTML revalidatable.";
    for (const auto& asset : assets) {
        auto evidence = asset;
        evidence.removeMember("timing_hint");
        const auto address = read(asset, "url");
        const auto parsed = parse_url(address);
        const auto settings = policy(asset["headers"]);
        const auto age = seconds(read(asset["headers"], "age")).value_or(0);
        const auto filename = location(address);
        std::smatch hash;
        const bool hashed_build = std::regex_search(filename, hash, build_hash) &&
            std::ranges::any_of(hash[1].str(), [](unsigned char ch) { return ch >= 'A' && ch <= 'Z'; }) &&
            std::ranges::any_of(hash[1].str(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
        const bool versioned = std::regex_search(filename, version) || hashed_build;
        evidence["versioned_filename"] = versioned;
        evidence["immutable"] = settings.immutable;
        evidence["private"] = settings.private_cache;
        if (settings.shared_age && !settings.private_cache && settings.store)
            evidence["shared_freshness_seconds"] = *settings.shared_age;
        const auto owner = provider(address, final_origin.empty() ? page.origin : final_origin);
        evidence["third_party"] = !owner.empty();
        if (!owner.empty()) evidence["provider"] = owner;
        if (settings.age) {
            evidence["freshness_seconds"] = *settings.age;
            evidence["remaining_freshness_seconds"] = *settings.age - std::min(*settings.age, age);
        }
        const bool editable = !evidence["third_party"].asBool();
        string code, message;
        if (!settings.store || settings.revalidate || !settings.age || *settings.age <= age) {
            if (editable) ++missed;
            code = "cache.asset_not_fresh";
            message = "This static asset has no explicit reusable freshness for a repeat visit.";
        } else if (*settings.age < year) {
            if (editable) ++short_lived;
            code = "cache.asset_short_ttl";
            message = "This static asset's freshness lifetime is below the strict one-year target.";
        } else if (!versioned) {
            if (editable) ++mutable_long;
            code = "cache.long_ttl_unversioned";
            message = "This long-cached asset has no recognized version or content hash in its filename.";
        } else if (!settings.immutable) {
            if (editable) ++mutable_long;
            code = "cache.versioned_without_immutable";
            message = "This versioned asset has no immutable directive.";
        }
        const auto add_issue = [&](const string& rule, const string& reason, const string& advice, const char* severity) {
            Value row;
            row["rule"] = rule;
            row["reason"] = reason;
            row["fix"] = advice;
            evidence["issues"].append(row);
            if (emitted++ >= 120) return;
            auto details = evidence;
            details.removeMember("issues");
            details["finding"] = rule;
            details["observed_on"].append(page.absolute);
            report.add(severity, rule, address, reason, {}, 0, advice, details);
        };
        if (!code.empty()) {
            evidence["finding"] = code;
            string reason = message, advice = safe_cache;
            if (code == "cache.asset_not_fresh") {
                if (!settings.store) reason = "Cache-Control: no-store prevents storing the asset.";
                else if (settings.revalidate) reason = "The policy requires validation or prevents reuse on each visit.";
                else if (!settings.age) reason = "The asset has no valid explicit freshness lifetime.";
                else reason = "Measured cache age has reached or exceeded the asset’s freshness lifetime.";
            } else if (code == "cache.asset_short_ttl" && versioned) {
                advice = "Keep the versioned URL and increase max-age to 31536000. Use immutable if the URL changes whenever the bytes change.";
            } else if (code == "cache.long_ttl_unversioned") {
                advice = "Add a content hash to the filename and update references. Keep the existing long lifetime after versioning the URL.";
            } else if (code == "cache.versioned_without_immutable") {
                advice = "Add immutable if every content change produces a new URL.";
            }
            if (!editable)
                advice = "Provider policy. No site change needed unless you manage this origin.";
            if (settings.private_cache)
                advice = "Keep private responses private. Set a longer browser lifetime only if it is appropriate for this representation.";
            add_issue(code, reason, advice, !editable ? "info" : code == "cache.asset_not_fresh" ? "error" : "warning");
        }
        if (parsed && editable && settings.store && !settings.private_cache) {
            auto vary = "," + lower(read(asset["headers"], "vary")) + ",";
            vary.erase(std::remove_if(vary.begin(), vary.end(), [](unsigned char ch) { return ch == ' ' || ch == '\t'; }), vary.end());
            if (vary.find(",cookie,") != string::npos || vary.find(",user-agent,") != string::npos ||
                vary.find(",authorization,") != string::npos)
                add_issue("cache.high_cardinality_vary", "The asset varies by a request field with many possible values.",
                          "Keep variants needed for correctness. Measure whether the other variants reduce cache reuse.", "warning");
        }
        result["assets"].append(std::move(evidence));
    }
    result["unfresh"] = missed;
    result["short_ttl"] = short_lived;
    result["versioning_warnings"] = mutable_long;
    if (emitted > 120) report.add("warning", "cache.report_limit", page.absolute,
        "Some cache findings are listed only in the asset evidence.", {}, 0, "Inspect the cache asset table for the remaining URLs.");
    return std::min(100, static_cast<int>(missed * 16 + short_lived * 8 + mutable_long * 10));
}

// Only count resource time after the first byte. Early hints can overlap TTFB.
Value paint_phases(const Value& sample) {
    for (const auto* key : {"ttfb_ms", "lcp_start", "lcp_end", "lcp_ms"})
        if (!sample[key].isNumeric()) return {};
    const double first = sample["ttfb_ms"].asDouble(), start = sample["lcp_start"].asDouble();
    const double end = sample["lcp_end"].asDouble(), paint = sample["lcp_ms"].asDouble();
    if (first < 0 || first > paint || start < 0 || end < start || end <= 0 || end > paint) return {};
    const auto address = read(sample, "lcp_url");
    if (address.size() > 4096 || !(address.starts_with("https://") || address.starts_with("http://"))) return {};
    const auto asset = parse_url(address);
    if (!asset) return {};
    Value phases;
    phases["resource"] = asset->absolute;
    phases["server_ms"] = first;
    phases["delay_ms"] = std::max(first, start) - first;
    phases["load_ms"] = std::max(first, end) - std::max(first, start);
    phases["render_ms"] = paint - std::max(first, end);
    return phases;
}

int timing(const Url& page, const Value& rendered, Value& result, Report& report) {
    const auto phases = paint_phases(rendered);
    if (!phases.isNull()) result["paint"] = phases;
    int penalty = 0, observed = 0;
    for (const auto& metric : lab::metrics) {
        const auto& value = rendered[metric.key];
        result[metric.key] = value;
        if (!value.isNumeric()) continue;
        ++observed;
        if (value.asDouble() <= metric.warning) continue;
        const bool within_margin = metric.is_near_miss(value.asDouble());
        const bool error = value.asDouble() > metric.error;
        penalty += metric.deduction(value.asDouble());
        Value evidence;
        evidence["metric"] = metric.label;
        evidence["value"] = value;
        evidence["strict_budget"] = metric.warning;
        evidence["samples"] = rendered["sample_counts"][metric.key];
        evidence["margin"] = value.asDouble() - metric.warning;
        evidence["margin_percent"] = 100 * (value.asDouble() - metric.warning) / metric.warning;
        const char* guidance = metric.guidance;
        if (std::string_view(metric.key) == "lcp_ms" && phases.isObject()) {
            evidence["paint"] = phases;
            const auto peak = std::max({phases["server_ms"].asDouble(), phases["delay_ms"].asDouble(),
                                        phases["load_ms"].asDouble(), phases["render_ms"].asDouble()});
            if (peak == phases["render_ms"].asDouble())
                guidance = "The resource was ready before it appeared. Check render-blocking CSS, long tasks and visibility transitions.";
            else if (peak == phases["load_ms"].asDouble())
                guidance = "Resource loading took the most time. Check transfer size, responsive image variants and CDN delivery.";
            else if (peak == phases["delay_ms"].asDouble())
                guidance = "The request started late. Check lazy loading, initial markup and fetch priority for the LCP resource.";
            else guidance = "The first byte took the most time. Check redirects, edge cache hits and origin latency.";
            result["paint"]["guidance"] = guidance;
        }
        report.add(within_margin ? "near_miss" : error ? "error" : "warning", string("performance.") + metric.key, page.absolute,
                   string(metric.label) + (within_margin ? " was within 5% above target." : " exceeded the strict lab budget."), {}, 0, guidance, evidence);
    }
    result["observed_metrics"] = observed;
    return observed == 4 ? std::min(100, penalty) : -1;
}

// Exact expansion of the finite English typo patterns. Build once at compile
// time. A hash collision never counts as a spelling match.
constexpr std::string_view english_typo(std::string_view key) {
    struct Entry { std::string_view word, suggestion; };
    constexpr auto slot = [](std::string_view word) {
        unsigned hash = 0;
        for (unsigned char c : word) hash = hash * 31 + c;
        return hash % 512;
    };
    static constexpr auto table = [slot] {
        constexpr Entry entries[] = {
            {"accomodate", "accommodate"},
            {"accomodated", "accommodated"},
            {"accomodates", "accommodates"},
            {"acommodate", "accommodate"},
            {"acommodated", "accommodated"},
            {"acommodates", "accommodates"},
            {"acomodate", "accommodate"},
            {"acomodated", "accommodated"},
            {"acomodates", "accommodates"},
            {"availabel", "available"},
            {"availible", "available"},
            {"avaliable", "available"},
            {"beacuse", "because"},
            {"becasue", "because"},
            {"becuase", "because"},
            {"compatability", "compatibility"},
            {"compatibilty", "compatibility"},
            {"definately", "definitely"},
            {"definatly", "definitely"},
            {"definetely", "definitely"},
            {"definitly", "definitely"},
            {"dependancies", "dependencies"},
            {"dependencys", "dependencies"},
            {"descripton", "description"},
            {"descriptons", "descriptions"},
            {"documantation", "documentation"},
            {"documentaion", "documentation"},
            {"enviornment", "environment"},
            {"enviornmental", "environmental"},
            {"enviornmentally", "environmentally"},
            {"enviornments", "environments"},
            {"enviroment", "environment"},
            {"enviromental", "environmental"},
            {"enviromentally", "environmentally"},
            {"enviroments", "environments"},
            {"existance", "existence"},
            {"existense", "existence"},
            {"foriegn", "foreign"},
            {"foriegner", "foreigner"},
            {"foriegners", "foreigners"},
            {"freind", "friend"},
            {"freindly", "friendly"},
            {"freinds", "friends"},
            {"freindship", "friendship"},
            {"freindships", "friendships"},
            {"goverment", "government"},
            {"govermental", "governmental"},
            {"goverments", "governments"},
            {"imediately", "immediately"},
            {"immediatly", "immediately"},
            {"independant", "independent"},
            {"independantly", "independently"},
            {"informaiton", "information"},
            {"infromation", "information"},
            {"instalation", "installation"},
            {"instalations", "installations"},
            {"lenght", "length"},
            {"lenghts", "lengths"},
            {"maintainance", "maintenance"},
            {"maintenence", "maintenance"},
            {"managment", "management"},
            {"neccessary", "necessary"},
            {"necesary", "necessary"},
            {"necesssary", "necessary"},
            {"occured", "occurred"},
            {"occurence", "occurrence"},
            {"occurences", "occurrences"},
            {"occuring", "occurring"},
            {"ocurred", "occurred"},
            {"ocurrence", "occurrence"},
            {"ocurrences", "occurrences"},
            {"ocurring", "occurring"},
            {"perfomance", "performance"},
            {"perfomances", "performances"},
            {"prefered", "preferred"},
            {"priviledge", "privilege"},
            {"priviledged", "privileged"},
            {"priviledges", "privileges"},
            {"recieve", "receive"},
            {"recieved", "received"},
            {"reciever", "receiver"},
            {"recievers", "receivers"},
            {"recieves", "receives"},
            {"recieving", "receiving"},
            {"recomend", "recommend"},
            {"recomendation", "recommendation"},
            {"recomendations", "recommendations"},
            {"recomended", "recommended"},
            {"recomending", "recommending"},
            {"recomends", "recommends"},
            {"refrence", "reference"},
            {"refrenced", "referenced"},
            {"refrences", "references"},
            {"responsability", "responsibility"},
            {"responsibilty", "responsibility"},
            {"secuirty", "security"},
            {"securty", "security"},
            {"seperate", "separate"},
            {"seperated", "separated"},
            {"seperately", "separately"},
            {"seperates", "separates"},
            {"seperating", "separating"},
            {"seperation", "separation"},
            {"seperations", "separations"},
            {"signficant", "significant"},
            {"signficantly", "significantly"},
            {"simmilar", "similar"},
            {"simmilarly", "similarly"},
            {"succesful", "successful"},
            {"succesfully", "successfully"},
            {"successfull", "successful"},
            {"successfullly", "successfully"},
            {"sucessful", "successful"},
            {"sucessfully", "successfully"},
            {"tommorow", "tomorrow"},
            {"tommorrow", "tomorrow"},
            {"tomorow", "tomorrow"},
            {"udpated", "updated"},
            {"updatd", "updated"},
            {"visiblity", "visibility"},
            {"wierd", "weird"},
            {"wierder", "weirder"},
            {"wierdest", "weirdest"},
            {"wierdly", "weirdly"},
        };
        std::array<Entry, 512> index{};
        static_assert(std::size(entries) < index.size() / 2);
        for (auto entry : entries) {
            auto i = slot(entry.word);
            while (!index[i].word.empty()) {
                if (index[i].word == entry.word) throw "Duplicate typo";
                i = (i + 1) % index.size();
            }
            index[i] = entry;
        }
        return index;
    }();
    if (key.size() < 5 || key.size() > 20) return {};
    for (auto i = slot(key); !table[i].word.empty(); i = (i + 1) % table.size())
        if (table[i].word == key) return table[i].suggestion;
    return {};
}

std::map<string, string> dictionary(const Options& options) {
    std::map<string, string> result;
    if (options.typo_dictionary.empty()) return result;
    std::ifstream input(utf8_path(options.typo_dictionary), std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size < 0 || size > 4 * 1024 * 1024) throw std::runtime_error("Cannot open typo dictionary (maximum 4 MiB).");
    input.seekg(0);
    for (string line; std::getline(input, line);) {
        const auto sep = line.find("->");
        if (sep == string::npos) continue;
        auto word = lower(trim(std::string_view(line).substr(0, sep)));
        auto replacements = trim(std::string_view(line).substr(sep + 2));
        if (!word.empty() && word.size() < 80 && !replacements.empty() && replacements.size() < 300)
            result.insert_or_assign(std::move(word), std::move(replacements));
    }
    return result;
}

void copy_checks(const Options& options, const Url& url, const Value& rendered, Value& copy, Report& report) {
    const auto text = read(rendered, "text");
    const auto language = lower(read(rendered, "language"));
    std::set<string> ignored;
#ifdef __APPLE__
    bool system_spelling = false;
#endif
    if (!options.copy_style.empty()) try {
        const auto style = read_json(utf8_path(options.copy_style));
#ifdef __APPLE__
        system_spelling = style.isObject() && style["system_spelling"].isBool() && style["system_spelling"].asBool();
#endif
        if (style.isObject())
            for (const auto& entry : style["ignore"]) if (entry.isString()) ignored.insert(lower(entry.asString()));
    } catch (const std::exception&) {
        // The editorial checks below report the malformed file.
    }
    std::set<string> known;
    const bool english = language == "en" || language.starts_with("en-");
    if ((english || !options.typo_dictionary.empty()) && !text.empty()) {
        try {
            const auto replacements = dictionary(options);
            struct Match { string example, excerpt, suggestion; unsigned count = 0; };
            std::map<string, Match> reported;
            // Keep each whitespace-delimited token intact so URL paths, email,
            // filenames, Unicode names and identifiers never become isolated words.
            constexpr std::string_view space = " \t\r\n\f\v", punctuation = ".,;:!?\"'()[]{}";
            const std::string_view input(text);
            for (size_t pos = 0; pos < input.size();) {
                const auto start = input.find_first_not_of(space, pos);
                if (start == input.npos) break;
                pos = input.find_first_of(space, start);
                auto token = input.substr(start, pos - start);
                const auto left = token.find_first_not_of(punctuation);
                if (left == token.npos) continue;
                token = token.substr(left, token.find_last_not_of(punctuation) - left + 1);
                if (token.size() < 2 || token.size() >= 80 ||
                    token.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ'-") != token.npos ||
                    token.substr(1).find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != token.npos) continue;
                const auto key = lower(string(token));
                if (ignored.contains(key) || (!reported.contains(key) && reported.size() >= 60)) continue;
                const auto it = replacements.find(key);
                std::string_view suggestion;
                if (it != replacements.end()) suggestion = it->second;
                else if (english) suggestion = english_typo(key);
                if (suggestion.empty() || suggestion == key) continue;
                auto& row = reported[key];
                if (row.count++ > 0) continue;
                row.example = token;
                row.suggestion = suggestion;
                if (token.front() >= 'A' && token.front() <= 'Z' && row.suggestion.front() >= 'a' && row.suggestion.front() <= 'z')
                    row.suggestion.front() -= 'a' - 'A';
                const auto offset = start + left;
                auto begin = offset > 24 ? offset - 24 : 0;
                auto end = std::min(text.size(), offset + token.size() + 24);
                while (begin && (text[begin] & 0xc0) == 0x80) --begin;
                while (end < text.size() && (text[end] & 0xc0) == 0x80) ++end;
                row.excerpt = text.substr(begin, end - begin);
            }
            for (const auto& [key, row] : reported) {
                known.insert(key);
                Value evidence;
                evidence["matched"] = row.example;
                evidence["suggestion"] = row.suggestion;
                evidence["count"] = row.count;
                evidence["excerpt"] = row.excerpt;
                report.add("warning", "copy.possible_typo", url.absolute, row.example + " → " + row.suggestion,
                           {}, 0, "Check the spelling in context before replacing it.", evidence);
            }
            copy["possible_typos"] = static_cast<unsigned>(reported.size());
        } catch (const std::exception& error) {
            report.add("warning", "copy.dictionary_unavailable", url.absolute, error.what());
        }
    }

#ifdef __APPLE__
    if (system_spelling && !text.empty()) {
        known.insert(ignored.begin(), ignored.end());
        const auto spelling = macos_spelling(text, language, known);
        if (spelling["locale"].isString()) {
            copy["system_dictionary"] = spelling["locale"];
            for (const auto& item : spelling["matches"]) {
                report.add("warning", "copy.dictionary_spelling", url.absolute,
                           "Possible spelling issue: " + read(item, "matched"), {}, 0,
                           "Check the selected language and context. Add intentional terms to the project’s spelling exceptions.", item);
            }
            copy["dictionary_matches"] = spelling["matches"].size();
        }
    }
#endif
    if (!options.copy_style.empty() && !text.empty()) try {
        const auto style = read_json(utf8_path(options.copy_style));
        const auto requested_locale = lower(read(style, "language"));
        const auto& forms = style["preferred"];
        if ((requested_locale.empty() || language == requested_locale ||
             language.starts_with(requested_locale + "-")) && forms.isObject()) {
            const auto folded = lower(text);
            unsigned checked = 0;
            const auto word_char = [](unsigned char ch) {
                return ch >= 128 || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
            };
            for (const auto& variant : forms.getMemberNames()) {
                const auto wanted = read(forms, variant.c_str());
                if (variant.empty() || wanted.empty() || wanted == variant || variant.size() > 120 || ++checked > 200) continue;
                const auto needle = lower(variant);
                unsigned count = 0;
                Value examples(Json::arrayValue);
                size_t start = 0;
                while ((start = folded.find(needle, start)) != string::npos) {
                    const auto end = start + needle.size();
                    if ((start == 0 || !word_char(folded[start-1])) &&
                        (end == folded.size() || !word_char(folded[end])) &&
                        text.compare(start, needle.size(), wanted) != 0 &&
                        (needle == lower(wanted) || text.compare(start, needle.size(), variant) == 0)) {
                        ++count;
                        if (examples.size() < 5) examples.append(text.substr(start, needle.size()));
                    }
                    start = end;
                }
                if (!count) continue;
                Value row;
                row["preferred"] = wanted;
                row["count"] = count;
                row["examples"] = std::move(examples);
                report.add("warning", "copy.preferred_form", url.absolute, "Visible copy uses a different editorial form.", {}, 0,
                           "Use the preferred form from the project’s style file.", row);
            }
        }
    } catch (const std::exception& error) {
        report.add("warning", "copy.style_unavailable", url.absolute, error.what());
    }
    auto& formats = copy["date_formats"];
    formats = Value(Json::objectValue);
    // Every supported date contains a four-digit year. Search only around
    // those runs, leaving context for both word boundaries. Merge overlaps
    // so regex traversal stays linear and no date can be counted twice.
    using Range = std::pair<size_t, size_t>;
    std::vector<Range> windows;
    constexpr size_t margin = 24; // longest date is "September 30, 2000"
    size_t digits = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        digits = text[i] >= '0' && text[i] <= '9' ? digits + 1 : 0;
        if (digits < 4) continue;
        const size_t start = i > margin ? i - margin : 0;
        const size_t end = std::min(text.size(), i + margin);
        if (!windows.empty() && windows.back().second >= start) windows.back().second = end;
        else windows.emplace_back(start, end);
    }
    if (windows.empty()) return;
    auto matches = [&](const Range& window, const std::regex& pattern) {
        return std::sregex_iterator(text.begin() + window.first, text.begin() + window.second, pattern);
    };
    static const std::regex date(R"(\b([0-9]{4}-[0-9]{2}-[0-9]{2}|[0-9]{1,2}[/\.][0-9]{1,2}[/\.][0-9]{4})\b)");
    auto count = [&](const string& format, const string& example) {
        auto& row = formats[format];
        row["count"] = row["count"].asUInt() + 1;
        if (row["examples"].size() < 5) row["examples"].append(example);
    };
    for (const auto& window : windows) for (auto it = matches(window, date); it != std::sregex_iterator(); ++it) {
        const auto raw = it->str();
        string format;
        if (raw[4] == '-') {
            const auto y = std::stoi(raw.substr(0,4)), m = std::stoi(raw.substr(5,2)), d = std::stoi(raw.substr(8,2));
            if (!std::chrono::year_month_day(std::chrono::year(y), std::chrono::month(m), std::chrono::day(d)).ok()) continue;
            format = "YYYY-MM-DD";
        } else {
            const auto separator = raw[raw.find_first_of("/.")];
            const auto first = raw.find(separator), second = raw.find(separator, first + 1);
            if (second == string::npos || raw.find_first_of("/.", first + 1) != second) continue;
            const auto a = std::stoi(raw.substr(0, first)), b = std::stoi(raw.substr(first + 1, second - first - 1));
            const auto y = std::stoi(raw.substr(second + 1));
            const auto valid = [y](int m, int d) { return std::chrono::year_month_day(
                std::chrono::year(y), std::chrono::month(m), std::chrono::day(d)).ok(); };
            if (separator == '.') {
                if (!valid(b,a)) continue;
                format = "DD.MM.YYYY";
            } else if (valid(a,b) && valid(b,a)) {
                format = "slash date (day/month ambiguous)";
            } else if (valid(b,a)) format = "DD/MM/YYYY";
            else if (valid(a,b)) format = "MM/DD/YYYY";
            else continue;
        }
        count(format, raw);
    }
    const string months = "(Jan(?:uary)?|Feb(?:ruary)?|Mar(?:ch)?|Apr(?:il)?|May|Jun(?:e)?|Jul(?:y)?|"
                          "Aug(?:ust)?|Sep(?:tember)?|Oct(?:ober)?|Nov(?:ember)?|Dec(?:ember)?)";
    static const std::regex day_month("\\b([0-9]{1,2}) " + months + " ([0-9]{4})\\b", std::regex::icase);
    static const std::regex month_day("\\b" + months + " ([0-9]{1,2}),? ([0-9]{4})\\b", std::regex::icase);
    auto named = [&](const std::regex& pattern, bool day_first) {
        constexpr std::string_view names = "janfebmaraprmayjunjulaugsepoctnovdec";
        for (const auto& window : windows) for (auto it = matches(window, pattern); it != std::sregex_iterator(); ++it) {
            const auto month = lower((*it)[day_first ? 2 : 1].str());
            const auto d = std::stoi((*it)[day_first ? 1 : 2].str());
            const auto y = std::stoi((*it)[3].str());
            const auto m = static_cast<unsigned>(names.find(month.substr(0, 3)) / 3 + 1);
            if (!std::chrono::year_month_day(std::chrono::year(y), std::chrono::month(m), std::chrono::day(d)).ok()) continue;
            const auto format = day_first ? (month.size() == 3 ? "D MMM YYYY" : "D MMMM YYYY") :
                                            (month.size() == 3 ? "MMM D, YYYY" : "MMMM D, YYYY");
            count(format, it->str());
        }
    };
    named(day_month, true);
    named(month_day, false);
}
}

Value audit_quality(const Options& options, const Url& url, const Value& rendered, const Value& assets,
                    const Value& axe, Report& report) {
    Value result;
    if (!assets.empty()) transfer_checks(url, read(rendered, "page_origin").empty() ? url.origin : read(rendered, "page_origin"), assets, result["transfer"], report);
    const auto network_penalty = cache_checks(url, read(rendered, "page_origin"), assets, result["cache"], report);
    const auto timing_penalty = timing(url, rendered, result["lab"], report);
    if (assets.size() < 1500 && std::ranges::any_of(result["cache"]["assets"],
            [](const Value& asset){return !asset["third_party"].asBool();}))
        result["cache"]["score"] = 100 - network_penalty;
    if (assets.size() >= 1500)
        report.add("warning", "cache.observation_limit", url.absolute, "The browser asset observation limit was reached.");
    if (timing_penalty >= 0) result["lab"]["score"] = 100 - timing_penalty;
    if (axe["violations"].isArray()) {
        result["accessibility"] = axe;
        int penalty = 0;
        for (const auto& rule : axe["violations"]) {
            const auto impact = read(rule, "impact");
            const bool high = impact == "critical" || impact == "serious";
            penalty += high ? 35 : 15;
            report.add(high ? "error" : "warning", "a11y." + read(rule, "id"), url.absolute,
                       read(rule, "help"), {}, 0, "Inspect the failed selectors and follow the axe rule guidance.", rule);
        }
        if (!axe["incomplete"].empty())
            report.add("info", "a11y.manual_review", url.absolute,
                       "Axe returned results requiring manual review.", {}, 0,
                       "Review the listed rules and verify them with keyboard and assistive-technology testing.", axe["incomplete"]);
        result["accessibility"]["score"] = 100 - std::min(100, penalty);
    } else {
        report.add("warning", "a11y.not_run", url.absolute, "Axe accessibility checks did not run.", {}, 0,
                   "Supply the local axe-core script on the CLI or retry with the bundled macOS app and a longer timeout.");
    }
    copy_checks(options, url, rendered, result["copy"], report);
    return result;
}

void audit_date_consistency(const Options& options, Report& report) {
    constexpr auto ambiguous = "slash date (day/month ambiguous)";
    std::map<string, unsigned> counts;
    for (const auto& page : report.browsers) {
        const auto& formats = page["quality"]["copy"]["date_formats"];
        for (const auto& name : formats.getMemberNames()) counts[name] += formats[name]["count"].asUInt();
    }
    if (counts.empty()) return;
    auto expected = options.date_format;
    // Fold ambiguous slash dates into an observed slash order only when one is known.
    if (expected.empty()) {
        const bool dmy = counts.contains("DD/MM/YYYY"), mdy = counts.contains("MM/DD/YYYY");
        if (dmy != mdy && counts.contains(ambiguous)) {
            counts[dmy ? "DD/MM/YYYY" : "MM/DD/YYYY"] += counts.at(ambiguous);
            counts.erase(ambiguous);
        }
        if (counts.size() < 2) return;
        expected = std::max_element(counts.begin(), counts.end(), [](const auto& x, const auto& y) {
            if (x.second != y.second) return x.second < y.second;
            return y.first == "YYYY-MM-DD" && x.first != "YYYY-MM-DD";
        })->first;
    }
    for (const auto& page : report.browsers) {
        const auto& formats = page["quality"]["copy"]["date_formats"];
        for (const auto& name : formats.getMemberNames()) {
            if (name == expected || (name == ambiguous && expected.find('/') != string::npos) ||
                (expected == ambiguous && name.find('/') != string::npos)) continue;
            auto evidence = formats[name];
            evidence["observed_format"] = name;
            evidence["expected_format"] = expected;
            report.add("warning", "copy.date_format", read(page, "requested_url"),
                       "Visible dates use " + name + " alongside " + expected + ".", {}, 0,
                       "Use a single formatting helper or template for visible dates across the site.", evidence);
        }
    }
}

std::optional<unsigned> error_cache_lifetime(const Value& headers) {
    const auto p=policy(headers);
    if (!p.store || p.revalidate) return {};
    return std::max(p.age.value_or(0u),p.private_cache?0u:p.shared_age.value_or(0u));
}
