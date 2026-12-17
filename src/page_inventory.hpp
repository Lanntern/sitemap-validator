#pragma once

#include "audit.hpp"

#include <algorithm>
#include <initializer_list>
#include <tuple>
#include <utility>

namespace page_inventory {

using Rows = std::map<string, Value>;

inline Rows collect(const Value& pages, const Value& browser_pages, const Value& inventory,
                    const Value& diagnostics, bool detail) {
    Rows rows;
    auto page_for = [&](const Value& url) -> Value* {
        if (!url.isString() || url.asString().empty()) return nullptr;
        return &rows[url.asString()];
    };
    for (const auto& item : inventory)
        if (auto* row = page_for(item["url"])) (*row)["sitemap"] = true;

    auto native = [&](const Value& input) {
        for (const auto& page : input) {
            auto* row = page_for(page["url"]);
            if (!row) continue;
            if (page["sitemap"].isString()) (*row)["sitemap"] = true;
            for (auto key : {"status", "link_depth", "final_url"})
                if (page.isMember(key)) (*row)[key] = page[key];
            const auto& indexing = page["indexing"];
            if (indexing["html_noindex"].isBool() || indexing["header_noindex"].isBool())
                (*row)["noindex"] = indexing["html_noindex"].asBool() || indexing["header_noindex"].asBool();
            if (indexing["canonicals"].isArray()) {
                std::set<string> canonicals;
                for (const auto& item : indexing["canonicals"])
                    if (item["target"].isString()) canonicals.insert(item["target"].asString());
                auto& canonical = (*row)["canonical"] = Value(Json::arrayValue);
                for (const auto& item : canonicals) canonical.append(item);
            }
            if (indexing["html_head_complete"].asBool()) {
                for (auto key : {"title", "description"})
                    if (indexing[key].isString()) (*row)[key] = indexing[key];
            }
            if (detail) {
                for (auto key : {"redirects", "redirect_statuses", "source_text", "source_text_limited", "links_limited"})
                    if (page.isMember(key)) (*row)[key] = page[key];
            }
        }
    };
    native(pages);
    native(diagnostics["crawl_pages"]);

    for (const auto& page : browser_pages) {
        if (!page["html"].asBool()) continue;
        auto* row = page_for(page["url"]);
        if (!row) continue;
        for (const auto& [key, field] : std::initializer_list<std::pair<const char*, const char*>>{
                {"rendered_title","title"},{"rendered_description","description_text"},{"headings","h1"},
                {"rendered_canonical","canonical"},{"main_content_fingerprint","main_content_fingerprint"}})
            if (page.isMember(field)) (*row)[key] = page[field];
        if (page["crawler_text"]["words"].isUInt()) (*row)["word_count"] = page["crawler_text"]["words"];
        if (detail) {
            (*row)["browser_tested"] = true;
            if (page["crawler_links_limited"].asBool()) (*row)["links_limited"] = true;
        }
        if (detail && page["crawler_text"]["visible"].isString()) (*row)["rendered_text"] = page["crawler_text"];
    }
    for (const auto& issue : diagnostics["search_console"]["inspections"])
        if (auto* row = page_for(issue["url"])) (*row)["google_index"] = issue["verdict"];

    if (diagnostics["discovery"]["crawl_complete"].asBool() &&
        !diagnostics["discovery"]["link_observations_partial"].asBool() && diagnostics["crawl_edges"].isArray()) {
        for (auto& [url,row] : rows)
            if (row["link_depth"].isUInt()) { row["inlink_count"] = 0u; row["outlink_count"] = 0u; }
        for (const auto& links : diagnostics["crawl_edges"]) {
            if (!links.isArray() || links.empty() || !links[0].isString()) continue;
            const auto source = rows.find(links[0].asString());
            if (source != rows.end()) source->second["outlink_count"] = links.size() - 1;
            for (Json::ArrayIndex i = 1; i < links.size(); ++i) {
                if (!links[i].isString()) continue;
                auto dest = rows.find(links[i].asString());
                if (dest != rows.end()) dest->second["inlink_count"] = dest->second["inlink_count"].asUInt() + 1;
            }
        }
    }

    if (detail) {
        const auto& analytics = diagnostics["search_analytics_pages"];
        for (auto& [url,row] : rows)
            if (analytics.isObject() && analytics.isMember(url)) row["traffic"] = analytics[url];
    }

    return rows;
}

inline void metadata_findings(Report& report) {
    const auto rows = collect(report.pages, report.browsers, report.inventory, report.diagnostics, false);
    std::set<std::pair<string,string>> existing;
    for (const auto& issue : report.findings) existing.emplace(issue.code,issue.url);
    for (const auto& [field, code, message] : std::initializer_list<std::tuple<const char*, const char*, const char*>>{
        {"title", "seo.duplicate_title", "Pages share a title."},
        {"description", "seo.duplicate_description", "Pages share a meta description."},
        {"main_content_fingerprint", "seo.duplicate_main_content", "Rendered pages share the same main text."}}) {
        std::map<string,std::vector<string>> groups;
        for (const auto& [url,row] : rows) {
            if (row["noindex"].asBool() || (row["status"].isIntegral() &&
                (row["status"].asInt() < 200 || row["status"].asInt() >= 300))) continue;
            if (row["final_url"].isString() && row["final_url"].asString() != url) continue;
            const auto& canonical = row["canonical"];
            if (canonical.size() == 1 && canonical[0].asString() != url) continue;
            const auto rendered = "rendered_" + string(field);
            const auto& value = row.isMember(rendered) ? row[rendered] : row[field];
            if (!value.isString()) continue;
            auto key = lower(trim(value.asString()));
            if (!key.empty() && key.size() <= 2048) groups[std::move(key)].push_back(url);
        }
        for (const auto& [key, urls] : groups) {
            if (urls.size() < 2) continue;
            for (const auto& url : urls) {
                if (existing.contains({code,url})) continue;
                Value evidence;
                evidence["pages"] = static_cast<Json::UInt64>(urls.size());
                if (string(field) != "main_content_fingerprint") evidence["shared_value"] = key;
                for (size_t i=0; i<std::min<size_t>(urls.size(), 12); ++i) evidence["examples"].append(urls[i]);
                report.add("info", code, url, message, {}, 0,
                    "Check canonical variants first. Give distinct indexable pages unique content and summaries.", evidence);
            }
        }
    }
}

inline Value changes(const Rows& current, const Value& previous) {
    const auto former = collect(previous["pages"], previous["browser_pages"], previous["sitemap_inventory"],
                                previous["diagnostics"], false);
    Value changes(Json::objectValue);
    for (const auto& [url,row] : current) {
        const auto old = former.find(url);
        if (old == former.end()) continue;
        for (auto key : {"status", "noindex", "canonical", "title", "description", "link_depth", "rendered_title",
                         "rendered_description", "rendered_canonical", "headings", "word_count", "inlink_count", "outlink_count", "main_content_fingerprint"}) {
            const auto& before = old->second[key];
            const auto& after = row[key];
            if (before.isNull() || after.isNull() || before == after) continue;
            auto& field = changes[url][key];
            if (string(key) == "main_content_fingerprint") {
                field["changed"] = true;
            } else {
                field["before"] = before;
                field["after"] = after;
            }
        }
    }
    return changes;
}
}
