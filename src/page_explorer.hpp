#pragma once

#include "page_inventory.hpp"
#include "text_ops.hpp"

#include <ostream>
#include <streambuf>
#include <unordered_map>

inline std::set<string> write_page_explorer(std::ostream& out, const Report& report,
                                            const string& origin, const string& nonce, bool show_browser) {
    auto rows = page_inventory::collect(report.pages, report.browsers, report.inventory, report.diagnostics, true);
    if (rows.empty() && !show_browser) return {};
    out << "<section id=pages-overview><h2>Pages</h2>";
    if (rows.empty()) return {};
    // Map keys are stable, so the graph shares canonical URL storage
    // with the inventory even before converting it to row indices.
    struct UrlLess {
        bool operator()(const string* left, const string* right) const { return *left < *right; }
    };
    std::map<const string*, std::vector<const string*>, UrlLess> links;
    struct Destination {
        std::string canonical;
        const std::string* key = nullptr;
    };
    // A site-wide navigation menu can repeat the same href on every page.
    // Normalize each commonly repeated href once; bound extra state for
    // reports with mostly unique URLs.
    std::unordered_map<std::string_view, Destination> normalized;
    constexpr size_t normalization_limit = 8192;
    const auto add = [&](const string& source, const Value& destination, std::vector<const string*>*& outgoing) {
        const char* begin;
        const char* end;
        if (source.empty() || !destination.getString(&begin, &end)) return;
        const std::string_view raw(begin, static_cast<size_t>(end - begin));
        auto normalize = [&] {
            auto target = parse_url(string(raw));
            return target && target->origin == origin ? std::move(target->absolute) : string();
        };
        auto found = normalized.find(raw);
        Destination one_use;
        if (found == normalized.end()) {
            if (normalized.size() < normalization_limit)
                found = normalized.emplace(raw, Destination{normalize()}).first;
            else one_use.canonical = normalize();
        }
        auto& next = found != normalized.end() ? found->second : one_use;
        if (next.key) {
            if (*next.key == source) return;
        } else {
            if (next.canonical.empty() || next.canonical == source) return;
            next.key = &rows.try_emplace(std::move(next.canonical)).first->first;
        }
        if (!outgoing) outgoing = &links[&rows.try_emplace(source).first->first];
        outgoing->push_back(next.key);
    };
    for (const auto& entry : report.diagnostics["crawl_edges"]) {
        if (!entry.isArray() || entry.empty() || !entry[0].isString()) continue;
        const auto source = entry[0].asString();
        std::vector<const string*>* outgoing = nullptr;
        for (Json::ArrayIndex i = 1; i < entry.size(); ++i) add(source, entry[i], outgoing);
    }
    const auto add_pages = [&](const Value& pages, const char* key) {
        for (const auto& page : pages) {
            const auto source = page["url"].asString();
            std::vector<const string*>* outgoing = nullptr;
            for (const auto& value : page[key]) add(source, value, outgoing);
        }
    };
    add_pages(report.pages, "outlinks");
    add_pages(report.browsers, "crawler_links");
    normalized.clear();
    // Both endpoints are in the same inventory. Encode each edge with an
    // integer row ID instead of repeating long URLs twice per edge.
    if (!links.empty()) {
        struct RowIndex { Json::ArrayIndex id; Value* row; };
        std::unordered_map<const string*, RowIndex> ids;
        ids.reserve(rows.size());
        std::vector<Value*> by_id;
        by_id.reserve(rows.size());
        for (auto& [url,row] : rows) {
            const auto next = static_cast<Json::ArrayIndex>(ids.size());
            ids.emplace(&url, RowIndex{next, &row});
            by_id.push_back(&row);
        }
        for (const auto& [source, destinations] : links) {
            const auto& from = ids.at(source);
            auto& outgoing = (*from.row)["outlinks"];
            // The input can contain duplicate edges across browser, crawl
            // and sitemap capture. Sort once using stable row IDs rather than
            // allocating a separate tree node and comparing paths on every edge.
            std::vector<Json::ArrayIndex> target_ids;
            target_ids.reserve(destinations.size());
            for (const auto* destination : destinations) target_ids.push_back(ids.at(destination).id);
            std::ranges::sort(target_ids);
            target_ids.erase(std::unique(target_ids.begin(), target_ids.end()), target_ids.end());
            for (const auto id : target_ids) {
                outgoing.append(id);
                (*by_id[id])["inlinks"].append(from.id);
            }
        }
        links.clear();
    }
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    writer["emitUTF8"] = true;
    writer["commentStyle"] = "None";
    // JSON in a data script is not HTML entity decoded. Escaping all raw
    // '<' prevents an input string ending the script or entering HTML's
    // script-comment state. Stream JSON directly to the report output.
    class ScriptData final : public std::streambuf {
        std::ostream& out;
        std::streamsize xsputn(const char* data, std::streamsize size) override {
            std::string_view pending(data, static_cast<size_t>(size));
            while (!pending.empty()) {
                const auto mark = pending.find('<');
                const auto prefix = mark == pending.npos ? pending.size() : mark;
                out.write(pending.data(), static_cast<std::streamsize>(prefix));
                if (mark == pending.npos) break;
                out << "\\u003c";
                pending.remove_prefix(mark + 1);
            }
            return size;
        }
        int_type overflow(int_type value) override {
            if (!traits_type::eq_int_type(value, traits_type::eof())) {
                const char ch = traits_type::to_char_type(value);
                xsputn(&ch, 1);
            }
            return traits_type::not_eof(value);
        }
    public:
        explicit ScriptData(std::ostream& target) : out(target) {}
    };
    out << R"HTML(<section id=site-explorer>
<h3>Site Explorer</h3>
<style>
#page-workspace{display:grid;grid-template-columns:minmax(0,1fr);gap:1rem}
#page-directory,#page-detail{min-width:0}
#page-workspace #page-detail{width:auto;max-height:none;overflow:visible;border:1px solid var(--line);border-radius:.7rem;padding:1rem;overflow-wrap:anywhere;align-self:start}
#page-heading{margin:.5rem 0;font-size:1.05rem}
#page-detail [data-page-view][aria-pressed=true]{color:var(--link);box-shadow:inset 0 -2px var(--link)}
#page-detail pre{white-space:pre-wrap;overflow:auto;max-height:18rem}
#page-detail dd{margin-inline-start:0;margin-block-end:.5rem}
#page-rows button[aria-current=true]{font-weight:700;color:var(--link);outline:1px solid var(--link)}
#page-workspace[data-inspecting] .page-compact-extra{display:none}
@media(min-width:57rem){
  #page-workspace[data-inspecting]{grid-template-columns:minmax(0,1fr) minmax(0,1fr)}
}
@media(max-width:56.999rem){
  #page-workspace[data-inspecting] #page-directory{display:none}
}
</style>
<div id=page-workspace><div id=page-directory><div class=page-controls>
<label>Search <input type=search id=page-query placeholder="URL, title or description"></label>
<label>Show <select id=page-filter><option value=all>All pages</option><option value=errors>HTTP and fetch errors</option>
<option value=changed>Changed fields</option><option value=rendered>Rendered text</option><option value=browser>Browser tested</option><option value=listed>In sitemap</option></select></label>
<label>Sort <select id=page-sort><option value=url>URL</option><option value=clicks>Organic clicks</option>
<option value=impressions>Impressions</option><option value=inlinks>Inlinks</option><option value=depth>Crawl depth</option></select></label>
<button type=button id=page-export><span class=page-download>Export filtered CSV</span><span class=page-copy>Copy filtered CSV</span></button>
</div>
<p role=status id=page-count></p><p id=page-export-status role=status hidden></p>
<textarea id=page-export-fallback aria-label="Filtered CSV" rows=6 readonly hidden></textarea>
<div class=table-scroll><table><thead><tr><th scope=col>Page</th><th scope=col>HTTP</th><th class=page-compact-extra scope=col>Noindex</th>
<th class=page-compact-extra scope=col>Sitemap</th><th class=page-compact-extra scope=col>Depth</th><th class=page-compact-extra scope=col>Inlinks</th><th class="page-secondary page-compact-extra" scope=col>Clicks</th>
<th class="page-secondary page-compact-extra" scope=col>Impressions</th></tr></thead><tbody id=page-rows></tbody></table></div>
<div class=page-controls><button type=button id=page-prev>Previous</button><button type=button id=page-next>Next</button></div></div>
<section id=page-detail hidden aria-labelledby=page-heading>
<button type=button id=page-close>Back to URL list</button>
<button type=button id=page-return-finding hidden>Return to finding</button><h3 id=page-heading tabindex=-1></h3>
<div role=group aria-label="Page detail view" class=page-controls>
<button type=button data-page-view=overview aria-pressed=true>Overview</button>
<button type=button data-page-view=links aria-pressed=false>Links</button>
<button type=button data-page-view=text aria-pressed=false>Text</button>
</div><dl id=page-fields></dl><div id=page-sections></div>
</section></div><script id=page-model type=application/json>[)HTML";
    std::set<string> urls;
    const auto& changes = report.baseline["page_changes"];
    ScriptData buffer(out);
    std::ostream json(&buffer);
    json.exceptions(std::ios::badbit | std::ios::failbit);
    const std::unique_ptr<Json::StreamWriter> stream(writer.newStreamWriter());
    // Keep the search/list model lightweight. Captured text and adjacency
    // are emitted in bounded chunks and are only parsed when their view opens.
    constexpr size_t detail_chunk = 16;
    std::map<size_t, Value> link_chunks, text_chunks;
    size_t index = 0;
    for (auto& [url,row] : rows) {
        if (index) json << ',';
        urls.insert(url);
        if (changes.isObject() && changes.isMember(url)) row["changes"] = changes[url];
        if (row.isMember("inlinks")) row["observed_inlinks"] = row["inlinks"].size();
        if (row.isMember("rendered_text")) row["has_rendered_text"] = true;
        const auto pack = [&](auto& chunks, std::initializer_list<const char*> keys) {
            Value data(Json::objectValue);
            for (const auto* key : keys) {
                Value field;
                if (row.removeMember(key, &field)) data[key] = std::move(field);
            }
            if (!data.empty()) {
                auto& chunk = chunks[index / detail_chunk];
                chunk[std::to_string(index % detail_chunk)] = std::move(data);
            }
        };
        pack(link_chunks, {"inlinks", "outlinks"});
        pack(text_chunks, {"source_text", "rendered_text"});
        Value item(Json::arrayValue);
        item.append(url);
        item.append(std::move(row));
        stream->write(item, &json);
        ++index;
    }
    out << "]</script>";
    const auto write_chunks = [&](const char* kind, const auto& chunks) {
        for (const auto& [id,data] : chunks) {
            out << "<script id=page-" << kind << '-' << id << " type=application/json>";
            stream->write(data, &json);
            out << "</script>";
        }
    };
    write_chunks("links", link_chunks);
    write_chunks("text", text_chunks);
    const auto& date = report.diagnostics["search_console"]["analytics"];
    if (date["start_date"].isString() && date["end_date"].isString())
        out << "<p>Search Console dates " << text_ops::escape_html(date["start_date"].asString()) << " to "
            << text_ops::escape_html(date["end_date"].asString()) << "</p>";
    out << R"HTML(</section><script nonce=")HTML" << nonce << R"HTML(">
(() => {
    const byId = id => document.getElementById(id);
    const model = byId('page-model');
    let pages, byUrl, indexByUrl;
    function loadPages() {
        if (pages) return;
        pages = JSON.parse(model.textContent);
        model.remove();
        byUrl = new Map(pages);
        indexByUrl = new Map(pages.map(([url],index)=>[url,index]));
        buildChangedFilters();
    }
    const chunkSize = )HTML" << detail_chunk << R"HTML(;
    const detailCache = {};
    function pageDetail(kind,url) {
        const index = indexByUrl.get(url);
        const id = Math.floor(index / chunkSize);
        let chunk = detailCache[kind];
        if (chunk?.id !== id) {
            const node = byId('page-'+kind+'-'+id);
            chunk = detailCache[kind] = {id,data:node ? JSON.parse(node.textContent) : {}};
        }
        return chunk.data[index % chunkSize] || {};
    }
    window.auditPageMatches=query=>{
        loadPages();
        const matches = [];
        for (const [url,row] of pages) {
            if (![url,row.title,row.rendered_title].some(value=>value?.toLowerCase().includes(query))) continue;
            matches.push(url);
            if (matches.length === 20) break;
        }
        return matches;
    };
    window.auditOpenPage=(url,trigger)=>open(url,trigger);
    const query = byId('page-query'), filter = byId('page-filter'), sort = byId('page-sort');
    const workspace = byId('page-workspace'), inspector = byId('page-detail'), title = byId('page-heading'), fields = byId('page-fields');
    const sections = byId('page-sections'), list = byId('page-rows'), count = byId('page-count');
    const prev = byId('page-prev'), next = byId('page-next');
    const exportButton = byId('page-export'), exportStatus = byId('page-export-status'), exportFallback = byId('page-export-fallback');
    function browserDetail(url) {
        const node = [...document.querySelectorAll('[data-browser-detail-url]')]
            .find(node => node.dataset.browserDetailUrl === url);
        return node?.querySelector('[id^="page-"]');
    }
    const inlinks = row => row.observed_inlinks ?? row.inlink_count;
    const size = 40;
    let offset = 0, selection = [], selectedUrl, opener, findingOpener;
    const returnFinding = byId('page-return-finding');
    returnFinding.addEventListener('click',()=>{
        if(!findingOpener) return;
        const origin = findingOpener;
        findingOpener = undefined;
        returnFinding.hidden = true;
        window.auditSwitchView?.('findings','#all-findings');
        if(origin.isConnected && !origin.closest('[hidden]')) origin.focus({preventScroll:true});
        else document.getElementById('search')?.focus({preventScroll:true});
    });
    const views = [...inspector.querySelectorAll('[data-page-view]')];
    const make = (tag, value) => {
        const node = document.createElement(tag);
        if (value !== undefined) node.textContent = value;
        return node;
    };
    const number = value => value == null ? '—' : value;
    const label = value => value == null ? '—' : Array.isArray(value) ? value.join(', ') || 'None' :
        typeof value === 'boolean' ? value ? 'Yes' : 'No' : value === '' ? 'Empty' : value;
    const names = {status:'HTTP',noindex:'Noindex directive',canonical:'Canonical',title:'Title',
        description:'Meta description',link_depth:'Crawl depth',rendered_title:'Rendered title',
        rendered_description:'Rendered description',rendered_canonical:'Rendered canonical',
        headings:'H1 count',inlink_count:'Crawl inlinks',outlink_count:'Crawl outlinks',word_count:'Rendered word count',main_content_fingerprint:'Main content'};
    function buildChangedFilters() {
        const changedFields = new Set();
        for (const [,row] of pages) if (row.changes)
            for (const key of Object.keys(row.changes)) changedFields.add(key);
        if (changedFields.size) {
            const group = make('optgroup');
            group.label = 'Changed field';
            for (const [key,name] of Object.entries(names)) {
                if (!changedFields.has(key)) continue;
                const option = make('option',name);
                option.value = 'changed:' + key;
                group.append(option);
            }
            filter.append(group);
        }
    }
    function field(name,value) {
        if (value == null) return;
        fields.append(make('dt',name),make('dd',label(value)));
    }
    function disclosure(name) {
        const detail = make('details');
        detail.append(make('summary',name));
        sections.append(detail);
        return detail;
    }
    function inspectButton(url, caption) {
        const button = make('button',caption || url);
        button.type = 'button';
        button.dataset.exploreUrl = url;
        return button;
    }
    function links(name, ids, limited = false) {
        if (!ids?.length && !limited) return;
        ids ||= [];
        const panel = disclosure(name + ' (' + (limited ? '≥' : '') + ids.length + ')');
        if (limited) panel.append(make('p','Partial link capture. Scan this page directly for another sample.'));
        panel.addEventListener('toggle', () => {
            if (!panel.open || panel.dataset.loaded) return;
            panel.dataset.loaded = 'true';
            let index = 0;
            const list = make('ul'), more = make('button','Show more');
            const batch = () => {
                for (const id of ids.slice(index, index + 100)) {
                    const url = pages[id][0];
                    const item = make('li');
                    item.append(inspectButton(url));
                    list.append(item);
                }
                index += 100;
                more.hidden = index >= ids.length;
                if (more.hidden && document.activeElement === more) panel.firstElementChild.focus();
            };
            more.type = 'button';
            more.addEventListener('click',batch);
            panel.append(list,more);
            batch();
        });
    }
    function crawlerText(row) {
        const panel = make('div');
        sections.append(panel);
        panel.append(make('p','Rendered samples are from local Chromium, not Google’s indexed copy.'));
        const input = make('input'), label = make('label','Check a phrase ');
        input.type = 'search';
        label.append(input);
        const result = make('ul');
        result.setAttribute('aria-live','polite');
        const samples = [
            ['Initial HTML text',row.source_text,row.source_text_limited],
            ['Rendered visible text',row.rendered_text?.body,row.rendered_text?.body_limited ?? row.rendered_text?.limited],
            ['Rendered ' + (row.rendered_text?.scope || 'main text'),row.rendered_text?.visible,row.rendered_text?.visible_limited ?? row.rendered_text?.limited],
            ['Rendered DOM text (includes hidden text)',row.rendered_text?.dom,row.rendered_text?.dom_limited ?? row.rendered_text?.limited]
        ];
        const normalize = value => value.normalize('NFKC').replace(/\s+/g,' ').trim().toLowerCase();
        input.addEventListener('input', () => {
            const phrase = normalize(input.value);
            result.replaceChildren();
            if (!phrase) return;
            for (const [name,value,limited] of samples) {
                const state = value == null ? 'Not captured' : normalize(value).includes(phrase) ?
                    'Found' : limited ? 'Not found in captured text' : 'Not found';
                result.append(make('li',name + ' — ' + state));
            }
        });
        panel.append(label,result);
        for (const [name,value,limited] of samples) {
            const sample = make('details'), summary = make('summary',name + (value == null ? ' · Not captured' : limited ? ' · Partial sample' : ''));
            sample.open = value != null && (name === 'Rendered visible text' || !row.rendered_text && name === 'Initial HTML text');
            const pre = value == null ? make('p','Not captured in this scan.') : make('pre',value || 'Captured, but empty.');
            sample.append(summary,pre);
            panel.append(sample);
        }
        if (!samples.some(([,value]) => value != null)) panel.append(make('p','No text captured. Scan this URL with browser checks enabled.'));
    }
)HTML";
    // Keep individual literals below the native MSVC size limit.
    out << R"HTML(    function renderView(view) {
        const url = selectedUrl, row = byUrl.get(url);
        if (!row) return;
        for (const button of views) button.setAttribute('aria-pressed',String(button.dataset.pageView === view));
        fields.replaceChildren();
        sections.replaceChildren();
        fields.hidden = view !== 'overview';
        if (view === 'text') { crawlerText({...row,...pageDetail('text',url)}); return; }
        if (view === 'links') {
            const detail = pageDetail('links',url);
            if (!detail.inlinks?.length && !detail.outlinks?.length && !row.links_limited)
                sections.append(make('p','No incoming or outgoing links observed in this scan.'));
            links('Inlinks',detail.inlinks);
            links('Outlinks',detail.outlinks,row.links_limited);
            return;
        }
        field('HTTP',row.status === 0 ? 'Fetch failed' : row.status ?? 'Not captured');
        field('Canonical',row.canonical ?? 'Not captured');
        field('Rendered canonical',row.rendered_canonical);
        field('Noindex directive',row.noindex ?? 'Not captured');
        field('In sitemap',row.sitemap ? 'Yes' : 'Not observed');
        if (row.title || row.rendered_title) field('Title',row.rendered_title ?? row.title);
        if (row.description || row.rendered_description) field('Meta description',row.rendered_description ?? row.description);
        if (window.auditHasPageFindings?.(url)) {
            const related = make('button','View related findings');
            related.type = 'button';
            related.addEventListener('click',()=>document.dispatchEvent(new CustomEvent('audit:page-findings',{detail:{url}})));
            sections.append(related);
        }
        if (row.final_url !== url) field('Final URL',row.final_url);
        field('Search Console index verdict',row.google_index);
        field('Crawl depth',row.link_depth);
        field('H1 count',row.headings);
        field('Rendered word count',row.word_count);
        field('Organic clicks',row.traffic?.clicks);
        field('Impressions',row.traffic?.impressions);
        if (row.traffic?.ctr != null) field('CTR',(row.traffic.ctr*100).toFixed(2) + '%');
        field('Average position',row.traffic?.position?.toFixed(1));
        if (row.redirects?.length) {
            const panel = disclosure('Redirect chain'), list = make('ol');
            row.redirects.forEach((hop,i) => list.append(make('li',[row.redirect_statuses?.[i],hop].filter(Boolean).join(' '))));
            panel.append(list);
        }
        if (row.changes) {
            const panel = disclosure('Changes'), list = make('dl');
            panel.open = true;
            for (const [key,change] of Object.entries(row.changes)) list.append(make('dt',names[key] || key),
                make('dd',change.changed ? 'Changed' : label(change.before) + ' → ' + label(change.after)));
            panel.append(list);
        }
        const browserAnchor = browserDetail(url);
        if (browserAnchor) {
            const detailLink = make('a','Open browser evidence');
            detailLink.href = '#' + browserAnchor.id;
            detailLink.addEventListener('click', () => {
                browserAnchor.tabIndex = -1;
                browserAnchor.focus({preventScroll:true});
            });
            sections.append(detailLink);
        }
    }
    function syncSelection() {
        for (const button of list.querySelectorAll('[data-explore-url]')) {
            if (button.dataset.exploreUrl === selectedUrl) button.setAttribute('aria-current','true');
            else button.removeAttribute('aria-current');
        }
    }
    function open(url, trigger) {
        if (!byUrl?.has(url)) {
            loadPages();
            if (!byUrl.has(url)) return;
        }
        mountDirectory();
        if (trigger?.matches('[data-inspect-finding]')) {
            findingOpener = trigger;
            returnFinding.hidden = false;
        }
        if (workspace.closest('[data-report-view]')?.hidden)
            window.auditSwitchView?.('pages','#site-explorer');
        if (trigger && !inspector.contains(trigger) && trigger !== findingOpener) opener = trigger;
        const view = trigger && inspector.contains(trigger)
            ? views.find(button=>button.getAttribute('aria-pressed') === 'true')?.dataset.pageView || 'overview'
            : 'overview';
        selectedUrl = url;
        title.textContent = url;
        inspector.hidden = false;
        workspace.dataset.inspecting = 'true';
        renderView(view);
        syncSelection();
        title.focus({preventScroll:true});
        title.scrollIntoView({block:'nearest'});
    }
    for (const button of views) button.addEventListener('click',()=>renderView(button.dataset.pageView));
    byId('page-close').addEventListener('click', () => {
        inspector.hidden = true;
        delete workspace.dataset.inspecting;
        selectedUrl = undefined;
        findingOpener = undefined;
        returnFinding.hidden = true;
        syncSelection();
        (opener?.isConnected && !opener.closest('[hidden]') ? opener : query).focus();
        opener = undefined;
    });
    inspector.addEventListener('keydown',event => {
        if (event.key === 'Escape' && !document.querySelector('dialog[open]')) {
            event.preventDefault();
            byId('page-close').click();
        }
    });
    document.addEventListener('click',event => {
        const button = event.target.closest('button[data-explore-url]');
        if (button) { open(button.dataset.exploreUrl,button); return; }
        const finding = event.target.closest('button[data-inspect-finding]');
        const link = finding?.previousElementSibling;
        if (link?.matches('a[href]')) open(link.getAttribute('href'),finding);
    });
    function update() {
        const term = query.value.toLowerCase().trim();
        const matches = row => {
            switch(filter.value) {
                case 'errors': return row.status === 0 || row.status >= 400;
                case 'changed': return Boolean(row.changes);
                case 'browser': return Boolean(row.browser_tested);
                case 'rendered': return Boolean(row.has_rendered_text);
                case 'listed': return row.sitemap === true;
                default: return !filter.value.startsWith('changed:') || Boolean(row.changes?.[filter.value.slice(8)]);
            }
        };
        selection = pages.filter(([url,row]) => matches(row) && (!term ||
            [url,row.title,row.description,row.rendered_title,row.rendered_description]
                .some(value => value?.toLowerCase().includes(term))));
        const metric = row => sort.value === 'depth' ? row.link_depth : sort.value === 'inlinks' ? inlinks(row) :
            row.traffic?.[sort.value];
        if (sort.value !== 'url') selection.sort((a,b) => sort.value === 'depth' ?
            (metric(a[1]) ?? Infinity) - (metric(b[1]) ?? Infinity) : (metric(b[1]) ?? -1) - (metric(a[1]) ?? -1));
        paint();
    }
    function paint() {
        const rows = document.createDocumentFragment();
        for (const [url,row] of selection.slice(offset,offset+size)) {
            const tr = make('tr'), cell = make('td');
            cell.append(inspectButton(url));
            tr.append(cell);
            const metrics = [row.status,row.noindex == null ? null : label(row.noindex),row.sitemap ? 'Yes' : null,
                row.link_depth,inlinks(row),row.traffic?.clicks,row.traffic?.impressions];
            metrics.forEach((value,i) => {
                const cell = make('td',number(value));
                if (value == null) cell.setAttribute('aria-label','Not observed');
                if (i >= 1) cell.classList.add('page-compact-extra');
                if (i >= 5) cell.classList.add('page-secondary');
                tr.append(cell);
            });
            rows.append(tr);
        }
        list.replaceChildren(rows);
        syncSelection();
        count.textContent = selection.length ? (offset+1) + '–' + Math.min(offset+size,selection.length) + ' of ' + selection.length + ' pages' : 'No matching pages';
        prev.disabled = offset === 0;
        next.disabled = offset+size >= selection.length;
        exportButton.disabled = selection.length === 0;
    }
    for (const control of [filter,sort]) control.addEventListener('change',() => { offset=0;update(); });
    let pending, queryDirty = false;
    query.addEventListener('input', () => {
        clearTimeout(pending);
        queryDirty = true;
        pending = setTimeout(() => { queryDirty=false;offset=0;update(); },120);
    });
    prev.addEventListener('click',() => { offset-=size;paint(); });
    next.addEventListener('click',() => { offset+=size;paint(); });
    exportButton.addEventListener('click',async () => {
        if (queryDirty) { clearTimeout(pending); queryDirty=false; offset=0; update(); }
        if (!selection.length) return;
        const csvField = value => {
            let text = value == null ? '' : String(value);
            if (/^\s*[=+@-]|^[\t\r\n]/.test(text)) text = "'" + text;
            return '"' + text.replaceAll('"','""') + '"';
        };
        const csv = [['URL','HTTP','Title','Description','Canonical','Noindex','Sitemap','Depth','Inlinks','Clicks','Impressions','CTR','Position','Changed fields']];
        for (const [url,row] of selection) csv.push([url,row.status,row.rendered_title??row.title,row.rendered_description??row.description,
            row.canonical?.join(' '),row.noindex,row.sitemap,row.link_depth,inlinks(row),row.traffic?.clicks,
            row.traffic?.impressions,row.traffic?.ctr,row.traffic?.position,
            Object.keys(row.changes || {}).map(key => names[key] || key).join(', ')]);
        const content = csv.map(row=>row.map(csvField).join(',')).join('\r\n');
        if (document.documentElement.dataset.embedded) {
            exportStatus.hidden = false;
            exportFallback.hidden = true;
            try {
                await navigator.clipboard.writeText(content);
                exportStatus.textContent = 'Filtered CSV copied';
            } catch {
                exportFallback.value = content;
                exportFallback.hidden = false;
                exportFallback.select();
                if (document.execCommand('copy')) {
                    exportFallback.hidden = true;
                    exportButton.focus();
                    exportStatus.textContent = 'Filtered CSV copied';
                } else exportStatus.textContent = 'Use your copy shortcut to copy the selected CSV';
            }
            return;
        }
        const link = make('a');
        link.download = 'site-explorer.csv';
        link.href = URL.createObjectURL(new Blob([content],{type:'text/csv;charset=utf-8'}));
        document.body.append(link);
        link.click();
        setTimeout(() => { URL.revokeObjectURL(link.href);link.remove(); },5000);
    });
    let painted = false;
    function mountDirectory() {
        if (painted) return;
        painted = true;
        loadPages();
        update();
    }
    window.addEventListener('beforeprint',mountDirectory);
    const pane = workspace.closest('[data-report-view]');
    if (pane) {
        const watcher = new MutationObserver(() => {
            if (!pane.hidden) {
                watcher.disconnect();
                mountDirectory();
            }
        });
        watcher.observe(pane,{attributes:true,attributeFilter:['hidden']});
        document.addEventListener('DOMContentLoaded',() => {
            if (!pane.hidden) {
                watcher.disconnect();
                mountDirectory();
            }
        }, {once:true});
    } else mountDirectory();
})();
</script>)HTML";
    return urls;
}
