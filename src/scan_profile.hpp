#pragma once
#include "audit.hpp"
#include <span>

namespace scan_profiles {
inline constexpr size_t desktop_report_cache_entries=4;
struct ProfileError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

enum class FieldKind { toggle, whole, text, lines, file, folder };
struct Field {
    const char* key;
    const char* label;
    const char* flag;
    FieldKind kind;
    unsigned low=0, high=0;
};
inline constexpr Field checks[]{
    {"diagnostics","Include diagnostic evidence",nullptr,FieldKind::toggle},
    {"delivery","Security and cache headers","--delivery",FieldKind::toggle},
    {"indexable","Expect public pages to be indexable","--expect-indexable",FieldKind::toggle},
    {"media","Check sitemap media","--extension-fetches",FieldKind::toggle},
    {"max_pages","Maximum URL checks","--max-pages",FieldKind::whole,0,250000},
    {"crawl","Link crawl budget","--crawl",FieldKind::whole,1,250000},
    {"origins","Additional allowed origins","--allow-origin",FieldKind::lines},
    {"sitemaps","Sitemap URLs","--sitemap",FieldKind::lines},
    {"crawler_paths","Paths to check in robots.txt","--robots-path",FieldKind::lines},
    {"bots","Crawler names","--bot",FieldKind::lines},
    {"llms","llms.txt URLs","--llms",FieldKind::lines},
    {"preview_origins","Preview origins","--preview-origin",FieldKind::lines}
};
inline constexpr Field browserFields[]{
    {"browser","Run browser checks",nullptr,FieldKind::toggle},
    {"quality","Strict quality checks",nullptr,FieldKind::toggle},
    {"deep","Deep browser scenarios",nullptr,FieldKind::toggle},
    {"experiments","Optimization experiments",nullptr,FieldKind::toggle},
    {"journeys","Staging interaction journeys","--journeys",FieldKind::toggle},
    {"crux","CrUX visitor measurements","--crux",FieldKind::toggle},
    {"browser_jobs","Browser workers","--browser-jobs",FieldKind::whole,1,4},
    {"explore_pages","Extra pages for Site Explorer","--explore-pages",FieldKind::whole,1,30},
    {"quality_pages","Pages for strict checks","--quality-pages",FieldKind::whole,1,20},
    {"repeat","Cold measurements per page","--repeat",FieldKind::whole,3,9},
    {"webdriver","Local WebDriver endpoints","--webdriver",FieldKind::lines},
    {"copy_style","Copy style","--copy-style",FieldKind::text},
    {"date_format","Expected date format","--date-format",FieldKind::text},
    {"dictionary","Custom spelling dictionary","--typo-dictionary",FieldKind::file}
};
inline constexpr Field reporting[]{
    {"changes","Changed routes","--changed",FieldKind::lines},
    {"source_map","Route-to-source map","--source-map",FieldKind::file},
    {"source_repo","Source repository","--source-repo",FieldKind::folder},
    {"changed_since","Compare source since Git ref","--changed-since",FieldKind::text},
    {"route_manifest","Route manifest","--route-manifest",FieldKind::file},
    {"baseline_site","Site to compare","--compare-site",FieldKind::text},
    {"redirect_map","Redirect map","--redirect-map",FieldKind::file},
    {"gsc_property","Search Console property","--gsc-property",FieldKind::text},
    {"gsc_inspect","Search Console URL inspection limit","--gsc-inspect",FieldKind::whole,0,200},
    {"gsc_export","Search Console data export","--gsc-export",FieldKind::file},
    {"crawler_log","Crawler log","--crawler-log",FieldKind::file},
    {"pagespeed_pages","Pages sent to PageSpeed","--pagespeed-pages",FieldKind::whole,1,20}
};

inline constexpr std::string_view desktop_limits[]{"max_pages","browser_jobs","quality_pages"};

inline const Field& setting(std::string_view key) {
    for (const auto fields:{std::span<const Field>(checks),std::span<const Field>(browserFields),
                            std::span<const Field>(reporting)})
        for (const auto& field:fields) if (field.key==key) return field;
    throw ProfileError("Unknown desktop setting");
}

inline unsigned default_value(std::string_view key) {
    const Options defaults;
    if (key=="max_pages") return defaults.max_pages;
    if (key=="browser_jobs") return defaults.browser_jobs;
    if (key=="quality_pages") return defaults.quality_pages;
    if (key=="repeat") return defaults.repeat;
    if (key=="pagespeed_pages") return 1;
    if (key=="gsc_inspect") return defaults.gsc_inspect;
    return setting(key).low;
}

inline Value schema() {
    Value result;
    result["schema_version"]=1;
    result["report_cache_entries"]=Json::UInt64(desktop_report_cache_entries);
    auto add=[&](const auto& group,const char* section,std::string_view capability) {
        for (const auto& field:group) {
            auto& out=result["fields"][field.key];
            out["label"]=field.label;
            result["sections"][section].append(field.key);
            switch(field.kind) {
            case FieldKind::toggle: out["type"]="boolean"; out["default"]=false; break;
            case FieldKind::whole:
                out["type"]="integer";
                out["minimum"]=field.low;
                out["maximum"]=field.high;
                out["default"]=default_value(field.key);
                break;
            case FieldKind::text: out["type"]="text"; break;
            case FieldKind::lines: out["type"]="lines"; break;
            case FieldKind::file: out["type"]="file"; break;
            case FieldKind::folder: out["type"]="folder"; break;
            }
            if (!capability.empty()) out["capability"]=string(capability);
        }
    };
    add(checks,"checks",{});
    add(browserFields,"browser","chromium");
    add(reporting,"reporting",{});
    for (const auto key:desktop_limits) result["desktop_limits"].append(string(key));
    result["fields"]["gsc_property"]["capability"]="search-console-credential";
    result["fields"]["gsc_inspect"]["capability"]="search-console-credential";
    result["fields"]["webdriver"]["capability"]="local-webdriver";
    return result;
}

inline bool policy_only(const Value& options) {
    auto kind=options.get("kind","").asString();
    return kind=="sitemap" || kind=="robots" || kind=="llms";
}
inline bool wants_browser(const Value& options) {
    return !policy_only(options) && (options["browser"].asBool() || options["quality"].asBool() ||
        options["deep"].asBool() || options["experiments"].asBool());
}
inline std::vector<string> arguments(const Value& options,bool browser) {
    std::vector<string> args;
    if (!options.isObject() ||
        (options.isMember("schema_version") && (!options["schema_version"].isInt() || options["schema_version"].asInt()!=1)))
        throw ProfileError("Unsupported scan profile");
    const auto kind=options.get("kind","").asString();
    if (!kind.empty() && kind!="full" && !policy_only(options))
        throw ProfileError("Unknown scan scope");
    if (options["diagnostics"].asBool()) args.push_back("--diagnose");
    if (kind=="full") args.push_back("--full");
    else if (kind=="sitemap" && options["sitemap_structure_only"].asBool()) args.push_back("--sitemap-only");
    else if (policy_only(options)) args.insert(args.end(),{"--only",kind});
    auto emit=[&](const Field& field) {
        const auto& value=options[field.key];
        if (!field.flag || value.isNull()) return;
        if (field.kind==FieldKind::toggle) {
            if (value.asBool()) args.push_back(field.flag);
            return;
        }
        if (field.kind==FieldKind::whole) {
            if (!value.isUInt() || value.asUInt()<field.low || value.asUInt()>field.high)
                throw ProfileError(string("Invalid scan setting: ")+field.key);
            args.insert(args.end(),{field.flag,std::to_string(value.asUInt())});
            return;
        }
        auto append=[&](std::string_view item) {
            const auto part=trim(item);
            if (!part.empty()) args.insert(args.end(),{field.flag,part});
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
    if (policy_only(options)) return args;
    auto pageSpeed=options.get("pagespeed","").asString();
    if (!pageSpeed.empty()) {
        if (pageSpeed!="mobile" && pageSpeed!="desktop" && pageSpeed!="both")
            throw ProfileError("Choose a supported PageSpeed mode");
        args.insert(args.end(),{"--pagespeed",pageSpeed});
    }
    auto gsc=options.get("gsc_property","").asString();
    const auto focused=trim(options.get("focused_rule","").asString());
    const auto changes=trim(options.get("changes","").asString());
    const bool targeted=options.get("verify_routes",false).asBool();
    for (const auto& field:reporting) {
        string key=field.key;
        if ((key=="gsc_inspect" && gsc.empty()) || (key=="gsc_export" && !gsc.empty()) ||
            (key=="pagespeed_pages" && pageSpeed.empty()) ||
            (targeted && focused.empty() && key=="changed_since")) continue;
        emit(field);
    }
    if (!focused.empty() || targeted) {
        if (changes.empty()) throw ProfileError("Add at least one path to verify.");
        if (targeted && focused.empty()) {
            unsigned count=0;
            std::string_view remaining(changes);
            while (!remaining.empty()) {
                const auto line=remaining.find('\n');
                if (!trim(remaining.substr(0,line)).empty()) ++count;
                if (line==remaining.npos) break;
                remaining.remove_prefix(line+1);
            }
            if (count>20) throw ProfileError("Verify a fix accepts up to 20 paths. Use Full audit for broader checks.");
        }
        args.push_back("--changed-only");
        if (!focused.empty()) args.insert(args.end(),{"--retest",focused});
        if (browser) emit({"changes","","--browser-url",FieldKind::lines});
    }
    if (!browser) return args;
    const bool deep=options["deep"].asBool();
    const bool strict=options["quality"].asBool() || deep || options["experiments"].asBool();
    if (strict) {
        args.push_back(deep?"--deep":"--quality");
        if (options["experiments"].asBool()) args.push_back("--experiments");
    }
    for (const auto& field:browserFields) {
        const std::string_view key=field.key;
        if ((!strict && key!="browser_jobs" && key!="explore_pages") || (strict && key=="browser_jobs") ||
            (!deep && (key=="journeys" || key=="crux" || key=="repeat" || key=="webdriver"))) continue;
        emit(field);
    }
    return args;
}
}
