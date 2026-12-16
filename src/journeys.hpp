#pragma once

// Test-deployment hooks. Only explicitly marked controls on the requested document
// can be activated. The page never supplies a URL or JavaScript for the driver.
namespace journeys {
inline constexpr auto boot=R"JS(((expected,mode)=>{
 if(window!==top||location.href.split('#')[0]!==expected)return;
 const visible=el=>el?.isConnected&&el.getClientRects().length&&getComputedStyle(el).visibility==='visible'&&
   !el.closest('form,a,[inert],[hidden],[aria-hidden=true],[disabled],[contenteditable]');
 const button=name=>{
   const el=document.querySelector('button[type=button][data-site-audit-'+name+']');
   if(!visible(el)||el.form)return null;
   const r=el.getBoundingClientRect();
   return el.contains(document.elementFromPoint(r.left+r.width/2,r.top+r.height/2))?el:null;
 };
 const wait=ms=>new Promise(resolve=>setTimeout(resolve,ms));
 const state=globalThis.journey={};
 const expanded=el=>el.getAttribute('aria-expanded')==='true';
 const tracking=(since=0)=>[...new Set(performance.getEntriesByType('resource').filter(e=>e.startTime>=since).map(e=>new URL(e.name).hostname)
   .filter(h=>/(^|\.)(google-analytics\.com|doubleclick\.net|connect\.facebook\.net|hotjar\.com)$/.test(h)))].slice(0,20);
 if(mode==='journey'){
   const probe=()=>{
     const el=button('toggle');
     if(!el||el.getAttribute('aria-expanded')!=='false'){
       if(document.readyState!=='complete')requestAnimationFrame(probe);
       return;
     }
     state.early_ms=Math.round(performance.now());
     state.before_load=document.readyState!=='complete';
     el.click();
     state.early=el;
   };
   requestAnimationFrame(probe);
 }
 globalThis.runJourney=async()=>{
   if(mode!=='journey'){
     const el=button(mode);
     if(!el)return {missing_hook:true};
     const before=tracking(),start=performance.now();
     el.click();await wait(850);
     return {before,after:tracking(start),dismissed:!visible(el)};
   }
   const out={};
   const el=button('toggle');
   if(el&&state.early){
     const toggle=out.toggle={first_click_ms:state.early_ms,before_load:state.before_load,opened:expanded(el)};
     if(expanded(el)){el.click();await wait(180)}
     const locked=()=>[document.body,document.documentElement].some(n=>['hidden','clip'].includes(getComputedStyle(n).overflowY));
     const initialLock=locked();
     const times=[];
     for(let i=0;i<20&&visible(el)&&!expanded(el);i++){
       const start=performance.now();
       el.click();
       while(!expanded(el)&&performance.now()-start<550)await wait(16);
       if(!expanded(el))break;
       await new Promise(resolve=>requestAnimationFrame(()=>requestAnimationFrame(resolve)));
       times.push(Math.round(performance.now()-start));
       if(!visible(el))break;
       el.click();await wait(65);
     }
     toggle.cycles=times.length;
     if(!toggle.opened&&state.before_load&&times.length)toggle.ignored=true;
     if(times.length===20){
       const median=x=>x.sort((a,b)=>a-b)[2];
       toggle.first_five_ms=median(times.slice(0,5));toggle.last_five_ms=median(times.slice(-5));
     }
     if(visible(el)&&!expanded(el)&&el.hasAttribute('data-site-audit-transition')&&document.startViewTransition){
       const pairs=[];
       for(let i=0;i<3;i++){
         const pair={};
         for(const disabled of i%2?[true,false]:[false,true]){
           if(!visible(el)||expanded(el))break;
           const style=disabled?new CSSStyleSheet():null;
           if(style){
             style.replaceSync('::view-transition-group(*),::view-transition-old(*),::view-transition-new(*){animation-duration:0s!important;animation-delay:0s!important}');
             document.adoptedStyleSheets.push(style);
           }
           try{
             const start=performance.now();
             el.click();await wait(60);
             const animations=document.getAnimations().filter(a=>a.effect?.pseudoElement?.includes('view-transition'));
             if(animations.length||disabled){
               await Promise.race([Promise.allSettled(animations.map(a=>a.finished)),wait(900)]);
               if(expanded(el)&&animations.every(a=>a.playState!=='running'))
                 pair[disabled?'suppressed_ms':'normal_ms']=Math.round(performance.now()-start);
             }
             if(expanded(el))el.click();
             await wait(450);
           }finally{if(style)document.adoptedStyleSheets=document.adoptedStyleSheets.filter(sheet=>sheet!==style)}
         }
         if(pair.normal_ms&&pair.suppressed_ms)pairs.push(pair);
       }
       if(pairs.length===3)toggle.transition_pairs=pairs;
     }
     if(visible(el)&&!expanded(el)){
       el.click();el.click();await wait(400);
       toggle.double_click_left_open=expanded(el);
       toggle.scroll_locked=!initialLock&&document.documentElement.scrollHeight>innerHeight&&locked();
     }
   }
   const search=document.querySelector('input[type=search][data-site-audit-search]');
   const results=document.querySelector('[data-site-audit-results]');
   if(visible(search)&&results&&!search.form&&!search.value){
     const set=text=>{
       search.value=text;
       search.dispatchEvent(new Event('input',{bubbles:true}));
     };
     const query='audit-empty-917243';
     set('audit');await wait(400);set(query);
     globalThis.finishSearch=async()=>{
     await wait(800);
     const live=results.closest('[aria-live=polite],[aria-live=assertive],[role=status],[role=alert]')||
       document.querySelector('[role=status],[aria-live=polite],[aria-live=assertive]');
     const sample={busy:results.getAttribute('aria-busy')==='true',live_region:!!live,
       empty_message:!!results.innerText.trim(),stale:results.hasAttribute('data-query')&&results.getAttribute('data-query')!==query};
     set('');
     return sample;
     };
     out.search_pending=true;
   }
   return Object.keys(out).length?out:{missing_hook:true};
 };
}))JS";
}
