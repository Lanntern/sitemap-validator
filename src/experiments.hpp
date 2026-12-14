#pragma once
#include "audit.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace experiments {
inline constexpr auto snapshot=R"JS((()=>{
 const v=globalThis.__siteAuditVitals;
 const entries=performance.getEntriesByType('resource').filter(e=>/^https?:/.test(e.name)&&e.name.length<2048);
 const list=entries.slice(0,250).map(e=>({url:e.name.split(/[?#]/)[0],kind:e.initiatorType,start:Math.round(e.startTime),
   end:Math.round(e.responseEnd),bytes:e.transferSize,blocking:e.renderBlockingStatus==='blocking',lcp:e.name===v?.lcp_url}));
 const tests=[];
 const hiddenImages=[], duplicateScripts=[], priorities=[];
 const scriptsByURL=new Map();
 for(const script of [...document.scripts].slice(0,500)){
   if(script.src && !script.noModule && (!script.type || /^(module|text\/javascript|application\/javascript)$/i.test(script.type))){
     const key=script.src;
     scriptsByURL.set(key,(scriptsByURL.get(key)||0)+1);
   }
 }
 for(const [src,count] of scriptsByURL)if(count>1&&duplicateScripts.length<12&&entries.some(e=>e.name===src))
   duplicateScripts.push({url:src.split(/[?#]/)[0],elements:count});
 for(const img of [...document.images].slice(0,500)){
   if(!img.currentSrc||!img.complete||!img.naturalWidth)continue;
   const entry=entries.find(e=>e.name===img.currentSrc&&e.transferSize>=32768);
   if(!entry)continue;
   const r=img.getBoundingClientRect();
   const image={url:img.currentSrc.split(/[?#]/)[0],bytes:entry.transferSize};
   if((!r.width||!r.height||getComputedStyle(img).visibility==='hidden')&&hiddenImages.length<12)
      hiddenImages.push(image);
   if(img.fetchPriority==='high'&&r.top>innerHeight*1.5&&priorities.length<12)
      priorities.push(image);
 }
 const add=(name,kind,target='')=>tests.push({name,kind,target});
 const safe=u=>/^https?:/.test(u)&&u.length<2048&&!/[?#]/.test(u)&&!new URL(u).username&&!new URL(u).password;
 const scripts=[...document.scripts].filter(s=>safe(s.src)&&new URL(s.src).origin!==location.origin&&entries.some(e=>e.name===s.src));
 const external=[...new Set(scripts.map(s=>s.src))].slice(0,3);
 if(external.length)add('Block external script','script',external[0]);
 if(safe(v?.lcp_url||'') && new URL(v.lcp_url).origin===location.origin &&
    ![...document.querySelectorAll('link[rel~=preload]')].some(l=>l.href===v.lcp_url) &&
    [...document.images].some(i=>i.currentSrc===v.lcp_url&&!i.crossOrigin))
   add('Preload the LCP image','preload',v.lcp_url);
 const sheet=[...document.querySelectorAll('link[rel~=stylesheet]')].find(l=>!l.disabled&&!l.media&&safe(l.href)&&
   entries.some(e=>e.name===l.href&&e.renderBlockingStatus==='blocking'));
 if(sheet) add('Defer a blocking stylesheet','style',sheet.href);
 if(document.getAnimations().some(a=>a.animationName || a.transitionProperty)) add('Stop CSS motion','motion');
 const elements=[...document.querySelectorAll('body *')].slice(0,1200);
 const effects=[],images=[],obscured=[],palette=new Map(),gaps=new Set();
 const near_colors=[],near_spacing=[];

 for(const el of elements){
   const r=el.getBoundingClientRect();
   if(r.bottom<0||r.top>innerHeight||r.right<0||r.left>innerWidth||!r.width||!r.height)continue;
   const s=getComputedStyle(el);
   if(s.visibility!=='visible'||s.opacity==='0'||el.closest('[hidden],[inert],[aria-hidden=true]'))continue;
   if(palette.size<60) for(const color of [s.color,s.backgroundColor]){
     const channels=color.match(/^rgb\((\d+), (\d+), (\d+)\)$/);
     if(channels)palette.set(color,channels.slice(1).map(Number));
   }
   for(const value of [s.columnGap,s.rowGap,s.paddingInlineStart,s.paddingBlockStart]){
     if(/^\d+px$/.test(value)&&parseInt(value)>2&&parseInt(value)<80)gaps.add(parseInt(value));
   }
   if(obscured.length<8&&el.matches('button,a[href],input,select')&&r.width>12&&r.height>12&&r.top>=0&&r.bottom<innerHeight&&r.left>=0&&r.right<innerWidth){
     const top=document.elementFromPoint(r.left+r.width/2,r.top+r.height/2);
     if(top&&!el.contains(top)&&!top.contains(el)&&top.closest('a,button,input,select'))
       obscured.push({control:el.localName,id:el.id.slice(0,100),covered_by:top.localName,cover_id:top.id.slice(0,100)});
   }
   if(r.width*r.height<10000)continue;
   if(effects.length<12&&(/blur\(/.test(s.backdropFilter)||s.backgroundImage.startsWith('url('))) {
     const kind=/blur\(/.test(s.backdropFilter)?'blur':'background';
     effects.push({kind,element:el.localName+(el.id?'#'+el.id.slice(0,80):''),pixels:Math.round(r.width*r.height*devicePixelRatio**2)});
     if(kind==='blur'&&!tests.some(t=>t.kind===kind))add('Disable backdrop blur',kind);
     if(kind==='background'&&r.width*r.height>innerWidth*innerHeight*.35&&!tests.some(t=>t.kind===kind)&&el.id&&el.id.length<128)
       add('Remove a large background',kind,el.id);
   }
   if(el.localName==='img'&&el.naturalWidth&&el.naturalHeight&&!el.srcset&&!el.closest('picture')&&s.objectFit==='fill'){
     const ratio=r.width*r.height*devicePixelRatio**2/(el.naturalWidth*el.naturalHeight);
     const bytes=entries.find(e=>e.name===el.currentSrc)?.encodedBodySize;
     if(ratio<.65&&bytes&&images.length<20) images.push({url:el.currentSrc.split(/[?#]/)[0],bytes,estimated_saving:Math.round(bytes*(1-ratio)),
       width:Math.ceil(r.width*devicePixelRatio),height:Math.ceil(r.height*devicePixelRatio)});
   }
 }
 for(const [color,a] of palette)for(const [other,b] of palette)
   if(color<other&&near_colors.length<12&&Math.hypot(...a.map((v,i)=>v-b[i]))<=7)
     near_colors.push({color,similar:other});
 for(const n of gaps)if(gaps.has(n+1))near_spacing.push(n+' and '+(n+1)+' px');
 const fonts=[...document.fonts].slice(0,80).map(f=>({family:f.family.slice(0,100),weight:f.weight,status:f.status,display:f.display}));
 const dynamic=[...document.querySelectorAll('time,[role=timer],[data-audit-ignore]')].slice(0,30).map(el=>{
   const r=el.getBoundingClientRect();return [r.x/innerWidth,r.y/innerHeight,r.width/innerWidth,r.height/innerHeight]
 }).filter(r=>r[2]*r[3]<.1&&r[1]+r[3]>0&&r[1]<1);
 const tasks=(v?.frames||[]).flatMap(f=>(f.scripts||[]).slice(0,12).map(s=>({
   file:(s.sourceURL||'').split(/[?#]/)[0].slice(0,300),function:(s.sourceFunctionName||'anonymous').slice(0,80),
   duration:Math.round(s.duration),layout:Math.round(s.forcedStyleAndLayoutDuration||0)})));
 for(const src of external.slice(1))add('Block external script','script',src);
 const tracking=external.filter(src=>/(^|\.)(googletagmanager\.com|google-analytics\.com|doubleclick\.net|cloudflareinsights\.com|connect\.facebook\.net)$/.test(new URL(src).hostname));
 if(tracking.length>1)tests.push({name:'Block observed analytics scripts',kind:'analytics',targets:tracking});
 if(external.length)add('Delay external script by 5 seconds','delay',external[0]);
 const fontHint=[...document.querySelectorAll('link[rel~=preload][as=font]')].find(l=>safe(l.href)&&
   entries.some(e=>e.name===l.href&&e.initiatorType==='link')&&!entries.some(e=>e.name===l.href&&e.initiatorType==='css'));
 if(fontHint)add('Test without a font preload','font_hint',fontHint.href);
 if(document.querySelector('[data-site-audit-prune][hidden]'))add('Remove marked hidden DOM','prune');
 if(fonts.some(f=>f.status==='loaded'))add('Use system fonts','system');
 if([...document.images].some(i=>i.loading!=='lazy'&&i.getBoundingClientRect().top>innerHeight))add('Defer offscreen images','lazy');
 if(v?.lcp_url&&safe(v.lcp_url)&&[...document.images].some(i=>i.currentSrc===v.lcp_url&&i.fetchPriority!=='high'))
   add('Prioritize the LCP image','priority',v.lcp_url);
 if(document.querySelector('link[rel~=prefetch]'))add('Remove prefetch hints','prefetch');
 if(document.querySelectorAll('main > section, main > article').length>3)add('Skip offscreen rendering','visibility');

 if(tests.some(t=>t.kind==='blur')&&tests.some(t=>t.kind==='motion'))
   add('Disable motion and backdrop blur together','motion_blur');
 return {requests:list,tests,hiddenImages,duplicateScripts,priorities,effects,images,tasks,fonts,dynamic,near_colors,near_spacing,obscured,shifts:v?.shifts||[]};
})())JS";

// Runs in an isolated world before parsing. No site storage or network policy changes.
inline constexpr auto install=R"JS(((kind,target)=>{
 if(window!==top)return;
 globalThis.__trialApplied=false;
 const done=()=>{globalThis.__trialApplied=true;observer.disconnect()};
 const observer=new MutationObserver(()=>{
   if(!document.head)return;
   if(kind==='prune'){
     for(const el of document.querySelectorAll('[data-site-audit-prune][hidden]')){
       if(el===document.documentElement||el===document.body||el===document.head)continue;
       el.remove();globalThis.__trialApplied=true;
     }
   }else if(kind==='font_hint'){
     const hint=[...document.querySelectorAll('link[rel~=preload][as=font]')].find(el=>el.href===target);
     if(!hint)return;
     hint.remove();done();
   }else if(kind==='priority'){
     const img=[...document.images].find(i=>i.src===target||i.currentSrc===target);
     if(!img||img.complete)return;
     img.fetchPriority='high';done();
   }else if(kind==='lazy'||kind==='prefetch'){
     const nodes=document.querySelectorAll(kind==='lazy'?'img:not([loading=lazy])':'link[rel~=prefetch]');
     for(const el of nodes){
       if(kind==='lazy'){
         if(el.complete||el.getBoundingClientRect().top<=innerHeight)continue;
         el.loading='lazy';
       }else el.remove();
       globalThis.__trialApplied=true;
     }
     if(document.readyState!=='loading')observer.disconnect();
   }else if(kind==='preload'){
     const link=document.createElement('link');
     link.rel='preload';link.as='image';link.href=target;
     document.head.prepend(link);done();
   }else if(kind==='style'){
     const link=[...document.querySelectorAll('link[rel~=stylesheet]')].find(l=>l.href===target&&!l.media&&!l.disabled);
     if(!link||document.readyState!=='loading')return;
     link.media='not all';
     document.addEventListener('DOMContentLoaded',()=>{link.removeAttribute('media')},{once:true});
     done();
   }else if(kind==='background'){
     const el=document.getElementById(target);
     if(!el)return;
     el.style.setProperty('background-image','none','important');done();
   }else{
     const style=document.createElement('style');
     style.textContent=kind==='system'?'*{font-family:system-ui!important}':
       kind==='visibility'?'main > section,main > article{content-visibility:auto!important;contain-intrinsic-size:auto 480px}':
       '*,*::before,*::after{'+(kind==='motion_blur'?'animation:none!important;transition:none!important;backdrop-filter:none!important':kind==='motion'?'animation:none!important;transition:none!important':'backdrop-filter:none!important')+'}';
     document.head.append(style);
     observer.disconnect();
     globalThis.__trialApplied=!!style.sheet;
   }
 });
 observer.observe(document,{subtree:true,childList:true});
}))JS";

inline constexpr auto health=R"JS((()=>{
 const body=document.body;
 const checks=[...document.querySelectorAll('[data-site-audit-required]')].slice(0,40);
 const ready=checks.filter(el=>el.getClientRects().length&&getComputedStyle(el).visibility==='visible'&&!el.closest('[inert],[disabled]')).length;
 return {ready,transfer_bytes:performance.getEntriesByType('resource').reduce((n,e)=>n+e.transferSize,0),path:location.origin+location.pathname,applied:!!globalThis.__trialApplied,
   content:body?.innerText.trim().length||0,controls:document.querySelectorAll('button,input,select,a[href]').length,
   broken:[...document.images].filter(el=>el.complete&&el.currentSrc&&!el.naturalWidth).length,
   overflow:document.documentElement.scrollWidth>innerWidth+4};
})())JS";

inline Value summarize(const Value& test,const Value& pairs) {
    auto result=test;
    result["pairs"]=pairs;
    bool valid=pairs.size()==3 || pairs.size()==5, risk=false;
    for (const auto& pair:pairs) {
        const auto& a=pair["control"];
        const auto& b=pair["variant"];
        valid &= b["applied"].asBool() && a["path"]==b["path"] && a["path"].isString() &&
                 !a["failed"].asBool() && !b["failed"].asBool();
        risk |= b["ready"].asUInt()<a["ready"].asUInt() || b["content"].asDouble()<a["content"].asDouble()*.95 ||
            b["controls"].asUInt()<a["controls"].asUInt() || b["broken"].asUInt()>a["broken"].asUInt() ||
            b["errors"].asUInt()>a["errors"].asUInt() || (b["overflow"].asBool()&&!a["overflow"].asBool()) ||
            (a["cls"].isNumeric()&&b["cls"].isNumeric()&&b["cls"].asDouble()>a["cls"].asDouble()+.02);
    }
    result["risk"]=risk;
    if (!valid) {result["status"]="Inconclusive"; return result;}
    for (auto key:{"lcp_ms","blocking_ms","cls","ttfb_ms","transfer_bytes"}) {
        std::vector<double> controls,variants,deltas;
        for (const auto& pair:pairs) {
            const auto& a=pair["control"][key];
            const auto& b=pair["variant"][key];
            if (!a.isNumeric()||!b.isNumeric()) continue;
            controls.push_back(a.asDouble());variants.push_back(b.asDouble());
            deltas.push_back(a.asDouble()-b.asDouble());
        }
        if (deltas.size()!=pairs.size()) continue;
        for (auto* values:{&controls,&variants,&deltas}) std::ranges::sort(*values);
        auto& m=result["metrics"][key];
        m["control"]=controls[pairs.size()/2];m["variant"]=variants[pairs.size()/2];m["paired_saving"]=deltas[pairs.size()/2];
        m["min"]=deltas.front();m["max"]=deltas.back();
    }
    for (auto key : {"blocking_ms", "ttfb_ms", "transfer_bytes"}) {
        const auto& metric = std::as_const(result)["metrics"][key];
        const double floor = string(key) == "transfer_bytes" ? 16384. : 50.;
        if (metric["paired_saving"].isNumeric() &&
            -metric["paired_saving"].asDouble() > std::max(floor, metric["control"].asDouble() * .05)) {
            result["regressions"].append(key);
            result["risk"] = true;
        }
    }
    const auto& lcp=std::as_const(result)["metrics"]["lcp_ms"];
    const auto margin=std::max(50.,lcp["control"].asDouble()*.05);
    result["status"]=risk?"Check for breakage":result.isMember("regressions")?"Performance trade-off":!lcp["control"].isNumeric()?"LCP unavailable":
        lcp["min"].asDouble()>margin?"LCP faster in all pairs":lcp["max"].asDouble() < -margin?"LCP slower in all pairs":"No clear LCP change";
    return result;
}

inline bool noisy(const Value& test,const Value& pairs) {
    const auto summary=summarize(test,pairs);
    const auto& timing=summary["metrics"]["lcp_ms"];
    if (summary["risk"].asBool() || !timing["min"].isNumeric()) return false;
    const auto margin=std::max(80.,timing["control"].asDouble()*.1);
    return timing["min"].asDouble() < -margin && timing["max"].asDouble() > margin;
}
}
