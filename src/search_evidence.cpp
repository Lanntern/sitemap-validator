#include "audit.hpp"
#include "curl_trust.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <algorithm>
#include <cstdlib>
#include <curl/curl.h>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace {
struct Network {
    int family;
    unsigned bits;
    std::array<unsigned char, 16> bytes{};
};

std::optional<Network> network(const string& raw, bool cidr) {
    auto split = raw.find('/');
    if (cidr && split == string::npos) return std::nullopt;
    auto text = raw.substr(0, split);
    Network result{text.find(':') == string::npos ? AF_INET : AF_INET6, 0, {}};
#ifdef _WIN32
    if (InetPtonA(result.family, text.c_str(), result.bytes.data()) != 1) return std::nullopt;
#else
    if (inet_pton(result.family, text.c_str(), result.bytes.data()) != 1) return std::nullopt;
#endif
    result.bits = result.family == AF_INET ? 32 : 128;
    if (cidr) {
        auto width = raw.substr(split + 1);
        unsigned bits = 0;
        auto parsed = std::from_chars(width.data(), width.data() + width.size(), bits);
        if (parsed.ec != std::errc{} || parsed.ptr != width.data() + width.size() || bits > result.bits || bits == 0)
            return std::nullopt;
        result.bits = bits;
    }
    return result;
}

bool within(const Network& range, const Network& ip) {
    if (range.family != ip.family) return false;
    auto bytes = range.bits / 8;
    if (!std::equal(range.bytes.begin(), range.bytes.begin() + bytes, ip.bytes.begin())) return false;
    if (range.bits % 8 == 0) return true;
    const auto mask = static_cast<unsigned char>(0xffu << (8 - range.bits % 8));
    return (range.bytes[bytes] & mask) == (ip.bytes[bytes] & mask);
}

Value parse_blob(const string& data) {
    Json::CharReaderBuilder builder;
    builder["collectComments"] = false;
    builder["rejectDupKeys"] = true;
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Value value;
    string errors;
    if (!reader->parse(data.data(), data.data() + data.size(), &value, &errors))
        throw std::runtime_error("Invalid crawler ranges or log input JSON");
    return value;
}
size_t receive_api(char* data, size_t size, size_t count, void* context) {
    auto& output = *static_cast<string*>(context);
    if (size * count > 4 * 1024 * 1024 - output.size()) return 0;
    try { output.append(data, size * count); }
    catch (...) { return 0; }
    return size * count;
}

Value google_api(const string& endpoint, const string& token, const Value& request, unsigned timeout) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    if (!handle) throw std::runtime_error("Cannot initialize Search Console connection");
    configure_system_trust(handle.get());
    curl_slist* head = curl_slist_append(nullptr, ("Authorization: Bearer " + token).c_str());
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(head, curl_slist_free_all);
    if (!head) throw std::runtime_error("Cannot allocate Search Console headers");
    string body, response;
    if (!request.isNull()) {
        auto updated = curl_slist_append(head, "Content-Type: application/json");
        if (!updated) throw std::runtime_error("Cannot allocate Search Console headers");
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        body = Json::writeString(writer, request);
        curl_easy_setopt(handle.get(), CURLOPT_POSTFIELDS, body.c_str());
    }
    curl_easy_setopt(handle.get(), CURLOPT_URL, endpoint.c_str());
    curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(handle.get(), CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(handle.get(), CURLOPT_HTTPHEADER, head);
    curl_easy_setopt(handle.get(), CURLOPT_WRITEFUNCTION, receive_api);
    curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(handle.get(), CURLOPT_TIMEOUT, static_cast<long>(timeout));
    curl_easy_setopt(handle.get(), CURLOPT_NOSIGNAL, 1L);
    auto result = curl_easy_perform(handle.get());
    long status = 0;
    curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &status);
    if (result != CURLE_OK || status != 200) throw std::runtime_error("Search Console API request failed (HTTP " +
        std::to_string(status) + ", transport " + std::to_string(result) + ")");
    return parse_blob(response);
}

Value fetch_gsc(const Options& options, Report& report) {
    auto secret = std::getenv("SITE_AUDIT_GSC_TOKEN");
    if (!secret) throw std::runtime_error("Set SITE_AUDIT_GSC_TOKEN to a Search Console read-only access token");
    string token(secret);
    if (token.empty() || token.size() > 8192 || token.find_first_of("\r\n \t") != string::npos)
        throw std::runtime_error("Invalid Search Console token");
    std::unique_ptr<char, decltype(&curl_free)> property(curl_easy_escape(nullptr, options.gsc_property.c_str(), 0), curl_free);
    if (!property) throw std::runtime_error("Cannot encode the Search Console property");
    Value data;
    data["property"] = options.gsc_property;
    data["sitemaps"] = google_api("https://www.googleapis.com/webmasters/v3/sites/" + string(property.get()) + "/sitemaps",
                                  token, Value(), options.timeout);
    data["inspections"] = Value(Json::arrayValue);
    for (const auto& item : report.inventory) {
        if (data["inspections"].size() >= options.gsc_inspect) break;
        Value query, observation;
        query["inspectionUrl"] = item["url"];
        query["siteUrl"] = options.gsc_property;
        observation["url"] = item["url"];
        try {
            auto result = google_api("https://searchconsole.googleapis.com/v1/urlInspection/index:inspect",
                                     token, query, options.timeout);
            observation["inspectionResult"] = result["inspectionResult"];
            data["inspections"].append(observation);
        } catch (const std::exception& error) {
            report.complete = false;
            report.add("warning", "search_console.inspection_unavailable", item["url"].asString(), error.what());
            break;
        }
    }
    using namespace std::chrono;
    const auto end = floor<days>(system_clock::now()) - days(3);
    const auto date = [](sys_days day) {
        const year_month_day value{day};
        std::ostringstream result;
        result << int(value.year()) << '-' << std::setfill('0') << std::setw(2) << unsigned(value.month())
               << '-' << std::setw(2) << unsigned(value.day());
        return result.str();
    };
    Value query, analytics;
    query["startDate"] = date(end - days(27));
    query["endDate"] = date(end);
    query["dimensions"].append("page");
    query["rowLimit"] = 10000;
    query["dataState"] = "final";
    analytics["start_date"] = query["startDate"];
    analytics["end_date"] = query["endDate"];
    try {
        auto result = google_api("https://www.googleapis.com/webmasters/v3/sites/" + string(property.get()) +
                                 "/searchAnalytics/query", token, query, options.timeout);
        analytics["rows"] = result.get("rows", Value(Json::arrayValue));
        analytics["row_limit_reached"] = analytics["rows"].size() == 10000;
    } catch (const std::exception& error) {
        analytics["error"] = error.what();
    }
    data["search_analytics"] = std::move(analytics);
    return data;
}

}

void reconcile_search_evidence(const Options& options, const Url& root, Report& report) {
    if (!options.gsc_file.empty() || !options.gsc_property.empty()) {
        Value data;
        if (!options.gsc_file.empty()) data = read_json(utf8_path(options.gsc_file));
        else try { data = fetch_gsc(options, report); }
        catch (const std::exception& error) {
            report.complete = false;
            report.add("warning", "search_console.unavailable", root.absolute, error.what());
        }
        if (!data.isNull()) {
        if (!data.isObject() || !data["property"].isString()) throw std::runtime_error("Search Console export requires its property");
        const auto property = data["property"].asString();
        bool matches = false;
        if (property.starts_with("sc-domain:")) {
            auto domain = lower(property.substr(10));
            auto host = root.origin.substr(root.origin.find("://") + 3);
            auto port = host.find(':');
            if (port != string::npos) host.resize(port);
            matches = !domain.empty() && (host == domain || host.ends_with("." + domain));
        } else if (auto prefix = parse_url(property)) {
            matches = prefix->origin == root.origin &&
                      (root.path.starts_with(prefix->path) || (root.path == "/" && prefix->path == "/"));
        }
        auto& sink = report.diagnostics["search_console"];
        sink["property"] = property;
        sink["matches_target"] = matches;
        if (data["captured_at"].isString()) sink["captured_at"] = data["captured_at"];
        if (!matches) report.add("warning", "search_console.property_mismatch", root.absolute,
            "The Search Console export belongs to a different property.", {}, 0, "Verify host, protocol and any URL prefix.", sink);
        else {
            const auto& analytics = static_cast<const Value&>(data)["search_analytics"];
            if (analytics.isObject()) {
                auto& summary = sink["analytics"];
                for (auto key : {"start_date","end_date","error"})
                    if (analytics[key].isString()) summary[key] = analytics[key].asString().substr(0, 256);
                const auto& rows = analytics["rows"];
                if (rows.isArray()) {
                    summary["row_limit_reached"] = (analytics["row_limit_reached"].isBool() &&
                        analytics["row_limit_reached"].asBool()) || rows.size() > 10000;
                    auto& metrics = report.diagnostics["search_analytics_pages"];
                    metrics = Value(Json::objectValue);
                    for (Json::ArrayIndex i = 0; i < std::min<Json::ArrayIndex>(rows.size(), 10000); ++i) {
                        const auto& row = rows[i];
                        if (!row.isObject() || !row["keys"].isArray() || row["keys"].size() != 1 ||
                            !row["keys"][0].isString() || row["keys"][0].asString().size() > 4096) continue;
                        auto page = parse_url(row["keys"][0].asString());
                        if (!page || page->origin != root.origin || page->fragment) continue;
                        Value values;
                        for (auto key : {"clicks","impressions","ctr","position"})
                            if (row[key].isNumeric() && std::isfinite(row[key].asDouble()) && row[key].asDouble() >= 0)
                                values[key] = row[key];
                        if (!values.empty()) metrics[page->absolute] = std::move(values);
                    }
                    summary["matched_origin_rows"] = metrics.size();
                }
            }
            auto listed_api = data["sitemaps"];
            if (listed_api.isObject()) listed_api = Value(listed_api["sitemap"]);
            std::map<string, Value> by_url;
            for (const auto& sitemap : listed_api) {
                if (!sitemap.isObject() || !sitemap["path"].isString()) continue;
                if (auto url = parse_url(sitemap["path"].asString())) by_url[url->absolute] = sitemap;
            }
            sink["sitemaps"] = Value(Json::arrayValue);
            for (const auto& local : report.sitemaps) {
                auto url = local["url"].asString();
                auto found = by_url.find(url);
                if (found == by_url.end()) continue;
                Value evidence;
                evidence["local"] = local;
                evidence["search_console"] = found->second;
                sink["sitemaps"].append(evidence);
                auto errors = found->second["errors"];
                bool bad = (errors.isIntegral() && errors.asInt64() > 0) ||
                           (errors.isString() && !errors.asString().empty() && errors.asString() != "0");
                if (bad && local["status"].asInt() == 200)
                    report.add("info", "search_console.fetch_disagreement", url,
                               "The current local fetch returned 200 while the saved Search Console record reports errors.",
                               {}, 0, "Compare lastDownloaded and verified crawler traffic before making a change.", evidence);
            }
            std::set<string> listed;
            for (const auto& item : report.inventory) listed.insert(item["url"].asString());
            sink["inspections"] = Value(Json::arrayValue);
            for (const auto& item : data["inspections"]) {
                if (!item.isObject() || !item["url"].isString() || !item["inspectionResult"].isObject()) continue;
                auto parsed = parse_url(item["url"].asString());
                if (!parsed || !listed.contains(parsed->absolute)) continue;
                const auto& status = item["inspectionResult"]["indexStatusResult"];
                if (!status.isObject()) continue;
                Value evidence;
                evidence["url"] = parsed->absolute;
                for (const auto* key : {"verdict", "coverageState", "pageFetchState", "robotsTxtState", "lastCrawlTime",
                                        "googleCanonical", "userCanonical", "indexingState"}) {
                    if (status[key].isString()) evidence[key] = status[key];
                }
                sink["inspections"].append(evidence);
                if (status["verdict"].isString() && status["verdict"].asString() != "PASS")
                    report.add("info", "search_console.index_verdict", parsed->absolute,
                               "The saved Google inspection does not report a passing index verdict.", {}, 0, {}, evidence);
                if (status["googleCanonical"].isString()) {
                    auto canonical = parse_url(status["googleCanonical"].asString());
                    if (canonical && canonical->absolute != parsed->absolute)
                        report.add("warning", "search_console.canonical_mismatch", parsed->absolute,
                            "Google's recorded canonical differs from this listed URL.", {}, 0, {}, evidence);
                }
            }
        }
    }

    }
    if (options.verified_log_file.empty()) return;
    auto file = read_json(utf8_path(options.verified_log_file));
    if (!file.isObject() || !file["events"].isArray()) throw std::runtime_error("Crawler log input requires an events array");
    constexpr auto origin = "https://developers.google.com";
    constexpr auto endpoint = "https://developers.google.com/static/search/apis/ipranges/googlebot.json";
    const auto response = fetch(*parse_url(endpoint), {origin}, options.timeout, 1024 * 1024);
    if (!response.error.empty() || response.status != 200 || response.truncated) {
        report.complete = false;
        report.add("warning", "crawler_log.ranges_unavailable", root.absolute,
                   "Could not load Google's published Googlebot address ranges.", {}, 0, {}, response_evidence(response));
        return;
    }
    auto ranges = parse_blob(response.body);
    std::vector<Network> networks;
    for (const auto& item : ranges["prefixes"]) {
        for (const auto* key : {"ipv4Prefix", "ipv6Prefix"}) {
            if (item[key].isString()) if (auto parsed = network(item[key].asString(), true)) networks.push_back(*parsed);
        }
    }
    if (networks.empty()) throw std::runtime_error("The published crawler range document contains no usable ranges");
    std::set<string> targets;
    for (const auto& sitemap : report.sitemaps) targets.insert(sitemap["url"].asString());
    targets.insert(root.origin + "/robots.txt");
    auto& sink = report.diagnostics["crawler_log"];
    sink["range_source"] = endpoint;
    if (ranges["creationTime"].isString()) sink["ranges_created"] = ranges["creationTime"];
    unsigned matched = 0, rejected = 0;
    for (const auto& item : file["events"]) {
        if (!item.isObject() || !item["ip"].isString() || !item["url"].isString() || !item["status"].isInt()) {
            ++rejected;
            continue;
        }
        auto url = parse_url(item["url"].asString(), root.origin + "/");
        if (!url || !targets.contains(url->absolute)) continue;
        auto ip = network(item["ip"].asString(), false);
        if (!ip || !std::ranges::any_of(networks, [&](const auto& range) { return within(range, *ip); })) {
            ++rejected;
            continue;
        }
        ++matched;
        auto status = item["status"].asInt();
        sink["status_counts"][std::to_string(status)] = sink["status_counts"][std::to_string(status)].asUInt() + 1;
        if (status >= 400 && matched <= 100) {
            Value evidence;
            evidence["status"] = status;
            if (item["timestamp"].isString()) evidence["timestamp"] = item["timestamp"];
            report.add("warning", "crawler_log.googlebot_http_error", url->absolute,
                       "An address in Google's published Googlebot ranges received an HTTP error.",
                       {}, 0, "Use the timestamp to find the request in your CDN or origin logs.", evidence);
        }
    }
    sink["matched_events"] = matched;
    sink["unverified_or_invalid_events"] = rejected;
}

void audit_extensions(const Options& options, const std::set<string>& origins, const Value& media, Report& report) {
    std::set<string> tested;
    std::vector<Url> urls;
    std::vector<const Value*> items;
    unsigned out_of_scope = 0;
    for (const auto& item : media) {
        auto parsed = parse_url(item["url"].asString());
        if (!parsed || !tested.insert(parsed->absolute).second) continue;
        if (!origins.contains(parsed->origin)) { ++out_of_scope; continue; }
        urls.push_back(*parsed);
        items.push_back(&item);
        if (urls.size() == (options.full ? 1000 : 100)) break;
    }
    auto results = fetch_batch(urls, origins, options.timeout, 8192, options.jobs, true);
    auto& summary = report.diagnostics["extension_assets"];
    summary["checked"] = static_cast<unsigned>(results.size());
    summary["external_encountered"] = out_of_scope;
    summary["entry_candidates"] = media.size();
    if (media.size() == 10'000 || urls.size() == (options.full ? 1000 : 100)) {
        report.complete = false;
        summary["budget_reached"] = true;
    }
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& result = results[i];
        const auto& item = *items[i];
        auto evidence = response_evidence(result);
        evidence["page"] = item["page"];
        auto mime = lower(result.header("content-type"));
        auto type = item["type"].asString();
        if (!result.error.empty() || result.status < 200 || result.status >= 300 || html_response(result) ||
            (!mime.empty() && !mime.starts_with(type + "/") && !mime.starts_with("application/octet-stream")))
            report.add("warning", "extension.asset_unavailable", urls[i].absolute,
                       "The sitemap asset failed its HTTP or content-type check.", item["sitemap"].asString(),
                       item["line"].asUInt(), "Verify the file, CDN behavior and public access.", evidence);
    }
}
