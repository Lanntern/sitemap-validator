#pragma once
#include "audit.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <stdexcept>

namespace project {
inline bool active(const string& date) {
    using namespace std::chrono;
    auto number = [](std::string_view text) {
        unsigned n{};
        auto end = text.data()+text.size();
        auto parsed = std::from_chars(text.data(), end, n);
        if (parsed.ec != std::errc{} || parsed.ptr != end) throw std::runtime_error("Invalid expiry date");
        return n;
    };
    if (date.size()!=10 || date[4]!='-' || date[7]!='-') throw std::runtime_error("Expected expiry YYYY-MM-DD");
    year_month_day until{year{int(number(date.substr(0,4)))}, month{number(date.substr(5,2))}, day{number(date.substr(8))}};
    if (!until.ok() || until.year()<year{1}) throw std::runtime_error("Invalid calendar date");
    return floor<days>(system_clock::now()) <= sys_days{until};
}

inline void apply(Report& report, const Value& policy) {
    if (!policy.isObject()) throw std::runtime_error("Expected a project policy object");
    for (const auto& key : policy.getMemberNames())
        if (key!="budgets" && key!="accept") throw std::runtime_error("Unknown policy field: "+key);
    const auto& limits=policy["budgets"];
    if (policy.isMember("budgets") && !limits.isObject()) throw std::runtime_error("Expected budgets object");
    if (limits.isObject()) for (const auto& key:limits.getMemberNames()) {
        if ((key!="lcp_ms" && key!="asset_bytes" && key!="requests") || !limits[key].isUInt64())
            throw std::runtime_error("Unknown budget or invalid limit: "+key);
        for (const auto& page:report.browsers) {
            const auto& lcp=page["measurements"]["cold"]["metrics"]["lcp_ms"];
            Value observed;
            string fix;
            if (key=="lcp_ms") {
                if (lcp["samples"].asUInt()>=3) observed=lcp["median"];
                fix="Inspect the cold LCP phases and shorten the largest delay.";
            } else if (key=="requests") {
                Json::UInt64 total=0;
                for (const auto& row:page["origin_costs"]) total+=row["requests"].asUInt64();
                if (total) observed=total;
                fix="Start with the busiest origins. Defer requests outside the first view.";
            } else {
                observed=page["quality"]["transfer"]["bytes"];
                fix="Inspect the largest transfers and split unused resources by page.";
            }
            const auto url=page["requested_url"].asString();
            if (!observed.isNumeric()) {
                report.add("info","budget.unmeasured_"+key,url,"No measurement for "+key+".",{},0,
                           "Run a fresh deep scan and verify that the page loaded.");
                continue;
            }
            if (observed.asDouble()<=limits[key].asDouble()) continue;
            Value evidence;
            evidence["limit"]=limits[key];
            evidence["observed"]=observed;
            evidence["margin"]=observed.asDouble()-limits[key].asDouble();
            auto label=key=="lcp_ms"?"Cold median LCP (ms)":key=="requests"?"Initial requests":"Asset transfer (bytes)";
            report.add(observed.asDouble()<limits[key].asDouble()*1.05?"near_miss":"warning",
                       "budget."+key,url,string(label)+" exceeded the project budget.",{},0,fix,evidence);
        }
        if (report.browsers.empty()) throw std::runtime_error("Budgets require a browser scan");
    }
    const auto& accept=policy["accept"];
    if (policy.isMember("accept") && (!accept.isArray() || accept.size()>500))
        throw std::runtime_error("Expected at most 500 accepted rules");
    for (const auto& entry:accept) {
        if (!entry.isObject() || !entry["rule"].isString() || trim(entry["rule"].asString()).empty() ||
            !entry["reason"].isString() || trim(entry["reason"].asString()).empty() ||
            !entry["expires"].isString() || !entry["url"].isString() || entry["url"].asString().empty())
            throw std::runtime_error("Accepted findings require rule, exact url, reason and expires");
        if (active(entry["expires"].asString()))
            std::erase_if(report.findings,[&](const Finding& f){return entry["rule"]==f.code && entry["url"]==f.url;});
    }
}

inline Value sarif(const Report& report, bool changes) {
    Value doc;
    doc["version"]="2.1.0";
    auto& run=doc["runs"][0];
    run["tool"]["driver"]["name"]="Site Audit";
    run["results"]=Value(Json::arrayValue);
    for (Json::ArrayIndex i=0;i<report.findings.size();++i) {
        const auto& f=report.findings[i];
        const auto& states=report.baseline["current_status"];
        const auto status=states.isArray()?states[i].asString():"";
        if (changes && status!="new" && status!="escalated") continue;
        Value item;
        item["ruleId"]=f.code;
        item["level"]=f.severity=="error"?"error":f.severity=="warning"?"warning":"note";
        item["message"]["text"]=f.message+(f.fix.empty()?"":" "+f.fix);
        if (!status.empty()) item["baselineState"]=status=="new"?"new":status=="escalated"?"updated":"unchanged";
        if (auto url=parse_url(f.url))
            item["locations"][0]["physicalLocation"]["artifactLocation"]["uri"]=url->origin+url->path;
        run["results"].append(std::move(item));
    }
    return doc;
}
}
