#pragma once
#include "audit.hpp"
#include "win_process.hpp"
#include <filesystem>
#include <vector>

namespace profiles {
inline Value settings(const std::filesystem::path& data) {
    auto path=data/"settings.json";
    if (!std::filesystem::exists(path)) return Value(Json::objectValue);
    if (std::filesystem::file_size(path)>262144) throw std::runtime_error("Settings exceed 256 KiB");
    auto config=read_json(path);
    if (!config.isObject()) throw std::runtime_error("Expected a settings object");
    return config;
}
inline Value options(const Value& config,const string& target) {
    Value result=config.get("defaults",Value(Json::objectValue));
    const auto& site=config["sites"][target];
    auto merge=[&](const Value& layer){
        if (layer.isNull()) return;
        if (!layer.isObject()) throw std::runtime_error("Invalid scan profile");
        for (auto& key:layer.getMemberNames()) result[key]=layer[key];
    };
    if (site.isMember("profile")) {
        const auto& profile=config["profiles"][site["profile"].asString()];
        if (!profile.isObject()) throw std::runtime_error("Unknown scan profile");
        merge(profile);
    }
    merge(site);
    return result;
}
enum class FieldKind { toggle, whole, text, lines, file, folder };
struct Field {
    const char* key;
    const wchar_t* label;
    const wchar_t* flag;
    FieldKind kind;
    unsigned low=0, high=0;
};
inline constexpr Field checks[]{
    {"diagnostics",L"Include diagnostic evidence",nullptr,FieldKind::toggle},
    {"delivery",L"Security and cache headers",L"--delivery",FieldKind::toggle},
    {"indexable",L"Expect public pages to be indexable",L"--expect-indexable",FieldKind::toggle},
    {"media",L"Check sitemap media",L"--extension-fetches",FieldKind::toggle},
    {"max_pages",L"Maximum URL checks",L"--max-pages",FieldKind::whole,0,100000},
    {"crawl",L"Link crawl budget",L"--crawl",FieldKind::whole,1,250000},
    {"origins",L"Additional allowed origins",L"--allow-origin",FieldKind::lines},
    {"sitemaps",L"Sitemap URLs",L"--sitemap",FieldKind::lines},
    {"crawler_paths",L"Paths to check in robots.txt",L"--robots-path",FieldKind::lines},
    {"bots",L"Crawler names",L"--bot",FieldKind::lines},
    {"llms",L"llms.txt URLs",L"--llms",FieldKind::lines},
    {"preview_origins",L"Preview origins",L"--preview-origin",FieldKind::lines}
};
inline constexpr Field browserFields[]{
    {"browser",L"Run browser checks",nullptr,FieldKind::toggle},
    {"quality",L"Strict quality checks",nullptr,FieldKind::toggle},
    {"deep",L"Deep browser scenarios",nullptr,FieldKind::toggle},
    {"experiments",L"Optimization experiments",nullptr,FieldKind::toggle},
    {"journeys",L"Staging interaction journeys",L"--journeys",FieldKind::toggle},
    {"crux",L"CrUX visitor measurements",L"--crux",FieldKind::toggle},
    {"browser_jobs",L"Browser workers",L"--browser-jobs",FieldKind::whole,1,4},
    {"quality_pages",L"Pages for strict checks",L"--quality-pages",FieldKind::whole,1,20},
    {"repeat",L"Cold measurements per page",L"--repeat",FieldKind::whole,3,9},
    {"webdriver",L"Local WebDriver endpoints",L"--webdriver",FieldKind::lines},
    {"copy_style",L"Copy style",L"--copy-style",FieldKind::text},
    {"date_format",L"Expected date format",L"--date-format",FieldKind::text},
    {"dictionary",L"Custom spelling dictionary",L"--typo-dictionary",FieldKind::file}
};
inline constexpr Field reporting[]{
    {"changes",L"Changed routes",L"--changed",FieldKind::lines},
    {"source_map",L"Route-to-source map",L"--source-map",FieldKind::file},
    {"source_repo",L"Source repository",L"--source-repo",FieldKind::folder},
    {"changed_since",L"Compare source since Git ref",L"--changed-since",FieldKind::text},
    {"route_manifest",L"Route manifest",L"--route-manifest",FieldKind::file},
    {"baseline_site",L"Site to compare",L"--compare-site",FieldKind::text},
    {"redirect_map",L"Redirect map",L"--redirect-map",FieldKind::file},
    {"gsc_property",L"Search Console property",L"--gsc-property",FieldKind::text},
    {"gsc_inspect",L"Search Console URL inspection limit",L"--gsc-inspect",FieldKind::whole,0,200},
    {"gsc_export",L"Search Console data export",L"--gsc-export",FieldKind::file},
    {"crawler_log",L"Crawler log",L"--crawler-log",FieldKind::file},
    {"pagespeed_pages",L"Pages sent to PageSpeed",L"--pagespeed-pages",FieldKind::whole,1,20}
};

inline bool policy_only(const Value& options) {
    auto kind=options.get("kind","").asString();
    return kind=="sitemap" || kind=="robots" || kind=="llms";
}
inline bool wants_browser(const Value& options) {
    return !policy_only(options) && (options["browser"].asBool() || options["quality"].asBool() ||
        options["deep"].asBool() || options["experiments"].asBool());
}
inline void arguments(std::vector<std::wstring>& args,const Value& options,bool browser,
                      const std::filesystem::path& app) {
    const auto kind=options.get("kind","").asString();
    if (kind=="full") args.push_back(L"--full");
    else if (policy_only(options)) args.insert(args.end(),{L"--only",win::wide(kind)});
    auto emit=[&](const Field& field) {
        const auto& value=options[field.key];
        if (!field.flag || value.isNull()) return;
        if (field.kind==FieldKind::toggle) {
            if (value.asBool()) args.push_back(field.flag);
            return;
        }
        if (field.kind==FieldKind::whole) {
            if (!value.isUInt() || value.asUInt()<field.low || value.asUInt()>field.high)
                throw std::runtime_error(string("Invalid scan setting: ")+field.key);
            args.insert(args.end(),{field.flag,std::to_wstring(value.asUInt())});
            return;
        }
        auto append=[&](std::string_view item) {
            const auto part=trim(item);
            if (!part.empty()) args.insert(args.end(),{field.flag,win::wide(part)});
        };
        const auto content=value.asString();
        if (field.kind!=FieldKind::lines) { append(content); return; }
        std::string_view remaining(content);
        while (!remaining.empty()) {
            auto line=remaining.find('\n');
            append(remaining.substr(0,line));
            if (line==remaining.npos) break;
            remaining.remove_prefix(line+1);
        }
    };
    for (const auto& field:checks) {
        string key=field.key;
        if ((key=="sitemaps" && (kind=="robots" || kind=="llms")) ||
            (key=="crawler_paths" && (kind=="sitemap" || kind=="llms")) ||
            (key=="llms" && (kind=="sitemap" || kind=="robots"))) continue;
        emit(field);
    }
    if (policy_only(options)) return;
    auto pageSpeed=options.get("pagespeed","").asString();
    if (!pageSpeed.empty()) args.insert(args.end(),{L"--pagespeed",win::wide(pageSpeed)});
    auto gsc=options.get("gsc_property","").asString();
    for (const auto& field:reporting) {
        string key=field.key;
        if ((key=="gsc_inspect" && gsc.empty()) || (key=="gsc_export" && !gsc.empty()) ||
            (key=="pagespeed_pages" && pageSpeed.empty())) continue;
        emit(field);
    }
    const auto focused=trim(options.get("focused_rule","").asString());
    const auto changes=trim(options.get("changes","").asString());
    if (!focused.empty()) {
        if (changes.empty()) throw std::runtime_error("Add the URLs to retest in Changed routes.");
        args.insert(args.end(),{L"--changed-only",L"--retest",win::wide(focused)});
        if (browser) emit({"changes",L"",L"--browser-url",FieldKind::lines});
    }
    if (!browser) return;
    const bool deep=options["deep"].asBool();
    const bool strict=options["quality"].asBool() || deep || options["experiments"].asBool();
    if (strict) {
        args.push_back(deep?L"--deep":L"--quality");
        if (options["experiments"].asBool()) args.push_back(L"--experiments");
        if (std::filesystem::is_regular_file(app/"axe.min.js"))
            args.insert(args.end(),{L"--axe-script",(app/"axe.min.js").wstring()});
    }
    for (const auto& field:browserFields) {
        const std::string_view key=field.key;
        if ((!strict && key!="browser_jobs") || (strict && key=="browser_jobs") ||
            (!deep && (key=="journeys" || key=="crux" || key=="repeat" || key=="webdriver"))) continue;
        emit(field);
    }
}
}
