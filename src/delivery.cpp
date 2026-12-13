#include "audit.hpp"

#include <algorithm>
#include <charconv>
#include <curl/curl.h>

namespace {
std::vector<string> split(std::string_view value, char delimiter) {
    std::vector<string> fields;
    while (!value.empty()) {
        const auto end = value.find(delimiter);
        auto field = trim(value.substr(0, end));
        if (!field.empty()) fields.push_back(std::move(field));
        if (end == value.npos) break;
        value.remove_prefix(end + 1);
    }
    return fields;
}

std::map<string, string> directives(std::string_view header, char delimiter) {
    std::map<string, string> result;
    for (const auto& member : split(header, delimiter)) {
        const auto divider = member.find_first_of(delimiter == ';' ? " \t=" : "=");
        auto name = lower(trim(std::string_view(member).substr(0, divider)));
        if (divider == member.npos) result.try_emplace(std::move(name), "");
        else result.try_emplace(std::move(name), trim(std::string_view(member).substr(divider + 1)));
    }
    return result;
}

bool valid_etag(std::string_view value) {
    if (value.starts_with("W/")) value.remove_prefix(2);
    return value.size() >= 2 && value.front() == '"' && value.back() == '"' &&
           std::ranges::all_of(value.substr(1, value.size() - 2), [](unsigned char ch) {
               return ch >= 33 && ch != 34 && ch != 127;
           });
}

std::optional<unsigned long long> number(std::string_view raw) {
    if (raw.size() > 1 && raw.starts_with('"') && raw.ends_with('"')) raw = raw.substr(1, raw.size() - 2);
    unsigned long long value = 0;
    const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size()) return std::nullopt;
    return value;
}
}

void check_delivery(const Url& url, const Response& response, Value& page, Report& report) {
    if (!response.error.empty() || response.status < 200 || response.status >= 300) return;
    auto& summary = page["delivery"];
    const auto final = parse_url(response.final_url);
    const bool https = final && final->origin.starts_with("https://");
    const auto emit = [&](const char* level, const char* rule, const char* header, const string& message, const char* fix) {
        Value evidence;
        evidence["header"] = header;
        evidence["final_url"] = response.final_url;
        report.add(level, rule, url.absolute, message, {}, 0, fix, evidence);
    };
    const auto etag = response.header("etag");
    if (!etag.empty() && !valid_etag(etag))
        emit("warning", "http.invalid_etag", "ETag", "The response has an invalid entity tag.",
             "Return one quoted entity tag. Use W/ only for a valid weak tag.");
    for (const auto* name : {"date", "last-modified", "expires"}) {
        const auto value = response.header(name);
        if (!value.empty() && curl_getdate(value.c_str(), nullptr) == -1)
            emit("warning", "http.invalid_date", name, "An HTTP date could not be parsed.",
                 "Emit an HTTP-date in IMF-fixdate format, using GMT.");
    }
    for (const auto& [name, values] : response.headers) for (const auto& value : values) {
        const auto bytes = name.size() + value.size() + 4;
        if (bytes < 7373) continue;
        Value details;
        details["header"] = name;
        details["field_bytes"] = static_cast<Json::UInt64>(bytes);
        details["reference_bytes"] = 8192;
        report.add("warning", "headers.field_size", url.absolute,
                   name + " uses at least 90% of an 8 KiB reference budget.", {}, 0,
                   "Confirm the smallest per-field limit across your host, CDN and proxy. Remove redundant values without weakening policy.", details);
    }
    const auto age = response.header("age");
    if (!age.empty() && !number(age))
        emit("warning", "http.invalid_age", "Age", "Cache age is malformed.",
             "Emit a nonnegative integer count of seconds.");
    const auto vary = lower(response.header("vary"));
    const auto varies = split(vary, ',');
    if (std::ranges::find(varies, "*") != varies.end())
        emit("warning", "http.vary_star", "Vary", "Vary: * prevents ordinary cache reuse.",
             "List the request headers that actually select a response, where practical.");

    string control;
    if (const auto it = response.headers.find("cache-control"); it != response.headers.end()) {
        for (const auto& value : it->second) {
            if (!control.empty()) control += ',';
            control += value;
        }
    }
    const auto cache = directives(control, ',');
    for (const auto* name : {"max-age", "s-maxage"}) {
        const auto found = cache.find(name);
        if (found != cache.end() && !number(found->second))
            emit("warning", "http.invalid_freshness", "Cache-Control", "A freshness directive has an invalid lifetime.",
                 "Use an integer count of seconds for max-age and s-maxage.");
    }
    if (cache.contains("public") && cache.contains("private"))
        emit("warning", "http.cache_policy_conflict", "Cache-Control", "The response declares both public and private cache policy.",
             "Choose one sharing policy that matches the representation.");
    if (cache.contains("immutable") && (cache.contains("no-cache") || cache.contains("no-store") ||
        (cache.contains("max-age") && number(cache.at("max-age")) == 0)))
        emit("warning", "http.immutable_conflict", "Cache-Control", "The immutable directive conflicts with the reuse policy.",
             "Use immutable only with a positive freshness lifetime for a stable representation.");
    summary["http_revalidated"] = response.revalidated;
    summary["has_validator"] = valid_etag(etag) ||
        (!response.header("last-modified").empty() && curl_getdate(response.header("last-modified").c_str(), nullptr) != -1);

    if (!html_response(response)) return;
    summary["document_checked"] = true;
    summary["https"] = https;
    if (!https)
        emit("warning", "headers.cleartext_document", "HTTPS", "The document was served over cleartext HTTP.",
             "Use HTTPS for the public site. Local development may deliberately use HTTP.");
    const auto hsts = directives(response.header("strict-transport-security"), ';');
    if (https && (!hsts.contains("max-age") || !number(hsts.at("max-age")).value_or(0)))
        emit("warning", "headers.hsts_absent", "Strict-Transport-Security", "HTTPS is in use but the response supplies no positive HSTS lifetime.",
             "Enable HSTS after HTTPS is ready. Increase the lifetime gradually and check subdomain coverage before opting in.");
    if (https && hsts.contains("preload") && (!hsts.contains("includesubdomains") ||
        !hsts.contains("max-age") || number(hsts.at("max-age")).value_or(0) < 31'536'000))
        emit("warning", "headers.hsts_preload_policy", "Strict-Transport-Security", "The advertised preload policy lacks a required directive or lifetime.",
             "Remove the preload token unless you intend to meet the browser preload requirements.");

    bool framing = false;
    const auto check_csp = [&](const char* header, bool enforced) {
        const auto values = response.headers.find(header);
        if (values == response.headers.end()) return;
        for (const auto& value : values->second) for (const auto& member : split(value, ',')) {
            const auto policy = directives(member, ';');
            if (const auto frame = policy.find("frame-ancestors"); enforced && frame != policy.end() &&
                !frame->second.empty() && frame->second != "*") framing = true;
            const auto get = [&](const char* key) {
                const auto found = policy.find(key);
                return found == policy.end() ? string{} : found->second;
            };
            const auto scripts = policy.contains("script-src-elem") ? get("script-src-elem") :
                policy.contains("script-src") ? get("script-src") : get("default-src");
            const auto sources = split(scripts, ' ');
            const auto contains = [&](const char* keyword) { return std::ranges::find(sources, keyword) != sources.end(); };
            const bool trusted = std::ranges::any_of(sources, [](const auto& item) {
                return item.starts_with("'nonce-") || item.starts_with("'sha256-") || item.starts_with("'sha384-") ||
                    item.starts_with("'sha512-");
            });
            const bool wide = (contains("'unsafe-inline'") && !trusted) ||
                ((contains("*") || contains("http:") || contains("https:")) && !(trusted && contains("'strict-dynamic'")));
            const auto fallback = policy.contains("script-src") ? get("script-src") : get("default-src");
            const auto attributes = split(policy.contains("script-src-attr") ? get("script-src-attr") : fallback, ' ');
            const auto includes = [](const auto& list, const char* keyword) {
                return std::ranges::find(list, keyword) != list.end();
            };
            const auto fallback_sources = split(fallback, ' ');
            if (!scripts.empty() && policy.contains("script-src-elem") &&
                includes(attributes, "'unsafe-inline'") && !includes(attributes, "'unsafe-hashes'"))
                emit(enforced ? "warning" : "info", "headers.csp_inline_attribute", header,
                     "A CSP policy permits inline script attributes.", "Move inline event handlers into scripts allowed by the policy.");
            if (includes(fallback_sources, "'unsafe-eval'"))
                emit(enforced ? "warning" : "info", "headers.csp_eval_permission", header,
                     "A CSP policy allows evaluation of JavaScript strings.", "Check whether production code requires this directive before removing it.");
            if (wide)
                emit(enforced ? "warning" : "info", enforced ? "headers.csp_broad_scripts" : "headers.csp_report_only_broad_scripts",
                     header, enforced ? "An enforced CSP policy contains a broad script source." : "A report-only CSP policy contains a broad script source.",
                     "Review the policy in context. Prefer narrowly scoped sources or a nonce/hash policy for scripts.");
        }
    };
    const bool csp = !response.header("content-security-policy").empty();
    summary["enforced_csp"] = csp;
    summary["report_only_csp"] = !response.header("content-security-policy-report-only").empty();
    check_csp("content-security-policy", true);
    check_csp("content-security-policy-report-only", false);
    if (!csp) emit("warning", "headers.csp_absent", "Content-Security-Policy",
                   "The response supplies no enforced Content Security Policy.",
                   "Test a suitable policy in report-only mode, then enforce it once legitimate requests pass.");
    const auto xfo = lower(response.header("x-frame-options"));
    summary["frame_protection"] = framing || xfo == "deny" || xfo == "sameorigin";
    summary["nosniff"] = lower(response.header("x-content-type-options")) == "nosniff";
    if (!summary["frame_protection"].asBool())
        emit("warning", "headers.framing_policy", "Content-Security-Policy",
             "No recognized restrictive framing policy was observed.",
             "Use frame-ancestors to declare intended embedding origins. Allow intentional embeds explicitly.");
    if (!summary["nosniff"].asBool())
        emit("warning", "headers.no_nosniff", "X-Content-Type-Options", "The document does not supply nosniff.",
             "Serve accurate Content-Type headers and add X-Content-Type-Options: nosniff.");
    const auto referrer = split(lower(response.header("referrer-policy")), ',');
    if (!referrer.empty() && (referrer.back() == "unsafe-url" || referrer.back() == "no-referrer-when-downgrade"))
        emit("warning", "headers.referrer_broad", "Referrer-Policy", "The explicit referrer policy can share more URL detail than the browser default.",
             "Use strict-origin-when-cross-origin or a stricter policy that suits the site.");

    for (const auto* key : {"cross-origin-opener-policy", "cross-origin-embedder-policy", "cross-origin-resource-policy"}) {
        const auto value=response.header(key);
        const auto token=lower(trim(value.substr(0,value.find(';'))));
        if (token.empty()) continue;
        const string name=key;
        const bool valid=name=="cross-origin-resource-policy" ?
            (token=="same-origin" || token=="same-site" || token=="cross-origin") :
            name=="cross-origin-embedder-policy" ? (token=="unsafe-none" || token=="require-corp" || token=="credentialless") :
            (token=="unsafe-none" || token=="same-origin" || token=="same-origin-allow-popups" || token=="noopener-allow-popups");
        if (!valid) emit("info","headers.isolation_token",key,"Unrecognized cross-origin policy value.",
            "Check the header token and test embedded resources and sign-in popups before deploying.");
    }
    for (const auto& permission: split(lower(response.header("permissions-policy")), ',')) {
        const auto eq=permission.find('=');
        if (eq==string::npos || trim(permission.substr(eq+1))!="*") continue;
        const auto feature=trim(permission.substr(0,eq));
        if (feature=="camera" || feature=="microphone" || feature=="geolocation")
            emit("info","headers.permission_wildcard","Permissions-Policy",
                "The policy allows any origin to request "+feature+".",
                "Limit the feature to required origins. Use an empty allowlist if no frame needs it.");
    }
    const auto cookies = response.headers.find("set-cookie");
    if (cookies != response.headers.end()) {
        for (const auto& cookie : cookies->second) {
            const auto parts = split(cookie, ';');
            if (parts.size() < 1) continue;
            const auto marker = parts.front().find('=');
            if (marker == string::npos) continue;
            const auto name = parts.front().substr(0, marker);
            const auto attributes = directives(std::string_view(cookie).substr(std::min(cookie.size(), cookie.find(';'))), ';');
            const bool secure = attributes.contains("secure");
            if (attributes.contains("samesite") && lower(attributes.at("samesite")) == "none" && !secure)
                emit("warning", "headers.cookie_samesite_none", "Set-Cookie", "A SameSite=None cookie lacks Secure.",
                     "Add Secure when cross-site delivery is intentional, or choose Lax or Strict.");
            if ((name.starts_with("__Host-") && (!secure || attributes.contains("domain") ||
                 !attributes.contains("path") || attributes.at("path") != "/")) ||
                (name.starts_with("__Secure-") && !secure))
                emit("warning", "headers.cookie_prefix", "Set-Cookie", "A cookie does not meet its prefix requirements.",
                     "Review Secure, Domain and Path for the affected prefixed cookie.");
            if (!attributes.contains("httponly")) summary["cookies_readable_by_script"]=summary["cookies_readable_by_script"].asUInt()+1;
            if (!attributes.contains("samesite")) summary["cookies_implicit_samesite"]=summary["cookies_implicit_samesite"].asUInt()+1;
            if (https && !secure)
                emit("info", "headers.cookie_without_secure", "Set-Cookie", "An HTTPS response sets a cookie without Secure.",
                     "Mark cookies restricted to HTTPS with Secure. Review whether the cookie is required.");
        }
        if (summary.isMember("cookies_readable_by_script"))
            emit("info","headers.cookie_script_access","Set-Cookie","A cookie omits HttpOnly.",
                 "Set HttpOnly on server-managed session cookies. Leave intentional script access alone.");
        if (summary.isMember("cookies_implicit_samesite"))
            emit("info","headers.cookie_samesite_default","Set-Cookie","A cookie relies on the browser’s SameSite default.",
                 "Choose Lax or Strict where possible. Test cross-site sign-in before changing the policy.");
    }
}

bool probe_delivery(const Url& url, const Response& response, unsigned timeout, Value& page, Report& report) {
    // Reuse a validator actually observed for this exact public representation.
    if (response.status != 200 || !response.error.empty() || !response.redirects.empty() || !url.query.empty() ||
        response.headers.contains("set-cookie") || lower(response.header("cache-control")).find("private") != string::npos ||
        lower(response.header("cache-control")).find("no-store") != string::npos) return false;
    const auto tag = response.header("etag");
    const auto modified = response.header("last-modified");
    if (!valid_etag(tag) && (modified.empty() || curl_getdate(modified.c_str(), nullptr) == -1)) return false;
    const auto reply = fetch(url, {url.origin}, std::min(timeout, 6u), 96 * 1024, {}, 0, {}, &response);
    auto& evidence = page["delivery"]["validator_probe"];
    evidence["status"] = static_cast<int>(reply.status);
    evidence["type"] = valid_etag(tag) ? "ETag" : "Last-Modified";
    if (!reply.error.empty()) {
        evidence["outcome"] = "unavailable";
        return true;
    }
    if (reply.status == 304 && reply.redirects.empty()) {
        evidence["outcome"] = "revalidated";
        if (response.total_ms>0 && reply.total_ms>0 && !response.revalidated) {
            page["delivery"]["initial_ms"]=static_cast<unsigned>(response.total_ms);
            page["delivery"]["conditional_ms"]=static_cast<unsigned>(reply.total_ms);
            if (reply.total_ms>300 && reply.total_ms>=response.total_ms*.9) {
                Value timing;
                timing["initial_ms"]=page["delivery"]["initial_ms"];
                timing["conditional_ms"]=page["delivery"]["conditional_ms"];
                report.add("info","http.slow_revalidation",url.absolute,
                    "The sampled 304 took nearly as long as the initial request or longer.",{},0,
                    "Repeat under comparable network conditions. Check whether validators can be evaluated before rendering.",timing);
            }
        }
        for (const auto* key : {"etag", "vary", "cache-control", "expires", "content-location"})
            if (!response.header(key).empty() && reply.header(key).empty()) evidence["headers_missing_on_304"].append(key);
        if (!evidence["headers_missing_on_304"].empty())
            report.add("info", "http.revalidation_headers_missing", url.absolute,
                       "The 304 omitted headers present on the sampled 200 response.", {}, 0,
                       "Browsers retain stored validators when a 304 omits them. If you control the response, keep applicable headers consistent with the 200.", evidence);
    } else if (reply.status == 200 && reply.redirects.empty()) {
        evidence["outcome"] = "full response";
        if (!valid_etag(tag) || tag != reply.header("etag") || response.truncated || reply.truncated) return true;
        if (response.body == reply.body)
            report.add("warning", "http.validator_ignored", url.absolute, "The origin resent identical bytes for a matching ETag.", {}, 0,
                       "Honor the conditional GET and send 304 when the selected representation is unchanged.", evidence);
        else if (!tag.starts_with("W/"))
            report.add("warning", "http.strong_etag_changed_bytes", url.absolute,
                       "The sampled bytes changed under the same strong ETag.", {}, 0,
                       "Generate a new strong validator whenever the representation bytes change.", evidence);
    }
    return true;
}
