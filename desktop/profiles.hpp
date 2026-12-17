#pragma once
#include "audit.hpp"
#include "scan_profile.hpp"
#include <filesystem>
#include <vector>

namespace profiles {
enum class Preset { restore, quick, verify, full, browser, quality, deep, experiments };

inline void apply_preset(Value& options, Preset preset) {
    if (preset==Preset::restore) { options=Value{}; return; }
    if (preset!=Preset::verify && (options.get("verify_routes",false).asBool() ||
        !options.get("focused_rule","").asString().empty())) options.removeMember("changes");
    options.removeMember("focused_rule");
    options["kind"]=preset==Preset::full?"full":"";
    options["verify_routes"]=preset==Preset::verify;
    options["browser"]=preset!=Preset::quick;
    options["quality"]=preset==Preset::verify || preset==Preset::full || preset==Preset::quality ||
        preset==Preset::deep || preset==Preset::experiments;
    options["deep"]=preset==Preset::deep || preset==Preset::experiments;
    options["experiments"]=preset==Preset::experiments;
}

inline void skip_browser(Value& options) {
    for (auto key:{"browser","quality","deep","experiments","journeys","crux"}) options[key]=false;
}

inline string scope_summary(const Value& options) {
    const auto kind=options.get("kind","").asString();
    if (kind=="sitemap") return "Sitemap files only. No page HTTP or browser checks.";
    if (kind=="robots") return "Robots.txt only. No page HTTP or browser checks.";
    if (kind=="llms") return "LLMs.txt and its linked resources. No browser checks.";
    const auto focused=options.get("focused_rule","").asString();
    const bool targeted=options.get("verify_routes",false).asBool();
    const auto fallback=kind=="full"?250000:scan_profiles::default_value("max_pages");
    const auto budget=options.get("max_pages",fallback).asUInt();
    const auto routes=trim(options.get("changes","").asString());
    const bool useBrowser=scan_profiles::wants_browser(options);
    if (!focused.empty()) return routes.empty()?"Add affected paths, one per line.":
        (useBrowser?"Retest the selected rule on the supplied paths. Browser checks enabled.":
                    "Retest the selected rule on the supplied paths. No browser checks.");
    string result;
    if (targeted) {
        if (routes.empty()) return "Add affected paths, one per line.";
        result="HTTP checks on the supplied paths";
        if (budget<20) result+=" (up to "+std::to_string(budget)+")";
        result+=". ";
    } else result="Up to "+std::to_string(budget)+" URLs get HTTP checks. ";
    if (!useBrowser) result+="No browser checks.";
    else if (targeted) result+="Browser checks on the supplied paths.";
    else {
        const bool strict=options["quality"].asBool() || options["deep"].asBool() || options["experiments"].asBool();
        const auto extra=options.get("explore_pages",0).asUInt();
        const bool inferred=!trim(options.get("changed_since","").asString()).empty();
        const auto changed=inferred?5u:std::min(5u,scan_profiles::line_count(routes));
        const auto count=(strict?options.get("quality_pages",scan_profiles::default_value("quality_pages")).asUInt():
                                  2u+changed)+extra;
        result+="Up to "+std::to_string(count)+" URLs get browser checks.";
    }
    if (!trim(options.get("pagespeed","").asString()).empty()) result+=" Google PageSpeed is enabled separately.";
    return result;

}

inline Value settings(const std::filesystem::path& data) {
    auto path=data/"settings.json";
    if (!std::filesystem::exists(path)) return Value(Json::objectValue);
    if (std::filesystem::file_size(path)>262144) throw std::runtime_error("Settings exceed 256 KiB");
    auto config=read_json(path);
    if (!config.isObject()) throw std::runtime_error("Expected a settings object");
    if (config.isMember("schema_version") && config["schema_version"]!=Value(1))
        throw std::runtime_error("Unsupported settings version");
    config["schema_version"]=1;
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
// The effective preset can come from saved, historical or draft options.
inline string preset_title(const Value& options) {
    auto kind=options.get("kind","").asString();
    if (kind=="sitemap") return "Sitemaps only";
    if (kind=="robots") return "Robots.txt";
    if (kind=="llms") return "LLMs.txt";
    if (!options.get("focused_rule","").asString().empty()) return "Focused retest";
    if (options.get("verify_routes",false).asBool()) return "Verify a fix";
    if (kind=="full") return "Full audit";
    if (options["experiments"].asBool()) return "Experiments";
    if (options["deep"].asBool()) return "Deep";
    if (options["quality"].asBool()) return "Quality";
    return options["browser"].asBool() ? "Browser checks" : "Quick check";
}
using scan_profiles::FieldKind;
using scan_profiles::Field;
using scan_profiles::checks;
using scan_profiles::browserFields;
using scan_profiles::reporting;
using scan_profiles::wants_browser;
using scan_profiles::policy_only;
}
