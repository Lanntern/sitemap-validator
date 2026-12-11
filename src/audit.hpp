#pragma once

#include <json/json.h>

#include <filesystem>
#include <map>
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
    Value profile, baseline, source_history;
    std::set<string> incomplete_urls, checked_source_urls;
    unsigned discovered = 0, page_limit = 0;
    bool complete = true;
    string target;
    void add(string severity, string code, string url, string message,
             string sitemap = {}, unsigned line = 0, string fix = {},
             Value evidence = Value(Json::objectValue));
    Value json() const;
    bool failed(const string& threshold, bool new_only = false) const;
    void compare(const Value& previous);
};

struct Options {
    unsigned max_sitemaps = 50, max_pages = 100, jobs = 4, timeout = 15, browser_wait = 750;
    string fail_on = "error", browser, target, json_path, html_path, only;
    unsigned max_llms_links = 30;
    string baseline_path, cache_dir, source_map, source_repo = ".", changed_since;
    std::vector<string> changed_routes, preview_origins;
    bool new_only = false, full = false, expect_indexable = false;
    std::vector<string> sitemaps, browser_urls, allow_origins, llms_urls, robots_probes, bots;
    bool sitemap_only = false;
};

struct Response {
    long status = 0;
    string final_url, error, body;
    std::map<string, std::vector<string>> headers;
    std::vector<string> redirects;
    bool truncated = false, revalidated = false;
    string header(const string& key) const;
};

constexpr size_t sitemap_limit = 52'428'800;
struct HttpCache {
    std::filesystem::path directory;
    bool refresh = false;
};
Response fetch(const Url& url, const std::set<string>& origins, unsigned timeout, size_t limit,
               const HttpCache& cache = {});
std::vector<Response> fetch_batch(const std::vector<Url>& urls, const std::set<string>& origins,
                                  unsigned timeout, size_t limit, unsigned jobs, bool retain_body, const HttpCache& cache = {});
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
    string name, ns, text;
    std::map<string, string> attrs;
    std::vector<size_t> children;
    unsigned line = 0;
};
struct Xml {
    std::vector<Element> elements;
    string error;
    unsigned error_line = 0;
    bool stylesheet = false;
};
Xml parse_xml(const string& body);

Value read_json(const std::filesystem::path& path);
Value audit_profile(const Options& options);
struct SourceHistory {
    std::map<string, std::vector<string>> routes;
    std::map<string, string> last_commit;
    std::set<string> changed_routes, working_tree_changes;
};
SourceHistory load_sources(const Options& options, const Url& root);
void check_indexing(const Url& url, const Response& response, const Options& options,
                    const string& sitemap, unsigned line, Value& page, Report& report);
Report run_audit(const Options& options);
void run_browser(const Options& options, const std::vector<Url>& urls, Report& report);
void write_html(const std::filesystem::path& path, const Report& report);
