#include "audit.hpp"
#include "report_archive.hpp"
#include "scan_profile.hpp"
#include "scan_progress.hpp"
#include "scan_diagnostics.hpp"
#include "project_report.hpp"
#include "mcp.hpp"
#include "win_process.hpp"

#include <curl/curl.h>

#include <charconv>
#include <chrono>
#include <csignal>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
constexpr auto help = "site-audit " SITE_AUDIT_VERSION R"HELP(

Usage: site-audit SITE [options]
       site-audit mcp SITE [options]
       site-audit profile-schema
       site-audit browser-test --browser EXECUTABLE
       site-audit report INPUT [--baseline JSON] [--html PATH] [--csv PATH]
                         [--diagnostics FILE] [--field-samples FILE] [--policy FILE] [--sarif PATH] [--new-only] [--fail-on error|warning|never]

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
  --browser-jobs N      Concurrent non-timing Chromium workers (1–4, default 1).
  --jobs N              Parallel listed-page HTTP checks (default 4, maximum 16).
  --timeout N           HTTP request chain or browser phase timeout in seconds (default 15).
  --browser EXECUTABLE  Enable Chrome/Chromium checks using this path or PATH command.
  --browser-url URL     Browser start URL, repeatable. Defaults to SITE and first XML sitemap.
  --quality             Strict browser audit for speed, asset caching, accessibility and copy.
  --deep                Add scroll, keyboard, layout, interaction and revisit scenarios.
  --deployment ID       Label this run with a deployed Git SHA or release name.
  --journeys            Activate marked test controls and consent choices on staging only.
  --experiments         Pair local optimization trials on the first browser page (up to 90 extra visits).
  --repeat N            Cold measurements in a deep scan (3–9, lower values use 3).
  --webdriver ADDRESS   Local W3C endpoint, safari=URL or firefox=URL. Repeatable.
  --pagespeed MODE      Opt in to Google PageSpeed (mobile, desktop or both).
  --pagespeed-pages N   Maximum public pages to send (default 3, maximum 20).
  --explore-pages N     Render up to N extra audited URLs for Site Explorer (1-30).
 --crux                Fetch public field metrics using SITE_AUDIT_CRUX_KEY.
  --copy-style PATH     Trusted local JSON dictionary exceptions and preferred forms.
  --quality-pages N     Maximum default quality pages (default 3, maximum 20).
  --axe-script PATH     Trusted local axe-core script for --quality.
  --typo-dictionary P   Add a local codespell-format dictionary for --quality.
  --date-format FORMAT  Require YYYY-MM-DD, DD/MM/YYYY, MM/DD/YYYY, or DD.MM.YYYY.
  --browser-wait N      Milliseconds to collect events after load (default 750).
  --json PATH           Save JSON. Use - for stdout with no text summary.
  --agent PATH          Write compact grouped findings for an agent.
  --html PATH           Save a self-contained HTML report.
  --check-retired       Fetch up to 24 previously observed same-origin immutable JS and CSS URLs. Requires --baseline.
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
  --delivery             Lint document security and HTTP cache response headers.
  --diagnose             Compare crawler user-agent, IP families and sitemap URL variants.
  --changed-only         HTTP-check only routes supplied with --changed or --changed-since.
  --crawl N              Compare a bounded same-origin link crawl with the sitemap.
  --crawl-state PATH     Resume that link crawl from a local checkpoint.
  --inventory            Include the URL inventory for snapshot comparison.
  --route-manifest PATH  Compare expected routes from a JSON array or route map.
  --compare-site URL     Compare sitemap membership and page policy across two sites.
  --redirect-map PATH    Verify old-to-new redirect pairs from a JSON object.
  --extension-fetches    Probe sitemap image and video assets on audited origins.
  --gsc-export PATH      Reconcile a local Search Console API data export.
  --gsc-property NAME    Read Search Console for an owned property with SITE_AUDIT_GSC_TOKEN.
  --gsc-inspect N        Inspect up to N listed URLs using the indexed-version API.
  --crawler-log PATH     Reconcile normalized server events and Google crawler ranges.
  --csv PATH             Export actionable findings as CSV.
  --affected-by FILE    Expand changed asset paths to observed same-origin consumers in a saved scan.
  --retest CODE          Verify one finding. Supported rules skip unrelated checks on selected URLs.
  --rule CODE            Filter the CSV to one exact finding code.
  --fail-on LEVEL       error (default), warning, or never.
  --scan-profile FILE   Apply a versioned desktop scan profile.
  --progress            Write newline-delimited progress events to stderr.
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

void distinct_paths(std::vector<std::filesystem::path> used,
                    std::initializer_list<std::filesystem::path> outputs) {
    auto same = [](const auto& a, const auto& b) {
        return !a.empty() && !b.empty() && (std::filesystem::weakly_canonical(std::filesystem::absolute(a)) == std::filesystem::weakly_canonical(std::filesystem::absolute(b)) ||
            (std::filesystem::exists(a) && std::filesystem::exists(b) && std::filesystem::equivalent(a, b)));
    };

    for (const auto& file:outputs) {
        for (const auto& path:used) if (same(path,file))
            throw std::runtime_error("Report inputs and outputs must identify different files");
        used.push_back(file);
    }
}

Options parse_args(int argc, char** argv) {
    Options options;
    string affected_by;
    bool show_progress = false;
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
        else if (flag == "--quality") options.quality = true;
        else if (flag == "--deployment") {
            options.deployment=take();
            if (options.deployment.size()>100 || options.deployment.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._/")!=string::npos)
                throw std::runtime_error("Use a short deployment identifier");
        }
        else if (flag == "--journeys") options.test_journeys = options.deep = options.quality = true;
        else if (flag == "--experiments") options.experiments = options.quality = true;
        else if (flag == "--deep") options.deep = options.quality = true;
        else if (flag == "--repeat") options.repeat = std::max(3u, integer(take(), 9, flag, 1));
        else if (flag == "--webdriver") options.webdriver.push_back(take());
        else if (flag == "--pagespeed") {
            options.pagespeed = take();
            if (options.pagespeed != "mobile" && options.pagespeed != "desktop" && options.pagespeed != "both")
                throw std::runtime_error("--pagespeed requires mobile, desktop or both");
        }
        else if (flag == "--pagespeed-pages") options.pagespeed_pages = integer(take(), 20, flag, 1);
        else if (flag == "--explore-pages") options.explore_pages = integer(take(), 30, flag);
        else if (flag == "--crux") options.crux = true;
        else if (flag == "--copy-style") options.copy_style = take();
        else if (flag == "--quality-pages") options.quality_pages = integer(take(), 20, flag, 1);
        else if (flag == "--axe-script") options.axe_script = take();
        else if (flag == "--typo-dictionary") options.typo_dictionary = take();
        else if (flag == "--date-format") options.date_format = take();
        else if (flag == "--browser-url") options.browser_urls.push_back(take());
        else if (flag == "--browser") options.browser = take();
        else if (flag == "--json") options.json_path = take();
        else if (flag == "--agent") options.agent_path = take();
        else if (flag == "--html") options.html_path = take();
        else if (flag == "--fail-on") options.fail_on = take();
        else if (flag == "--check-retired") options.check_retired=true;
        else if (flag == "--baseline") options.baseline_path = take();
        else if (flag == "--progress") show_progress = true;
        else if (flag == "--new-only") options.new_only = true;
        else if (flag == "--delivery") options.delivery = true;
        else if (flag == "--diagnose") options.diagnose = true;
        else if (flag == "--changed-only") options.changed_only = true;
        else if (flag == "--extension-fetches") options.extension_fetches = true;
        else if (flag == "--crawl") options.crawl_limit = integer(take(), 250'000, flag, 1);
        else if (flag == "--inventory") options.inventory_requested = true;
        else if (flag == "--crawl-state") options.crawl_state = take();
        else if (flag == "--route-manifest") options.crawl_manifest = take();
        else if (flag == "--compare-site") options.compare_site = take();
        else if (flag == "--redirect-map") options.redirect_maps.push_back(take());
        else if (flag == "--gsc-export") options.gsc_file = take();
        else if (flag == "--gsc-property") options.gsc_property = take();
        else if (flag == "--gsc-inspect") options.gsc_inspect = integer(take(), 200, flag);
        else if (flag == "--crawler-log") options.verified_log_file = take();
        else if (flag == "--csv") options.csv_path = take();
        else if (flag == "--affected-by") affected_by = take();
        else if (flag == "--retest") options.retest = take();
        else if (flag == "--rule") options.only_rule = take();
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
        else if (flag == "--browser-jobs") options.browser_jobs = integer(take(), 4, flag, 1);
        else if (flag == "--jobs") options.jobs = integer(take(), 16, flag, 1);
        else if (flag == "--timeout") options.timeout = integer(take(), 120, flag, 1);
        else if (flag == "--browser-wait") options.browser_wait = integer(take(), 10'000, flag);
        else if (!flag.starts_with('-') && options.target.empty()) options.target = flag;
        else throw std::runtime_error("Unexpected argument: " + flag);
    }
    if (options.explore_pages && options.browser.empty()) throw std::runtime_error("--explore-pages requires --browser");
    if (!options.gsc_file.empty() && !options.gsc_property.empty()) throw std::runtime_error("Choose a Search Console export or a live property");
    if (options.gsc_inspect && options.gsc_property.empty()) throw std::runtime_error("--gsc-inspect requires --gsc-property");
    if (!options.crawl_state.empty() && !options.crawl_limit) throw std::runtime_error("--crawl-state requires --crawl");
    if (options.changed_only && options.changed_routes.empty() && options.changed_since.empty())
        throw std::runtime_error("--changed-only requires --changed or --changed-since");
    if (options.changed_only && options.sitemap_only)
        throw std::runtime_error("--changed-only requires page checks");
    if (!options.retest.empty() && (!options.baseline_path.empty() || !options.only_rule.empty()))
        throw std::runtime_error("--retest cannot be combined with --baseline or --rule");
    if (!options.only_rule.empty() && options.csv_path.empty()) throw std::runtime_error("--rule requires --csv");
    if ((!options.compare_site.empty() || !options.crawl_manifest.empty() || options.crawl_limit ||
         options.extension_fetches || !options.gsc_file.empty() || !options.gsc_property.empty() || !options.redirect_maps.empty() ||
         !options.verified_log_file.empty() || options.diagnose) &&
        (options.only == "robots" || options.only == "llms"))
        throw std::runtime_error("Advanced diagnostics require the sitemap check");
    if (options.full) {
        if (!explicit_page_limit) options.max_pages = 250'000;
        if (!explicit_sitemap_limit) options.max_sitemaps = 1000;
        if (!explicit_llms_limit) options.max_llms_links = 1000;
    }
    if (options.check_retired && (options.baseline_path.empty() || !options.deep)) throw std::runtime_error("--check-retired requires --baseline and --deep");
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
    if ((options.repeat != 3 || options.crux || !options.webdriver.empty()) && !options.deep)
        throw std::runtime_error("Specify --deep with repeat, field data or WebDriver options");
    if (options.quality && options.browser.empty()) throw std::runtime_error("--quality requires --browser");
    if ((!options.axe_script.empty() || !options.typo_dictionary.empty() || !options.date_format.empty() || !options.copy_style.empty()) && !options.quality)
        throw std::runtime_error("Specify --quality with its accessibility, typo or date configuration");
    if (!options.date_format.empty() && options.date_format != "YYYY-MM-DD" &&
        options.date_format != "DD/MM/YYYY" && options.date_format != "MM/DD/YYYY" && options.date_format != "DD.MM.YYYY")
        throw std::runtime_error("--date-format expects YYYY-MM-DD, DD/MM/YYYY, MM/DD/YYYY, or DD.MM.YYYY");
    if (options.browser_jobs > 1 && (options.browser.empty() || options.quality)) throw std::runtime_error("--browser-jobs above one requires a browser without timing checks");
    if (!options.browser_urls.empty() && options.browser.empty()) throw std::runtime_error("--browser-url requires --browser");
    if (options.fail_on != "error" && options.fail_on != "warning" && options.fail_on != "never")
        throw std::runtime_error("--fail-on expects error, warning or never");
    std::vector<std::filesystem::path> inputs;
    if (!affected_by.empty()) {
        if (options.changed_routes.empty() || !options.changed_only || options.browser.empty() ||
            !options.browser_urls.empty() || !options.changed_since.empty())
            throw std::runtime_error("--affected-by requires --changed-only, --changed and --browser without explicit browser targets or Git selection");
        inputs.push_back(utf8_path(affected_by));
        const auto snapshot = read_json(inputs.back());
        const auto root = parse_url(options.target);
        if (!root || snapshot["target"] != root->absolute || !snapshot["browser_pages"].isArray())
            throw std::runtime_error("Expected a dependency report for the same target");
        std::set<string> changes, consumers, matched;
        for (const auto& path : options.changed_routes) {
            const auto url = parse_url(path, root->origin + "/");
            if (!url || url->origin != root->origin || url->fragment) throw std::runtime_error("Invalid changed asset");
            changes.insert(url->absolute);
        }
        for (const auto& page : snapshot["browser_pages"]) {
            const auto url = parse_url(page["requested_url"].asString());
            if (!url || url->origin != root->origin || url->fragment) continue;
            for (const auto& asset : page["quality"]["cache"]["assets"]) {
                const auto resource = parse_url(asset["url"].asString());
                if (resource && changes.contains(resource->absolute)) {
                    matched.insert(resource->absolute);
                    consumers.insert(url->absolute);
                }
            }
        }
        if (matched != changes || consumers.empty() || consumers.size() > 20 || consumers.size() > options.max_pages)
            throw std::runtime_error("No observed consumers or too many for a focused scan. Run a full scan.");
        options.changed_routes.assign(consumers.begin(), consumers.end());
        options.browser_urls = options.changed_routes;
    }
    for (const auto& file : {options.baseline_path, options.source_map, options.axe_script, options.typo_dictionary,
                             options.copy_style, options.gsc_file, options.verified_log_file, options.crawl_manifest,
                             options.browser})
        if (!file.empty()) inputs.push_back(utf8_path(file));
    for (const auto& file : options.redirect_maps) inputs.push_back(utf8_path(file));
    distinct_paths(std::move(inputs), {utf8_path(options.json_path == "-" ? "" : options.json_path),
        utf8_path(options.html_path), utf8_path(options.csv_path), utf8_path(options.agent_path), utf8_path(options.crawl_state)});
    if (show_progress) {
        options.progress = [stage = string(), last = std::chrono::steady_clock::time_point{}]
            (std::string_view name, std::string_view item, size_t completed, size_t total) mutable {
                const auto now = std::chrono::steady_clock::now();
                if (name == stage && item.empty() && completed && completed != total &&
                    now - last < std::chrono::milliseconds(125)) return;
                stage = name;
                last = now;
                Value event;
                event["schema_version"] = 1;
                event["stage"] = string(name);
                event["message"] = string(scan_progress::title(name));
                if (!item.empty()) event["item"] = string(item.substr(0, 2048));
                event["completed"] = static_cast<Json::UInt64>(completed);
                if (total) event["total"] = static_cast<Json::UInt64>(total);
                Json::StreamWriterBuilder writer;
                writer["indentation"] = "";
                std::cerr << Json::writeString(writer, event) + '\n';
            };
    }
    return options;
}

int render_saved_report(int argc, char** argv) {
    if (argc < 3) throw std::runtime_error("report requires an input JSON path");
    const auto input = utf8_path(argv[2]);
    std::filesystem::path html, csv, baseline, agent, sarif, policy, samples, diagnostics;
    bool changes=false;
    string fail="never";
    for (int i = 3; i < argc; ++i) {
        const string option = argv[i];
        if (option=="--new-only") { changes=true; continue; }
        if (++i >= argc || !*argv[i]) throw std::runtime_error("Missing value for " + option);
        if (option == "--html") html = utf8_path(argv[i]);
        else if (option == "--diagnostics") diagnostics = utf8_path(argv[i]);
        else if (option == "--field-samples") samples=utf8_path(argv[i]);
        else if (option == "--policy") policy = utf8_path(argv[i]);
        else if (option == "--sarif") sarif = utf8_path(argv[i]);
        else if (option == "--fail-on") fail = argv[i];
        else if (option == "--agent") agent = utf8_path(argv[i]);
        else if (option == "--csv") csv = utf8_path(argv[i]);
        else if (option == "--baseline") baseline = utf8_path(argv[i]);
        else throw std::runtime_error("Unknown report option: " + option);
    }
    if (changes && baseline.empty()) throw std::runtime_error("--new-only requires --baseline");
    if (fail!="never" && fail!="warning" && fail!="error") throw std::runtime_error("Invalid failure threshold");
    if (html.empty() && csv.empty() && agent.empty() && sarif.empty() && diagnostics.empty())
        throw std::runtime_error("report requires an output such as --html or --diagnostics");
    distinct_paths({input,baseline,policy,samples},{html,csv,agent,sarif,diagnostics});
    auto report = report_from_json(read_json(input));
    if (!samples.empty()) {
        if (html.empty()) throw std::runtime_error("--field-samples requires --html");
        project::import_field(report,read_json(samples));
    }
    const auto rules=policy.empty()?Value():read_json(policy);
    if (!policy.empty()) project::apply(report,rules);
    if (!baseline.empty()) {
        auto previous=read_json(baseline);
        if (!policy.empty()) {
            auto prior=report_from_json(previous);
            project::apply(prior,rules);
            previous["findings"]=Value(Json::arrayValue);
            for (const auto& f:prior.findings) previous["findings"].append(f.json());
        }
        report.compare(previous);
    }
    if (!diagnostics.empty()) write_json_atomic(diagnostics,diagnostic_summary(report,SITE_AUDIT_VERSION));
    if (!sarif.empty()) write_json_atomic(sarif,project::sarif(report,changes));
    if (!html.empty()) publish_file(html, [&](const auto& file) { write_html(file, report); });
    if (!csv.empty()) publish_file(csv, [&](const auto& file) { write_csv(file, report, {}); });
    if (!agent.empty()) publish_file(agent, [&](const auto& file) { write_agent_findings(file, report); });
    return report.failed(fail,changes) ? 1 : 0;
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

int run_cli(int argc, char** argv) {
    if (argc == 2 && string(argv[1]) == "--help") {
        std::cout << help;
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "profile-schema") {
        std::cout << scan_profiles::schema() << '\n';
        return 0;
    }
    if (argc == 2 && string(argv[1]) == "--version") {
        std::cout << "site-audit " SITE_AUDIT_VERSION "\n";
        return 0;
    }
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    try {
        if (argc > 1 && std::string_view(argv[1]) == "browser-test") {
            if (argc != 4 || std::string_view(argv[2]) != "--browser" || !*argv[3])
                throw std::runtime_error("Usage: site-audit browser-test --browser EXECUTABLE");
            const auto result = browser_startup_probe(argv[3]);
            if (result["ok"].asBool()) {
                const auto product = result["product"].asString();
                std::cout << (product.empty() ? "Browser" : product) << " is ready for scans.\n";
                return 0;
            }
            std::cerr << result["phase"].asString() << ": " << result["message"].asString() << '\n';
            if (result.isMember("stderr_tail")) std::cerr << result["stderr_tail"].asString() << '\n';
            return 1;
        }
        if (argc > 1 && string(argv[1]) == "report") return render_saved_report(argc, argv);
        if (argc > 1 && string(argv[1]) == "archive") {
            if (argc>=5 && std::string_view(argv[2])=="seal") {
                const auto snapshot=utf8_path(argv[4]);
                if (std::filesystem::file_size(snapshot)>(1u<<20))
                    throw std::runtime_error("Oversized report summary");
                std::vector<std::filesystem::path> previous;
                for (int i=5;i<argc;++i) previous.push_back(utf8_path(argv[i]));
                archive::seal(utf8_path(argv[3]),previous,read_json(snapshot));
                return 0;
            }
            if (argc==5 && std::string_view(argv[2])=="restore") {
                const auto contents=archive::restore_bytes(utf8_path(argv[3]));
                publish_file(utf8_path(argv[4]),[&](const auto& path) {
                    std::ofstream output(path,std::ios::binary);
                    output.exceptions(std::ios::failbit|std::ios::badbit);
                    output.write(contents.data(),static_cast<std::streamsize>(contents.size()));
                    output.close();
                });
                return 0;
            }
            throw std::runtime_error("Usage: archive seal FOLDER SNAPSHOT [PREVIOUS...] or archive restore FOLDER OUTPUT");
        }
        const bool mcp=argc>1 && string(argv[1])=="mcp";
        std::vector<string> arguments{argv[int(mcp)]};
        bool have_profile=false;
        for (int i=1+int(mcp);i<argc;++i) {
            if (std::string_view(argv[i])!="--scan-profile") {
                arguments.emplace_back(argv[i]);
                continue;
            }
            if (have_profile || ++i==argc) throw scan_profiles::ProfileError("Supply one scan profile file");
            have_profile=true;
            const auto path=utf8_path(argv[i]);
            Value profile;
            try {
                if (std::filesystem::file_size(path)>262144)
                    throw scan_profiles::ProfileError("Scan profile exceeds 256 KiB");
                profile=read_json(path);
            } catch (const scan_profiles::ProfileError&) { throw; }
            catch (const std::exception&) { throw scan_profiles::ProfileError("Cannot read scan profile"); }
            auto settings=scan_profiles::arguments(profile,scan_profiles::wants_browser(profile));
            arguments.insert(arguments.end(),settings.begin(),settings.end());
        }
        std::vector<char*> values;
        for (auto& argument:arguments) values.push_back(argument.data());
        auto options = parse_args(static_cast<int>(values.size()),values.data());
        options.step("preparing");
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("Cannot initialize libcurl");
        struct CurlCleanup { ~CurlCleanup() { curl_global_cleanup(); } } cleanup;
        if (mcp && !options.retest.empty()) throw std::runtime_error("--retest requires a CLI scan");
        if (mcp) {
            if (options.json_path=="-" || !options.html_path.empty() || !options.csv_path.empty() || !options.agent_path.empty())
                throw std::runtime_error("MCP supports only --json FILE for output");
            return serve_audit(options);
        }
        auto previous = options.baseline_path.empty() ? Value() : read_json(utf8_path(options.baseline_path));
        if (!options.cache_dir.empty()) std::filesystem::create_directories(utf8_path(options.cache_dir));
        auto report = run_audit(options);
        if (!options.retest.empty()) {
            report.profile["retest"]=options.retest;
            report.diagnostics["retest"]=options.retest;
            const bool found = std::ranges::any_of(report.findings, [&](const Finding& f) {
                return f.code == options.retest;
            });
            const bool focused=report.diagnostics["retest_strategy"].isString();
            if (!focused) report.diagnostics["retest_strategy"]="configured scan";
            bool observed = focused && report.diagnostics["retest_requested"].asUInt()>0 &&
                report.diagnostics["retest_requested"]==report.diagnostics["retest_observed"];
            if (options.retest == "lastmod.missing" || options.retest == "lastmod.invalid")
                observed = report.diagnostics["checked_dates"].asUInt() > 0;
            if (!focused && options.retest.starts_with("performance.") && !report.browsers.empty()) {
                const auto key=options.retest.substr(12);
                if (key=="lcp_ms" || key=="blocking_ms" || key=="ttfb_ms" || key=="cls") {
                    observed=true;
                    for (const auto& page : report.browsers)
                        observed &= page["measurements"]["cold"]["metrics"][key]["samples"].asUInt()>=3 &&
                                    page["quality"]["lab"][key].isNumeric();
                }
            }
            if (options.retest == "performance.scroll_stalls" && !report.browsers.empty()) {
                observed = true;
                for (const auto& page : report.browsers)
                    observed &= page["deep"]["observations"]["scroll"]["frames"]["samples"].asUInt() >= 12;
            }
            const bool uncertain = !found && (!observed || !report.complete || !report.incomplete_urls.empty());
            report.diagnostics["retest_status"] = found ? "reproduced" : uncertain ? "inconclusive" : "passed";
            const bool inspection_failed=!report.complete || !report.incomplete_urls.empty();
            if (uncertain) {
                report.complete = false;
                report.add("error","retest.inconclusive",report.target,
                    "No verified result for " + options.retest + ".",{},0,
                    "Check the selected URLs, audit mode and measurement coverage before closing this issue.");
            }
            std::erase_if(report.findings,[&](const Finding& f){
                return f.code!=options.retest && !(f.severity=="error" && (focused?inspection_failed:!report.complete)) &&
                       f.code!="retest.inconclusive" && f.code!="scenario.incomplete" &&
                       f.code!="browser.unavailable" && f.code!="browser.scan_failed";
            });
            if (focused) report.complete=false;
        }
        if (!options.deployment.empty()) report.diagnostics["deployment"]=options.deployment;
        options.step("writing");
        if (options.check_retired) check_retired_assets(options,previous,report);
        if (!options.baseline_path.empty()) report.compare(previous);
        if (!options.html_path.empty()) publish_file(utf8_path(options.html_path), [&](const auto& file) { write_html(file, report); });
        if (!options.agent_path.empty()) publish_file(utf8_path(options.agent_path), [&](const auto& file) { write_agent_findings(file, report); });
        if (!options.csv_path.empty()) publish_file(utf8_path(options.csv_path), [&](const auto& file) { write_csv(file, report, options.only_rule); });
        if (!options.json_path.empty()) {
            Json::StreamWriterBuilder writer;
            writer["indentation"] = "  ";
            auto data = Json::writeString(writer, report.json());
            if (options.json_path == "-") {
                std::cout << data << '\n' << std::flush;
            } else {
                publish_file(utf8_path(options.json_path), [&](const auto& file) {
                    std::ofstream output(file);
                    output.exceptions(std::ios::failbit | std::ios::badbit);
                    output << data << '\n';
                    output.close();
                });
            }
        }
        if (options.json_path != "-") print_text(report);
        if (!std::cout) throw std::runtime_error("Cannot write stdout");
        if (!options.retest.empty() && report.diagnostics["retest_status"] == "inconclusive") return 3;
        return report.failed(options.fail_on, options.new_only) ? 1 : 0;
    } catch (const std::exception& error) {
        const auto progress=std::find_if(argv+1,argv+argc,[](const char* value){
            return std::string_view(value)=="--progress";
        });
        if (progress!=argv+argc) {
            const bool profile=dynamic_cast<const scan_profiles::ProfileError*>(&error)!=nullptr;
            Value event;
            event["schema_version"]=1;
            event["stage"]="failed";
            event["message"]="Scan failed";
            event["error"]["code"]=profile?"scan.profile_invalid":"scan.engine_failed";
            event["error"]["detail"]=error.what();
            event["error"]["remedy"]=profile?"Review the scan settings and try again":"Review the scan details and try again";
            Json::StreamWriterBuilder writer;
            writer["indentation"]="";
            std::cerr << Json::writeString(writer,event) << '\n';
        }
        std::cerr << "site-audit: " << error.what() << '\n';
        return 2;
    }
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    try {
        std::vector<string> arguments;
        for (int i = 0; i < argc; ++i) arguments.push_back(win::utf8(argv[i]));
        std::vector<char*> values;
        for (auto& argument : arguments) values.push_back(argument.data());
        return run_cli(argc, values.data());
    } catch (const std::exception& error) {
        std::cerr << "site-audit: " << error.what() << '\n';
        return 2;
    }
}
#else
int main(int argc, char** argv) { return run_cli(argc, argv); }
#endif
