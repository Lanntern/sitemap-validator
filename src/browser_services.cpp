#include "audit.hpp"
#include "browser_scenarios.hpp"
#include "curl_trust.hpp"

#include <algorithm>
#include <memory>

namespace {
struct Reply {
    long status = 0;
    Value document;
};

struct Body { string output; size_t limit; };
size_t receive(char* data, size_t width, size_t count, void* context) {
    auto& [output, limit] = *static_cast<Body*>(context);
    const auto length = width * count;
    if (length > limit - output.size()) return 0;
    try {
        output.append(data, length);
        return length;
    } catch (...) { return 0; }
}

Reply json_request(const string& address, const char* method, const Value& payload, unsigned timeout, bool local,
                   const char* api_key = nullptr, size_t limit = 2 * 1024 * 1024) {
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) throw std::runtime_error("Could not initialize the HTTP client.");
    Body body{{}, limit};
    Reply reply;
    auto* handle = curl.get();
    configure_system_trust(handle);
    curl_easy_setopt(handle, CURLOPT_URL, address.c_str());
    curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, static_cast<long>(timeout));
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &body);
    if (local) curl_easy_setopt(handle, CURLOPT_PROXY, "");
    auto* list = curl_slist_append(nullptr, "Content-Type: application/json");
    if (!list) throw std::runtime_error("Could not allocate HTTP request headers.");
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(list, curl_slist_free_all);
    if (api_key) {
        const auto key = string("X-Goog-Api-Key: ") + api_key;
        auto* appended = curl_slist_append(list, key.c_str());
        if (!appended) throw std::runtime_error("Could not allocate HTTP request headers.");
        headers.release();
        headers.reset(appended);
    }
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get());
    string encoded;
    if (string(method) == "POST") {
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "";
        encoded = Json::writeString(writer, payload);
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE, static_cast<long>(encoded.size()));
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, encoded.data());
    }
    const auto status = curl_easy_perform(handle);
    if (status != CURLE_OK)
        throw std::runtime_error(string(local ? "WebDriver connection failed. " : "Field data request failed. ") +
                                 curl_easy_strerror(status));
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &reply.status);
    Json::CharReaderBuilder parser;
    parser["collectComments"] = false;
    std::unique_ptr<Json::CharReader> reader(parser.newCharReader());
    string errors;
    if (!reader->parse(body.output.data(), body.output.data() + body.output.size(), &reply.document, &errors) || !reply.document.isObject())
        throw std::runtime_error("The endpoint did not return valid JSON.");
    return reply;
}

string read(const Value& object, const char* key) {
    return object[key].isString() ? object[key].asString() : string();
}

bool public_report_url(const Url& url) {
    const auto host = url.origin.substr(url.origin.find("://") + 3);
    return url.origin.starts_with("https://") && host.find('.') != string::npos &&
        host.find(':') == string::npos && !host.ends_with(".localhost") && !host.ends_with(".local") &&
        !host.ends_with(".internal") && !host.ends_with(".test") && !host.ends_with(".invalid") &&
        host.find_first_not_of("0123456789.") != string::npos;
}
class Driver {
    string service;
    string session;
    unsigned timeout;
public:
    Value capabilities;

    Driver(string address, const string& engine, unsigned wait) : service(std::move(address)), timeout(wait) {
        Value payload;
        payload["capabilities"]["alwaysMatch"]["browserName"] = engine;
        const auto reply = request("/session", "POST", payload);
        const auto id = read(reply, "sessionId");
        if (id.empty() || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != string::npos)
            throw std::runtime_error("WebDriver did not provide a valid session ID.");
        session = "/session/" + id;
        capabilities = reply["capabilities"];
    }
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;
    ~Driver() {
        if (session.empty()) return;
        try { request(session, "DELETE"); } catch (const std::exception&) {}
    }

    Value command(const string& path, const char* method, const Value& payload = Value(Json::objectValue)) {
        return request(session + path, method, payload);
    }

    Value evaluate(const string& script) {
        Value value;
        value["script"] = script;
        value["args"] = Value(Json::arrayValue);
        return command("/execute/sync", "POST", value);
    }
private:
    Value request(const string& path, const char* method, const Value& payload = Value(Json::objectValue)) {
        const auto result = json_request(service + path, method, payload, timeout, true);
        if (result.status < 200 || result.status >= 300 || !result.document.isMember("value")) {
            const auto code = read(result.document["value"], "error");
            throw std::runtime_error("WebDriver command failed (" + std::to_string(result.status) +
                                     (code.empty() ? "" : ", " + code.substr(0, 100)) + ").");
        }
        return result.document["value"];
    }
};
}

Value field_vitals(const Url& url, unsigned timeout) {
    Value value;
    value["scope"] = "unavailable";
    const auto* key = std::getenv("SITE_AUDIT_CRUX_KEY");
    if (!key || !*key || string(key).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != string::npos) {
        value["reason"] = "A valid SITE_AUDIT_CRUX_KEY was not configured.";
        return value;
    }
    // CrUX is opt-in. Exclude credentials, query parameters and non-HTTPS/local targets.
    if (!public_report_url(url)) {
        value["reason"] = "Field data is requested only for public HTTPS hostnames.";
        return value;
    }
    constexpr auto endpoint = "https://chromeuxreport.googleapis.com/v1/records:queryRecord";
    try {
        for (const auto* scope : {"url", "origin"}) {
            Value query;
            const bool page = string(scope) == "url";
            query[scope] = page ? url.origin + url.path : url.origin;
            for (const auto* metric : {"largest_contentful_paint", "cumulative_layout_shift", "interaction_to_next_paint"})
                query["metrics"].append(metric);
            const auto result = json_request(endpoint, "POST", query, timeout, false, key);
            if (result.status == 404) continue;
            const auto& record = result.document["record"];
            if (result.status != 200 || !record["metrics"].isObject()) {
                value["reason"] = "CrUX request returned HTTP " + std::to_string(result.status) + ".";
                return value;
            }
            value["scope"] = page ? "this URL" : "whole origin";
            value["collection_period"] = record["collectionPeriod"];
            for (const auto& metric : record["metrics"].getMemberNames())
                value["p75"][metric] = record["metrics"][metric]["percentiles"]["p75"];
            return value;
        }
        value["reason"] = "CrUX has insufficient data for this URL and origin.";
    } catch (const std::exception& error) {
        value["reason"] = error.what();
    }
    return value;
}

void audit_pagespeed(const Options& options, const std::vector<Url>& urls, Report& report) {
    auto& results = report.diagnostics["pagespeed"];
    results["selected_pages"] = static_cast<Json::UInt>(urls.size());
    results["observations"] = Value(Json::arrayValue);
    constexpr auto endpoint = "https://www.googleapis.com/pagespeedonline/v5/runPagespeed";
    const auto* key = std::getenv("SITE_AUDIT_PAGESPEED_KEY");
    if (key && string(key).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != string::npos)
        key = nullptr;
    size_t i = 0;
    for (const auto& url : urls) {
        options.step("pagespeed", url.absolute, i++, urls.size());
        for (const auto* strategy : {"mobile", "desktop"}) {
            if (options.pagespeed != "both" && options.pagespeed != strategy) continue;
            Value row;
            row["url"] = url.origin + url.path;
            row["strategy"] = strategy;
            if (!public_report_url(url) || !url.query.empty()) {
                row["status"] = "skipped";
                row["reason"] = "Only HTTPS hostnames without query parameters are eligible for remote testing.";
                results["observations"].append(row);
                continue;
            }
            try {
                const auto public_url = row["url"].asString();
                std::unique_ptr<char, decltype(&curl_free)> encoded(
                    curl_easy_escape(nullptr, public_url.c_str(), static_cast<int>(public_url.size())), curl_free);
                if (!encoded) throw std::runtime_error("Could not encode the selected page URL.");
                const auto request = string(endpoint) + "?url=" + encoded.get() + "&strategy=" + strategy +
                    "&category=performance&category=accessibility&category=best-practices&category=seo";
                const auto reply = json_request(request, "GET", {}, std::max(options.timeout, 75u), false, key, 8 * 1024 * 1024);
                const auto& lighthouse = reply.document["lighthouseResult"];
                if (reply.status != 200 || !lighthouse.isObject()) {
                    row["status"] = "unavailable";
                    row["reason"] = "PageSpeed returned HTTP " + std::to_string(reply.status) + ".";
                } else {
                    row["status"] = lighthouse["runtimeError"].isObject() ? "incomplete" : "measured";
                    row["lighthouse_version"] = lighthouse["lighthouseVersion"];
                    for (const auto* category : {"performance", "accessibility", "best-practices", "seo"}) {
                        const auto& score = lighthouse["categories"][category]["score"];
                        if (score.isNumeric()) row["scores"][category] = score.asDouble() * 100;
                    }
                    const auto& audits = lighthouse["audits"];
                    for (const auto* metric : {"largest-contentful-paint", "cumulative-layout-shift", "first-contentful-paint",
                        "speed-index", "total-blocking-time"}) {
                        const auto& audit = audits[metric];
                        if (audit["numericValue"].isNumeric()) row["lab"][metric] = audit["displayValue"];
                    }
                    for (const auto& id : audits.getMemberNames()) {
                        const auto& audit = audits[id];
                        if (!audit["score"].isNumeric() || audit["score"].asDouble() >= .9 || row["opportunities"].size() >= 35) continue;
                        Value issue;
                        issue["rule"] = id;
                        issue["title"] = audit["title"];
                        if (audit["displayValue"].isString()) issue["measurement"] = audit["displayValue"];
                        row["opportunities"].append(issue);
                    }
                }
            } catch (const std::exception& error) {
                row["status"] = "unavailable";
                row["reason"] = error.what();
            }
            results["observations"].append(std::move(row));
        }
    }
}

void audit_webdrivers(const Options& options, const std::vector<Url>& urls, const std::set<string>& origins, Report& report) {
    std::set<string> engines;
    auto& observations = report.diagnostics["browser_engines"];
    for (const auto& configuration : options.webdriver) {
        const auto equals = configuration.find('=');
        const auto engine = configuration.substr(0, equals);
        const auto address = equals == string::npos ? std::nullopt : parse_url(configuration.substr(equals + 1));
        if ((engine != "firefox" && engine != "safari") || !address || address->fragment || !address->query.empty() ||
            !(address->origin.starts_with("http://127.0.0.1:") || address->origin.starts_with("http://[::1]:"))) {
            report.add("warning", "cross_browser.invalid_endpoint", report.target,
                       "WebDriver requires a Safari or Firefox endpoint on an explicit loopback port.", {}, 0,
                       "Use safari=http://127.0.0.1:4444 or firefox=http://127.0.0.1:4445.");
            report.complete = false;
            continue;
        }
        if (!engines.insert(engine).second) continue;
        options.step("cross-browser", engine);
        auto service = address->absolute;
        if (service.ends_with('/')) service.pop_back();
        try {
            Driver driver(service, engine, std::min(options.timeout, 30u));
            Value timeout;
            timeout["pageLoad"] = std::max(1000u, (std::min(options.timeout, 30u) - 1) * 1000u);
            timeout["script"] = 4000;
            driver.command("/timeouts", "POST", timeout);
            auto& coverage = observations[engine];
            coverage["version"] = read(driver.capabilities, "browserVersion");
            coverage["status"] = "attempted";
            const auto count = std::min<size_t>(3, urls.size());
            coverage["selected"] = static_cast<Json::UInt>(count);
            for (size_t i = 0; i < count; ++i) {
                options.step("cross-browser", urls[i].absolute, i, count);
                Value target;
                target["url"] = urls[i].absolute;
                try {
                    driver.command("/url", "POST", target);
                    const auto current = driver.command("/url", "GET");
                    const auto actual = current.isString() ? parse_url(current.asString()) : std::nullopt;
                    if (!actual || !origins.contains(actual->origin))
                        throw std::runtime_error("The browser ended outside the configured origins.");
                    auto initial = driver.evaluate("return { title: document.title, url: location.href,"
                        " width: document.documentElement.clientWidth, overflow: document.documentElement.scrollWidth,"
                        " h1: document.querySelectorAll('h1').length, navigation: performance.getEntriesByType('navigation')[0]?.type };");
                    driver.evaluate(string(scenarios::boot));
                    Value key;
                    key["type"] = "key";
                    key["id"] = "keyboard";
                    key["actions"][0]["type"] = "keyDown";
                    key["actions"][0]["value"] = "\uE004";
                    key["actions"][1]["type"] = "keyUp";
                    key["actions"][1]["value"] = "\uE004";
                    Value actions;
                    actions["actions"].append(key);
                    driver.command("/actions", "POST", actions);
                    initial["focus"] = driver.evaluate(string("return ") + scenarios::focus);
                    driver.command("/actions", "DELETE");
                    initial["requested_url"] = urls[i].absolute;
                    coverage["pages"].append(initial);
                    if (initial["overflow"].asInt() > initial["width"].asInt() + 4)
                        report.add("warning", "cross_browser.overflow", urls[i].absolute,
                                   engine + " shows horizontal page overflow.", {}, 0,
                                   "Open the page in this engine and check element widths and feature support.", initial);
                } catch (const std::exception& error) {
                    report.complete = false;
                    report.add("warning", "cross_browser.incomplete", urls[i].absolute, error.what());
                }
            }
            coverage["status"] = coverage["pages"].size() == count ? "measured" : "incomplete";
        } catch (const std::exception& error) {
            observations[engine]["status"] = "unavailable";
            observations[engine]["reason"] = error.what();
            report.complete = false;
            report.add("warning", "cross_browser.unavailable", report.target, error.what(), {}, 0,
                       "Start the requested local WebDriver and enable automation in the browser.");
        }
    }
}
