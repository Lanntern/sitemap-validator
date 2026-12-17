#include "audit.hpp"
#include "robots.hpp"
#include "win_process.hpp"
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#include <utility>

#include <curl/curl.h>
#include <algorithm>
#include <deque>
#include <cmath>
#include <future>
#include <stdexcept>

namespace {
string route_key(const Url& url) {
    return url.path + (url.query.empty() ? "" : "?" + url.query);
}
std::set<string> inventory(const Value& rows) {
    std::set<string> result;
    for (const auto& item : rows) if (item["url"].isString()) result.insert(item["url"].asString());
    return result;
}

void diagnose_fetches(const Options& options, const Url& root, const std::set<string>& origins, Report& report) {
    report.diagnostics["fetch_probes"] = Value(Json::arrayValue);
    std::vector<std::pair<Url, string>> targets;
    auto robots = *parse_url(root.origin + "/robots.txt");
    targets.emplace_back(robots, "robots");
    for (const auto& item : report.sitemaps) {
        auto url = parse_url(item["url"].asString());
        if (url && origins.contains(url->origin)) targets.emplace_back(*url, "sitemap");
        if (targets.size() == 5) break;
    }
    for (const auto& [url, type] : targets) {
        // Requests originate from this machine. A crawler UA is only a comparison input.
        std::vector<std::tuple<string, Url, long, string>> profiles{
            {"repeat", url, CURL_IPRESOLVE_WHATEVER, {}},
            {"ipv4", url, CURL_IPRESOLVE_V4, {}},
            {"ipv6", url, CURL_IPRESOLVE_V6, {}},
            {"crawler_user_agent", url, CURL_IPRESOLVE_WHATEVER, "Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)"}
        };
        if (type == "sitemap" && url.query.empty() && !url.path.ends_with('/'))
            profiles.emplace_back("trailing_slash", *parse_url(url.absolute + "/"), CURL_IPRESOLVE_WHATEVER, string{});
        std::vector<std::future<Response>> responses;
        responses.reserve(profiles.size());
        for (const auto& [mode, endpoint, family, agent] : profiles) {
            (void)mode;
            responses.push_back(std::async(std::launch::async, [&, endpoint, family, agent] {
                return fetch(endpoint, origins, std::min(options.timeout, 5u), 16 * 1024, {}, family, agent);
            }));
        }
        Value observed(Json::arrayValue);
        string normal;
        size_t position = 0;
        for (const auto& [mode, endpoint, family, agent] : profiles) {
            (void)family;
            (void)agent;
            auto response = responses[position].get();
            auto evidence = response_evidence(response);
            auto payload = classify_payload(response);
            evidence["mode"] = mode;
            evidence["requested_url"] = endpoint.absolute;
            evidence["payload"] = payload;
            observed.append(evidence);
            if (!position++) normal = payload;
            if (mode == "crawler_user_agent" && (payload != normal || payload == "edge_challenge"))
                report.add("warning", "fetch.user_agent_difference", endpoint.absolute,
                           "A crawler user-agent got a different payload or an edge challenge.", {}, 0,
                           "Compare the CDN rule and verified crawler logs.", evidence);
            if (mode == "trailing_slash" && payload == "html" && normal != "html")
                report.add("info", "fetch.trailing_slash_html", endpoint.absolute,
                           "The trailing-slash sitemap URL returns HTML.", {}, 0, "Submit the exact XML URL.", evidence);
        }
        Value group;
        group["url"] = url.absolute;
        group["observations"] = observed;
        report.diagnostics["fetch_probes"].append(group);
        const auto v4 = observed[1u]["payload"].asString(), v6 = observed[2u]["payload"].asString();
        if (v4 != v6 && !observed[1u]["peer_ip"].asString().empty() && !observed[2u]["peer_ip"].asString().empty())
            report.add("warning", "fetch.ip_family_difference", url.absolute, "IPv4 and IPv6 returned different payload types.",
                       {}, 0, "Check the origin and edge configuration for each address family.", group);
    }
}

class CrawlLease {
#ifdef _WIN32
    win::Handle handle;
#else
    int descriptor = -1;
#endif
public:
    explicit CrawlLease(const std::filesystem::path& checkpoint) {
        if (checkpoint.empty()) return;
        auto lock = checkpoint;
        lock += ".lock";
#ifdef _WIN32
        handle = win::Handle(CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                         nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!handle) win::fail("Cannot lock crawl checkpoint");
#else
        descriptor = open(lock.c_str(), O_CREAT | O_CLOEXEC | O_RDWR, 0600);
        if (descriptor < 0) throw std::runtime_error("Cannot open crawl checkpoint lock");
        if (flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
            close(descriptor);
            descriptor = -1;
            throw std::runtime_error("The crawl checkpoint is already in use");
        }
#endif
    }
    CrawlLease(const CrawlLease&) = delete;
    CrawlLease& operator=(const CrawlLease&) = delete;
    ~CrawlLease() {
#ifndef _WIN32
        if (descriptor >= 0) close(descriptor);
#endif
    }
};

void audit_reachability(const Options& options, const Url& root, const std::set<string>& origins, Report& report) {
    if (!options.crawl_limit && options.crawl_manifest.empty()) return;
    auto listed = inventory(report.inventory);
    std::set<string> reached, scheduled, expected, excluded;
    for (const auto& issue : report.findings)
        if (issue.code == "html.meta_noindex" || issue.code == "page.header_noindex" || issue.code == "page.meta_noindex")
            excluded.insert(issue.url);
    std::deque<Url> queue;
    if (options.crawl_limit) {
        auto seed = root;
        if (seed.path.ends_with(".xml") || seed.path.ends_with(".xml.gz") || seed.path.ends_with(".txt"))
            seed = *parse_url(seed.origin + "/");
        queue.push_back(seed);
        scheduled.insert(seed.absolute);
    }
    auto robots = options.crawl_limit ? fetch(*parse_url(root.origin + "/robots.txt"), origins, options.timeout, 500 * 1024) : Response{};
    auto rules = robots.error.empty() && robots.status == 200 ? crawler_rules(robots.body) : RobotsRules{};
    bool uncertain = robots.status != 0 && robots.status != 200 && robots.status != 404 && robots.status != 410;
    unsigned attempted = 0;
    auto checkpoint = utf8_path(options.crawl_state);
    CrawlLease lease(checkpoint);
    auto seed = queue.empty() ? string() : queue.front().absolute;
    if (!checkpoint.empty() && !options.full && std::filesystem::exists(checkpoint)) {
        auto saved = read_json(checkpoint);
        if (!saved.isObject() || !saved["seed"].isString() || saved["seed"].asString() != seed ||
            !saved["queue"].isArray() || !saved["reached"].isArray() || !saved["scheduled"].isArray() ||
            saved["queue"].size() > 250'000 || saved["scheduled"].size() > 250'000 ||
            saved["reached"].size() > 500'000)
            throw std::runtime_error("Crawl checkpoint is incompatible with this audit");
        auto restore = [&](const Value& rows, auto&& use) {
            for (const auto& entry : rows) {
                if (!entry.isString()) throw std::runtime_error("Invalid URL in the crawl checkpoint");
                auto url = parse_url(entry.asString());
                if (!url || url->fragment || url->origin != root.origin)
                    throw std::runtime_error("Crawl checkpoint contains an out-of-scope URL");
                use(*url);
            }
        };
        queue.clear();
        scheduled.clear();
        restore(saved["queue"], [&](const Url& url) { queue.push_back(url); });
        restore(saved["scheduled"], [&](const Url& url) { scheduled.insert(url.absolute); });
        restore(saved["reached"], [&](const Url& url) { reached.insert(url.absolute); });
        if (saved["excluded"].isArray()) restore(saved["excluded"], [&](const Url& url) { excluded.insert(url.absolute); });
        uncertain = uncertain || saved["uncertain"].asBool();
    }
    auto save = [&] {
        if (checkpoint.empty()) return;
        Value document;
        document["seed"] = seed;
        document["uncertain"] = uncertain;
        for (const auto* key : {"queue", "scheduled", "reached"}) document[key] = Value(Json::arrayValue);
        for (const auto& url : queue) document["queue"].append(url.absolute);
        for (const auto& url : scheduled) document["scheduled"].append(url);
        for (const auto& url : reached) document["reached"].append(url);
        for (const auto& address : excluded)
            if (auto parsed = parse_url(address); parsed && parsed->origin == root.origin) document["excluded"].append(address);
        write_json_atomic(checkpoint, document);
    };
    std::map<string,std::set<string>> edges;
    size_t edge_count=0;
    auto& pages = report.diagnostics["crawl_pages"];
    pages = Value(Json::arrayValue);
    FetchSession http;
    while (!queue.empty() && attempted < options.crawl_limit) {
        std::vector<Url> batch;
        while (!queue.empty() && batch.size() < options.jobs && batch.size() + attempted < options.crawl_limit) {
            auto url = std::move(queue.front());
            queue.pop_front();
            if (blocking_rule(rules, route_key(url))) { uncertain = true; continue; }
            batch.push_back(std::move(url));
        }
        auto responses = http.batch(batch, origins, options.timeout, 256 * 1024, options.jobs, true);
        attempted += static_cast<unsigned>(batch.size());
        if (!batch.empty()) options.step("reachability", {}, attempted);
        for (size_t i = 0; i < batch.size(); ++i) {
            const auto& response = responses[i];
            auto page = response_evidence(response);
            page["url"] = batch[i].absolute;
            if (!response.error.empty() || response.status < 200 || response.status >= 300) {
                pages.append(std::move(page));
                uncertain = true;
                continue;
            }
            Report scratch;
            check_indexing(batch[i], response, options, {}, 0, {}, page, scratch);
            if (pages.size() < 128 && page.isMember("indexing")) capture_source_text(response, page);
            auto& check = page;
            if (check["indexing"]["html_noindex"].asBool() || check["indexing"]["header_noindex"].asBool()) {
                excluded.insert(batch[i].absolute);
                if (auto final = parse_url(response.final_url); final && final->origin == root.origin) excluded.insert(final->absolute);
            }
            reached.insert(batch[i].absolute);
            if (auto final = parse_url(response.final_url); final && final->origin == root.origin) reached.insert(final->absolute);
            if (response.truncated) uncertain = true;
            for (const auto& raw : document_links(response)) {
                if (scheduled.size() >= 250'000) { uncertain = true; break; }
                auto url = parse_url(raw);
                if (!url || url->origin!=root.origin) continue;
                if (edge_count<250000 && url->absolute!=batch[i].absolute &&
                    edges[batch[i].absolute].insert(url->absolute).second) ++edge_count;
                if (scheduled.insert(raw).second) queue.push_back(*url);
            }
            pages.append(std::move(page));
        }
        if (attempted > 0 && attempted % 256 < options.jobs) save();
    }
    save();
    if (!options.crawl_manifest.empty()) {
        auto document = read_json(utf8_path(options.crawl_manifest));
        auto add = [&](const string& raw) {
            auto url = parse_url(raw, root.origin + "/");
            if (!url || url->fragment || url->origin != root.origin)
                throw std::runtime_error("Expected a same-origin route in the crawl manifest: " + raw);
            expected.insert(url->absolute);
        };
        if (document.isObject() && document["routes"].isObject()) {
            for (const auto& name : document["routes"].getMemberNames()) add(name);
        } else if (document.isArray()) {
            for (const auto& item : document) {
                if (!item.isString()) throw std::runtime_error("Crawl manifest must contain URL strings");
                add(item.asString());
            }
        } else throw std::runtime_error("Crawl manifest expects a URL array or a routes object");
    }
    auto& result = report.diagnostics["discovery"];
    auto& observed_edges = report.diagnostics["crawl_edges"];
    observed_edges = Value(Json::arrayValue);
    result["link_observations_partial"] = !checkpoint.empty() || !queue.empty() || uncertain || edge_count >= 250000;
    for (const auto& [source, destinations] : edges) {
        auto& outgoing = observed_edges.append(Value(Json::arrayValue));
        outgoing.append(source);
        for (const auto& destination : destinations) outgoing.append(destination);
    }
    // A resumed crawl lacks earlier edges. Never compare a partial graph as a complete one.
    if (!seed.empty() && checkpoint.empty() && !edges.empty() && edge_count<250000) {
        std::map<string,unsigned> depth{{seed,0}},incoming;
        std::deque<string> frontier{seed};
        while (!frontier.empty()) {
            auto source=frontier.front();
            frontier.pop_front();
            for (const auto& dest:edges[source]) {
                ++incoming[dest];
                if (depth.emplace(dest,depth.at(source)+1).second) frontier.push_back(dest);
            }
        }
        // A fresh, exhausted frontier is required for internal PageRank.
        // Store adjacency as integers so repeated iterations do not copy URLs.
        std::map<string,size_t> ids;
        std::vector<double> rank;
        if (queue.empty() && !uncertain && depth.size()>1) {
            for (const auto& entry : depth) ids.emplace(entry.first,ids.size());
            const size_t count=ids.size();
            std::vector<std::vector<size_t>> links(count);
            for (const auto& [source,targets]:edges)
                if (auto from=ids.find(source);from!=ids.end())
                    for (const auto& target:targets) links[from->second].push_back(ids.at(target));
            rank.assign(count,1.0/count);
            std::vector<double> next(count);
            for (int step=0;step<40;++step) {
                double dangling=0;
                for (size_t i=0;i<count;++i) if (links[i].empty()) dangling+=rank[i];
                std::fill(next.begin(),next.end(),(.15+.85*dangling)/count);
                for (size_t i=0;i<count;++i) if (!links[i].empty()) {
                    const double share=.85*rank[i]/links[i].size();
                    for (size_t dest:links[i]) next[dest]+=share;
                }
                double change=0;
                for (size_t i=0;i<count;++i) change+=std::abs(next[i]-rank[i]);
                rank.swap(next);
                if (change<1e-8) break;
            }
        }
        auto add_depth=[&](Value& page) {
            const auto address=page["url"].asString();
            if (!depth.contains(address)) return;
            if (!rank.empty()) page["internal_pagerank"]=rank[ids.at(address)];
            page["link_depth"]=depth.at(address);
            page["linking_pages"]=incoming[address];
        };
        for (auto& page : pages) add_depth(page);
        for (auto& page : report.pages) add_depth(page);
    }
    result["attempted"] = attempted;
    result["remaining"] = static_cast<Json::UInt64>(queue.size());
    result["crawl_complete"] = options.crawl_limit && queue.empty() && !uncertain;
    result["reached_urls"] = static_cast<Json::UInt64>(reached.size());
    result["expected_urls"] = static_cast<Json::UInt64>(expected.size());
    if (options.crawl_limit && !result["crawl_complete"].asBool()) report.complete = false;
    for (const auto& url : reached) {
        if (!listed.contains(url) && !excluded.contains(url)) report.add("info", "discovery.reachable_unlisted", url,
            "An internally reachable URL is absent from the audited sitemap inventory.");
    }
    if (options.crawl_limit) for (const auto& url : listed) {
        if (!reached.contains(url))
            report.add("info", "discovery.listed_unreached", url, "The bounded link crawl did not reach this listed URL.",
                       {}, 0, "Check internal links or widen the crawl before classifying it as orphaned.", result);
    }
    for (const auto& url : expected) {
        if (listed.contains(url) || excluded.contains(url)) continue;
        report.add("warning", options.crawl_limit && !reached.contains(url) ? "discovery.expected_missing_both" :
                   "discovery.expected_unlisted", url, "An expected route is absent from the audited sitemap inventory.",
                   {}, 0, "Check route generation and the sitemap's inclusion conditions.", result);
    }
}

void audit_migration(const Options& options, const Url& root, const std::set<string>& origins, Report& report) {
    if (!options.compare_site.empty()) {
        auto alternate = parse_url(options.compare_site);
        if (!alternate || alternate->fragment) throw std::runtime_error("Invalid --compare-site URL");
        Options other;
        other.target = alternate->absolute;
        other.only = "sitemap";
        other.max_pages = options.max_pages;
        other.max_sitemaps = options.max_sitemaps;
        other.jobs = options.jobs;
        other.timeout = options.timeout;
        other.inventory_requested = true;
        other.progress = {};
        auto comparison = run_audit(other);
        std::set<string> main_routes, other_routes;
        for (const auto& raw : inventory(report.inventory))
            if (auto url = parse_url(raw); url && url->origin == root.origin) main_routes.insert(route_key(*url));
        for (const auto& raw : inventory(comparison.inventory))
            if (auto url = parse_url(raw); url && url->origin == alternate->origin) other_routes.insert(route_key(*url));
        auto& migration = report.diagnostics["migration"];
        migration["other_site"] = alternate->absolute;
        migration["other_coverage_complete"] = comparison.complete;
        migration["only_current"] = Value(Json::arrayValue);
        migration["only_other"] = Value(Json::arrayValue);
        for (const auto& route : main_routes) if (!other_routes.contains(route)) migration["only_current"].append(route);
        for (const auto& route : other_routes) if (!main_routes.contains(route)) migration["only_other"].append(route);
        std::map<string, Value> now;
        for (const auto& page : report.pages) if (auto url = parse_url(page["url"].asString())) now[route_key(*url)] = page;
        for (const auto& page : comparison.pages) {
            auto url = parse_url(page["url"].asString());
            if (!url || !now.contains(route_key(*url))) continue;
            const auto& current = now.at(route_key(*url));
            const auto& observed = std::as_const(current)["indexing"];
            const auto& other_indexing = page["indexing"];
            auto canonical_targets = [](const Value& indexing, const string& site) {
                std::set<string> result;
                for (const auto& candidate : indexing["canonicals"]) {
                    if (auto parsed = parse_url(candidate["target"].asString()))
                        result.insert(parsed->origin == site ? route_key(*parsed) : parsed->absolute);
                }
                return result;
            };
            if (current["status"] != page["status"] || observed["html_noindex"] != other_indexing["html_noindex"] ||
                observed["header_noindex"] != other_indexing["header_noindex"] ||
                canonical_targets(observed, root.origin) != canonical_targets(other_indexing, alternate->origin)) {
                Value evidence;
                evidence["current"] = current;
                evidence["other"] = page;
                report.add("warning", "migration.page_difference", current["url"].asString(),
                           "HTTP status, canonical targets, or noindex policy differs between the two site routes.", {}, 0, {}, evidence);
            }
        }
    }
    for (const auto& file : options.redirect_maps) {
        auto redirects = read_json(utf8_path(file));
        if (!redirects.isObject()) throw std::runtime_error("Redirect map expects an object of old URL to expected URL");
        for (const auto& source : redirects.getMemberNames()) {
            if (!redirects[source].isString()) throw std::runtime_error("Redirect destinations must be URL strings");
            auto from = parse_url(source, root.origin + "/");
            auto to = parse_url(redirects[source].asString(), root.origin + "/");
            if (!from || !to || from->fragment || to->fragment || !origins.contains(from->origin) || !origins.contains(to->origin))
                throw std::runtime_error("Redirect endpoints need audited HTTP(S) origins: " + source);
            auto response = fetch(*from, origins, options.timeout, 0);
            auto evidence = response_evidence(response);
            evidence["expected_destination"] = to->absolute;
            if (!response.error.empty() || response.status < 200 || response.status >= 300 ||
                response.redirects.empty() || response.final_url != to->absolute ||
                std::ranges::any_of(response.redirect_statuses, [](long status) { return status != 301 && status != 308; }))
                report.add("error", "migration.redirect_mismatch", from->absolute,
                           "The old route lacks a permanent redirect chain to the expected working URL.", {}, 0,
                           "Check redirect destinations including the path and query string.", evidence);
        }
    }
}
}

void advanced_audit(const Options& options, const Url& root, const std::set<string>& origins, Report& report) {
    if (options.diagnose) {
        options.step("delivery");
        diagnose_fetches(options, root, origins, report);
    }
    if (options.crawl_limit || !options.crawl_manifest.empty()) options.step("reachability");
    audit_reachability(options, root, origins, report);
    if (!options.compare_site.empty() || !options.redirect_maps.empty()) options.step("migration");
    audit_migration(options, root, origins, report);
    if (!options.gsc_property.empty() || !options.gsc_file.empty() || !options.verified_log_file.empty())
        options.step("evidence");
    reconcile_search_evidence(options, root, report);
}

void check_retired_assets(const Options& options,const Value& previous,Report& report) {
    const auto root=parse_url(report.target);
    if (!root || previous["target"]!=report.target || !previous["browser_pages"].isArray())
        throw std::runtime_error("Retired asset checks require a matching browser baseline");
    std::set<string> seen;
    for (const auto& page:report.browsers)
        for (const auto& asset:page["quality"]["cache"]["assets"]) seen.insert(asset["url"].asString());
    std::vector<Url> batch;
    for (const auto& page:previous["browser_pages"]) {
        for (const auto& asset:page["quality"]["cache"]["assets"]) {
            if (batch.size()==24) break;
            if (!asset["immutable"].asBool() || !asset["body_fingerprint"].isString()) continue;
            const auto url=parse_url(asset["url"].asString());
            if (!url || url->origin!=root->origin || url->fragment || !url->query.empty() ||
                !(url->path.ends_with(".js") || url->path.ends_with(".mjs") || url->path.ends_with(".css")) ||
                !seen.insert(url->absolute).second) continue;
            batch.push_back(*url);
        }
        if (batch.size()==24) break;
    }
    if (batch.empty()) return;
    options.step("retired");
    const auto responses=fetch_batch(batch,{root->origin},options.timeout,8192,options.jobs,false);
    for (size_t i=0;i<responses.size();++i) {
        const auto& r=responses[i];
        const bool html=r.status==200 && lower(r.header("content-type")).starts_with("text/html");
        if (r.status==404 || r.status==410 || html) {
            Value evidence;
            evidence["status"]=static_cast<int>(r.status);
            evidence["content_type"]=r.header("content-type");
            report.add("warning","cache.previous_asset_missing",batch[i].absolute,
                "A script or stylesheet referenced by the previous build is no longer available.",{},0,
                "Keep previous fingerprinted files available for open tabs. Test lazy navigation across deployments.",evidence);
        } else if (!r.error.empty() || r.status>=400) {
            report.complete=false;
            report.incomplete_urls.insert(batch[i].absolute);
            report.add("info","cache.previous_asset_unverified",batch[i].absolute,
                "The previous asset could not be verified.",{},0,"Check the deployment archive and retry.",response_evidence(r));
        }
    }
}
