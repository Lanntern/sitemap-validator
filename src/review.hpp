#pragma once
namespace review {
inline constexpr auto prepare = R"JS((async()=>{
  const visible = el => el.getClientRects().length && getComputedStyle(el).visibility === 'visible';
  const overlays = [];
  const dialog = 'dialog[open],[role=dialog],[aria-modal=true],[role=alertdialog]';
  const seen = new Set();
  for (const el of [...document.querySelectorAll(dialog+', [role=banner], [id], [class]')].slice(0,6000)) {
    if (el === document.body || el === document.documentElement || !visible(el)) continue;
    const rect = el.getBoundingClientRect(), s = getComputedStyle(el);
    const fixed = s.position === 'fixed' || s.position === 'sticky';
    const name = (el.id+' '+el.getAttribute('class')+' '+el.getAttribute('aria-label')).slice(0,500);
    const notice = /cookie|consent|first[-_ ]?visit|welcome[-_ ]?(modal|notice)|privacy[-_ ]?banner/i.test(name);
    const backdrop = fixed && rect.width >= innerWidth*.9 && rect.height >= innerHeight*.9 &&
      (/backdrop|scrim|overlay/i.test(name) || el.querySelector(dialog)) && !el.querySelector('main');
    if (!el.matches(dialog) && !backdrop && !(fixed && notice)) continue;
    if (el.closest('main') === el || el.querySelector('main')) continue;
    seen.add(el);
    if (seen.size >= 24) break;
  }
  for (const el of seen) {
    const row = {kind:el.matches(dialog)?'Dialog':'Banner or backdrop', element:(el.id || el.tagName).slice(0,100)};
    if (el.matches('dialog[open]')) el.close();
    el.style.setProperty('display','none','important');
    row.action = visible(el) ? 'Still visible' : 'Hidden locally';
    overlays.push(row);
  }
  await new Promise(r=>requestAnimationFrame(()=>requestAnimationFrame(r)));
  return {viewport:innerWidth+' × '+innerHeight, pixel_ratio:devicePixelRatio,
    scheme:matchMedia('(prefers-color-scheme: dark)').matches?'Dark':'Light',
    overlays, overlay_count:overlays.length};
})())JS";

inline constexpr auto inspect = R"JS((()=>{
  const result = {small_targets:[], hover_only:[], expired:[], reader_gaps:[], duplicate_ids:[], fonts:[], effects:[]};
  const visible = el => el.getClientRects().length && !el.closest('[hidden],[inert],[aria-hidden=true]') &&
    getComputedStyle(el).visibility === 'visible';
  const selector = siteAudit.selector;
  const record=(key,data)=>{
    const rows = result[key] ??= [];
    if(rows.length<12) rows.push(data);
  };
  const root=document.documentElement;
  const lang=root.lang.trim();
  if(lang) {
    try { Intl.getCanonicalLocales(lang); }
    catch { result.language_tag=lang.slice(0,40); }
  }
  if(root.hasAttribute('dir') && !root.dir) result.direction='Invalid dir attribute';
  else if(/^(ar|he|fa|ur|ps|yi)(-|$)/i.test(lang) && getComputedStyle(root).direction!=='rtl')
    result.direction='Right-to-left language with left-to-right document direction';
  for(const el of [...document.querySelectorAll('input,textarea,select')].slice(0,300)) {
    if(!visible(el)||el.disabled||el.readOnly||['button','submit','hidden','reset','image'].includes(el.type)) continue;
    const field=selector(el);
    if(!el.labels?.length && !el.getAttribute('aria-label')?.trim() &&
       !el.getAttribute('aria-labelledby')?.split(/\s+/).some(id=>document.getElementById(id)?.textContent.trim()) &&
       !el.title.trim()) record('unlabelled',field);
    const purpose=el.autocomplete?.split(' ').at(-1);
    if(['email','tel','password'].includes(el.type) && !purpose && el.form)
      record('autofill',{selector:field,type:el.type});
    if(el.type==='text' && !el.inputMode && ['email','tel'].includes(purpose)) record('keyboard_hint',{selector:field,purpose});
    if(el.getAttribute('aria-invalid')==='true' && !['aria-describedby','aria-errormessage'].some(attr=>
       el.getAttribute(attr)?.split(/\s+/).some(id=>document.getElementById(id)?.textContent.trim())))
      record('error_link',field);
    if(/\b(?:return\s+false|preventDefault\s*\()/.test(el.getAttribute('onpaste')||'')) record('paste',field);
  }
  for(const el of [...document.querySelectorAll('[tabindex]')].slice(0,500))
    if(el.tabIndex>0 && visible(el)) record('focus_order',{selector:selector(el),tabindex:el.tabIndex});
  for(const script of [...document.querySelectorAll('script[type="application/ld+json"]')].slice(0,20)) {
    if(script.textContent.length>262144) continue;
    let data;
    try { data=JSON.parse(script.textContent); } catch { continue; } // Syntax is checked separately.
    for(const node of (Array.isArray(data)?data:Array.isArray(data?.['@graph'])?data['@graph']:[data]).slice(0,100)) {
      if(!node || typeof node!=='object' || Object.keys(node).length<2) continue;
      const type=node['@type'];
      const missing=[];
      if(type==='Product'){
        if(!node.name) missing.push('name');
        if(!node.offers&&!node.review&&!node.aggregateRating) missing.push('offers, review or aggregateRating');
      }
      if(type==='BreadcrumbList' && Array.isArray(node.itemListElement) && node.itemListElement.length<2)
        missing.push('at least two breadcrumb items');
      if(missing.length) record('rich_fields',{type,missing});
    }
  }
  const connected=new Set();
  for(const link of document.querySelectorAll('link[rel~=preconnect][href]')) {
    try { connected.add(new URL(link.href,location.href).origin); } catch {}
  }
  for(const el of [...document.images].slice(0,500)) {
    if(!el.currentSrc || el.currentSrc!==globalThis.__siteAuditVitals?.lcp_url) continue;
    if(el.fetchPriority==='low') result.low_priority_lcp=selector(el);
    const origin=new URL(el.currentSrc).origin;
    const entry=performance.getEntriesByName(el.currentSrc,'resource')[0];
    if(origin!==location.origin && origin!=='null' && !connected.has(origin) && entry?.connectEnd-entry?.connectStart>100)
      result.lcp_connection={origin,connection_ms:Math.round(entry.connectEnd-entry.connectStart)};
  }
  const ids = new Set();
  for (const el of [...document.querySelectorAll('[id]')].slice(0,10000)) {
    if (ids.has(el.id) && result.duplicate_ids.length<20) result.duplicate_ids.push(el.id.slice(0,120));
    ids.add(el.id);
  }
  for (const el of [...document.querySelectorAll('button,a[href],input,select,summary,[role=button],[role=tab],[onmouseover],[onmouseenter]')].slice(0,800)) {
    if (!visible(el) || el.disabled) continue;
    const s = getComputedStyle(el), r = el.getBoundingClientRect();
    if (s.display!=='inline' && (r.width < 44 || r.height < 44) && result.small_targets.length<20)
      result.small_targets.push({selector:selector(el),size:Math.round(r.width)+' × '+Math.round(r.height)});
    if ((el.onmouseover || el.onmouseenter) && el.tabIndex < 0 && !el.onclick && result.hover_only.length<12)
      result.hover_only.push(selector(el));
  }
  for (const el of [...document.querySelectorAll('p,li,h1,h2,h3,time,[data-expires],[data-countdown]')].slice(0,800)) {
    if (!visible(el)) continue;
    const text = el.innerText.trim().slice(0,500);
    const date = el.dataset.expires || el.dataset.countdown ||
      text.match(/\b(?:expires?|ends?|valid until|deadline)\s*(?:on|:)?\s*(\d{4}-\d\d-\d\d)/i)?.[1];
    if (date && /^\d{4}-\d\d-\d\d(?:T|$)/.test(date) &&
        Date.parse(date)+(date.length===10 ? 86400000 : 0)<Date.now() && result.expired.length<10)
      result.expired.push({selector:selector(el),date:date.slice(0,40),text:text.slice(0,180)});
    if (result.reader_gaps.length>=12 || !el.querySelector('[role=button],button,[aria-hidden=true]')) continue;
    const copy = el.cloneNode(true);
    for (const child of copy.querySelectorAll('[role=button],button,[aria-hidden=true]')) {
      const word = child.textContent.trim();
      if (word && /\p{L}/u.test(word) && text.includes(word) && text.length>word.length+5) {
        child.remove();
        result.reader_gaps.push({selector:selector(el),visible:text,without_controls:copy.textContent.trim().slice(0,500)});
        break;
      }
    }
  }
  const head = document.querySelector('h1,main h2');
  const firstFont = head && getComputedStyle(head).fontFamily.split(',')[0].replace(/["']/g,'').trim();
  const preloads = [...document.querySelectorAll('link[rel~=preload][as=font]')];
  for (const font of [...document.fonts].slice(0,80)) {
    const family=font.family.replace(/["']/g,'');
    if (font.status==='loaded' && ['auto','block'].includes(font.display))
      result.fonts.push({family,weight:font.weight,display:font.display});
    if (font.status==='unloaded') {
      result.unrequested_weights ||= [];
      if (result.unrequested_weights.length<16 && !result.unrequested_weights.some(x=>x.family===family && x.weight===font.weight))
        result.unrequested_weights.push({family,weight:font.weight});
    }
    if (family===firstFont && font.status==='loaded' && !preloads.length && head.getBoundingClientRect().top<innerHeight)
      result.heading_font_without_preload=family;
  }
  const lcpUrl=globalThis.__siteAuditVitals?.lcp_url;
  for (const el of [...document.querySelectorAll('body *')].slice(0,1200)) {
    if (result.effects.length>=10) break;
    const r=el.getBoundingClientRect();
    if (r.width*r.height < innerWidth*innerHeight*.25 || r.bottom<0 || r.top>innerHeight || !visible(el)) continue;
    const s=getComputedStyle(el);
    if (/blur\(/.test(s.filter+s.backdropFilter) || (lcpUrl && s.backgroundImage.includes(lcpUrl)))
      result.effects.push({selector:selector(el),area_css_px:Math.round(r.width*r.height),filter:s.filter,backdrop:s.backdropFilter,lcp_background:!!lcpUrl && s.backgroundImage.includes(lcpUrl)});
  }
  return result;
})())JS";
inline constexpr auto boot = R"JS((()=>{
 const audit=globalThis.reviewState={changes:[],shifts:[],font:[],long:[],errors:[]};
 const observe=(type,fn)=>{if(PerformanceObserver.supportedEntryTypes.includes(type))
   new PerformanceObserver(list=>list.getEntries().forEach(fn)).observe({type,buffered:true})};
 observe('layout-shift',e=>{
   if(!e.hadRecentInput && audit.shifts.length<30) audit.shifts.push({at_ms:Math.round(e.startTime),cls:e.value,
     elements:e.sources.map(s=>s.node?.id||s.node?.nodeName).slice(0,5)});
 });
 observe('longtask',e=>{if(audit.long.length<300)audit.long.push({start:e.startTime,duration:e.duration})});
 addEventListener('securitypolicyviolation',e=>{
   if(audit.errors.length<16)audit.errors.push({directive:e.effectiveDirective,disposition:e.disposition});
 });
 const snap=()=>{
   const head=document.querySelector('h1,main h2');
   if(!head)return;
   const r=head.getBoundingClientRect();
   const style=getComputedStyle(head), spec=style.fontSize+' '+style.fontFamily;
   const ctx=document.createElement('canvas').getContext('2d');
   if (!ctx) return;
   ctx.font=spec;
   audit.font.push({at_ms:Math.round(performance.now()),status:document.fonts.status,width:r.width,height:r.height,top:r.top,
     ready:document.fonts.check(spec), text_width:Math.round(ctx.measureText(head.textContent.slice(0,200)).width)});
 };
 addEventListener('DOMContentLoaded',()=>{snap();document.fonts.ready.then(snap)},{once:true});
})())JS";

inline constexpr auto animation = R"JS((()=>{
 const rows=[];
 for(const a of document.getAnimations().slice(0,150)) {
   const el=a.effect?.target;
   if(!el || a.playState!=='running')continue;
   const r=el.getBoundingClientRect();
   const area=Math.max(0,Math.min(innerWidth,r.right)-Math.max(0,r.left))*Math.max(0,Math.min(innerHeight,r.bottom)-Math.max(0,r.top));
   if(!area)continue;
   const frames=a.effect.getKeyframes().slice(0,100);
   const properties=['width','height','top','left','filter','backdropFilter'].filter(k=>{
     const vals=frames.map(f=>f[k]).filter(Boolean);
     return new Set(vals).size>1 && (!/filter/i.test(k)||vals.some(v=>v.includes('blur(')));
   });
   rows.push({selector:siteAudit.selector(el),properties,visible_bounds_css_px:Math.round(area),
      duration_ms:parseFloat(a.effect.getTiming().duration)||0,loop:a.effect.getTiming().iterations===Infinity});
   if(rows.length>=30)break;
 }
 return rows;
})())JS";

inline constexpr auto controls = R"JS((()=>{
 const rows = [];
 for(const el of document.querySelectorAll('details>summary,button[role=tab],[role=tab][aria-controls],button[popovertarget],button[aria-expanded][aria-controls],[data-site-audit-menu],button[aria-describedby]')) {
   if(rows.length>=5)break;
   if(el.closest('a,form,[disabled],[hidden],[inert],[aria-hidden=true],[contenteditable]') || !el.getClientRects().length)continue;
   const id=el.getAttribute('aria-controls')||el.getAttribute('popovertarget')||el.getAttribute('aria-describedby');
   const target=el.matches('summary')?el.parentNode:document.getElementById(id);
   if(!target||target===el||el.matches('[aria-selected=true],[aria-expanded=true]')||target.open)continue;
   const tip=target.matches('[role=tooltip]');
   if(!tip && el.hasAttribute('aria-describedby') && !el.hasAttribute('aria-controls'))continue;
   const tab=el.matches('[role=tab]');
   const previous=tab?el.closest('[role=tablist]')?.querySelector('[role=tab][aria-selected=true]'):null;
   if(tab && (!previous || previous.closest('form,a')))continue;
   rows.push({el,target,previous,tip,tab});
 }
 siteAudit.probes=rows;
 return rows.map(({el,target,tip,tab})=>({selector:siteAudit.selector(el),kind:tip?'Tooltip':tab?'Tab':el.matches('summary')?'Disclosure':'Popup',
   prebuilt:!!target.textContent.trim(),prefetch_links:document.querySelectorAll('link[rel~=prefetch]').length}));
})())JS";

inline constexpr auto start = R"JS((i=>{
 const control=siteAudit.probes[i], el=control.el;
 if(!el.isConnected||el.closest('a,form,[disabled],[hidden],[inert]'))return null;
 el.scrollIntoView({block:'center',behavior:'instant'});
 const r=el.getBoundingClientRect(),x=r.left+r.width/2,y=r.top+r.height/2;
 if(!el.contains(document.elementFromPoint(x,y)))return null;
 siteAudit.phase='interaction:'+i;
 const probe=siteAudit.probe={...control,start:performance.now(),events:siteAudit.events.length,
    before:control.target.textContent.trim().length,wasOpen:control.target.matches('details')?control.target.open:!!control.target.getClientRects().length};
 if(siteAudit.mode==='keyboard')el.focus({preventScroll:true});
 return {x,y,tip:control.tip};
}))JS";

inline constexpr auto finish = R"JS((async()=>{
 const p=siteAudit.probe, t=p.target;
 const visible=()=> t.matches('details') ? t.open :
   t.checkVisibility({opacityProperty:true,visibilityProperty:true}) && t.getClientRects().length &&
   !t.closest('[hidden],[aria-hidden=true]') && (!p.tab||t.innerText.trim().length);
 let opened=null;
 for(let f=0;f<90 && performance.now()-p.start<900;f++){
   await new Promise(r=>requestAnimationFrame(r));
   if(visible()){opened=Math.round(performance.now()-p.start);break;}
 }
 await siteAudit.wait(100);
 const r=t.getBoundingClientRect(), events=siteAudit.events.slice(p.events);
 const resources=performance.getEntriesByType('resource').filter(e=>e.startTime>=p.start);
 const hints=new Set([...document.querySelectorAll('link[rel~=prefetch]')].map(e=>e.href));
 const longest=events.reduce((a,b)=>a&&a.duration_ms>=b.duration_ms?a:b,null);
 const result={event_breakdown:longest||undefined,new_requests:resources.length, matching_prefetch:resources.some(e=>hints.has(e.name)),
   content_prebuilt:p.before>0, already_visible:p.wasOpen, open_ms:p.wasOpen?null:opened, visible:!!visible(),clipped:!!visible() && !p.tab && !t.matches('details') &&
   (r.left<0||r.right>innerWidth+1||r.top<0||r.bottom>innerHeight+1),
   longest_event_ms:events.length?Math.max(...events.map(x=>x.duration_ms)):null,
   long_task_ms:reviewState.long.filter(x=>x.start>=p.start).reduce((n,x)=>n+x.duration,0)};
 siteAudit.phase='';
 return result;
})())JS";

inline constexpr auto reset = R"JS((()=>{
 const {el,target,tip,previous}=siteAudit.probe;
 if(tip)el.blur();
 else if(previous?.isConnected && !previous.closest('a,form'))previous.click();
 else if(target.matches('details'))target.open=false;
 else if(target.matches(':popover-open'))target.hidePopover();
 else if(el.isConnected&&el.matches('button[aria-expanded=true]')&&!el.closest('form,a'))el.click();
})())JS";

inline constexpr auto compare = R"JS((source=>{
 const template=document.createElement('template');
 template.innerHTML=source;
 const changes=[];
 const ordinals=new Map();
 for(const el of template.content.querySelectorAll('h1,h2,p,time,[data-countdown]')){
   if(changes.length>=12)break;
   const n=ordinals.get(el.tagName)||0;
   ordinals.set(el.tagName,n+1);
   if(n>=100)continue;
   const current=el.id?document.getElementById(el.id):document.getElementsByTagName(el.tagName)[n];
   if(!current||current.tagName!==el.tagName||!current.getClientRects().length)continue;
   const text=n=>n.textContent.trim().replace(/\s+/g,' ').slice(0,200);
   if(text(el)&&text(current)&&text(el)!==text(current))
     changes.push({selector:siteAudit.selector(current),server:text(el),rendered:text(current)});
 }
 const [before,after]=reviewState.font;
 const fcp=performance.getEntriesByName('first-contentful-paint')[0]?.startTime;
 const normalize=el=>{
   try{
     const u=new URL(el.getAttribute('href'),document.baseURI);
     return u.origin===location.origin&&!u.search&&!u.hash?u.pathname:null;
   }catch{return null}
 };
 const raw=new Set([...template.content.querySelectorAll('a[href]')].slice(0,2000).map(normalize));
 const only=[...new Set([...document.querySelectorAll('a[href]')].slice(0,1500).map(normalize)
   .filter(path=>path&&path.length<300&&!raw.has(path)))].slice(0,12);
 const render={changes,layout_shifts:reviewState.shifts,font_samples:reviewState.font};
 if(only.length&&raw.size<2000)render.rendered_only_paths=only;
 if(before && after && !before.ready && after.ready && fcp) {
   if(fcp<after.at_ms && before.text_width!==after.text_width) render.font_signal='Possible fallback font swap after first paint';
   if(fcp>=after.at_ms && after.at_ms-before.at_ms>100) render.font_signal='Possible text blocking until font load';
 }
 const vitals=globalThis.__siteAuditVitals;
 const asset=performance.getEntriesByName(vitals?.lcp_url||'','resource').at(-1);
 if(asset && vitals.lcp_ms>asset.responseEnd) render.after_download_ms=Math.round(vitals.lcp_ms-asset.responseEnd);
 return render;
}))JS";
}
