#include "audit.hpp"

#include <curl/curl.h>

#include <charconv>
#include <csignal>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
constexpr auto help = R"HELP(site-audit 0.1.0

Usage: site-audit SITE [options]

Options
  --sitemap URL         Override discovery. Repeat for multiple sitemaps.
  --allow-origin URL    Allow additional native HTTP origins and browser start URLs.
  --sitemap-only        Run sitemap validation without URL or crawler-file checks.
  --only CHECK          Run only sitemap, robots, or llms. Sitemap mode still checks listed pages.
  --robots-path URL     Check a URL against robots rules. Repeat for multiple URLs.
  --bot NAME            Test these crawler policies. Repeat for multiple crawlers.
  --llms URL            Check this llms.txt path, repeatable. Default /llms.txt.
  --max-llms-links N    Maximum live link checks per llms.txt (default 30, 0 to skip).
  --max-sitemaps N      Maximum sitemap audit requests, excluding robots.txt (default 50).
  --max-pages N         Maximum sitemap URLs to HTTP-check (default 100, 0 to skip).
  --jobs N              Parallel listed-page HTTP checks (default 4, maximum 16).
  --timeout N           HTTP request chain or browser phase timeout in seconds (default 15).
  --browser EXECUTABLE  Enable Chrome/Chromium checks using this path or PATH command.
  --browser-url URL     Browser start URL, repeatable. Defaults to SITE and first XML sitemap.
  --browser-wait N      Milliseconds to collect events after load (default 750).
  --json PATH           Save JSON. Use - for stdout with no text summary.
  --html PATH           Save a self-contained HTML report.
  --baseline PATH       Compare findings with a previous JSON report for this site.
  --new-only            Fail only for new or escalated findings. Requires --baseline.
  --cache-dir DIR       Reuse validated HTTP responses between runs.
  --full                Refresh the HTTP cache and use full audit budgets unless capped.
  --changed URL         Prioritize this route even if absent from the sitemap. Repeatable.
  --source-map PATH     Map routes to content files for Git-based lastmod validation.
  --source-repo DIR     Git working tree for the source map (default current directory).
  --changed-since REF   Prioritize routes mapped to files changed since this Git ref.
  --expect-indexable    Treat Googlebot blocks and noindex on public routes as errors.
  --preview-origin URL  Flag sitemap, canonical and llms.txt links to this origin.
  --fail-on LEVEL       error (default), warning, or never.
  --version             Print the version.
  --help                Show this help.

Exit 0 = below configured threshold, 1 = findings meet threshold,
     2 = invalid invocation or execution/output failure.
)HELP";

unsigned integer(const string& raw, unsigned maximum, const string& flag, unsigned minimum = 0) {
    unsigned result = 0;
    auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size() ||
        result < minimum || result > maximum) {
        throw std::runtime_error(flag + " expects an integer from " + std::to_string(minimum) + " to " + std::to_string(maximum));
    }
    return result;
}

Options parse_args(int argc, char** argv) {
    Options options;
    bool explicit_page_limit = false, explicit_sitemap_limit = false, explicit_llms_limit = false;
    for (int i = 1; i < argc; ++i) {
        const string flag = argv[i];
        auto take = [&]() -> string {
            if (++i == argc || string(argv[i]).starts_with("--") || !*argv[i])
                throw std::runtime_error("Missing value for " + flag);
            return argv[i];
        };
        if (flag == "--sitemap") options.sitemaps.push_back(take());
        else if (flag == "--allow-origin") options.allow_origins.push_back(take());
        else if (flag == "--browser-url") options.browser_urls.push_back(take());
        else if (flag == "--browser") options.browser = take();
        else if (flag == "--json") options.json_path = take();
        else if (flag == "--html") options.html_path = take();
        else if (flag == "--fail-on") options.fail_on = take();
        else if (flag == "--baseline") options.baseline_path = take();
        else if (flag == "--new-only") options.new_only = true;
        else if (flag == "--cache-dir") options.cache_dir = take();
        else if (flag == "--full") options.full = true;
        else if (flag == "--changed") options.changed_routes.push_back(take());
        else if (flag == "--source-map") options.source_map = take();
        else if (flag == "--source-repo") options.source_repo = take();
        else if (flag == "--changed-since") options.changed_since = take();
        else if (flag == "--expect-indexable") options.expect_indexable = true;
        else if (flag == "--preview-origin") options.preview_origins.push_back(take());
        else if (flag == "--only") options.only = take();
        else if (flag == "--robots-path") options.robots_probes.push_back(take());
        else if (flag == "--bot") options.bots.push_back(take());
        else if (flag == "--llms") options.llms_urls.push_back(take());
        else if (flag == "--max-llms-links") {
            options.max_llms_links = integer(take(), 1000, flag);
            explicit_llms_limit = true;
        }
        else if (flag == "--sitemap-only") options.sitemap_only = true;
        else if (flag == "--max-pages") {
            options.max_pages = integer(take(), 250'000, flag);
            explicit_page_limit = true;
        }
        else if (flag == "--max-sitemaps") {
            options.max_sitemaps = integer(take(), 1000, flag, 1);
            explicit_sitemap_limit = true;
        }
        else if (flag == "--jobs") options.jobs = integer(take(), 16, flag, 1);
        else if (flag == "--timeout") options.timeout = integer(take(), 120, flag, 1);
        else if (flag == "--browser-wait") options.browser_wait = integer(take(), 10'000, flag);
        else if (!flag.starts_with('-') && options.target.empty()) options.target = flag;
        else throw std::runtime_error("Unexpected argument: " + flag);
    }
    if (options.full) {
        if (!explicit_page_limit) options.max_pages = 250'000;
        if (!explicit_sitemap_limit) options.max_sitemaps = 1000;
        if (!explicit_llms_limit) options.max_llms_links = 1000;
    }
    if (options.new_only && options.baseline_path.empty()) throw std::runtime_error("--new-only requires --baseline");
    if (!options.changed_since.empty() && options.source_map.empty()) throw std::runtime_error("--changed-since requires --source-map");
    if ((!options.source_map.empty() || !options.changed_routes.empty() || options.expect_indexable) &&
        (options.only == "robots" || options.only == "llms"))
        throw std::runtime_error("Source maps, changed routes and indexing expectations require the sitemap check");
    if (options.expect_indexable && options.sitemap_only)
        throw std::runtime_error("--expect-indexable requires native page checks");
    if (options.target.empty()) throw std::runtime_error("Provide a website URL. See --help.");
    if (!options.only.empty() && options.only != "robots" && options.only != "llms" && options.only != "sitemap")
        throw std::runtime_error("--only expects robots, llms, or sitemap");
    if (options.sitemap_only && !options.only.empty() && options.only != "sitemap")
        throw std::runtime_error("--sitemap-only requires the sitemap check");
    if ((options.only == "robots" || options.only == "llms") && (!options.sitemaps.empty() || !options.browser.empty()))
        throw std::runtime_error("Sitemap and browser options require the sitemap check");
    if (!options.llms_urls.empty() && (options.only == "robots" || options.only == "sitemap" || options.sitemap_only))
        throw std::runtime_error("--llms requires the llms check");
    if (!options.robots_probes.empty() && (options.only == "llms" || options.only == "sitemap" || options.sitemap_only))
        throw std::runtime_error("--robots-path requires the robots check");
    if (!options.browser_urls.empty() && options.browser.empty()) throw std::runtime_error("--browser-url requires --browser");
    if (options.fail_on != "error" && options.fail_on != "warning" && options.fail_on != "never")
        throw std::runtime_error("--fail-on expects error, warning or never");
    if (!options.json_path.empty() && !options.html_path.empty() && options.json_path != "-" &&
        (std::filesystem::weakly_canonical(options.json_path) == std::filesystem::weakly_canonical(options.html_path) ||
         (std::filesystem::exists(options.json_path) && std::filesystem::exists(options.html_path) &&
          std::filesystem::equivalent(options.json_path, options.html_path)))) {
        throw std::runtime_error("JSON and HTML paths must identify different files");
    }
    return options;
}

void print_text(const Report& report) {
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    for (const auto& issue : report.findings) {
        std::cout << issue.severity << " [" << issue.code << "] "
                  << Json::writeString(writer, issue.url) << " " << Json::writeString(writer, issue.message) << '\n';
    }
    if (!report.baseline.isNull()) {
        for (const auto* key : {"new", "escalated", "recurring", "fixed", "unverified"})
            std::cout << report.baseline[key].size() << " " << key << "  ";
        std::cout << '\n';
    }
    std::cout << report.sitemaps.size() << " sitemap responses, " << report.discovered << " unique URLs, "
              << report.pages.size() << " HTTP checks, " << report.browsers.size() << " browser checks, "
              << report.crawl_files.size() << " crawler-file checks, " << report.findings.size() << " findings\n";
}
}

int main(int argc, char** argv) {
    if (argc == 2 && string(argv[1]) == "--help") {
        std::cout << help;
        return 0;
    }
    if (argc == 2 && string(argv[1]) == "--version") {
        std::cout << "site-audit 0.1.0\n";
        return 0;
    }
    std::signal(SIGPIPE, SIG_IGN);
    try {
        auto options = parse_args(argc, argv);
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("Cannot initialize libcurl");
        struct CurlCleanup { ~CurlCleanup() { curl_global_cleanup(); } } cleanup;
        auto previous = options.baseline_path.empty() ? Value() : read_json(options.baseline_path);
        if (!options.cache_dir.empty()) std::filesystem::create_directories(options.cache_dir);
        auto report = run_audit(options);
        if (!options.baseline_path.empty()) report.compare(previous);
        if (!options.html_path.empty()) write_html(options.html_path, report);
        if (!options.json_path.empty()) {
            Json::StreamWriterBuilder writer;
            writer["indentation"] = "  ";
            auto data = Json::writeString(writer, report.json());
            if (options.json_path == "-") {
                std::cout << data << '\n' << std::flush;
            } else {
                std::ofstream output(options.json_path);
                output.exceptions(std::ios::failbit | std::ios::badbit);
                output << data << '\n';
                output.close();
            }
        }
        if (options.json_path != "-") print_text(report);
        if (!std::cout) throw std::runtime_error("Cannot write stdout");
        return report.failed(options.fail_on, options.new_only) ? 1 : 0;
    } catch (const std::exception& error) {
        std::cerr << "site-audit: " << error.what() << '\n';
        return 2;
    }
}
