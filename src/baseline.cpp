#include "audit.hpp"
#include "page_inventory.hpp"

#include <algorithm>
#include <deque>
#include <fstream>
#include <stdexcept>
#include <tuple>

Value read_json(const std::filesystem::path& path) {
    constexpr auto max_bytes = 256 * 1024 * 1024;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open JSON file: " + path.string());
    auto size = input.tellg();
    if (size < 0 || size > max_bytes) throw std::runtime_error("JSON input exceeds 256 MiB: " + path.string());
    input.seekg(0);
    Json::CharReaderBuilder reader;
    reader["collectComments"] = false;
    reader["rejectDupKeys"] = true;
    reader["failIfExtra"] = true;
    Value result;
    string errors;
    if (!Json::parseFromStream(reader, input, &result, &errors))
        throw std::runtime_error("Invalid JSON in " + path.string() + ": " + errors);
    return result;
}

Value audit_profile(const Options& options) {
    Value profile;
    auto list = [](auto values) {
        std::ranges::sort(values);
        Value result(Json::arrayValue);
        for (const auto& value : values) result.append(value);
        return result;
    };
    profile["mode"] = options.only;
    profile["sitemap_only"] = options.sitemap_only;
    profile["browser"] = !options.browser.empty();
    if (options.quality) {
        profile["quality"] = true;
        profile["quality_pages"] = static_cast<int>(options.quality_pages);
        if (options.deep) {
            profile["deep"] = true;
            if (options.test_journeys) profile["journeys"]=true;
            profile["repeat"] = static_cast<int>(options.repeat);
            profile["crux"] = options.crux;
            profile["webdriver"] = list(options.webdriver);
        }
        if (!options.copy_style.empty()) profile["custom_copy_style"] = true;
        profile["axe_script"] = !options.axe_script.empty();
        profile["typo_dictionary"] = options.typo_dictionary;
        profile["date_format"] = options.date_format;
    }
    if (!options.pagespeed.empty()) profile["pagespeed"] = options.pagespeed;
    profile["browser_wait"] = static_cast<int>(options.browser_wait);
    profile["browser_urls"] = Value(Json::arrayValue);
    for (const auto& url : options.browser_urls) profile["browser_urls"].append(url);
    profile["max_pages"] = static_cast<int>(options.max_pages);
    profile["max_sitemaps"] = static_cast<int>(options.max_sitemaps);
    profile["max_llms_links"] = static_cast<int>(options.max_llms_links);
    profile["crawl_limit"] = static_cast<int>(options.crawl_limit);
    profile["pagespeed_pages"] = static_cast<int>(options.pagespeed_pages);
    profile["experiments"] = options.experiments;
    profile["changed_only"] = options.changed_only;
    profile["changed_routes"] = list(options.changed_routes);
    profile["sitemaps"] = list(options.sitemaps);
    profile["origins"] = list(options.allow_origins);
    profile["preview_origins"] = list(options.preview_origins);
    profile["bots"] = list(options.bots);
    profile["robots_paths"] = list(options.robots_probes);
    profile["llms_files"] = list(options.llms_urls);
    profile["llms_link_checks"] = options.max_llms_links != 0;
    profile["page_checks"] = options.max_pages != 0;
    profile["expect_indexable"] = options.expect_indexable;
    if (options.delivery || options.deep) profile["delivery_headers"] = true;
    profile["diagnose"] = options.diagnose;
    profile["extension_fetches"] = options.extension_fetches;
    profile["crawl_enabled"] = options.crawl_limit > 0;
    profile["crawl_manifest"] = options.crawl_manifest;
    if (options.explore_pages) profile["explore_pages"] = options.explore_pages;
    profile["gsc_export"] = options.gsc_file;
    profile["gsc_property"] = options.gsc_property;
    profile["gsc_inspection"] = options.gsc_inspect != 0;
    profile["crawler_log"] = options.verified_log_file;
    profile["compare_site"] = options.compare_site;
    profile["redirect_maps"] = list(options.redirect_maps);
    profile["source_map"] = options.source_map;
    return profile;
}

namespace {
int severity(std::string_view value) {
    if (value == "error") return 3;
    if (value == "warning") return 2;
    if (value == "info" || value == "near_miss") return 1;
    return 0;
}

std::string_view view(const Value& value) {
    const char* begin=nullptr;
    const char* end=nullptr;
    return value.getString(&begin,&end)?std::string_view(begin,static_cast<size_t>(end-begin)):std::string_view{};
}

using Identity = std::tuple<std::string_view,std::string_view,std::string_view,string>;
Identity identity(std::string_view code,std::string_view url,std::string_view sitemap,
                  std::string_view message,const Value& evidence) {
    string variant;
    if (code.starts_with("browser.console_") || code == "browser.exception")
        variant=message.substr(0,message.find('\n'));
    if (evidence.isObject()) {
        for (const auto* key : {"agent", "alternate_url", "hreflang", "resource_url", "source_url", "selector", "scenario", "destination", "anchor", "preferred", "metric"}) {
            if (evidence[key].isString()) {
                const auto part=view(evidence[key]);
                variant+='\n';
                variant+=key;
                variant+='=';
                variant+=std::to_string(part.size());
                variant+=':';
                variant+=part;
            }
        }
    }
    return {code,url,sitemap,std::move(variant)};
}

struct Occurrence {
    size_t index;
    int severity;
};
using Groups = std::map<Identity, std::vector<Occurrence>>;

void order_groups(Groups& groups) {
    for (auto& [key, list] : groups) {
        if (list.size()<2) continue;
        std::stable_sort(list.begin(),list.end(),[](const auto& a,const auto& b) { return a.severity>b.severity; });
        if (is_asset_cache_finding(std::get<0>(key))) list.resize(1);
    }
}

Groups group(const Value& findings) {
    Groups result;
    for (Json::ArrayIndex index=0; index<findings.size(); ++index) {
        const auto& finding=findings[index];
        if (!finding.isObject() || !finding["code"].isString() || !finding["url"].isString() ||
            !finding["severity"].isString() || !severity(view(finding["severity"])) ||
            (finding.isMember("sitemap") && !finding["sitemap"].isString()))
            throw std::runtime_error("Baseline contains an invalid finding");
        result[identity(view(finding["code"]),view(finding["url"]),view(finding["sitemap"]),
                        view(finding["message"]),finding["evidence"])].push_back({index,severity(view(finding["severity"]))});
    }
    order_groups(result);
    return result;
}

Groups group(const std::vector<Finding>& findings) {
    Groups result;
    for (size_t index=0;index<findings.size();++index) {
        const auto& finding=findings[index];
        const auto rank=severity(finding.severity);
        if (!rank) throw std::runtime_error("Baseline contains an invalid finding");
        result[identity(finding.code,finding.url,finding.sitemap,finding.message,finding.evidence)].push_back({index,rank});
    }
    order_groups(result);
    return result;
}

}

void Report::compare(const Value& previous) {
    if (!previous.isObject() || !previous["schema_version"].isInt() || previous["schema_version"].asInt() != 1 ||
        !previous["target"].isString() || !previous["findings"].isArray())
        throw std::runtime_error("Expected a schema v1 site-audit report as the baseline");
    if (previous["target"].asString() != target) throw std::runtime_error("Baseline target differs from the current target");
    if (previous["diagnostics"].isObject() && previous["diagnostics"]["deployment"].isString())
        baseline["previous_deployment"]=previous["diagnostics"]["deployment"];
    if (previous["sitemap_inventory"].isArray() && !inventory.empty()) {
        const bool same_profile = previous["audit_profile"] == profile;
        std::map<string, const Value*> before, after;
        std::map<string, string> previous_bodies, current_bodies;
        for (const auto& item : previous["sitemap_inventory"]) before[item["url"].asString()] = &item;
        for (const auto& item : inventory) after[item["url"].asString()] = &item;
        if (previous["pages"].isArray()) {
            for (const auto& item : previous["pages"]) if (item["body_fingerprint"].isString())
                previous_bodies[item["url"].asString()] = item["body_fingerprint"].asString();
        }
        for (const auto& item : pages) if (item["body_fingerprint"].isString())
            current_bodies[item["url"].asString()] = item["body_fingerprint"].asString();
        auto& changes = baseline["inventory"];
        changes["added"] = Value(Json::arrayValue);
        changes["absent"] = Value(Json::arrayValue);
        changes["date_changes"] = 0;
        for (const auto& [url, entry] : after) {
            const auto& current = *entry;
            auto former = before.find(url);
            if (former == before.end()) {
                changes["added"].append(current);
                continue;
            }
            if (same_profile && current["lastmod"].isString() &&
                !current["lastmod"].asString().empty() && current["lastmod"] == (*former->second)["lastmod"] &&
                previous_bodies.contains(url) && current_bodies.contains(url) &&
                previous_bodies.at(url) != current_bodies.at(url)) {
                Value evidence;
                evidence["lastmod"] = current["lastmod"];
                add("info", "lastmod.response_changed", url, "Page bytes changed while the sitemap date stayed the same.",
                    current["sitemap"].asString(), current["line"].asUInt(),
                    "Check the content diff. Update lastmod only for meaningful changes, excluding build IDs and dynamic values.", evidence);
            }
            if (!current["lastmod"].isString() || !(*former->second)["lastmod"].isString() ||
                current["lastmod"] == (*former->second)["lastmod"]) continue;
            changes["date_changes"] = changes["date_changes"].asUInt() + 1;
            if (!previous_bodies.contains(url) || !current_bodies.contains(url) ||
                previous_bodies.at(url) != current_bodies.at(url)) continue;
            Value evidence;
            evidence["previous_lastmod"] = (*former->second)["lastmod"];
            evidence["current_lastmod"] = current["lastmod"];
            add("info", "lastmod.changed_unchanged_response", url, "The sitemap date changed while the sampled HTTP response stayed identical.",
                current["sitemap"].asString(), current["line"].asUInt(),
                "Check whether a rebuild updates lastmod independently of page content.", evidence);
        }
        for (const auto& [url, item] : before) if (!after.contains(url)) changes["absent"].append(*item);
        changes["coverage_complete"] = complete && previous["coverage_complete"].isBool() &&
                                       previous["coverage_complete"].asBool();
    }
    const bool comparable = previous.isMember("audit_profile") && previous["audit_profile"] == profile;
    if (comparable && previous["diagnostics"]["discovery"]["crawl_complete"].asBool() &&
        diagnostics["discovery"]["crawl_complete"].asBool()) {
        std::map<string,unsigned> depths;
        for (const auto& page:previous["pages"]) if (page["link_depth"].isUInt())
            depths[page["url"].asString()]=page["link_depth"].asUInt();
        for (const auto& page:pages) {
            const auto address=page["url"].asString();
            if (!depths.contains(address) || !page["link_depth"].isUInt() || page["link_depth"].asUInt()<=depths.at(address)) continue;
            Value info;
            info["previous_clicks"]=depths.at(address);
            info["current_clicks"]=page["link_depth"];
            info["linking_pages"]=page["linking_pages"];
            add("info","discovery.deeper",address,"The shortest observed link path grew.",{},0,
                "Check whether a navigation link was removed. Link important destinations from a relevant hub.",info);
        }
    }
    const bool deep_profile = profile.isMember("deep") && profile["deep"].asBool();
    if (comparable && profile.isMember("quality") && profile["quality"].asBool() && previous["browser_pages"].isArray()) {
        std::map<string, const Value*> old_pages;
        std::map<string, std::set<std::pair<string, bool>>> old_assets, new_assets;
        auto assets = [](const Value& page, auto& collected) {
            for (const auto& asset : page["quality"]["cache"]["assets"]) {
                const auto vary = lower(asset["headers"]["vary"].asString());
                if (asset["immutable"].asBool() && asset["body_fingerprint"].isString() &&
                    (vary.empty() || vary == "accept-encoding") && asset["url"].isString()) {
                    collected[asset["url"].asString()].emplace(asset["body_fingerprint"].asString(),
                        asset["fingerprint_base64"].asBool());
                }
            }
        };
        for (const auto& page : previous["browser_pages"]) {
            old_pages.emplace(page["requested_url"].asString(), &page);
            assets(page, old_assets);
        }
        for (const auto& page : browsers) {
            assets(page, new_assets);
            const auto address = page["requested_url"].asString();
            const auto match = old_pages.find(address);
            if (match == old_pages.end() || (*match->second)["browser"] != page["browser"] ||
                (*match->second)["deep"]["viewport"] != page["deep"]["viewport"]) continue;
            if ((*match->second)["conditions"]["viewport"]!=page["conditions"]["viewport"] ||
                (*match->second)["conditions"]["scheme"]!=page["conditions"]["scheme"]) continue;
            const auto& old_usage=(*match->second)["deep"]["observations"]["experience"]["storage"]["origin_bytes"];
            const auto& new_usage=page["deep"]["observations"]["experience"]["storage"]["origin_bytes"];
            if (old_usage.isUInt64() && new_usage.isUInt64() &&
                new_usage.asDouble()>old_usage.asDouble()*1.5+1048576) {
                Value info;
                info["previous_bytes"]=old_usage;
                info["current_bytes"]=new_usage;
                add("info","performance.storage_growth",address,"Fresh-visit storage usage increased substantially.",{},0,
                    "Compare cache contents and database initialization on clean visits. Check for outdated precache entries.",info);
            }
            std::set<string> known;
            for (const auto& cost : (*match->second)["origin_costs"]) known.insert(cost["origin"].asString());
            if (!known.empty()) for (const auto& cost : page["origin_costs"]) {
                if (!cost["external"].asBool() || known.contains(cost["origin"].asString())) continue;
                add("info", "privacy.new_origin", address, "The initial load contacted a new external origin.",
                    {}, 0, "Verify this dependency and check which data it receives before consent.", cost);
            }
            if (page["viewport_jpeg"].isString() && (*match->second)["viewport_jpeg"].isString() &&
                !page["viewport_jpeg"].asString().empty() && !(*match->second)["viewport_jpeg"].asString().empty())
                baseline["previous_views"][address]=(*match->second)["viewport_jpeg"];
            for (auto mode:{"light","dark","mobile"}) {
                const auto& earlier=(*match->second)["views"][mode];
                if (earlier.isString() && page["views"][mode].isString() && earlier.asString().size()<=180000)
                    baseline["visual_history"][address][mode]=earlier;
            }
            for (const auto* phase:{"cold","warm"}) {
            auto metrics=[&](const Value& sample)->const Value& {
                if (!sample["measurements"].isObject() && string(phase)=="cold")
                    return sample["deep"]["observations"]["repeats"]["metrics"];
                return sample["measurements"][phase]["metrics"];
            };
            const auto& before = metrics(*match->second);
            const auto& after = metrics(page);
            for (const auto* metric : {"lcp_ms", "ttfb_ms", "cls", "blocking_ms"}) {
                const auto& a = before[metric];
                const auto& b = after[metric];
                if (a["samples"].asUInt() < 3 || b["samples"].asUInt() < 3 ||
                    !a["maximum"].isNumeric() || !b["minimum"].isNumeric()) continue;
                const auto gap = b["minimum"].asDouble() - a["maximum"].asDouble();
                const auto floor = string(metric) == "cls" ? .02 : 60.0;
                if (gap <= floor || b["median"].asDouble() <= a["median"].asDouble() * 1.15) continue;
                Value evidence;
                evidence["metric"] = metric;
                evidence["cache"] = phase;
                evidence["before"] = a;
                evidence["after"] = b;
                add("warning", "performance.repeat_regression", address, "Repeated measurements show a slower result than the baseline.",
                    {}, 0, "Inspect the metric and compare the affected page under the same test conditions.", evidence);
            }
            }
        }
        std::map<std::pair<string,bool>,string> retired;
        for (const auto& [address, samples] : old_assets)
            if (samples.size()==1 && !new_assets.contains(address)) retired.emplace(*samples.begin(), address);
        for (const auto& [address, observed] : new_assets) {
            if (observed.size()==1 && !old_assets.contains(address)) {
                const auto old=retired.find(*observed.begin());
                if (old!=retired.end() && !observed.begin()->first.empty()) {
                    Value evidence;
                    evidence["previous_url"]=old->second;
                    add("info","cache.renamed_unchanged",address,"A new immutable URL matches a previously downloaded asset.",
                        {},0,"Compare both files. Use a content hash to keep unchanged assets reusable across deployments.",evidence);
                }
            }
            const auto former = old_assets.find(address);
            if (former == old_assets.end() || former->second.size() != 1 || observed.size() != 1 ||
                former->second.begin()->second != observed.begin()->second || former->second == observed) continue;
            add("error", "cache.immutable_bytes_changed", address, "A long-lived immutable asset changed without a new URL.",
                {}, 0, "Publish changed bytes at a new fingerprinted URL and update references.");
        }
    }
    const bool can_resolve = comparable && complete && previous["coverage_complete"].asBool();
    if (comparable) {
        const auto rows = page_inventory::collect(pages, browsers, inventory, diagnostics, false);
        baseline["page_changes"] = page_inventory::changes(rows, previous);
    }
    baseline["comparable_scope"] = comparable;
    baseline["fixed_eligible"] = can_resolve;
    for (const auto* key : {"new", "recurring", "escalated", "fixed", "unverified"})
        baseline[key] = Value(Json::arrayValue);
    baseline["current_status"] = Value(Json::arrayValue);
    for (size_t i = 0; i < findings.size(); ++i) baseline["current_status"].append("new");

    const auto& prior=previous["baseline"];
    const auto& generation=prior["scan_number"];
    const unsigned run=comparable && generation.isUInt() && generation.asUInt()<1000000000?generation.asUInt()+1:comparable?2u:1u;
    baseline["scan_number"]=run;
    // Keep references only, never the entire prior report.
    auto& history=baseline["history"];
    history=Value(Json::objectValue);
    if (comparable && prior["history"].isObject()) {
        for (auto iter=prior["history"].begin();iter!=prior["history"].end() && history.size()<20000;++iter) {
            const auto key=iter.name();
            if (key.size()>64 || !(*iter)["first"].isUInt() || !(*iter)["last"].isUInt()) continue;
            history[key]["first"]=(*iter)["first"];
            history[key]["last"]=(*iter)["last"];
        }
    }
    const auto fingerprint=[](const Identity& key){
        const auto& [code,url,map,variant]=key;
        string text;
        text.reserve(code.size()+url.size()+map.size()+variant.size()+3);
        text.append(code).push_back('\0');
        text.append(url).push_back('\0');
        text.append(map).push_back('\0');
        text.append(variant);
        return body_fingerprint(text);
    };
    auto old = group(previous["findings"]);
    if (comparable) for (const auto& entry:old) {
        const auto id=fingerprint(entry.first);
        if (history.size()>=20000 && !history.isMember(id)) break;
        if (!history.isMember(id)) history[id]["first"]=run-1;
        history[id]["last"]=run-1;
    }
    const auto current=group(findings);
    for (const auto& [key, list] : current) {
        auto matched = old.find(key);
        const auto id=fingerprint(key);
        if (history.isMember(id) || history.size()<20000) {
            if (!history.isMember(id)) history[id]["first"]=run;
            const auto last=history[id]["last"].asUInt();
            if (last>0 && last<run) for (const auto& item:list) {
                auto& info=baseline["finding_history"][std::to_string(item.index)];
                info["first"]=history[id]["first"];
                if (last<run-1) info["returned_after"]=run-last-1;
            }
            history[id]["last"]=run;
        }
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& item = list[i];
            string state = "new";
            if (comparable && matched != old.end() && i < matched->second.size())
                state = item.severity > matched->second[i].severity ? "escalated" : "recurring";
            baseline["current_status"][static_cast<Json::ArrayIndex>(item.index)] = state;
            Value reference;
            const auto& finding=findings[item.index];
            reference["code"]=finding.code;
            reference["url"]=finding.url;
            reference["severity"]=finding.severity;
            if (!finding.sitemap.empty()) reference["sitemap"]=finding.sitemap;
            if (finding.line) reference["line"]=finding.line;
            baseline[state].append(reference);
        }
    }
    std::set<string> observed_browser, observed_pages;
    for (const auto& page : browsers) observed_browser.insert(page["requested_url"].asString());
    for (const auto& page : pages) observed_pages.insert(page["url"].asString());
    std::set<string> checked_assets;
    std::set<std::pair<string,string>> unresolved;
    for (const auto& page : browsers)
        for (const auto& asset : page["quality"]["cache"]["assets"])
            if (asset["third_party"].isBool() && !asset["third_party"].asBool() && asset["url"].isString())
            {
                const auto address = asset["url"].asString();
                checked_assets.insert(address);
                for (const auto& issue : asset["issues"])
                    unresolved.emplace(address, issue["rule"].asString());
                if (asset["finding"].isString()) unresolved.emplace(address,asset["finding"].asString());
            }
    for (const auto& [key, list] : old) {
        auto found = current.find(key);
        size_t matched = found == current.end() ? 0 : found->second.size();
        for (size_t i = matched; i < list.size(); ++i) {
            const auto& item=previous["findings"][static_cast<Json::ArrayIndex>(list[i].index)];
            auto code = item["code"].asString();
            auto url = item["url"].asString();
            auto sitemap = item["sitemap"].asString();
            bool verified = can_resolve && !incomplete_urls.contains(url) && !incomplete_urls.contains(sitemap);
            if (is_asset_cache_finding(code)) verified = verified && checked_assets.contains(url) && !unresolved.contains({url,code});
            if (code.starts_with("browser.") || code.starts_with("html.") || code.starts_with("policy.rendered_") ||
                code.starts_with("a11y.") || code.starts_with("performance.") || code.starts_with("copy.") || code.starts_with("seo."))
                verified = verified && observed_browser.contains(url);
            // The scan's configuration alone cannot prove a particular interaction, target or asset was re-observed.
            if (code.starts_with("privacy.") || code.starts_with("analytics.") || code.starts_with("layout.") ||
                code.starts_with("cache.previous_") || code=="cache.error_lifetime" || code=="cache.renamed_unchanged" ||
                code=="discovery.deeper" || code=="lastmod.response_changed") verified=false;
            if (deep_profile && (code.starts_with("scenario.") || code.starts_with("cross_browser.") ||
                code.starts_with("a11y.") || code.starts_with("seo.") || code.starts_with("performance.") ||
                code == "cache.immutable_bytes_changed"))
                verified = false;
            if (sitemap.empty() && (code.starts_with("page.") || code == "policy.noindex" ||
                code == "policy.robots_disallowed" || code == "policy.preview_canonical"))
                verified = verified && observed_pages.contains(url);
            if (code == "lastmod.before_source" || code == "lastmod.after_source" ||
                code == "lastmod.source_missing" || code == "lastmod.source_unverified")
                verified = verified && checked_source_urls.contains(url);
            baseline[verified ? "fixed" : "unverified"].append(item);
        }
    }
}

bool Report::failed(const string& threshold, bool new_only) const {
    if (threshold == "never") return false;
    const int minimum = severity(threshold);
    for (size_t i = 0; i < findings.size(); ++i) {
        if (new_only && baseline["current_status"][static_cast<Json::ArrayIndex>(i)].asString() == "recurring") continue;
        if (findings[i].severity != "near_miss" && severity(findings[i].severity) >= minimum) return true;
    }
    return false;
}
