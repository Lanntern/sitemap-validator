#pragma once
#include <iosfwd>

#include <json/json.h>

#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using Json::Value;
using std::string;

struct Url {
    string absolute, origin, path, query;
    bool fragment = false;
};

std::optional<Url> parse_url(const string& raw, const string& base = {});
string trim(std::string_view text);
string lower(string text);
inline std::filesystem::path utf8_path(const string& value) {
    return std::filesystem::path(std::u8string(value.begin(), value.end()));
}

struct Finding {
    string severity, code, url, message, sitemap, fix;
    unsigned line = 0;
    Value evidence = Value(Json::objectValue);
    Value json() const;
};

struct Options;

struct Report {
    std::vector<Finding> findings;
    Value sitemaps{Json::arrayValue}, pages{Json::arrayValue}, browsers{Json::arrayValue};
    Value crawl_files{Json::arrayValue};
    Value profile, baseline, source_history, diagnostics;
    Value inventory{Json::arrayValue};
    std::set<string> incomplete_urls, checked_source_urls;
    unsigned discovered = 0, page_limit = 0;
    bool complete = true;
    string target;
    void add(string severity, string code, string url, string message,
             string sitemap = {}, unsigned line = 0, string fix = {},
             Value evidence = Value(Json::objectValue));
    void coalesce_cache_findings();
    Value json() const;
    bool failed(const string& threshold, bool new_only = false) const;
    void compare(const Value& previous);
};

bool is_asset_cache_finding(std::string_view code);

struct Options {
    unsigned max_sitemaps = 50, max_pages = 100, jobs = 4, timeout = 15, browser_wait = 750;
    string fail_on = "error", browser, target, json_path, html_path, only;
    unsigned max_llms_links = 30;
    string agent_path, baseline_path, cache_dir, source_map, source_repo = ".", changed_since;
    std::vector<string> changed_routes, preview_origins;
    bool new_only = false, full = false, expect_indexable = false;
    bool diagnose = false, changed_only = false, extension_fetches = false, inventory_requested = false;
    unsigned crawl_limit = 0, gsc_inspect = 0;
    string retest, gsc_file, gsc_property, verified_log_file, compare_site, csv_path, only_rule, crawl_manifest, crawl_state;
    std::vector<string> redirect_maps;
    std::vector<string> sitemaps, browser_urls, allow_origins, llms_urls, robots_probes, bots;
    bool check_retired = false, test_journeys = false, experiments = false, sitemap_only = false, quality = false, deep = false, crux = false, delivery = false;
    bool focused_retest = false;
    unsigned browser_jobs = 1, explore_pages = 0;
    unsigned quality_pages = 3, repeat = 3, pagespeed_pages = 3;
    string pagespeed, deployment;
    string axe_script, typo_dictionary, date_format, copy_style;
    std::vector<string> webdriver;
    std::function<void(std::string_view, std::string_view, size_t, size_t)> progress;

    void step(std::string_view stage, std::string_view item = {}, size_t completed = 0, size_t total = 0) const {
        if (progress) progress(stage, item, completed, total);
    }
};

struct Response {
    long status = 0;
    string final_url, error, body;
    std::map<string, std::vector<string>> headers;
    std::vector<string> redirects;
    std::vector<long> redirect_statuses;
    bool truncated = false, revalidated = false;
    double total_ms = 0;
    long transport_code = 0;
    string peer_ip;
    string header(const string& key) const;
};

constexpr size_t sitemap_limit = 52'428'800;
struct HttpCache {
    std::filesystem::path directory;
    bool refresh = false;
};
Response fetch(const Url& url, const std::set<string>& origins, unsigned timeout, size_t limit,
               const HttpCache& cache = {}, long ip_family = 0, const string& user_agent = {},
               const Response* validate = nullptr);
// A sequential series of batches may share transport state without sharing HTTP responses.
class FetchSession {
public:
    FetchSession();
    ~FetchSession();
    FetchSession(const FetchSession&) = delete;
    FetchSession& operator=(const FetchSession&) = delete;
    std::vector<Response> batch(const std::vector<Url>& urls, const std::set<string>& origins,
                                unsigned timeout, size_t limit, unsigned jobs, bool retain_body,
                                const HttpCache& cache = {}, const std::function<void(size_t)>& progress = {});

private:
    struct State;
    std::unique_ptr<State> state_;
};

std::vector<Response> fetch_batch(const std::vector<Url>& urls, const std::set<string>& origins,
                                  unsigned timeout, size_t limit, unsigned jobs, bool retain_body, const HttpCache& cache = {},
                                  const std::function<void(size_t)>& progress = {});
string gunzip(const string& input, size_t limit);
Value response_evidence(const Response& response);

struct SitemapDirective {
    Url url;
    unsigned line;
};
std::vector<SitemapDirective> robots_sitemaps(const Response& response);
void audit_robots(const Url& url, const Response& response, const Options& options, Report& report);
void audit_llms(const Url& url, const Url& root, const Options& options, const std::set<string>& origins,
                const Response& root_robots, Report& report, const HttpCache& cache);

struct Element {
    std::string_view name, ns;
    string text;
    std::vector<std::pair<string, string>> attrs;
    std::vector<size_t> children;
    unsigned line = 0;
};
struct Xml {
    // Views in elements refer to immutable entries in this node-based pool.
    // Moving the document preserves those addresses; copying it would not.
    Xml() = default;
    Xml(Xml&&) = default;
    Xml& operator=(Xml&&) = default;
    std::set<string, std::less<>> qualified_names;
    std::deque<Element> elements;
    string error;
    unsigned error_line = 0, error_column = 0;
    size_t error_offset = 0;
    bool stylesheet = false;
    string stylesheet_href, error_excerpt;
};
Xml parse_xml(const string& body);

Value read_json(const std::filesystem::path& path);
Report report_from_json(Value value);
void publish_file(const std::filesystem::path& path, const std::function<void(const std::filesystem::path&)>& write);
void stream_report_json(std::ostream& out, const Report& report);
void write_json_atomic(const std::filesystem::path& path, const Value& value);
std::optional<unsigned> error_cache_lifetime(const Value& headers);
string body_fingerprint(std::string_view input);
Value audit_profile(const Options& options);
struct SourceHistory {
    std::map<string, std::vector<string>> routes;
    std::map<string, string> last_commit;
    std::set<string> changed_routes, working_tree_changes;
};
SourceHistory load_sources(const Options& options, const Url& root);
void check_indexing(const Url& url, const Response& response, const Options& options,
                    const string& sitemap, unsigned line, const std::map<string, string>& alternates, Value& page, Report& report);
Value document_setup_head(const Response& response);
void audit_site_setup(const Options& options, const Url& url, const std::set<string>& origins,
                      const Response* existing, Report& report);
std::vector<string> document_links(const Response& response);
void capture_source_text(const Response& response, Value& page);
bool html_response(const Response& response);
string classify_payload(const Response& response);
void reconcile_search_evidence(const Options& options, const Url& root, Report& report);
void check_retired_assets(const Options& options,const Value& previous,Report& report);
void advanced_audit(const Options& options, const Url& root, const std::set<string>& origins, Report& report);
void audit_extensions(const Options& options, const std::set<string>& origins, const Value& media, Report& report);
void write_csv(const std::filesystem::path& path, const Report& report, const string& rule);
Report run_audit(const Options& options);
Value browser_startup_probe(const string& executable);
void run_browser(const Options& options, const std::vector<Url>& urls, const std::set<string>& origins, Report& report);
void audit_webdrivers(const Options& options, const std::vector<Url>& urls, const std::set<string>& origins, Report& report);
void audit_pagespeed(const Options& options, const std::vector<Url>& urls, Report& report);
Value field_vitals(const Url& url, unsigned timeout);
void check_delivery(const Url& url, const Response& response, Value& page, Report& report);
bool probe_delivery(const Url& url, const Response& response, unsigned timeout, Value& page, Report& report);
void audit_frontend(const Url& page, Value& evidence, Report& report);
void audit_site_graph(const Options& options, const std::set<string>& origins, Report& report);
void audit_date_consistency(const Options& options, Report& report);
Value audit_quality(const Options& options, const Url& url, const Value& rendered, const Value& assets,
                    const Value& axe, Report& report);
string agent_findings(const Report& report);
void write_agent_findings(const std::filesystem::path& path, const Report& report);
using ReportRetests = std::vector<std::pair<string,std::set<string>>>;
void write_html(const std::filesystem::path& path, const Report& report, ReportRetests* retests = nullptr);
