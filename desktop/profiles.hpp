#pragma once
#include "audit.hpp"
#include "scan_profile.hpp"
#include <filesystem>
#include <vector>

namespace profiles {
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
using scan_profiles::FieldKind;
using scan_profiles::Field;
using scan_profiles::checks;
using scan_profiles::browserFields;
using scan_profiles::reporting;
using scan_profiles::wants_browser;
using scan_profiles::policy_only;
}
