#pragma once
#include <string_view>
#include <utility>

namespace scan_progress {
inline std::string_view title(std::string_view stage) {
    constexpr std::pair<std::string_view,std::string_view> stages[]{
        {"preparing","Preparing scan"},
        {"source","Reading source history"},
        {"robots","Checking robots.txt"},
        {"llms","Checking llms.txt"},
        {"llms-links","Checking llms.txt links"},
        {"discovery","Finding sitemaps"},
        {"sitemaps","Reading sitemaps"},
        {"alternates","Checking alternate URLs"},
        {"page-policy","Reading page crawl rules"},
        {"pages","Checking pages"},
        {"browser-start","Starting browser"},
        {"experiment","Testing optimizations"},
        {"quality","Measuring page quality"},
        {"accessibility","Running axe accessibility rules"},
        {"retired","Checking previous build assets"},
        {"journeys","Testing marked staging controls"},
        {"experience","Checking images, controls and text spacing"},
        {"controls","Timing interactions"},
        {"slow-controls","Timing interactions on a slow device"},
        {"review","Checking rendered content"},
        {"warm-timings","Measuring warm visits"},
        {"fallbacks","Testing API failures"},
        {"scroll","Checking layout while scrolling"},
        {"keyboard","Checking keyboard focus"},
        {"interactions","Testing page controls"},
        {"layout","Checking themes and narrow layouts"},
        {"pagespeed","Running Google PageSpeed"},
        {"app-offline","Checking offline app launch"},
        {"site-setup","Checking icons, sharing and app setup"},
        {"frontend","Checking CSS and design tokens"},
        {"coverage","Checking script and stylesheet use"},
        {"navigation","Testing back navigation"},
        {"repeats","Repeating cold browser measurements"},
        {"warm-cache","Checking repeat-visit caching"},
        {"cross-browser","Checking the additional browser"},
        {"site-graph","Checking internal links and indexing signals"},
        {"browser","Checking browser console"},
        {"delivery","Checking delivery variants"},
        {"reachability","Checking internal links"},
        {"migration","Checking migration and redirects"},
        {"evidence","Checking search and crawler evidence"},
        {"media","Checking sitemap media"},
        {"writing","Writing report"},
        {"saving","Saving scan to history"},
    };
    for (const auto& [key, label]:stages) if (key==stage) return label;
    return "Scanning";
}
}
