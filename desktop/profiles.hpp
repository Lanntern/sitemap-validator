#pragma once
#include "audit.hpp"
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
inline void arguments(std::vector<std::wstring>& args,const Value& options,bool browser,
                      const std::filesystem::path& app) {
    auto number=[&](const char* key,const wchar_t* flag,unsigned low,unsigned high){
        if (!options.isMember(key)) return;
        const auto& n=options[key];
        if (!n.isUInt() || n.asUInt()<low || n.asUInt()>high)
            throw std::runtime_error(string("Invalid scan setting: ")+key);
        args.insert(args.end(),{flag,std::to_wstring(n.asUInt())});
    };
    number("max_pages",L"--max-pages",0,100000);
    number("crawl",L"--crawl",1,250000);
    if (!browser) return;
    if (options["deep"].asBool() || options["quality"].asBool() || options["experiments"].asBool()) {
        args.push_back(options["deep"].asBool()?L"--deep":L"--quality");
        if (options["experiments"].asBool()) args.push_back(L"--experiments");
        number("quality_pages",L"--quality-pages",1,20);
        if (options["deep"].asBool()) number("repeat",L"--repeat",3,9);
        if (std::filesystem::is_regular_file(app/"axe.min.js"))
            args.insert(args.end(),{L"--axe-script",(app/"axe.min.js").wstring()});
    } else number("browser_jobs",L"--browser-jobs",1,4);
}
}
