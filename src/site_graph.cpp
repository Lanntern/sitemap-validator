#include "audit.hpp"

#include <algorithm>
#include <charconv>

namespace {
string decoded_anchor(std::string_view value) {
    string result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            unsigned byte = 0;
            const auto digits = value.substr(i + 1, 2);
            const auto converted = std::from_chars(digits.data(), digits.data() + digits.size(), byte, 16);
            if (converted.ec == std::errc{} && converted.ptr == digits.data() + digits.size()) {
                result += static_cast<char>(byte);
                i += 2;
                continue;
            }
        }
        result += value[i];
    }
    return result;
}

string string_field(const Value& object, const char* name) {
    return object[name].isString() ? object[name].asString() : string{};
}
}

void audit_site_graph(const Options& options, const std::set<string>& origins, Report& report) {
    options.step("site-graph");
    std::map<string, const Value*> rendered, native;
    std::set<string> listed, incoming;
    for (const auto& page : report.pages) native.emplace(string_field(page, "url"), &page);
    for (const auto& page : report.inventory) listed.insert(string_field(page, "url"));
    for (const auto& page : report.browsers)
        if (page["deep"]["index"].isObject()) rendered.emplace(string_field(page, "url"), &page);

    struct Link { string source, destination, anchor; };
    std::vector<Link> links;
    std::map<string, string> canonical;
    std::set<string> pending;
    auto& summary = report.diagnostics["site_graph"];
    summary["rendered_pages"] = static_cast<Json::UInt>(rendered.size());
    summary["anchors_checked"] = 0;
    summary["anchors_unverified"] = 0;
    summary["targets_unverified"] = 0;
    summary["heads_capped"] = 0;
    auto collect = [&](const string& source, const string& raw) {
        auto parsed = parse_url(raw);
        if (!parsed || !origins.contains(parsed->origin)) return;
        const auto fragment = raw.find('#');
        auto anchor = fragment != string::npos ? decoded_anchor(std::string_view(raw).substr(fragment + 1)) : string{};
        if (anchor.find(":~:") != string::npos || lower(anchor) == "top") anchor.clear();
        if (source != parsed->absolute) incoming.insert(parsed->absolute);
        if (!native.contains(parsed->absolute) && !rendered.contains(parsed->absolute))
            pending.insert(parsed->absolute);
        links.push_back({source, parsed->absolute, std::move(anchor)});
    };

    for (const auto& [source, row] : native) {
        std::set<string> targets;
        for (const auto& value : (*row)["indexing"]["canonicals"]) {
            auto address = string_field(value, "target");
            if (!address.empty()) targets.insert(std::move(address));
        }
        if (targets.size() == 1) canonical[source] = *targets.begin();
    }
    for (const auto& [source, row] : rendered) {
        const auto& index = (*row)["deep"]["index"];
        if (index["capped"].asBool()) summary["heads_capped"] = summary["heads_capped"].asUInt() + 1;
        for (const auto& address : index["links"]) collect(source, address.asString());
        if (native.contains(source)) {
            const auto& indexing = (*native.at(source))["indexing"];
            const auto& signals = (*row)["canonical"];
            if (canonical.contains(source) && signals.size() == 1 && canonical.at(source) != signals[0].asString()) {
                Value evidence;
                evidence["initial_canonical"] = canonical.at(source);
                evidence["rendered_canonical"] = signals[0];
                report.add("warning", "seo.rendered_canonical_conflict", source,
                           "The canonical target changes after JavaScript runs.", {}, 0,
                           "Emit the intended canonical URL in the initial response and preserve it when rendering.", evidence);
            }
            if (indexing["html_noindex"].isBool() && indexing["html_head_complete"].asBool()) {
                const bool rendered_exclusion = std::ranges::any_of((*row)["robots"], [](const auto& raw) {
                    auto directives = lower(raw.asString()) + ",";
                    size_t start = 0;
                    while (start < directives.size()) {
                        const auto end = directives.find(',', start);
                        const auto value = trim(std::string_view(directives).substr(start, end - start));
                        if (value == "noindex" || value == "none") return true;
                        start = end + 1;
                    }
                    return false;
                });
                if (rendered_exclusion != indexing["html_noindex"].asBool())
                    report.add("warning", "seo.rendered_indexability_conflict", source,
                               "JavaScript changes the page’s robots meta indexing policy.", {}, 0,
                               "Set the intended indexing policy in the initial HTML.");
            }
        }
        const auto& alternates = index["alternates"];
        for (const auto& alternate : alternates) {
            const auto destination = string_field(alternate, "url");
            const auto match = rendered.find(destination);
            if (destination == source || match == rendered.end()) continue;
            const auto& destination_index = (*match->second)["deep"]["index"];
            if (destination_index["capped"].asBool()) continue;
            if (std::ranges::none_of(destination_index["alternates"], [&](const auto& backlink) {
                return string_field(backlink, "url") == source;
            })) {
                Value evidence;
                evidence["alternate_url"] = destination;
                evidence["hreflang"] = string_field(alternate, "language");
                report.add("warning", "seo.hreflang_no_rendered_return", source,
                           "The rendered language alternate lacks a return declaration.", {}, 0,
                           "Add the reciprocal hreflang link to the alternate page.", evidence);
            }
        }
    }

    std::vector<Url> targets;
    const auto budget = std::min(options.max_pages, 150u);
    for (const auto& address : pending) {
        if (targets.size() == budget) break;
        targets.push_back(*parse_url(address));
    }
    auto responses = fetch_batch(targets, origins, options.timeout, 8 * 1024, options.jobs, false, {},
        [&](size_t completed) { options.step("site-graph", {}, completed, targets.size()); });
    std::map<string, long> statuses;
    for (const auto& [address, row] : native) statuses[address] = (*row)["status"].asInt();
    for (size_t i = 0; i < targets.size(); ++i) statuses[targets[i].absolute] = responses[i].status;
    std::map<string, unsigned> hops;
    for (const auto& [address, row] : native) hops[address] = (*row)["redirects"].size();
    for (size_t i = 0; i < targets.size(); ++i) hops[targets[i].absolute] = responses[i].redirects.size();
    for (const auto& [source, destination] : canonical) {
        if (source == destination) continue;
        const auto next = canonical.find(destination);
        const auto checked = native.find(destination);
        if ((next != canonical.end() && next->second != destination) ||
            (checked != native.end() && !(*checked->second)["redirects"].empty())) {
            Value evidence;
            evidence["destination"] = destination;
            if (next != canonical.end()) evidence["next_canonical"] = next->second;
            if (checked != native.end()) evidence["final_url"] = (*checked->second)["final_url"];
            report.add("warning", "seo.canonical_chain", source, "The canonical destination redirects or declares another canonical.",
                       {}, 0, "Point directly to the final, indexable canonical URL.", evidence);
        }
    }
    std::map<string, std::set<string>> anchors;
    for (const auto& [address, page] : rendered)
        for (const auto& anchor : (*page)["deep"]["index"]["anchors"]) anchors[address].insert(anchor.asString());
    std::set<std::tuple<string, string, string>> emitted;
    unsigned missing = 0;
    for (const auto& link : links) {
        Value evidence;
        evidence["destination"] = link.destination;
        if (hops[link.destination] > 1 && emitted.emplace(link.source,link.destination,"#redirect").second) {
            evidence["redirects"]=hops[link.destination];
            report.add("warning","seo.link_redirect_chain",link.source,"An internal link follows multiple redirects.",{},0,
                       "Update the link to point directly to the final canonical URL.",evidence);
        }
        const auto status = statuses.find(link.destination);
        if (status != statuses.end() && (status->second == 404 || status->second == 410)) {
            evidence["status"] = static_cast<int>(status->second);
            if (emitted.emplace(link.source, link.destination, "").second)
                report.add("error", "seo.broken_internal_link", link.source, "An internal link leads to a missing page.",
                           {}, 0, "Correct the link on this page or restore the destination.", evidence);
        } else if (status != statuses.end() && status->second >= 200 && status->second < 300) {
            // HTTP success is sufficient for the destination check. Test anchors below.
        } else if (!rendered.contains(link.destination)) {
            ++missing;
        }
        if (link.anchor.empty()) continue;
        const auto destination = rendered.find(link.destination);
        if (destination == rendered.end() || (*destination->second)["deep"]["index"]["capped"].asBool()) {
            summary["anchors_unverified"] = summary["anchors_unverified"].asUInt() + 1;
            continue;
        }
        summary["anchors_checked"] = summary["anchors_checked"].asUInt() + 1;
        if (anchors[link.destination].contains(link.anchor) ||
            !emitted.emplace(link.source, link.destination, link.anchor).second) continue;
        evidence["anchor"] = link.anchor;
        report.add("warning", "seo.broken_anchor", link.source, "A link’s fragment target was missing in the rendered page.",
                   {}, 0, "Correct the fragment or give the destination element a matching ID.", evidence);
    }
    summary["targets_unverified"] = missing;
    summary["links_discovered"] = static_cast<Json::UInt64>(links.size());
    summary["new_targets_checked"] = static_cast<Json::UInt>(targets.size());
    summary["new_targets_budget"] = budget;
    summary["listed_without_sampled_inbound_links"] = static_cast<Json::UInt>(
        std::ranges::count_if(listed, [&](const auto& address) { return !incoming.contains(address); }));
}
