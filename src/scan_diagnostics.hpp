#pragma once
#include "audit.hpp"

inline Value diagnostic_summary(const Report& report,std::string_view engine_version) {
    Value summary;
    summary["schema_version"]=1;
    summary["engine_version"]=string(engine_version);
    summary["coverage_complete"]=report.complete;
    summary["sitemaps"]=Json::UInt64(report.sitemaps.size());
    summary["http_checks"]=Json::UInt64(report.pages.size());
    summary["browser_checks"]=Json::UInt64(report.browsers.size());
    summary["findings"]=Json::UInt64(report.findings.size());
    return summary;
}
