#pragma once
#include "audit.hpp"
#include <array>
#include <algorithm>
#include <tuple>

namespace desktop {
inline string category(const string& code) {
    static const std::map<string,string> labels{
        {"performance","Performance"},
        {"budget","Performance"},
        {"quality","Performance"},
        {"cache","Caching"},
        {"cdn","Caching"},
        {"a11y","Accessibility"},
        {"forms","Accessibility"},
        {"css","Design and DOM"},
        {"dom","Design and DOM"},
        {"layout","Design and DOM"},
        {"copy","Content"},
        {"i18n","Content"},
        {"headers","Security headers"},
        {"delivery","Security headers"},
        {"privacy","Privacy"},
        {"analytics","Privacy"},
        {"http","HTTP"},
        {"fetch","HTTP"},
        {"setup","Site setup"},
        {"browser","Browser"},
        {"scenario","Browser"},
        {"cross_browser","Browser"},
        {"seo","Search and discovery"},
        {"page","Search and discovery"},
        {"policy","Search and discovery"},
        {"migration","Search and discovery"},
        {"extension","Search and discovery"},
        {"crawler_log","Search and discovery"},
        {"sitemap","Search and discovery"},
        {"lastmod","Search and discovery"},
        {"hreflang","Search and discovery"},
        {"discovery","Search and discovery"},
        {"robots","Search and discovery"},
        {"llms","Search and discovery"},
        {"search_console","Search and discovery"},
        {"url","Search and discovery"},
        {"html","Search and discovery"},
        {"image","Search and discovery"},
        {"news","Search and discovery"},
        {"video","Search and discovery"},
    };
    auto found=labels.find(code.substr(0,code.find('.')));
    return found==labels.end()?"Other":found->second;
}
struct Summary {
    std::array<int,6> scores{-1,-1,-1,-1,-1,-1};
    struct Issue {
        string severity,code,message,fix,search,status;
        std::set<string> urls;
    };
    std::vector<Issue> groups;
    string task;
    unsigned pages=0, browsers=0;
    bool complete=false;
    bool compared=false, comparable=false;
    std::array<unsigned,5> changes{};
    string retest;

    explicit Summary(const Report& report) {
        pages=report.pages.size();
        browsers=report.browsers.size();
        complete=report.complete;
        task=agent_findings(report);
        auto lowest=[&](size_t i,const Value& value){
            if (value.isInt() && value.asInt()>=0 && value.asInt()<=100)
                scores[i]=scores[i]<0?value.asInt():std::min(scores[i],value.asInt());
        };
        int stable=0, layouts=0, documents=0, checks=0;
        for (auto& page:report.browsers) {
            const auto& q=page["quality"];
            if (!q.isObject()) continue;
            lowest(0,q["lab"]["score"]);
            lowest(1,q["cache"]["score"]);
            lowest(2,q["accessibility"]["score"]);
            const auto& front=page["frontend"].isObject()?page["frontend"]:page["deep"]["observations"]["frontend"];
            lowest(3,front["visual_style"]["score"]);
            auto& cls=q["lab"]["cls"];
            if (cls.isNumeric() && cls.asDouble()>=0) { ++layouts; stable+=cls.asDouble()<=.03; }
        }
        for (auto& page:report.pages) {
            const auto& d=page["delivery"];
            if (!d["document_checked"].asBool() || !d["frame_protection"].isBool() || !d["nosniff"].isBool()
                || !d["https"].isBool() || !d["enforced_csp"].isBool()) continue;
            ++documents;
            for (auto key:{"frame_protection","nosniff","https","enforced_csp"}) checks+=d[key].asBool();
        }
        if (layouts) scores[4]=100*stable/layouts;
        if (documents) scores[5]=25*checks/documents;
        compared=report.baseline.isMember("comparable_scope");
        comparable=report.baseline["comparable_scope"].asBool();
        retest=report.diagnostics["retest_status"].asString();
        std::map<std::tuple<string,string,string,string,string>,size_t> index;
        auto add=[&](const string& severity,const string& code,const string& message,const string& fix,
                     const string& url,const string& status) {
            auto [pos,added]=index.emplace(std::make_tuple(severity,code,message,fix,status),groups.size());
            if (added) groups.push_back({severity,code,message,fix,lower(code+" "+message+" "+fix),status,{}});
            auto& group=groups[pos->second];
            if (!url.empty() && group.urls.insert(url).second) group.search+=" "+lower(url);
        };
        for (Json::ArrayIndex i=0;i<report.findings.size();++i) {
            const auto& f=report.findings[i];
            auto status=compared?report.baseline["current_status"][i].asString():string{};
            if (!comparable && status=="new") status.clear();
            add(f.severity,f.code,f.message,f.fix,f.url,status);
        }
        if (compared) {
            constexpr std::array keys{"new","escalated","fixed","unverified","recurring"};
            for (size_t i=0;i<keys.size();++i) changes[i]=report.baseline[keys[i]].size();
            for (const auto* status:{"fixed","unverified"}) for (const auto& f:report.baseline[status])
                add(f["severity"].asString(),f["code"].asString(),f["message"].asString(),{},
                    f["url"].asString(),status);
        }
        auto rank=[](const string& severity){
            return severity=="error"?0:severity=="warning"?1:severity=="near_miss"?2:3;
        };
        std::stable_sort(groups.begin(),groups.end(),[&](auto& a,auto& b){
            if (a.severity!=b.severity) return rank(a.severity)<rank(b.severity);
            return a.urls.size()>b.urls.size();
        });
    }
};
}
