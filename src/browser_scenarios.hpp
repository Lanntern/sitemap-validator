#pragma once

// Run in a dedicated JavaScript world. Fixtures can opt into interactive probes
// with data-site-audit attributes without requiring a test runner in the page.
namespace scenarios {
inline constexpr auto boot = R"JS((() => {
  if (globalThis.siteAudit) return;
  const state = globalThis.siteAudit = {phase: '', shifts: [], events: [], restored: false};
  addEventListener('pageshow', event => { state.restored = event.persisted; });
  const types = PerformanceObserver.supportedEntryTypes;
  const listen = (type, options, consume) => {
    if (!types.includes(type)) return;
    new PerformanceObserver(list => list.getEntries().forEach(consume)).observe({type, ...options});
  };
  state.selector = el => {
    if (!el || el.nodeType !== 1) return '';
    if (el.id) return '#' + CSS.escape(el.id).slice(0, 100);
    const parent = el.parentElement;
    const type = el.localName;
    return parent ? parent.localName + ' > ' + type + ':nth-child(' +
      ([...parent.children].indexOf(el) + 1) + ')' : type;
  };
  listen('layout-shift', {}, e => {
    if (state.phase !== 'scroll' || e.hadRecentInput || state.shifts.length >= 100) return;
    state.shifts.push({at_ms: e.startTime, value: e.value, step: state.scrollStep,
      elements: (e.sources || []).slice(0, 4).map(x => ({
        selector: state.selector(x.node), from_y: x.previousRect.y, to_y: x.currentRect.y
      }))});
  });
  listen('event', {durationThreshold: 16}, e => {
    if (!state.phase.startsWith('interaction:') || state.events.length >= 30 || !e.interactionId) return;
    state.events.push({action: state.phase.slice(12), event: e.name, duration_ms: e.duration,
      input_delay_ms: Math.max(0, e.processingStart - e.startTime),
      work_ms: Math.max(0, e.processingEnd - e.processingStart),
      presentation_delay_ms: Math.max(0, e.startTime + e.duration - e.processingEnd)});
  });
  state.wait = ms => new Promise(resolve => setTimeout(resolve, ms));
})())JS";

inline constexpr auto layout = R"JS((() => {
  const d = document, width = d.documentElement.clientWidth;
  const candidates = [...d.querySelectorAll('a[href],button,input,select,textarea,[role=button]')];
  const outside = [];
  for (const el of candidates.slice(0, 800)) {
    const rect = el.getBoundingClientRect(), style = getComputedStyle(el);
    if (!rect.width || !rect.height || style.visibility !== 'visible') continue;
    if (el.closest('[inert],[hidden]')) continue;
    let container = el.parentElement, scrollable = false;
    while (container && container !== d.body) {
      if (/^(auto|scroll)$/.test(getComputedStyle(container).overflowX) && container.scrollWidth > container.clientWidth) {
        scrollable = true; break;
      }
      container = container.parentElement;
    }
    if (!scrollable && (rect.left < -4 || rect.right > width + 4) && outside.length < 10)
      outside.push({selector: siteAudit.selector(el), left: Math.round(rect.left), right: Math.round(rect.right)});
  }
  return {viewport_width: width, document_width: d.documentElement.scrollWidth,
    clipped_controls: outside, controls_inspected: Math.min(candidates.length, 800),
    controls_capped: candidates.length > 800};
})())JS";

inline constexpr auto focus = R"JS((() => {
  let el = document.activeElement;
  while (el?.shadowRoot?.activeElement) el = el.shadowRoot.activeElement;
  if (!el || el === document.body || el === document.documentElement) return null;
  const r = el.getBoundingClientRect(), s = getComputedStyle(el);
  const x = Math.min(innerWidth - 1, Math.max(0, r.left + r.width / 2));
  const y = Math.min(innerHeight - 1, Math.max(0, r.top + r.height / 2));
  const hit = document.elementFromPoint(x, y);
  const shadow = el.getRootNode().host;
  const dialog = document.querySelector('dialog:modal,[aria-modal=true]:not([hidden])');
  return {selector: siteAudit.selector(el), covered: Boolean(r.width && r.height && hit &&
    hit !== el && !el.contains(hit) && (!shadow || hit !== shadow) && !hit.contains(el)),
    outside_modal: Boolean(dialog && dialog.getClientRects().length && !dialog.contains(shadow || el)),
    visible_cue: (s.outlineStyle !== 'none' && parseFloat(s.outlineWidth) > 0) || s.boxShadow !== 'none',
    skip_link: el.matches('a[href^="#"]') && (el.hasAttribute('data-site-audit-skip') ||
      (/^en(?:-|$)/i.test(document.documentElement.lang) && /\bskip\b/i.test(el.textContent)))};
})())JS";

inline constexpr auto index = R"JS((() => {
  const links = [...document.querySelectorAll('a[href],area[href]')];
  const ids = [...document.querySelectorAll('[id],a[name]')];
  const alternates = [...document.querySelectorAll('head link[rel~="alternate"][hreflang]')];
  const structured = [...document.querySelectorAll('script[type="application/ld+json" i]')];
  const invalid_json_ld = [];
  let checked = 0;
  let capped = links.length > 1500 || ids.length > 3000 || alternates.length > 100 || structured.length > 100;
  for (const [i, node] of structured.slice(0, 100).entries()) {
    if (node.textContent.length > 500000) { capped = true; continue; }
    checked++;
    try {
      const value = JSON.parse(node.textContent);
      if (!value || typeof value !== 'object' || (Array.isArray(value) &&
          (!value.length || value.some(x => !x || typeof x !== 'object' || Array.isArray(x)))))
        invalid_json_ld.push({block: i + 1, reason: 'Expected a JSON object or a nonempty array of objects.'});
    } catch { invalid_json_ld.push({block: i + 1, reason: 'Invalid JSON syntax.'}); }
  }
  const bounded = (input, length) => {
    if (input.length <= length) return input;
    capped = true;
    return '';
  };
  return {
    links: [...new Set(links.slice(0, 1500).map(x => bounded(x.href, 4096)).filter(x => /^https?:/.test(x)))],
    anchors: [...new Set(ids.slice(0, 3000).map(x => bounded(x.id || x.name || '', 512)).filter(Boolean))],
    alternates: alternates.slice(0, 100).map(x => ({language: bounded(x.hreflang, 100), url: bounded(x.href, 4096)})),
    structured_blocks: checked, invalid_json_ld, capped};
})())JS";

inline constexpr auto preload = R"JS((() => {
  const entries = performance.getEntriesByType('resource').slice(0, 3000);
  const byURL = new Map();
  for (const entry of entries) {
    if (!byURL.has(entry.name)) byURL.set(entry.name, []);
    byURL.get(entry.name).push(entry);
  }
  return [...document.querySelectorAll('link[rel~=preload][href]')].slice(0, 60).map(link => {
    const rows = byURL.get(link.href) || [];
    return {url: link.href, kind: link.as, transfers: rows.filter(row => row.transferSize > 0).length,
      distinct_consumer_observed: rows.some(row => row.initiatorType !== 'link')};
  });
})())JS";

inline constexpr auto history_state = R"JS((() => {
  const keys = [...document.querySelectorAll('input:not([type=password]):not([type=hidden]),select')].slice(0, 100);
  return {url: location.href, x: scrollX, y: scrollY, focus: siteAudit.selector(document.activeElement),
    controls: keys.map(x => x.type === 'checkbox' || x.type === 'radio' ? x.checked : x.value),
    restored: siteAudit.restored};
})())JS";

inline constexpr auto safe_actions = R"JS((() => {
  const rows = [];
  const visible = el => el.getClientRects().length && !el.closest('[disabled],[inert],[hidden]');
  for (const el of document.querySelectorAll('details > summary,[data-site-audit-menu],input[data-site-audit-search],[data-site-audit-filter]')) {
    if (rows.length >= 6 || !visible(el) || el.closest('a[href]')) continue;
    if (el.matches('button') && el.form && el.type !== 'button') continue;
    if (el.matches('input') && !['text', 'search'].includes(el.type)) continue;
    const action = el.matches('summary,[data-site-audit-menu]') ? 'menu' :
      el.matches('input[data-site-audit-search]') ? 'search' : 'filter';
    if (!rows.some(row => row.action === action)) rows.push({action, element: el});
  }
  siteAudit.actions = rows;
  return rows.map(({action, element}) => ({action, selector: siteAudit.selector(element)}));
})())JS";
}
