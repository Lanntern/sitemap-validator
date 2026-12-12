#pragma once

// Inspect browser-parsed CSS, preserving rule contexts and explicitly reporting
// sheets the browser does not permit the audit to inspect.
inline constexpr auto frontend_inspection = R"JS((() => {
  const d = document;
  const counts = { rules: 0, declarations: 0, variables: 0, important: 0, inline_styles: 0,
    sheets: 0, skipped_external: 0, inaccessible: 0, max_nesting: 0, capped: false };
  const duplicate = [], override = [], longSelectors = [];
  const tokens = new Map(), computed = new Map();
  const visited = new Set();
  const watched = new Set(['font-size', 'font-family', 'font-weight', 'line-height', 'color', 'background-color',
    'border-radius', 'gap', 'row-gap', 'column-gap', 'padding', 'margin', 'box-shadow']);
  const safe = (value, limit=200) => value.slice(0, limit);
  function collect(property, value, item) {
    if (!watched.has(property) || value.includes('var(') || value.includes('url(') ||
        /^(inherit|initial|unset|revert|revert-layer|normal|auto|none|0|currentcolor|transparent)$/i.test(value)) return;
    if (!tokens.has(property)) tokens.set(property, new Map());
    const set = tokens.get(property);
    if (!set.has(value) && set.size < 256) set.set(value, {value:safe(value,100), declarations:0, examples:[]});
    const row = set.get(value);
    if (!row) return;
    ++row.declarations;
    if (row.examples.length < 2) row.examples.push(item);
  }
  function rules(sheet, address, treeDepth) {
    if (visited.has(sheet)) return;
    if (sheet.href && new URL(sheet.href, location.href).origin !== location.origin) {
      counts.skipped_external++; visited.add(sheet); return;
    }
    let entries;
    try { entries = sheet.cssRules; }
    catch { counts.inaccessible++; return; }
    visited.add(sheet);
    counts.sheets++;
    walk(entries, address, '', treeDepth);
  }
  function walk(entries, address, context, depth) {
    if (depth > 20) { counts.capped = true; return; }
    counts.max_nesting = Math.max(counts.max_nesting, depth);
    const seen = new Map();
    for (const rule of entries) {
      if (++counts.rules >= 14000 || counts.declarations >= 75000) { counts.capped = true; return; }
      if (rule.selectorText && rule.style) {
        const selector = rule.selectorText;
        const item = {url:address, selector:safe(selector), context:safe(context)};
        const exact = [];
        for (const name of rule.style) {
          if (++counts.declarations >= 75000) { counts.capped = true; break; }
          const value = rule.style.getPropertyValue(name).trim();
          const priority = rule.style.getPropertyPriority(name);
          exact.push([name, value, priority]);
          if (name.startsWith('--')) counts.variables++;
          if (priority === 'important') counts.important++;
          collect(name, value, item);
        }
        // Only consecutive rules with identical declarations in a single group
        // are definite duplicates. Other repeated selectors may be intentional.
        const effective = JSON.stringify(exact);
        const prior = seen.get(selector);
        if (prior === effective && duplicate.length < 16) duplicate.push(item);
        else if (prior !== undefined && override.length < 16) override.push(item);
        if (selector.length > 260 && longSelectors.length < 12) longSelectors.push(item);
        seen.clear();
        seen.set(selector,effective);
      } else {
        seen.clear();
      }
      if (rule.styleSheet) rules(rule.styleSheet, rule.href || address, depth + 1);
      else if (rule.cssRules?.length) {
        const label = rule.conditionText || rule.name || rule.selectorText || rule.constructor.name;
        walk(rule.cssRules, address, context ? context + ' / ' + safe(label,100) : safe(label,100), depth+1);
      }
    }
  }
  for (const sheet of [...d.styleSheets, ...(d.adoptedStyleSheets || [])].slice(0,80))
    rules(sheet, sheet.href || location.href, 0);
  if (d.styleSheets.length > 80) counts.capped = true;
  const available = d.body || d.documentElement;
  const walker = d.createTreeWalker(available, NodeFilter.SHOW_ELEMENT);
  let sample = 0, documentNodes = 1, depth = 1, maximumDepth = 1, widest = 0;
  let element = available;
  const roots = [];
  const duplicateIds = [], ids = new Set();
  while (element && documentNodes <= 12000) {
    if (element.id && ids.has(element.id) && duplicateIds.length < 12)
      duplicateIds.push('#' + safe(CSS.escape(element.id)));
    if (element.id) ids.add(element.id);
    if (element.localName === 'iframe') roots.push(element);
    if (element.hasAttribute('style')) counts.inline_styles++;
    widest = Math.max(widest, element.childElementCount);
    maximumDepth = Math.max(maximumDepth, depth);
    if (sample < 250 && Array.from(element.childNodes).slice(0,8).some(node => node.nodeType === 3 && node.textContent.trim())) {
      const style = getComputedStyle(element);
      if (style.display !== 'none' && style.visibility === 'visible' && element.getClientRects().length) {
        sample++;
        const size = style.fontSize;
        if (!computed.has(size)) computed.set(size,{value:size, elements:0, examples:[]});
        const item = computed.get(size);
        item.elements++;
        if (item.examples.length < 3) item.examples.push(siteAudit.selector(element));
      }
    }
    ++documentNodes;
    if (walker.firstChild()) { depth++; element = walker.currentNode; continue; }
    while (!walker.nextSibling() && walker.parentNode()) depth--;
    element = walker.currentNode === available ? null : walker.currentNode;
  }
  const scales = Object.fromEntries([...tokens].map(([key, set]) => [key, {
    distinct: set.size, values: [...set.values()].sort((a,b) => b.declarations-a.declarations).slice(0,16)
  }]));
  const transfer = {};
  for (const row of performance.getEntriesByType('resource').slice(0, 4000)) {
    const key = row.initiatorType;
    if (!transfer[key]) transfer[key] = {requests:0, measured_bytes:0, zero_or_unavailable:0};
    transfer[key].requests++;
    transfer[key].measured_bytes += row.transferSize;
    if (!row.transferSize) transfer[key].zero_or_unavailable++;
  }
  return {counts, scales, duplicate, repeated_adjacent_selectors:override, long_selectors:longSelectors,
    typography:{sampled:sample,distinct_sizes:computed.size,sizes:[...computed.values()].sort((a,b)=>parseFloat(a.value)-parseFloat(b.value)).slice(0,24)},
    dom:{observed_elements:documentNodes - 1, maximum_depth:maximumDepth, widest_element:widest,
      capped:Boolean(element), repeated_ids:duplicateIds, iframes:roots.length}, transfers:transfer};
})())JS";
