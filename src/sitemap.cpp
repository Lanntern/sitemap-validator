#include "audit.hpp"
#include "page_inventory.hpp"
#include "retest.hpp"
#include "robots.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <sstream>

namespace {
constexpr std::string_view sm = "http://www.sitemaps.org/schemas/sitemap/0.9";
constexpr std::string_view image = "http://www.google.com/schemas/sitemap-image/1.1";
constexpr std::string_view video = "http://www.google.com/schemas/sitemap-video/1.1";
constexpr std::string_view news = "http://www.google.com/schemas/sitemap-news/0.9";
constexpr std::string_view xhtml = "http://www.w3.org/1999/xhtml";

struct Entry {
    Url url;
    string sitemap;
    unsigned line;
    std::map<string, string> alternates;
    string lastmod;
};
struct Pending {
    Url url;
    string parent;
    unsigned line = 0;
    bool fallback = false;
    bool parent_index = false;
};
struct Counts {
    unsigned entries = 0, missing_dates = 0, dated = 0, images = 0, videos = 0, news_items = 0;
    std::set<string> dates;
};

bool digits(std::string_view value) {
    return !value.empty() && std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; });
}
int number(std::string_view value) {
    int result = 0;
    std::from_chars(value.data(), value.data() + value.size(), result);
    return result;
}
enum class Date { invalid, valid, future };
std::optional<std::chrono::sys_seconds> parse_date(std::string_view date) {
    using namespace std::chrono;
    if (date.size() < 10 || date[4] != '-' || date[7] != '-' || !digits(date.substr(0, 4)) ||
        !digits(date.substr(5, 2)) || !digits(date.substr(8, 2))) return std::nullopt;
    year_month_day day{year(number(date.substr(0, 4))), month(number(date.substr(5, 2))),
                       std::chrono::day(number(date.substr(8, 2)))};
    if (!day.ok() || int(day.year()) == 0) return std::nullopt;
    if (date.size() == 10) return sys_days(day);
    if (date.size() < 17 || date[10] != 'T' || date[13] != ':' ||
        !digits(date.substr(11, 2)) || !digits(date.substr(14, 2))) return std::nullopt;
    int hour = number(date.substr(11, 2)), minute = number(date.substr(14, 2)), second = 0;
    size_t pos = 16;
    if (date[pos] == ':') {
        if (!digits(date.substr(++pos, 2)) || date.size() < pos + 2) return std::nullopt;
        second = number(date.substr(pos, 2));
        pos += 2;
        if (pos < date.size() && date[pos] == '.') {
            size_t start = ++pos;
            while (pos < date.size() && digits(date.substr(pos, 1))) ++pos;
            if (start == pos) return std::nullopt;
        }
    }
    if (hour > 23 || minute > 59 || second > 59 || pos >= date.size()) return std::nullopt;
    int offset = 0;
    auto zone = date.substr(pos);
    if (zone != "Z") {
        if (zone.size() != 6 || (zone[0] != '+' && zone[0] != '-') || zone[3] != ':' ||
            !digits(zone.substr(1, 2)) || !digits(zone.substr(4, 2))) return std::nullopt;
        int zh = number(zone.substr(1, 2)), zm = number(zone.substr(4, 2));
        if (zh > 14 || zm > 59 || (zh == 14 && zm != 0)) return std::nullopt;
        offset = (zh * 60 + zm) * (zone[0] == '-' ? -1 : 1);
    }
    return sys_days(day) + hours(hour) + minutes(minute - offset) + seconds(second);
}


Date date_state(std::string_view date) {
    using namespace std::chrono;
    auto time = parse_date(date);
    if (!time) return Date::invalid;
    auto now = system_clock::now();
    if (date.size() == 10) return *time > floor<days>(now) + days(1) ? Date::future : Date::valid;
    return *time > now + minutes(5) ? Date::future : Date::valid;
}

std::vector<const Element*> children(const Xml& xml, const Element& parent,
                                     std::string_view ns, std::string_view name) {
    std::vector<const Element*> found;
    for (auto index : parent.children) {
        const auto& child = xml.elements[index];
        if (child.ns == ns && child.name == name) found.push_back(&child);
    }
    return found;
}

string attr(const Element& element, const string& key) {
    auto entry = std::ranges::find(element.attrs, key, &std::pair<string, string>::first);
    return entry == element.attrs.end() ? string() : entry->second;
}

string directory(const Url& url) {
    return url.path.substr(0, url.path.rfind('/') + 1);
}

void check_extensions(const Xml& xml, const Element& node, Entry& entry, Counts& counts, Report& report, Value& assets) {
    unsigned image_count = 0, video_count = 0, news_count = 0;
    auto issue = [&](string severity, string code, string message, unsigned line, string fix = {}) {
        report.add(severity, code, entry.url.absolute, message, entry.sitemap, line, fix);
    };
    auto asset = [&](const string& url, const string& type, unsigned line) {
        if (assets.isNull() || assets.size() >= 10'000) return;
        auto parsed = parse_url(url);
        if (!parsed) return;
        Value item;
        item["url"] = parsed->absolute;
        item["type"] = type;
        item["page"] = entry.url.absolute;
        item["sitemap"] = entry.sitemap;
        item["line"] = line;
        assets.append(item);
    };
    for (auto index : node.children) {
        const auto& child = xml.elements[index];
        if (child.ns == image && child.name == "image") {
            ++image_count;
            auto locations = children(xml, child, image, "loc");
            if (locations.size() != 1 || !parse_url(trim(locations.front()->text))) {
                issue("error", "image.invalid_location", "An image entry needs exactly one absolute image URL.", child.line);
            } else asset(trim(locations.front()->text), "image", child.line);
        } else if (child.ns == video && child.name == "video") {
            ++video_count;
            for (const auto* tag : {"title", "description", "thumbnail_loc"}) {
                auto fields = children(xml, child, video, tag);
                if (fields.size() != 1 || trim(fields.front()->text).empty() ||
                    (string(tag) == "thumbnail_loc" && !parse_url(trim(fields.front()->text)))) {
                    issue("error", "video.required_field", string("Missing or invalid video:") + tag, child.line);
                } else if (string(tag) == "thumbnail_loc") asset(trim(fields.front()->text), "image", child.line);
            }
            auto content = children(xml, child, video, "content_loc");
            auto player = children(xml, child, video, "player_loc");
            if (!content.empty()) asset(trim(content.front()->text), "video", child.line);
            if ((content.empty() || !parse_url(trim(content.front()->text))) &&
                (player.empty() || !parse_url(trim(player.front()->text)))) {
                issue("error", "video.missing_source", "Supply a valid video content or player URL.", child.line);
            }
        } else if (child.ns == news && child.name == "news") {
            ++news_count;
            auto publication = children(xml, child, news, "publication");
            auto title = children(xml, child, news, "title");
            auto date = children(xml, child, news, "publication_date");
            auto has = [&](const char* name) {
                if (publication.size() != 1) return false;
                auto fields = children(xml, *publication.front(), news, name);
                return fields.size() == 1 && !trim(fields.front()->text).empty();
            };
            if (!has("name") || !has("language") || title.size() != 1 || trim(title.front()->text).empty() ||
                date.size() != 1 || date_state(trim(date.front()->text)) != Date::valid) {
                issue("error", "news.required_fields", "News entry needs publication name and language, title, and a valid publication date.", child.line);
            } else if (auto timestamp = parse_date(trim(date.front()->text)); timestamp &&
                       *timestamp < std::chrono::system_clock::now() - std::chrono::days(2)) {
                issue("warning", "news.expired_metadata", "News publication date is older than two days.", date.front()->line,
                      "Remove News metadata for older articles while retaining the ordinary sitemap entry if needed.");
            }
        } else if (child.ns == xhtml && child.name == "link" && lower(attr(child, "rel")) == "alternate") {
            auto language = lower(attr(child, "hreflang"));
            auto href = parse_url(attr(child, "href"));
            if (language.empty() || !href || href->fragment) {
                issue("error", "hreflang.invalid", "Alternate needs an hreflang value and an absolute HTTP(S) URL without a fragment.", child.line);
            } else if (!entry.alternates.emplace(language, href->absolute).second) {
                issue("warning", "hreflang.duplicate_language", "Repeated hreflang on this URL: " + language, child.line);
            }
        }
    }
    if (image_count > 1000) issue("error", "image.entry_limit", "Google supports up to 1,000 image entries per page.", node.line);
    if (news_count > 1) issue("error", "news.multiple_entries", "A URL can contain one news:news element.", node.line);
    if (!entry.alternates.empty() && std::ranges::none_of(entry.alternates, [&](const auto& item) {
            return item.second == entry.url.absolute;
        })) issue("warning", "hreflang.missing_self", "Alternate set has no self-reference.", node.line);
    counts.images += image_count;
    counts.videos += video_count;
    counts.news_items += news_count;
}

class Audit {
public:
    Audit(Options options, Url root) : options(std::move(options)), root(std::move(root)) {
        report.target = this->root.absolute;
        if (this->options.extension_fetches) assets = Value(Json::arrayValue);
        cache = {utf8_path(this->options.cache_dir), this->options.full};
        for (auto& raw : this->options.preview_origins) {
            auto preview = parse_url(raw);
            if (!preview || preview->path != "/" || !preview->query.empty() || preview->fragment ||
                preview->origin == this->root.origin)
                throw std::runtime_error("--preview-origin expects a distinct HTTP(S) origin: " + raw);
            raw = preview->origin;
        }
        report.profile = audit_profile(this->options);
        report.page_limit = this->options.sitemap_only || this->options.only == "robots" ||
                            this->options.only == "llms" ? 0 : this->options.max_pages;
        origins.insert(this->root.origin);
        for (const auto& raw : this->options.allow_origins) {
            auto url = parse_url(raw);
            if (!url || url->path != "/" || !url->query.empty() || url->fragment)
                throw std::runtime_error("--allow-origin expects an HTTP(S) origin: " + raw);
            origins.insert(url->origin);
        }
    }

    std::optional<Report> focused() {
        const auto& rule=options.retest;
        const bool http=rule=="page.redirect" || rule=="page.fetch";
        const bool metric=retests::metric(rule)!=nullptr;
        const bool axe=retests::axe_rule(rule) && !options.axe_script.empty();
        const bool browser=metric || axe || rule=="browser.console_error" || rule=="browser.console_warning" ||
            rule=="browser.exception" || rule=="browser.csp" || rule=="browser.hydration_mismatch" ||
            rule=="browser.http_error";
        if (!http && !browser) return std::nullopt;
        const auto& routes=browser && !options.browser_urls.empty()?options.browser_urls:options.changed_routes;
        if (routes.empty() || (http && !options.changed_only) || (browser && options.browser.empty()))
            return std::nullopt;
        std::vector<Url> targets;
        std::set<string> seen;
        for (const auto& route:routes) {
            auto target=parse_url(route,root.origin+"/");
            if (!target || target->fragment || !origins.contains(target->origin))
                throw std::runtime_error("Retest URL outside audit scope: "+route);
            if (seen.insert(target->absolute).second) targets.push_back(std::move(*target));
        }
        if (targets.size()>20) throw std::runtime_error("Retest at most 20 URLs at a time");
        report.diagnostics["retest_strategy"]=http?"http":metric?"cold timings":axe?"axe rule":"browser";
        report.diagnostics["retest_requested"]=Json::UInt(targets.size());
        if (http) {
            auto responses=fetch_batch(targets,origins,options.timeout,64*1024,options.jobs,false,{},
                [&](size_t completed){options.step("pages",{},completed,targets.size());});
            for (size_t i=0;i<targets.size();++i) {
                const auto& response=responses[i];
                auto evidence=response_evidence(response);
                evidence["url"]=targets[i].absolute;
                report.pages.append(evidence);
                const bool success=response.error.empty() && response.status>=200 && response.status<300;
                report.diagnostics["retest_pages"][targets[i].absolute]=success?"verified fixed":"not rechecked";
                if (rule=="page.redirect" && !response.redirects.empty())
                    report.add("warning",rule,targets[i].absolute,"Listed page redirects.",{},0,"List the final canonical URL.",evidence);
                if (rule=="page.fetch" && !success)
                    report.add("error",rule,targets[i].absolute,"Listed URL did not return a successful HTTP response.",{},0,
                        "Fix the URL or remove it from the sitemap.",evidence);
                if (!success) report.incomplete_urls.insert(targets[i].absolute);
            }
            report.diagnostics["retest_observed"]=Json::UInt(targets.size()-report.incomplete_urls.size());
        } else {
            auto narrow=options;
            narrow.focused_retest=true;
            narrow.quality=metric || axe;
            narrow.deep=narrow.experiments=narrow.test_journeys=narrow.crux=false;
            narrow.browser_wait=std::max(750u,narrow.browser_wait);
            if (!axe) narrow.axe_script.clear();
            narrow.webdriver.clear();
            run_browser(narrow,targets,origins,report);
            unsigned observed=0;
            for (const auto& target:targets) report.diagnostics["retest_pages"][target.absolute]="not rechecked";
            for (const auto& page:report.browsers) {
                if (!page["retest_observed"].asBool()) continue;
                ++observed;
                const auto requested=page["requested_url"].asString();
                if (!report.incomplete_urls.contains(requested) && report.diagnostics["retest_pages"].isMember(requested))
                    report.diagnostics["retest_pages"][requested]="verified fixed";
            }
            report.diagnostics["retest_observed"]=observed;
        }
        for (const auto& finding:report.findings) {
            if (finding.code!=rule || !report.diagnostics["retest_pages"].isMember(finding.url)) continue;
            // HTTP rules directly diagnose the response. For browser rules a partial
            // page can prove a recurrence, but cannot prove absence of the rule.
            report.diagnostics["retest_pages"][finding.url]="still failing";
        }
        return std::move(report);
    }

    Report run() {
        if (auto result=focused()) return std::move(*result);
        if (!options.source_map.empty()) options.step("source");
        sources = load_sources(options, root);
        for (const auto& changed : sources.changed_routes) {
            auto url = parse_url(changed);
            if (!origins.contains(url->origin)) throw std::runtime_error("Changed route outside audit scope: " + changed);
        }
        if (!options.source_map.empty()) {
            report.source_history["mapped_routes"] = static_cast<unsigned>(sources.routes.size());
            report.source_history["checked"] = 0;
            report.source_history["skipped"] = 0;
            report.source_history["matched"] = 0;
        }
        const bool crawl_files = !options.sitemap_only && options.only != "sitemap";
        if (crawl_files && options.only != "llms") {
            auto robots = *parse_url(root.origin + "/robots.txt");
            options.step("robots", robots.absolute);
            audit_robots(robots, robots_response(root.origin), options, report);
        }
        if (crawl_files && options.only != "robots") {
            auto urls = options.llms_urls;
            if (urls.empty()) urls.push_back(root.path.ends_with("/llms.txt") && options.only == "llms" ?
                                            root.absolute : root.origin + "/llms.txt");
            std::set<string> checked_llms;
            for (const auto& raw : urls) {
                auto url = parse_url(raw, root.origin + "/");
                if (!url || url->fragment || !origins.contains(url->origin))
                    throw std::runtime_error("--llms expects a URL on an audited origin: " + raw);
                if (checked_llms.insert(url->absolute).second) {
                    options.step("llms", url->absolute);
                    audit_llms(*url, root, options, origins, options.bots.empty() ? Response{} : robots_response(root.origin), report, cache);
                }
            }
        }
        if (options.only == "robots" || options.only == "llms") return std::move(report);
        for (const auto& raw : options.sitemaps) {
            auto url = parse_url(raw, root.absolute);
            if (!url || url->fragment) throw std::runtime_error("Invalid --sitemap URL: " + raw);
            queue.push_back({*url, {}});
        }
        if (queue.empty() && (root.path.ends_with(".xml") || root.path.ends_with(".xml.gz") ||
                              (root.path.ends_with(".txt") && !root.path.ends_with("/robots.txt")))) {
            queue.push_back({root, {}});
        }
        if (queue.empty()) {
            options.step("discovery");
            discover();
        }
        while (!queue.empty()) {
            auto next = std::move(queue.front());
            queue.pop_front();
            if (seen.contains(next.url.absolute) || (next.fallback && valid_sitemaps > 0)) continue;
            if (sitemap_requests >= options.max_sitemaps) {
                report.complete = false;
                report.add("warning", "audit.sitemap_budget", root.absolute, "Sitemap traversal stopped at the configured budget.",
                           {}, 0, "Raise --max-sitemaps to cover the remaining index entries.");
                break;
            }
            seen.insert(next.url.absolute);
            ++sitemap_requests;
            options.step("sitemaps", next.url.absolute, sitemap_requests - 1);
            sitemap(next);
        }
        if (!valid_sitemaps) report.complete = false;
        if (!valid_sitemaps) report.add("error", "sitemap.none_valid", root.absolute,
            "No supported sitemap could be parsed.", {}, 0, "Check robots.txt or supply --sitemap explicitly.");
        report.discovered = static_cast<unsigned>(pages.size());
        if (options.inventory_requested || options.deep || options.diagnose || options.crawl_limit || !options.compare_site.empty() ||
            !options.crawl_manifest.empty() || !options.gsc_file.empty() || !options.gsc_property.empty()) {
            for (const auto& key : page_order) {
                const auto& entry = pages.at(key);
                Value item;
                item["url"] = key;
                item["sitemap"] = entry.sitemap;
                item["line"] = entry.line;
                if (!entry.lastmod.empty()) item["lastmod"] = entry.lastmod;
                report.inventory.append(std::move(item));
            }
        }
        options.step("alternates");
        check_reciprocity();
        if (!options.sitemap_only) check_pages();
        if (!options.sitemap_only && options.only.empty() && !options.changed_only) {
            options.step("site-setup", setup_url().absolute);
            audit_site_setup(options, setup_url(), origins, setup_response ? &*setup_response : nullptr, report);
        }
        if (!options.browser.empty()) {
            std::vector<Url> urls;
            if (options.browser_urls.empty()) {
                if (!options.changed_only) {
                    const bool input_file = root.path.ends_with(".xml") || root.path.ends_with(".xml.gz") ||
                                            root.path.ends_with(".txt");
                    urls.push_back(options.quality && input_file ? *parse_url(root.origin + "/") : root);
                }
                for (const auto& changed : sources.changed_routes) {
                    if (urls.size() >= (options.quality ? options.quality_pages : 6)) break;
                    if (options.changed_only || changed != root.absolute) urls.push_back(*parse_url(changed));
                }
                if (!options.changed_only && !options.quality) for (const auto& item : report.sitemaps) {
                    if (item["format"].asString() == "xml" && !item["gzip"].asBool()) {
                        auto url = parse_url(item["final_url"].asString());
                        if (url && origins.contains(url->origin) && std::ranges::none_of(urls, [&](const auto& existing) { return existing.absolute == url->absolute; })) {
                            urls.push_back(*url);
                            break;
                        }
                    }
                }
            }
            for (const auto& raw : options.browser_urls) {
                auto url = parse_url(raw, root.absolute);
                if (!url || !origins.contains(url->origin)) throw std::runtime_error("Browser URL outside audit scope: " + raw);
                if (std::ranges::none_of(urls, [&](const Url& item) { return item.absolute == url->absolute; }))
                    urls.push_back(*url);
            }
            if (options.quality && options.browser_urls.empty() && !options.changed_only) {
                select_quality_pages(urls, options.quality_pages);
            }
            if (options.explore_pages && !options.changed_only) {
                unsigned added = 0;
                for (const auto& page : report.pages) {
                    if (added == options.explore_pages) break;
                    if (!page["indexing"].isObject() || !page["indexing"]["html_head_complete"].asBool()) continue;
                    auto url = parse_url(page["url"].asString());
                    if (url && origins.contains(url->origin) && std::ranges::none_of(urls, [&](const auto& item) {
                        return item.absolute == url->absolute;
                    })) {
                        urls.push_back(*url);
                        ++added;
                    }
                }
            }
            run_browser(options, urls, origins, report);
            if (!options.webdriver.empty()) audit_webdrivers(options, urls, origins, report);
            if (options.quality) {
                audit_date_consistency(options, report);
                report.coalesce_cache_findings();
            }
        }
        if (!options.pagespeed.empty()) {
            std::vector<Url> urls;
            if (!root.path.ends_with(".xml") && !root.path.ends_with(".txt") && !root.path.ends_with(".xml.gz"))
                urls.push_back(root);
            select_quality_pages(urls, options.pagespeed_pages);
            audit_pagespeed(options, urls, report);
        }
        advanced_audit(options, root, origins, report);
        if (options.deep) audit_site_graph(options, origins, report);
        page_inventory::metadata_findings(report);
        if (!assets.isNull()) {
            options.step("media");
            audit_extensions(options, origins, assets, report);
        }
        if (!sources.changed_routes.empty() || !options.changed_since.empty()) {
            report.source_history["changed_routes"] = Value(Json::arrayValue);
            for (const auto& changed : sources.changed_routes) report.source_history["changed_routes"].append(changed);
        }
        // Preserve the route mapping separately from evidence, which is part
        // of the finding identity and grouping key.
        if (!sources.routes.empty()) {
            std::set<string> annotated;
            for (const auto& finding : report.findings) {
                auto where=sources.routes.find(finding.url);
                if (where==sources.routes.end() || !annotated.insert(finding.url).second) continue;
                for (const auto& file:where->second)
                    report.source_history["affected_sources"][finding.url].append(file);
            }
        }
        return std::move(report);
    }

private:
    Options options;
    Url root;
    HttpCache cache;
    SourceHistory sources;
    Value assets;
    std::map<string, Response> missing_probes;
    Report report;
    std::set<string> origins, seen, processed;
    std::deque<Pending> queue;
    std::map<string, Entry> pages;
    std::vector<string> page_order;
    unsigned valid_sitemaps = 0, sitemap_requests = 0;
    std::map<string, Response> robots_responses;

    const Response& robots_response(const string& origin) {
        if (auto found = robots_responses.find(origin); found != robots_responses.end()) return found->second;
        return robots_responses.emplace(origin, fetch(*parse_url(origin + "/robots.txt"),
            origins, options.timeout, 500 * 1024, cache)).first->second;
    }
    unsigned inspected_entries = 0;
    bool entry_budget_reported = false;

    bool within_entry_budget(const Url& source) {
        if (inspected_entries < 250'000) {
            ++inspected_entries;
            return true;
        }
        if (!entry_budget_reported) {
            entry_budget_reported = true;
            report.complete = false;
            report.add("warning", "audit.entry_budget", source.absolute, "The audit inspected its maximum of 250,000 entries.");
        }
        return false;
    }

    void discover() {
        auto robots = *parse_url(root.origin + "/robots.txt");
        const auto& response = robots_response(root.origin);
        if (!response.error.empty() || response.truncated || (response.status != 200 && response.status != 404 &&
            response.status != 410)) report.incomplete_urls.insert(robots.absolute);
        for (const auto& entry : robots_sitemaps(response)) {
            if (std::ranges::find(options.preview_origins, entry.url.origin) != options.preview_origins.end())
                report.add("error", "policy.preview_robots_sitemap", entry.url.absolute,
                           "robots.txt advertises a sitemap on a configured preview origin.", robots.absolute, entry.line,
                           "Publish a sitemap URL on the public site origin.");
            queue.push_back({entry.url, robots.absolute, entry.line});
        }
        if (queue.empty()) {
            report.add("info", "robots.no_sitemap", robots.absolute, "No usable Sitemap directive was found. Trying /sitemap.xml and /sitemap_index.xml.");
            queue.push_back({*parse_url(root.origin + "/sitemap.xml"), {}, 0, true});
            queue.push_back({*parse_url(root.origin + "/sitemap_index.xml"), {}, 0, true});
        }
    }

    void register_page(Entry entry) {
        auto key = entry.url.absolute;
        auto found = pages.find(key);
        if (found != pages.end()) {
            Value evidence;
            evidence["first_sitemap"] = found->second.sitemap;
            evidence["first_line"] = found->second.line;
            report.add("warning", "url.duplicate", key, "URL appears more than once in the audited sitemaps.",
                       entry.sitemap, entry.line, "Keep one canonical entry for this URL.", evidence);
            return;
        }
        page_order.push_back(key);
        pages.emplace(std::move(key), std::move(entry));
    }

    void validate_scope(const Url& owner, const Url& url, unsigned line) {
        if (std::ranges::find(options.preview_origins, url.origin) != options.preview_origins.end())
            report.add("error", "policy.preview_sitemap_url", url.absolute, "The sitemap references a configured preview origin.",
                       owner.absolute, line, "Generate sitemap URLs using the public site origin.");
        if (owner.origin != url.origin) {
            report.add("warning", "url.cross_origin", url.absolute, "Sitemap and entry use different origins.", owner.absolute, line,
                       "Verify cross-site submission where applicable.");
        } else if (!url.path.starts_with(directory(owner))) {
            report.add("warning", "url.outside_directory", url.absolute, "Entry is outside the sitemap directory scope.",
                       owner.absolute, line, "Place the sitemap at a common parent or verify Search Console submission rules.");
        }
    }

    void check_source_date(const string& url, const Url& sitemap, unsigned line, const string& observed) {
        const auto mapped = sources.routes.find(url);
        if (mapped == sources.routes.end()) return;
        auto& summary = report.source_history;
        auto update = [&](const char* key) { summary[key] = summary[key].asUInt() + 1; };
        std::optional<std::chrono::sys_seconds> latest;
        string stamp;
        Value evidence;
        evidence["sources"] = Value(Json::arrayValue);
        for (const auto& file : mapped->second) {
            evidence["sources"].append(file);
            auto found = sources.last_commit.find(file);
            auto date = found == sources.last_commit.end() ? std::nullopt : parse_date(found->second);
            if (!date || sources.working_tree_changes.contains(file)) {
                update("skipped");
                report.incomplete_urls.insert(url);
                evidence["source"] = file;
                report.add("info", "lastmod.source_unverified", url, "A mapped source has working-tree changes or no usable commit date.",
                           sitemap.absolute, line, "Commit the source changes or correct the source map before comparing dates.", evidence);
                return;
            }
            if (!latest || *date > *latest) {
                latest = date;
                stamp = found->second;
                evidence["latest_source"] = file;
            }
        }
        if (!latest) return;
        update("checked");
        report.checked_source_urls.insert(url);
        evidence["source_commit_date"] = stamp;
        evidence["observed_lastmod"] = observed;
        if (observed.empty()) {
            report.add("info", "lastmod.source_missing", url, "A mapped source date is available for this missing lastmod.",
                       sitemap.absolute, line, "Generate lastmod from the relevant content revision.", evidence);
            return;
        }
        auto date = parse_date(observed);
        if (!date) return;
        auto expected = *latest;
        if (observed.size() == 10) expected = std::chrono::floor<std::chrono::days>(expected);
        if (*date == expected) update("matched");
        else report.add("warning", *date > expected ? "lastmod.after_source" : "lastmod.before_source", url,
                        *date > expected ? "Sitemap lastmod is later than the latest mapped source commit."
                                         : "Sitemap lastmod predates the latest mapped source commit.",
                        sitemap.absolute, line, "Verify that the source map covers meaningful page changes and that generation uses those dates.", evidence);
    }

    void check_date(const Xml& xml, const Element& node, const Url& source, const string& url, Counts& counts, bool index) {
        auto dates = children(xml, node, sm, "lastmod");
        if (dates.empty()) {
            ++counts.missing_dates;
            if (!index) {
                report.add("info", "lastmod.missing", url, "Optional lastmod is missing.", source.absolute, node.line,
                           "Add a date only when it can track significant changes to this page.");
                check_source_date(url, source, node.line, {});
            }
            return;
        }
        if (dates.size() > 1) report.add("error", "lastmod.duplicate", url, "Entry contains multiple lastmod values.",
                                         source.absolute, dates[1]->line);
        auto date = trim(dates.front()->text);
        auto validity = dates.front()->children.empty() ? date_state(date) : Date::invalid;
        if (validity == Date::invalid) {
            report.add("error", "lastmod.invalid", url, "Invalid lastmod date: " + date, source.absolute, dates.front()->line,
                       "Use a real calendar date or an ISO timestamp with an explicit timezone.");
        } else if (validity == Date::future) {
            report.add("warning", "lastmod.future", url, "lastmod appears to be in the future: " + date,
                       source.absolute, dates.front()->line, "Check the date source and timezone.");
        } else {
            ++counts.dated;
            counts.dates.insert(date);
            if (!index) check_source_date(url, source, dates.front()->line, date);
        }
    }

    void validate_optional(const Xml& xml, const Element& node, const Url& source, const Url& url) {
        for (const auto* name : {"priority", "changefreq"}) {
            auto fields = children(xml, node, sm, name);
            if (fields.empty()) continue;
            auto value = trim(fields.front()->text);
            bool valid = false;
            if (string(name) == "priority") {
                std::string_view decimal(value);
                if (decimal.starts_with('+')) decimal.remove_prefix(1);
                auto dot = decimal.find('.');
                auto integer = decimal.substr(0, dot);
                auto fraction = dot == decimal.npos ? std::string_view{} : decimal.substr(dot + 1);
                if ((!integer.empty() || !fraction.empty()) && (integer.empty() || digits(integer)) &&
                    (fraction.empty() || digits(fraction))) {
                    auto nonzero = integer.find_first_not_of('0');
                    valid = nonzero == integer.npos || (integer.substr(nonzero) == "1" &&
                            fraction.find_first_not_of('0') == fraction.npos);
                }
            } else {
                static const std::set<string> frequencies{"always", "hourly", "daily", "weekly", "monthly", "yearly", "never"};
                valid = frequencies.contains(value);
            }
            if (!valid || fields.size() > 1 || !fields.front()->children.empty()) {
                report.add("error", "sitemap.invalid_optional_field", url.absolute, string("Invalid or repeated ") + name + ".",
                           source.absolute, fields.front()->line);
            }
        }
    }

    void xml_entries(const Pending& pending, const Url& source, const Xml& xml, Counts& counts, Value& item) {
        if (!xml.error.empty()) {
            Value evidence;
            evidence["column"] = xml.error_column;
            evidence["byte_offset"] = static_cast<Json::UInt64>(xml.error_offset);
            if (!xml.error_excerpt.empty()) evidence["excerpt"] = xml.error_excerpt;
            report.add("error", "sitemap.invalid_xml", source.absolute, xml.error, source.absolute, xml.error_line,
                       "Serve well-formed UTF-8 XML.", evidence);
            return;
        }
        const auto& top = xml.elements.front();
        if ((top.name != "urlset" && top.name != "sitemapindex") || top.ns != sm) {
            report.add("error", "sitemap.invalid_root", source.absolute,
                       "Expected urlset or sitemapindex in the sitemap protocol namespace.", source.absolute, top.line);
            return;
        }
        ++valid_sitemaps;
        bool index = top.name == "sitemapindex";
        item["kind"] = index ? "index" : "urlset";
        item["xml_stylesheet"] = xml.stylesheet;
        if (xml.stylesheet && options.diagnose) {
            report.add("info", "sitemap.stylesheet_presentation", source.absolute,
                       "An XML stylesheet controls browser presentation independently of sitemap validity.");
            if (auto stylesheet = parse_url(xml.stylesheet_href, source.absolute); stylesheet &&
                origins.contains(stylesheet->origin)) {
                auto response = fetch(*stylesheet, origins, std::min(options.timeout, 5u), 8192, cache);
                item["stylesheet_response"] = response_evidence(response);
                if (!response.error.empty() || response.status < 200 || response.status >= 300 || html_response(response))
                    report.add("warning", "sitemap.stylesheet_fetch", stylesheet->absolute,
                               "The sitemap's browser stylesheet did not return a usable response.",
                               source.absolute, 0, "Fix the optional stylesheet separately from the sitemap payload.", item["stylesheet_response"]);
            }
        }
        if (index && pending.parent_index) {
            report.add("error", "sitemap.nested_index", source.absolute, "Google does not support a sitemap index inside another index.",
                       pending.parent, pending.line, "Reference the child sitemap files directly.");
        }
        if (!trim(top.text).empty()) report.add("error", "sitemap.unexpected_text", source.absolute, "Unexpected text in sitemap root.", source.absolute, top.line);
        std::set<string> child_sitemaps;
        for (auto id : top.children) {
            const auto& node = xml.elements[id];
            if (node.ns != sm || node.name != (index ? "sitemap" : "url")) {
                if (node.ns == sm || node.ns.empty())
                    report.add("error", "sitemap.unexpected_entry", source.absolute, "Unexpected root child: " + string(node.name), source.absolute, node.line);
                continue;
            }
            if (++counts.entries > 50'000 || !within_entry_budget(source)) continue;
            auto loc = children(xml, node, sm, "loc");
            auto raw = loc.empty() ? string() : trim(loc.front()->text);
            auto url = parse_url(raw);
            if (!url || url->fragment || raw.size() >= 2048 || loc.size() != 1 || !loc.front()->children.empty()) {
                report.add("error", "url.invalid_loc", raw.empty() ? source.absolute : raw,
                           "Entry needs one absolute HTTP(S) loc under 2,048 bytes, without a fragment.", source.absolute, node.line);
                continue;
            }
            validate_scope(source, *url, node.line);
            if (!index && options.retest.starts_with("lastmod.")) {
                auto& n=report.diagnostics["checked_dates"];
                n=n.asUInt()+1;
            }
            check_date(xml, node, source, url->absolute, counts, index);
            if (index) {
                if (url->absolute == source.absolute) {
                    report.add("error", "sitemap.self_reference", url->absolute, "Sitemap index references itself.", source.absolute, node.line);
                } else if (!child_sitemaps.insert(url->absolute).second || seen.contains(url->absolute)) {
                    report.add("warning", "sitemap.repeated_reference", url->absolute, "Sitemap was already visited.", source.absolute, node.line);
                } else {
                    queue.push_back({*url, source.absolute, node.line, false, true});
                }
            } else {
                validate_optional(xml, node, source, *url);
                Entry entry{*url, source.absolute, node.line, {}, {}};
                auto dates = children(xml, node, sm, "lastmod");
                if (!dates.empty()) entry.lastmod = trim(dates.front()->text);
                check_extensions(xml, node, entry, counts, report, assets);
                register_page(std::move(entry));
            }
        }
    }

    void text_entries(const Url& source, const string& body, Counts& counts, Value& item) {
        item["kind"] = "urlset";
        std::istringstream lines(body);
        string raw;
        unsigned line = 0, invalid = 0;
        while (std::getline(lines, raw)) {
            ++line;
            raw = trim(raw);
            if (raw.empty()) continue;
            if (++counts.entries > 50'000 || !within_entry_budget(source)) continue;
            auto url = parse_url(raw);
            if (!url || url->fragment || raw.size() >= 2048) {
                ++invalid;
                if (invalid <= 20) report.add("error", "url.invalid_text_entry", source.absolute,
                    "Expected one absolute HTTP(S) URL per line.", source.absolute, line);
                continue;
            }
            validate_scope(source, *url, line);
            ++counts.missing_dates;
            register_page({*url, source.absolute, line, {}, {}});
        }
        if (counts.entries > invalid) ++valid_sitemaps;
        if (invalid > 20) report.add("error", "sitemap.invalid_text_count", source.absolute,
                                      std::to_string(invalid) + " invalid URL lines. Showing the first 20.");
    }

    void sitemap(const Pending& pending) {
        auto response = fetch(pending.url, origins, options.timeout, sitemap_limit, cache);
        if (pending.fallback && response.error.empty() && (response.status == 404 || response.status == 410)) return;
        auto item = response_evidence(response);
        item["url"] = pending.url.absolute;
        item["discovered_from"] = pending.parent;
        if (!response.error.empty() || response.status != 200 || response.truncated) {
            report.complete = false;
            report.add("error", response.truncated ? "sitemap.byte_limit" : "sitemap.fetch", pending.url.absolute,
                       response.truncated ? "Sitemap exceeds 50 MiB." : "Sitemap fetch did not return HTTP 200.",
                       pending.parent, pending.line, "Check the final URL, status and redirect scope.", item);
            report.sitemaps.append(item);
            return;
        }
        if (!response.redirects.empty()) report.add("warning", "sitemap.redirect", pending.url.absolute,
            "Sitemap URL redirects.", pending.parent, pending.line, "Advertise the final sitemap URL.", item);
        auto source = *parse_url(response.final_url);
        if (!processed.insert(source.absolute).second) {
            item["duplicate_final_url"] = true;
            report.sitemaps.append(item);
            return;
        }
        seen.insert(source.absolute);
        const auto payload = classify_payload(response);
        if (payload == "html" || payload == "edge_challenge") {
            report.complete = false;
            item["payload"] = payload;
            item["prefix"] = trim(response.body.substr(0, 200));
            report.add("error", payload == "html" ? "sitemap.html_fallback" : "sitemap.edge_challenge",
                       source.absolute, "The sitemap URL served an HTML page or edge challenge.", source.absolute, 0,
                       "Check routing, authentication and the submitted sitemap address.", item);
            report.sitemaps.append(item);
            return;
        }
        const bool gzip = response.body.starts_with("\x1f\x8b");
        item["gzip"] = gzip;
        if (gzip) {
            try {
                response.body = gunzip(response.body, sitemap_limit);
            } catch (const std::runtime_error& error) {
                report.add("error", "sitemap.gzip", source.absolute, error.what());
                report.complete = false;
                report.sitemaps.append(item);
                return;
            }
        }
        if (response.body.starts_with("\xef\xbb\xbf")) response.body.erase(0, 3);
        item["bytes"] = static_cast<Json::UInt64>(response.body.size());
        const auto mime = lower(response.header("content-type"));
        const auto first = response.body.find_first_not_of(" \t\r\n");
        Counts counts;
        if (first != string::npos && response.body[first] == '<') {
            item["format"] = "xml";
            if (!gzip && !mime.starts_with("application/xml") && !mime.starts_with("text/xml") &&
                mime.find("+xml") == string::npos) {
                report.add("warning", "sitemap.xml_mime", source.absolute, "XML payload has an unexpected Content-Type.",
                           source.absolute, 0, "Serve XML as application/xml.", item);
            }
            auto before = valid_sitemaps;
            xml_entries(pending, source, parse_xml(response.body), counts, item);
            if (before == valid_sitemaps) report.complete = false;
        } else {
            item["format"] = "text";
            text_entries(source, response.body, counts, item);
        }
        item["entries"] = counts.entries;
        item["lastmod_valid"] = counts.dated;
        item["lastmod_missing"] = counts.missing_dates;
        item["lastmod_distinct"] = static_cast<unsigned>(counts.dates.size());
        item["image_entries"] = counts.images;
        item["video_entries"] = counts.videos;
        item["news_entries"] = counts.news_items;
        if (counts.entries == 0) report.add("warning", "sitemap.empty", source.absolute, "Sitemap has no usable entries.");
        if (counts.entries > 50'000) {
            report.complete = false;
            report.add("error", "sitemap.entry_limit", source.absolute, "Sitemap exceeds 50,000 entries. Inspected the first 50,000.");
        }
        if (counts.news_items > 1000) report.add("error", "news.sitemap_limit", source.absolute, "Google supports up to 1,000 news entries in one sitemap.");
        if (counts.dated >= 20 && counts.dates.size() == 1) report.add("info", "lastmod.uniform", source.absolute,
            "At least 20 entries share the same lastmod. Verify that the dates track individual content updates.");
        report.sitemaps.append(item);
    }

    void check_reciprocity() {
        std::map<string, std::vector<std::string_view>, std::less<>> reverse_targets;
        for (const auto& [key, page] : pages) {
            if (page.alternates.size() <= 16) continue;
            auto& targets = reverse_targets[key];
            targets.reserve(page.alternates.size());
            for (const auto& alternate : page.alternates) targets.emplace_back(alternate.second);
            std::ranges::sort(targets);
        }
        for (const auto& [key, page] : pages) {
            for (const auto& [language, target] : page.alternates) {
                auto found = pages.find(target);
                if (target == key || found == pages.end() || found->second.alternates.empty()) continue;
                const auto indexed = reverse_targets.find(target);
                const bool reciprocal = indexed != reverse_targets.end()
                    ? std::ranges::binary_search(indexed->second, std::string_view(key))
                    : std::ranges::any_of(found->second.alternates, [&](const auto& alternate) {
                        return alternate.second == key;
                    });
                if (!reciprocal) {
                    Value evidence;
                    evidence["alternate_url"] = target;
                    evidence["hreflang"] = language;
                    report.add("warning", "hreflang.missing_return", key,
                               "Audited alternate does not link back in its sitemap set.", page.sitemap, page.line,
                               "Make alternate relationships reciprocal across the localized URLs.", evidence);
                }
            }
        }
    }

    // Plan in sitemap order so parallel completion never changes which
    // twelve controls are sampled, or the order of reported findings.
    std::vector<string> prepare_controls(const std::vector<const Entry*>& selected, size_t first,
                                         const std::vector<Response>& results) {
        std::vector<string> controls(results.size());
        std::vector<Url> pending;
        for (size_t i = 0; i < results.size(); ++i) {
            const auto& response = results[i];
            if (selected[first + i]->sitemap.empty() || response.status != 200 || !response.error.empty() ||
                response.truncated || !html_response(response) || response.body.empty()) continue;
            auto final = parse_url(response.final_url);
            if (!final) continue;
            auto directory = final->path.substr(0, final->path.rfind('/') + 1);
            auto probe = final->origin + directory + "site-audit-missing-497da971";
            if (probe == final->absolute || pages.contains(probe)) continue;
            if (!missing_probes.contains(probe)) {
                if (missing_probes.size() >= 12) continue;
                auto url = parse_url(probe);
                if (!url) continue;
                pending.push_back(std::move(*url));
                missing_probes.try_emplace(probe);
            }
            controls[i] = std::move(probe);
        }
        if (!pending.empty()) {
            auto replies = fetch_batch(pending, origins, std::min(options.timeout, 5u),
                                       96 * 1024, options.jobs, true, cache);
            for (size_t i = 0; i < pending.size(); ++i)
                missing_probes.at(pending[i].absolute) = std::move(replies[i]);
        }
        return controls;
    }

    void check_soft_404(const Entry& entry, const Response& response, const string& probe) {
        if (probe.empty()) return;
        const auto& missing = missing_probes.at(probe);
        if (missing.status != 200 || !missing.error.empty() || missing.truncated ||
            (missing.final_url != response.final_url && missing.body != response.body)) return;
        Value evidence;
        evidence["control_url"] = probe;
        evidence["control"] = response_evidence(missing);
        report.add("warning", "page.soft_404_candidate", entry.url.absolute,
                   "The listed URL matches the HTML returned for a deliberately missing route.",
                   entry.sitemap, entry.line, "Check the deployed route and compare rendered content if the site uses a shared shell.", evidence);
    }

    std::optional<Response> setup_response;

    Url setup_url() const {
        if (root.path.ends_with(".xml") || root.path.ends_with(".xml.gz") || root.path.ends_with(".txt"))
            return *parse_url(root.origin + "/");
        return root;
    }

    void select_quality_pages(std::vector<Url>& selected, unsigned budget) const {
        const auto group = [](const Url& url) {
            return url.origin + url.path.substr(0, url.path.find('/', 1));
        };
        std::set<string> used_groups, used_urls;
        for (const auto& url : selected) {
            used_groups.insert(group(url));
            used_urls.insert(url.absolute);
        }
        for (const bool prefer_new_group : {true, false}) {
            for (const auto& address : page_order) {
                if (selected.size() >= budget) return;
                const auto& url = pages.at(address).url;
                if (!origins.contains(url.origin) || used_urls.contains(address)) continue;
                if (prefer_new_group && used_groups.contains(group(url))) continue;
                used_urls.insert(address);
                used_groups.insert(group(url));
                selected.push_back(url);
            }
        }
    }

    void check_pages() {
        std::vector<const Entry*> selected;
        unsigned eligible = 0;
        auto add = [&](const Entry& entry) {
            if (!origins.contains(entry.url.origin)) return;
            ++eligible;
            if (selected.size() < options.max_pages) selected.push_back(&entry);
        };
        std::vector<Entry> unlisted;
        unlisted.reserve(sources.changed_routes.size());
        for (const auto& changed : sources.changed_routes) {
            if (auto found = pages.find(changed); found != pages.end()) add(found->second);
            else {
                unlisted.push_back({*parse_url(changed), {}, 0, {}, {}});
                add(unlisted.back());
            }
        }
        if (!options.changed_only) for (const auto& key : page_order) {
            if (!sources.changed_routes.contains(key)) add(pages.at(key));
        }
        if (options.changed_only) {
            report.complete = false;
            report.add("info", "audit.changed_only", root.absolute, "HTTP coverage is limited to the requested changed routes.");
        }
        if (!options.changed_only && eligible < pages.size() + unlisted.size()) {
            report.complete = false;
            report.add("info", "audit.page_scope", root.absolute, "Some listed URLs are outside the configured HTTP audit origins.");
        }
        if (eligible > selected.size()) {
            report.complete = false;
            report.add("info", "audit.page_budget", root.absolute, "HTTP checks sampled the first " +
                       std::to_string(selected.size()) + " of " + std::to_string(eligible) + " in-scope URLs.");
        }
        std::optional<Entry> public_entry;
        if (options.expect_indexable) {
            auto public_url = root;
            if (root.path.ends_with(".xml") || root.path.ends_with(".xml.gz") || root.path.ends_with(".txt"))
                public_url = *parse_url(root.origin + "/");
            if (std::ranges::none_of(selected, [&](const auto* entry) { return entry->url.absolute == public_url.absolute; })) {
                public_entry = Entry{public_url, {}, 0, {}, {}};
                selected.push_back(&*public_entry);
            }
        }
        if (selected.empty()) return;
        options.step("page-policy");
        std::map<string, RobotsRules> rules;
        for (const auto* page : selected) {
            if (rules.contains(page->url.origin)) continue;
            const auto& robots = robots_response(page->url.origin);
            rules[page->url.origin] = robots.error.empty() && !robots.truncated && robots.status == 200
                ? crawler_rules(robots.body) : RobotsRules{};
            if (options.expect_indexable && (!robots.error.empty() || robots.truncated ||
                (robots.status != 200 && robots.status != 404 && robots.status != 410))) {
                auto robots_url = page->url.origin + "/robots.txt";
                report.complete = false;
                report.add("error", "policy.robots_unverified", robots_url,
                           "Cannot verify robots.txt for the expected public origin.", {}, 0,
                           "Serve the intended crawl policy or an HTTP 404 when no file is required.", response_evidence(robots));
            }
        }
        options.step("pages", {}, 0, selected.size());
        unsigned delivery_probes = 0;
        const auto setup_address = setup_url().absolute;
        FetchSession http;
        for (size_t first = 0; first < selected.size(); first += 64) {
            auto end = std::min(first + 64, selected.size());
            std::vector<Url> urls;
            urls.reserve(end - first);
            for (size_t i = first; i < end; ++i) urls.push_back(selected[i]->url);
            std::function<void(size_t)> progress;
            if (options.progress) progress = [&](size_t completed) {
                options.step("pages", {}, first + completed, selected.size());
            };
            auto results = http.batch(urls, origins, options.timeout, 96 * 1024, options.jobs, true, cache, progress);
            std::vector<string> controls;
            if (options.diagnose) controls = prepare_controls(selected, first, results);
            for (size_t i = first; i < end; ++i) {
                const auto& entry = *selected[i];
                const auto& response = results[i - first];
                auto evidence = response_evidence(response);
                evidence["url"] = entry.url.absolute;
                evidence["sitemap"] = entry.sitemap;
                evidence["line"] = entry.line;
                evidence["changed_route"] = sources.changed_routes.contains(entry.url.absolute);
                if (response.status == 200 && !response.truncated && response.error.empty())
                    evidence["body_fingerprint"] = body_fingerprint(response.body);
                auto finding = [&](string severity, string code, string message, string fix) {
                    report.add(severity, code, entry.url.absolute, message, entry.sitemap, entry.line, fix, evidence);
                };
                auto path = entry.url.path + (entry.url.query.empty() ? "" : "?" + entry.url.query);
                if (auto rule = blocking_rule(rules.at(entry.url.origin), path)) {
                    Value details;
                    details["robots_url"] = entry.url.origin + "/robots.txt";
                    details["robots_line"] = rule->line;
                    details["rule"] = rule->pattern;
                    report.add(options.expect_indexable ? "error" : "warning",
                               options.expect_indexable ? "policy.robots_disallowed" : "page.robots_disallowed",
                               entry.url.absolute, "A Googlebot robots.txt rule disallows crawling this audited URL.", entry.sitemap,
                               entry.line, "Align robots.txt and the intended public indexing policy.", details);
                }
                if (!response.redirects.empty()) finding("warning", "page.redirect", "Listed page redirects.", "List the final canonical URL.");
                if (!response.error.empty() || response.status < 200 || response.status >= 300) {
                    finding("error", "page.fetch", "Listed URL did not return a successful HTTP response.",
                            "Fix the URL or remove it from the sitemap.");
                }
                check_indexing(entry.url, response, options, entry.sitemap, entry.line, entry.alternates, evidence, report);
                if (report.pages.size() < 128 && evidence.isMember("indexing")) {
                    capture_source_text(response, evidence);
                    std::set<string> links;
                    for (const auto& address : document_links(response)) {
                        if (links.size() == 256) { evidence["links_limited"] = true; break; }
                        const auto link = parse_url(address);
                        if (link && link->origin == entry.url.origin && link->absolute != entry.url.absolute)
                            links.insert(link->absolute);
                    }
                    evidence["outlinks"] = Value(Json::arrayValue);
                    for (const auto& address : links) evidence["outlinks"].append(address);
                }
                if (options.diagnose) check_soft_404(entry, response, controls[i - first]);
                if (options.delivery || options.deep) {
                    check_delivery(entry.url, response, evidence, report);
                    if (delivery_probes < 4 && probe_delivery(entry.url, response, options.timeout, evidence, report))
                        ++delivery_probes;
                }
                if (!response.error.empty() || response.status < 200 || response.status >= 300 ||
                    (evidence["indexing"].isObject() && evidence["indexing"]["html_head_complete"].isBool() &&
                     !evidence["indexing"]["html_head_complete"].asBool()))
                    report.incomplete_urls.insert(entry.url.absolute);
                if (!options.changed_only && options.only.empty() && entry.url.absolute == setup_address)
                    setup_response = response;
                report.pages.append(std::move(evidence));
            }
        }
    }
};
}

Report run_audit(const Options& options) {
    auto root = parse_url(options.target);
    if (!root || root->fragment) throw std::runtime_error("Expected an absolute HTTP(S) website URL without a fragment");
    return Audit(options, *root).run();
}
