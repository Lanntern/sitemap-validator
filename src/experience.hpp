#pragma once

namespace experience {
// All probes execute in the scanner's isolated world. Never persist storage values.
inline constexpr auto snapshot=R"JS((async()=>{
 const data={}, pick=siteAudit.selector;
 const add=(name,value)=>{const a=data[name]??=[];if(a.length<8)a.push(value)};
 const ctx=document.createElement('canvas').getContext('2d');
 if(ctx&&document.title){
   ctx.font='20px Arial';
   const width=Math.round(ctx.measureText(document.title).width);
   if(width>600)add('wide_title',{width_px:width,preview_px:600});
 }
 const main=document.querySelector('main,article');
 if(main){
   const words=main.innerText.slice(0,48000).toLowerCase().split(/\s+/).filter(Boolean);
   if(words.length>=100){
     const hashes=new Set();
     for(let i=0;i<words.length-4;i++){
       let h=2166136261;
       for(const ch of words.slice(i,i+5).join(' '))h=Math.imul(h^ch.codePointAt(0),16777619);
       hashes.add(h>>>0);
     }
     if(hashes.size>=80)data.shingles=[...hashes].sort((a,b)=>a-b).slice(0,128);
   }
 }
 const targets=new Set();
 for(const a of [...document.querySelectorAll('a[href]')].slice(0,600)){
   if(!a.hash||a.origin!==location.origin||a.pathname!==location.pathname||a.search!==location.search)continue;
   try{const el=document.getElementById(decodeURIComponent(a.hash.slice(1)));if(el)targets.add(el)}catch{}
 }
 const roots=[...document.querySelectorAll('body *')].slice(0,1500);
 let inset=0;
 for(const el of roots){
   const s=getComputedStyle(el);
   if(s.visibility!=='visible'||s.opacity==='0')continue;
   if(s.position==='fixed'||s.position==='sticky'){
     const r=el.getBoundingClientRect();
     if(r.top<=1&&r.bottom>0&&r.bottom<innerHeight/3&&r.width>innerWidth*.8&&el.contains(document.elementFromPoint(innerWidth/2,r.bottom/2)))
       inset=Math.max(inset,r.bottom);
   }
   if(el.matches('[role=link]:not(a[href],area[href])')&&el.getClientRects().length)add('synthetic_links',pick(el));
   if(el.draggable&&el.hasAttribute('draggable')&&!el.matches('img,a')&&el.getClientRects().length)add('drag_targets',pick(el));
 }
 const padding=parseFloat(getComputedStyle(document.documentElement).scrollPaddingTop)||0;
 for(const el of targets){
   const room=(parseFloat(getComputedStyle(el).scrollMarginTop)||0)+padding;
   const top=el.getBoundingClientRect().top+scrollY;
   if(inset>room+4&&top>inset&&top<document.documentElement.scrollHeight-innerHeight)
     add('anchors',{target:pick(el),header_px:Math.round(inset),offset_px:Math.round(room)});
 }
 const seen=new Map();
 const text=(document.body?.innerText||'').slice(0,24000);
 const glyphs=[...new Set(text)].map(c=>c.codePointAt(0));
 for(const font of [...document.fonts].slice(0,64)){
   if(font.status!=='loaded'||!font.unicodeRange||font.unicodeRange.length>3000)continue;
   const ranges=font.unicodeRange.split(',').map(r=>r.trim().match(/^U\+([0-9a-f]+)(?:-([0-9a-f]+))?$/i))
     .filter(Boolean).map(m=>[parseInt(m[1],16),parseInt(m[2]||m[1],16)]);
   const coverage=ranges.reduce((n,[a,b])=>n+b-a+1,0);
   if(coverage<1500||coverage>=0x110000)continue;
   const used=glyphs.filter(c=>c>127&&ranges.some(([a,b])=>c>=a&&c<=b));
   if(used.length>0&&used.length<=4&&ranges.every(([a])=>a>127))
     add('font_ranges',{family:font.family.slice(0,100),weight:font.weight,declared_points:coverage,matching_characters:used.length});
 }
 for(const el of roots){
   if(!el.matches('video,canvas,img,[style]'))continue;
   const r=el.getBoundingClientRect();
   if(r.width*r.height<innerWidth*innerHeight*.15||r.left<0||r.top<0||r.right>innerWidth||r.bottom>innerHeight)continue;
   if(el.localName!=='video'&&el.localName!=='canvas'&&el.localName!=='img'&&!getComputedStyle(el).backgroundImage.startsWith('url('))continue;
   const opaque=[.1,.5,.9].every(x=>[.1,.5,.9].every(y=>{
     const top=document.elementFromPoint(r.left+x*r.width,r.top+y*r.height);
     if(!top||el.contains(top)||top.contains(el))return false;
     const s=getComputedStyle(top);
     return s.opacity==='1'&&s.backgroundColor.startsWith('rgb(');
   }));
   if(opaque)add('covered_media',{element:pick(el),area_px:Math.round(r.width*r.height)});
 }
 for(const el of document.querySelectorAll('[aria-live="polite"],[aria-live="assertive"],[role=status],[role=alert]')){
   const text=el.textContent.trim();
   if(!text||el.closest('[hidden],[aria-hidden=true]'))continue;
   if(seen.has(text))add('duplicate_regions',[seen.get(text),pick(el)]);
   else seen.set(text,pick(el));
   if(seen.size>80)break;
 }
 const analytics=new Map();
 for(const entry of performance.getEntriesByType('resource').slice(0,800)){
   const u=new URL(entry.name);
   if(!/(^|\.)google-analytics\.com$/.test(u.hostname)||u.searchParams.get('en')!=='page_view')continue;
   const k=[u.searchParams.get('tid'),u.searchParams.get('dl')].join('|');
   if(analytics.has(k)&&entry.startTime-analytics.get(k)<500)add('double_views',{host:u.hostname,interval_ms:Math.round(entry.startTime-analytics.get(k))});
   analytics.set(k,entry.startTime);
 }
 try{
   const st={local_keys:localStorage.length,session_keys:sessionStorage.length};
   if(globalThis.caches)st.cache_names=(await caches.keys()).length;
   if(globalThis.indexedDB?.databases)st.databases=(await indexedDB.databases()).length;
   if(navigator.storage?.estimate){
     const x=await navigator.storage.estimate();
     st.origin_bytes=x.usage;
     for(const [k,v] of Object.entries(x.usageDetails||{}))if(v)st[k+'_bytes']=v;
   }
   if(Object.values(st).some(Boolean))data.storage=st;
 }catch{}
 return data;
})())JS";

inline constexpr auto images=R"JS((()=>{
 const issues=[];
 for(const img of [...document.images].slice(0,250)){
   if(!img.srcset||!img.sizes||img.closest('picture')||img.srcset.includes('data:'))continue;
   const width=img.getBoundingClientRect().width, need=Math.ceil(width*devicePixelRatio);
   if(width<32||!img.complete||!img.naturalWidth||getComputedStyle(img).objectFit==='cover')continue;
   const choices=[];
   for(const candidate of img.srcset.split(',')){
     const m=candidate.trim().match(/^(\S+)\s+(\d+)w$/);
     if(m)try{choices.push([new URL(m[1],document.baseURI).href,Number(m[2])])}catch{}
   }
   const chosen=choices.find(([url])=>url===img.currentSrc)?.[1];
   const best=Math.min(...choices.map(x=>x[1]).filter(n=>n>=need));
   if(chosen>best*1.35&&chosen>need*1.6)issues.push({element:siteAudit.selector(img),viewport:innerWidth,
     dpr:devicePixelRatio,required_px:need,chosen_px:chosen,alternative_px:best,sizes:img.sizes.slice(0,120)});
   if(issues.length>=8)break;
 }
 return issues;
})())JS";

inline constexpr auto spacing=R"JS((async()=>{
 const nodes=[...document.querySelectorAll('h1,h2,h3,p,label,button,a[href]')].slice(0,350)
   .filter(el=>el.clientWidth&&el.scrollWidth<=el.clientWidth+2&&el.scrollHeight<=el.clientHeight+2);
 const style=new CSSStyleSheet();
 style.replaceSync('*{line-height:1.5!important;letter-spacing:.12em!important;word-spacing:.16em!important}p{margin-bottom:2em!important}');
 document.adoptedStyleSheets.push(style);
 try{
   await siteAudit.wait(80);
   return nodes.filter(el=>{
     const s=getComputedStyle(el);
     return (el.scrollWidth>el.clientWidth+4&&['hidden','clip'].includes(s.overflowX))||
       (el.scrollHeight>el.clientHeight+4&&['hidden','clip'].includes(s.overflowY));
   }).slice(0,10).map(siteAudit.selector);
 }finally{document.adoptedStyleSheets=document.adoptedStyleSheets.filter(sheet=>sheet!==style)}
})())JS";
}
