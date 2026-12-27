// Headless / Remote Display Scale page (/scale): 1:1 mirror of the NG two-card
// display (Spool card + Live Net Weight card) with context-dependent action
// panel directly below the cards (never a modal overlay).
#include "web/pages/page_scale_live.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <math.h>
#include <string.h>

#include "app/app_state.h"
#include "hardware/scale.h"
#include "hardware/scale_state.h"
#include "hardware/sd_logger.h"
#include "services/auto_weight_state.h"
#include "services/backend.h"
#include "services/backend_api.h"
#include "services/spoolman_actions.h"
#include "services/user_options.h"
#include "ui/main_screen.h"
#include "ui/spoolman_lookup.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() macro vs ArduinoJson template parameter T
#include "lang.h"

static const char* label() {
  if (g_lang == LANG_DE) return "Waage";
  if (g_lang == LANG_FR) return "Balance";
  return "Scale";
}

static const char* activeTagUid() {
  if (g_tag.tray_uuid[0]) return g_tag.tray_uuid;
  if (g_tag.uid_str[0])   return g_tag.uid_str;
  return "";
}

static float currentNetWeight() {
  float tare = (sm_found || sm_archived) ? sm_spool_weight : g_spool_offset_g;
  if (tare < 0.0f) tare = 0.0f;
  float net = scale_weight_g - tare - bag_weight_g;
  if (net < 0.0f) net = 0.0f;
  return net;
}

static String scaleLiveJson() {
  JsonDocument doc;
  doc["scaleFitted"]  = g_scale_fitted;
  doc["scaleReady"]   = scale_ready;
  doc["grossG"]       = roundf(scale_weight_g * 10.0f) / 10.0f;
  doc["netG"]         = roundf(currentNetWeight() * 10.0f) / 10.0f;
  doc["bagG"]         = roundf(bag_weight_g * 10.0f) / 10.0f;
  doc["autoWeight"]   = g_auto_weight;
  doc["tagPresent"]   = tag_present;
  doc["tagUid"]       = activeTagUid();
  doc["lookupBusy"]   = lookupPending();
  doc["backendOk"]    = backendIsConfigured() && sm_reachable;
  doc["backendName"]  = backendName();
  doc["backendBase"]  = cfg_spoolman_base;

  const bool hasSpool = (sm_found || sm_archived) && sm_id > 0;
  doc["hasSpool"]     = hasSpool;
  doc["archived"]     = sm_archived;
  if (hasSpool) {
    JsonObject sp = doc["spool"].to<JsonObject>();
    sp["id"]          = sm_id;
    sp["filamentId"]  = sm_filament_id;
    sp["vendor"]      = sm_vendor_g;
    sp["name"]        = sm_filament_name;
    sp["material"]    = sm_material_global;
    sp["colorHex"]    = sm_color_global[0] ? sm_color_global : "3B82F6";
    sp["location"]    = sm_location_name;
    sp["remainingG"]  = roundf(sm_remaining * 10.0f) / 10.0f;
    sp["totalG"]      = roundf(sm_total * 10.0f) / 10.0f;
    sp["spoolWeightG"]= roundf(sm_spool_weight * 10.0f) / 10.0f;
    sp["pageUrl"]     = sm_page_url;
    sp["boundUids"]   = smBoundUidCount();
  }
  String out;
  serializeJson(doc, out);
  return out;
}

static String body() {
  String h;
  h.reserve(16000);
  h += F("<style>"
         ".ng-stage{background:#000;border:1px solid #2A2F3A;border-radius:18px;padding:16px;"
         "box-shadow:0 12px 32px rgba(0,0,0,.45)}"
         ".ng-grid{display:grid;grid-template-columns:1fr 1fr;gap:14px;align-items:stretch}"
         "@media(max-width:740px){.ng-grid{grid-template-columns:1fr}}"
         ".ng-card{border-radius:14px;padding:20px 22px;min-height:270px;display:flex;flex-direction:column;"
         "justify-content:space-between;background:#181B22;border:1px solid #2A2F3A;color:#F3F4F6;"
         "cursor:pointer;transition:border-color .15s,transform .1s;user-select:none}"
         ".ng-card:hover{border-color:#3B82F6}"
         ".ng-card.sel{border-color:#3B82F6;box-shadow:0 0 0 2px rgba(59,130,246,.35)}"
         ".ng-top{display:flex;align-items:center;justify-content:space-between;gap:8px}"
         ".ng-kick{font-size:12px;font-weight:700;letter-spacing:.08em;text-transform:uppercase;color:#8B92A0}"
         ".ng-stab{display:inline-flex;align-items:center;gap:6px;padding:3px 9px;border-radius:999px;"
         "font-size:11.5px;font-weight:600;background:#222630;border:1px solid #2A2F3A;color:#8B92A0}"
         ".ng-stab i{width:7px;height:7px;border-radius:50%;display:inline-block;background:#8B92A0}"
         ".ng-stab.ok{color:#22C55E;border-color:rgba(34,197,94,.35);background:rgba(34,197,94,.12)}"
         ".ng-stab.ok i{background:#22C55E}"
         ".ng-stab.mv{color:#F59E0B;border-color:rgba(245,158,11,.35);background:rgba(245,158,11,.12)}"
         ".ng-stab.mv i{background:#F59E0B}"
         ".ng-sp-main{margin:auto 0;display:flex;flex-direction:column;gap:4px}"
         ".ng-sp-line{font-size:22px;font-weight:700;line-height:1.22}"
         ".ng-sp-sub{font-size:14.5px;opacity:.88;margin-top:4px}"
         ".ng-sp-foot{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-top:14px}"
         ".ng-pill{display:inline-flex;align-items:center;padding:4px 10px;border-radius:999px;"
         "font-size:12px;font-weight:600;background:rgba(0,0,0,.28);border:1px solid rgba(255,255,255,.18)}"
         ".ng-tap{font-size:12px;opacity:.75}"
         ".ng-wt-val{font-size:54px;font-weight:700;line-height:1.02;letter-spacing:-.02em;margin:14px 0 6px;color:#F3F4F6}"
         ".ng-wt-val small{font-size:22px;font-weight:500;color:#8B92A0;margin-left:5px}"
         ".ng-bar{height:10px;border-radius:999px;background:#222630;overflow:hidden;margin:14px 0 8px}"
         ".ng-bar i{display:block;height:100%;width:0;background:#3B82F6;border-radius:999px;transition:width .25s}"
         ".ng-pct{font-size:20px;font-weight:600;color:#F3F4F6;margin-bottom:14px}"
         ".ng-save{width:100%;padding:12px 16px;border-radius:999px;font-size:15px;font-weight:700;"
         "background:#22C55E;border:1px solid #22C55E;color:#052e16;cursor:pointer}"
         ".ng-save:hover:not(:disabled){filter:brightness(1.06)}"
         ".ng-save:disabled{opacity:.4;cursor:not-allowed}"
         ".ng-drawer{margin-top:16px;display:none}"
         ".ng-drawer.open{display:block}"
         ".ng-dhead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}"
         ".ng-dhead h2{margin:0}"
         ".ng-menu{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:10px;margin-bottom:14px}"
         ".ng-mbtn{text-align:left;padding:12px 14px;border-radius:12px;background:var(--surface-2);"
         "border:1px solid var(--line);color:var(--ink);cursor:pointer;display:flex;flex-direction:column;gap:3px}"
         ".ng-mbtn:hover{border-color:#3B82F6}"
         ".ng-mbtn b{font-size:14px}.ng-mbtn span{font-size:12px;color:var(--ink-soft)}"
         ".ng-inline{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}"
         "</style>");

  // 1:1 NG 2-Card Display Stage
  h += F("<div class='ng-stage'><div class='ng-grid'>"
         // Left Card: Spool
         "<div class='ng-card' id='ng-left' role='button' tabindex='0'>"
         "<div class='ng-top'><span class='ng-kick' id='sp-kick'>");
  h += (g_lang == LANG_DE) ? F("SPULE") : (g_lang == LANG_FR ? F("BOBINE") : F("SPOOL"));
  h += F("</span><span class='ng-pill' id='sp-id' style='display:none'></span></div>"
         "<div class='ng-sp-main'>"
         "<div class='ng-sp-line' id='sp-l1'>");
  h += (g_lang == LANG_DE) ? F("Keine Spule") : (g_lang == LANG_FR ? F("Aucune bobine") : F("No spool"));
  h += F("</div><div class='ng-sp-line' id='sp-l2' style='display:none'></div>"
         "<div class='ng-sp-sub' id='sp-sub'>");
  h += (g_lang == LANG_DE) ? F("Spule auf die Waage legen")
     : (g_lang == LANG_FR ? F("Poser une bobine sur la balance") : F("Place a spool on the scale"));
  h += F("</div></div>"
         "<div class='ng-sp-foot'><span class='ng-pill' id='sp-mat' style='display:none'></span>"
         "<span class='ng-tap' id='sp-hint'></span></div></div>"

         // Right Card: Net Weight
         "<div class='ng-card' id='ng-right' role='button' tabindex='0'>"
         "<div><div class='ng-top'><span class='ng-kick' id='wt-kick'>");
  h += T(STR_SLIM_NET_WEIGHT);
  h += F("</span><span class='ng-stab' id='wt-stab'><i></i><span id='wt-stab-t'>---</span></span></div>"
         "<div class='ng-wt-val'><span id='wt-num'>---</span><small>g</small></div>"
         "<div class='ng-bar'><i id='wt-bar'></i></div>"
         "<div class='ng-pct' id='wt-pct'>-- %</div></div>"
         "<button type='button' class='ng-save' id='btn-save' disabled>");
  h += T(STR_SLIM_SAVE_WEIGHT);
  h += F("</button></div></div></div>"
         "<div style='margin-top:8px'><span class='msg' id='sc-msg'></span></div>");

  // Context-dependent action panel directly BELOW the two cards (NO modal overlay)
  h += F("<div class='card wide ng-drawer' id='ng-drawer'>"
         "<div class='ng-dhead'><h2 id='dr-title'></h2>"
         "<button type='button' class='quiet' id='dr-close'>&#10005;</button></div>"
         "<div id='dr-body'></div>"
         "<span class='msg' id='dr-msg'></span></div>");

  // Localized UI strings + Live polling & context-dependent drawer JS
  h += F("<script>"
         "const L={");
  if (g_lang == LANG_DE) {
    h += F("noSpool:'Keine Spule',placeSpool:'Spule auf die Waage legen',tapTare:'Tippen: Tara (0 g)',"
           "noTag:'Spule ohne NFC-Tag',noTagSub:'Tippen für Spule per ID',tapId:'Spule per ID',"
           "unkTag:'Unbekannter Tag',tapNew:'Neu / Kopieren',tapInfo:'Mehr Infos',tapOpt:'Gewichts-Optionen',"
           "netW:'NETTOGEWICHT',grossW:'GEWICHT',stable:'Stabil',measuring:'Misst…',offline:'Waage aus',"
           "moreInfo:'Mehr Infos',weightOpts:'Gewichts-Optionen',spoolById:'Spule per ID',newCopy:'Neu / Kopieren',"
           "save:'Gewicht speichern',tare:'Tara (0 g)',full:'Als volle Spule',unlink:'Tag trennen',"
           "archive:'Archivieren',freeTag:'NFC-Tag beim Archivieren freigeben',"
           "enterId:'Spoolman-ID eingeben',loadAssign:'Laden / Zuweisen',newFromFil:'Neu aus Filament',"
           "filId:'Filament-ID',initW:'Anfangsgewicht (g)',create:'Spule anlegen',"
           "activeSp:'Aktive Spulen',archSp:'Archivierte Spulen',fromDb:'Aus Datenbank',"
           "openSpools:'In Spulen-Übersicht öffnen',bagW:'Beutelgewicht',autoW:'Auto-Wiegen',"
           "vendor:'Hersteller',material:'Material',location:'Lagerort',stored:'Gespeichert',tareW:'Leergewicht',"
           "on:'Ein',off:'Aus',tareOk:'Tara auf 0 g gesetzt'};");
  } else if (g_lang == LANG_FR) {
    h += F("noSpool:'Aucune bobine',placeSpool:'Poser une bobine sur la balance',tapTare:'Toucher : Tare (0 g)',"
           "noTag:'Bobine sans tag NFC',noTagSub:'Toucher pour Bobine par ID',tapId:'Bobine par ID',"
           "unkTag:'Tag inconnu',tapNew:'Nouveau / Copier',tapInfo:'Plus d\'infos',tapOpt:'Options de poids',"
           "netW:'POIDS NET',grossW:'POIDS',stable:'Stable',measuring:'Mesure…',offline:'Balance off',"
           "moreInfo:'Plus d\'infos',weightOpts:'Options de poids',spoolById:'Bobine par ID',newCopy:'Nouveau / Copier',"
           "save:'Enregistrer le poids',tare:'Tare (0 g)',full:'Bobine pleine',unlink:'Dissocier le tag',"
           "archive:'Archiver',freeTag:'Libérer le tag NFC lors de l\'archivage',"
           "enterId:'Saisir l\'ID Spoolman',loadAssign:'Charger / Assigner',newFromFil:'Nouveau depuis filament',"
           "filId:'ID filament',initW:'Poids initial (g)',create:'Créer bobine',"
           "activeSp:'Bobines actives',archSp:'Bobines archivées',fromDb:'Depuis la base',"
           "openSpools:'Ouvrir la liste des bobines',bagW:'Poids du sac',autoW:'Pesée auto',"
           "vendor:'Fabricant',material:'Matériau',location:'Emplacement',stored:'Enregistré',tareW:'Tare bobine',"
           "on:'Activé',off:'Désactivé',tareOk:'Tare réglée à 0 g'};");
  } else {
    h += F("noSpool:'No spool',placeSpool:'Place a spool on the scale',tapTare:'Click: Tare (0 g)',"
           "noTag:'Spool without NFC tag',noTagSub:'Click for Spool by ID',tapId:'Spool by ID',"
           "unkTag:'Unknown NFC tag',tapNew:'New / Copy',tapInfo:'More Info',tapOpt:'Weight Options',"
           "netW:'NET WEIGHT',grossW:'WEIGHT',stable:'Stable',measuring:'Measuring…',offline:'Scale off',"
           "moreInfo:'More Info',weightOpts:'Weight Options',spoolById:'Spool by ID',newCopy:'New / Copy',"
           "save:'Save Weight',tare:'Tare (0 g)',full:'Set Full Spool',unlink:'Unlink Tag',"
           "archive:'Archive',freeTag:'Release NFC tag when archiving',"
           "enterId:'Enter Spoolman ID',loadAssign:'Load / Assign',newFromFil:'New from Filament',"
           "filId:'Filament ID',initW:'Initial weight (g)',create:'Create Spool',"
           "activeSp:'Active Spools',archSp:'Archived Spools',fromDb:'New from Database',"
           "openSpools:'Open Spools list',bagW:'Bag weight',autoW:'Auto-Weight',"
           "vendor:'Manufacturer',material:'Material',location:'Location',stored:'Stored',tareW:'Empty spool',"
           "on:'On',off:'Off',tareOk:'Scale tared to 0 g'};");
  }

  h += F(R"JS(
let D=null,openPanel='',hist=[];
function esc(s){return String(s==null?'':s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function fgFor(hex){const c=parseInt(hex||'181B22',16);const r=(c>>16)&255,g=(c>>8)&255,b=c&255;return (0.299*r+0.587*g+0.114*b)>155?'#0b0d12':'#F3F4F6';}
function stateOf(d){if(!d)return 'empty';if(d.hasSpool&&d.spool)return 'spool';if(d.tagPresent)return 'unknown_tag';if(d.scaleReady&&d.grossG>5)return 'no_tag';return 'empty';}
function closeDrawer(){openPanel='';$('ng-drawer').classList.remove('open');$('ng-left').classList.remove('sel');$('ng-right').classList.remove('sel');}
function showDrawer(kind,title,html){openPanel=kind;$('dr-title').textContent=title;$('dr-body').innerHTML=html;$('dr-msg').textContent='';$('ng-drawer').classList.add('open');$('ng-left').classList.toggle('sel',kind==='info'||kind==='id'||kind==='newcopy');$('ng-right').classList.toggle('sel',kind==='weight');}
function openMoreInfo(){
  if(!D||!D.spool)return;const s=D.spool;
  const html='<div class="rows">'
    +'<div class="row"><span class="k">'+L.vendor+'</span><span class="v">'+esc(s.vendor||'—')+'</span></div>'
    +'<div class="row"><span class="k">'+L.material+'</span><span class="v">'+esc(s.material||'—')+' · '+esc(s.name||'—')+'</span></div>'
    +'<div class="row"><span class="k">'+L.location+'</span><span class="v">'+esc(s.location||'—')+'</span></div>'
    +'<div class="row"><span class="k">'+L.stored+'</span><span class="v">'+Math.round(s.remainingG)+' / '+Math.round(s.totalG)+' g</span></div>'
    +'<div class="row"><span class="k">'+L.tareW+'</span><span class="v">'+Math.round(s.spoolWeightG)+' g</span></div></div>'
    +'<label class="check" style="margin:12px 0"><input type="checkbox" id="mi-free" checked><span>'+L.freeTag+'</span></label>'
    +'<div class="ng-inline">'
    +'<button type="button" class="quiet" onclick="doUnlink()">'+L.unlink+'</button>'
    +'<button type="button" class="danger" onclick="doArchive()">'+L.archive+'</button>'
    +(s.pageUrl?'<a class="quiet" style="text-decoration:none;display:inline-flex;align-items:center;padding:8px 14px;border-radius:10px;border:1px solid var(--line)" href="'+esc(s.pageUrl)+'" target="_blank" rel="noopener">'+esc(D.backendName||'Backend')+' &#8599;</a>':'')
    +'</div>';
  showDrawer('info',L.moreInfo+' · #'+s.id,html);
}
function openWeightOpts(){
  if(!D||!D.spool)return;
  const html='<div class="rows" style="margin-bottom:12px">'
    +'<div class="row"><span class="k">'+L.bagW+'</span><span class="v">'+Math.round(D.bagG||0)+' g</span></div>'
    +'<div class="row"><span class="k">'+L.autoW+'</span><span class="v">'+(D.autoWeight?L.on:L.off)+'</span></div></div>'
    +'<div class="ng-inline">'
    +'<button type="button" onclick="doSave()">'+L.save+'</button>'
    +'<button type="button" class="quiet" onclick="doFull()">'+L.full+'</button>'
    +'<button type="button" class="quiet" onclick="doTare()">'+L.tare+'</button>'
    +'<button type="button" class="danger" onclick="doArchive(true)">'+L.archive+'</button></div>';
  showDrawer('weight',L.weightOpts,html);
}
function assignFormsHtml(showNewCopyMenu){
  let m='';
  if(showNewCopyMenu){
    m='<div class="ng-menu">'
      +'<button type="button" class="ng-mbtn" onclick="document.getElementById(\'cr-fid\').focus()"><b>'+L.newFromFil+'</b><span>'+L.filId+' + '+L.initW+'</span></button>'
      +'<button type="button" class="ng-mbtn" onclick="document.getElementById(\'as-id\').focus()"><b>'+L.enterId+'</b><span>'+L.loadAssign+'</span></button>'
      +'<a class="ng-mbtn" style="text-decoration:none" href="/spools"><b>'+L.activeSp+'</b><span>'+L.openSpools+'</span></a>'
      +'<a class="ng-mbtn" style="text-decoration:none" href="/spools"><b>'+L.archSp+'</b><span>'+L.openSpools+'</span></a>'
      +'<a class="ng-mbtn" style="text-decoration:none" href="/tags"><b>'+L.fromDb+'</b><span>NFC / Tags</span></a></div>';
  }
  return m+'<div class="grid">'
    +'<div class="field"><label>'+L.enterId+'</label><div class="inrow">'
    +'<input type="number" id="as-id" min="1" placeholder="ID">'
    +'<button type="button" onclick="doAssign()">'+L.loadAssign+'</button></div></div>'
    +'<div class="field"><label>'+L.newFromFil+'</label><div class="inrow">'
    +'<input type="number" id="cr-fid" min="1" placeholder="'+L.filId+'">'
    +'<input type="number" id="cr-wt" min="1" value="1000" placeholder="'+L.initW+'">'
    +'<button type="button" onclick="doCreate()">'+L.create+'</button></div></div></div>';
}
function doTare(){post('/api/scale/tare','').then(r=>{flash('sc-msg',r.ok?L.tareOk:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);poll();});}
function doSave(){post('/api/scale/save','').then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doFull(){post('/api/scale/full','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doUnlink(){post('/api/scale/unlink','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doArchive(defFree){const cb=$('mi-free');const free=cb?cb.checked:(defFree!==false);post('/api/scale/archive',JSON.stringify({freeTag:free})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doAssign(){const id=+$('as-id').value;if(!id){flash('dr-msg','Enter a valid Spool ID',true,3000);return;}post('/api/scale/assign',JSON.stringify({id:id})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doCreate(){const fid=+$('cr-fid').value,wt=+$('cr-wt').value||1000;if(!fid){flash('dr-msg','Enter a Filament ID',true,3000);return;}post('/api/scale/create',JSON.stringify({filamentId:fid,initialWeight:wt})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function render(d){
  D=d;const st=stateOf(d);
  const lc=$('ng-left'),sid=$('sp-id'),l1=$('sp-l1'),l2=$('sp-l2'),sub=$('sp-sub'),mat=$('sp-mat'),hint=$('sp-hint');
  if(st==='spool'){
    const s=d.spool,hex=(s.colorHex||'3B82F6').replace('#',''),fg=fgFor(hex);
    lc.style.background='#'+hex;lc.style.color=fg;lc.style.borderColor='rgba(255,255,255,.15)';
    $('sp-kick').style.color=fg;sid.style.display='inline-flex';sid.textContent='#'+s.id;
    l1.textContent=s.vendor||'—';l2.style.display='block';l2.textContent=s.name||'—';
    sub.textContent=s.location||'';mat.style.display='inline-flex';mat.textContent=s.material||'—';
    hint.textContent=L.tapInfo;
  }else{
    lc.style.background='#181B22';lc.style.color='#F3F4F6';lc.style.borderColor='#2A2F3A';
    $('sp-kick').style.color='#8B92A0';sid.style.display='none';l2.style.display='none';mat.style.display='none';
    if(st==='unknown_tag'){l1.textContent=L.unkTag;sub.textContent='UID: '+(d.tagUid||'—');hint.textContent=L.tapNew;}
    else if(st==='no_tag'){l1.textContent=L.noTag;sub.textContent=L.noTagSub;hint.textContent=L.tapId;}
    else{l1.textContent=L.noSpool;sub.textContent=L.placeSpool;hint.textContent='';}
  }
  const wtReady=d.scaleFitted&&d.scaleReady;
  const val=st==='spool'?d.netG:d.grossG;
  $('wt-kick').textContent=(st==='spool')?L.netW:L.grossW;
  $('wt-num').textContent=wtReady?Math.round(val):'---';
  const stab=$('wt-stab'),stxt=$('wt-stab-t');
  if(!wtReady){stab.style.display='none';hist=[];}
  else{
    hist.push(d.grossG);if(hist.length>3)hist.shift();
    const spread=hist.length>=2?Math.max(...hist)-Math.min(...hist):99;
    if(spread<=1.5){stab.style.display='inline-flex';stxt.textContent=L.stable;}
    else{stab.style.display='none';}
  }
  let pct=0;if(st==='spool'&&d.spool.totalG>0){pct=Math.max(0,Math.min(100,Math.round(d.netG*100/d.spool.totalG)));}
  $('wt-bar').style.width=(st==='spool'&&wtReady?pct:0)+'%';
  $('wt-pct').textContent=(st==='spool'&&wtReady)?(pct+' %'):'-- %';
  $('btn-save').disabled=!(st==='spool'&&wtReady);
}
function poll(){fetch('/api/scale/live',{cache:'no-store'}).then(r=>r.json()).then(render).catch(()=>{});}
poll();setInterval(poll,900);
$('dr-close').addEventListener('click',closeDrawer);
$('btn-save').addEventListener('click',e=>{e.stopPropagation();doSave();});
$('ng-left').addEventListener('click',()=>{
  const st=stateOf(D);
  if(st==='spool'){if(openPanel==='info')closeDrawer();else openMoreInfo();}
  else if(st==='unknown_tag'){if(openPanel==='newcopy')closeDrawer();else showDrawer('newcopy',L.newCopy,assignFormsHtml(true));}
  else{if(openPanel==='id')closeDrawer();else showDrawer('id',L.spoolById,assignFormsHtml(false));}
});
$('ng-right').addEventListener('click',()=>{
  const st=stateOf(D);
  if(st==='spool'){if(openPanel==='weight')closeDrawer();else openWeightOpts();}
  else{doTare();}
});
</script>)JS");
  return h;
}

static void routes(WebServer &srv) {
  srv.on("/api/scale/live", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_OPEN, label())) return;
    srv.send(200, "application/json", scaleLiveJson());
  });

  srv.on("/api/scale/tare", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!g_scale_fitted || !scale_ready || !scaleHardwarePresent()) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"Scale not ready\"}");
      return;
    }
    const int32_t raw = scaleHardwareReadRaw();
    saveTareOffset(raw, "WebUI TARE");
    scale_weight_g = 0.0f;
    resetScaleFilter();
    logSDf("Web: TARE applied (raw=%d)", (int)raw);
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/scale/save", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!sm_found || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No spool selected\"}");
      return;
    }
    const float net = currentNetWeight();
    const int code = patchSpoolmanWeight(net, true);
    if (code >= 200 && code < 300) {
      mainScreenWeightSaved();
      srv.send(200, "application/json", String("{\"ok\":true,\"savedG\":") + String(net, 1) + "}");
    } else {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Backend HTTP ") + code + "\"}");
    }
  });

  srv.on("/api/scale/full", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!sm_found || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No spool selected\"}");
      return;
    }
    const float net = currentNetWeight();
    patchInitialWeight(net);
    patchSpoolmanWeight(net, true);
    mainScreenWeightSaved();
    srv.send(200, "application/json", String("{\"ok\":true,\"initialG\":") + String(net, 1) + "}");
  });

  srv.on("/api/scale/unlink", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if ((!sm_found && !sm_archived) || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No spool selected\"}");
      return;
    }
    unlinkTagOnReader(sm_id, true);
    if (tagBindingFailedOnNetwork()) {
      srv.send(502, "application/json", "{\"ok\":false,\"error\":\"Network error\"}");
      return;
    }
    sm_found = false;
    sm_archived = false;
    sm_id = 0;
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/scale/archive", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!sm_found || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No spool selected\"}");
      return;
    }
    JsonDocument doc;
    deserializeJson(doc, srv.arg("plain"));
    const bool freeTag = doc["freeTag"] | true;
    const int id = sm_id;
    if (!patchArchiveSpool()) {
      srv.send(502, "application/json", "{\"ok\":false,\"error\":\"Archive failed\"}");
      return;
    }
    if (freeTag && activeTagUid()[0]) {
      unlinkTagOnReader(id, true);
    }
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/scale/assign", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const int id = doc["id"] | 0;
    if (id <= 0) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid spool ID\"}");
      return;
    }
    const char *uid = activeTagUid();
    if (uid[0]) {
      if (!patchSpoolTag(id, uid)) {
        srv.send(409, "application/json", "{\"ok\":false,\"error\":\"Could not link tag\"}");
        return;
      }
    }
    querySpoolmanById(id);
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/scale/create", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const int fid = doc["filamentId"] | 0;
    const float initW = doc["initialWeight"] | 1000.0f;
    if (fid <= 0) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid filament ID\"}");
      return;
    }
    int newId = 0;
    const float rem = scale_ready ? currentNetWeight() : initW;
    const int code = backendCreateSpool(cfg_spoolman_base, 0, fid, initW, 0.0f, rem, &newId, 8000);
    if (code < 200 || code >= 300 || newId <= 0) {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Create failed (HTTP ") + code + ")\"}");
      return;
    }
    const char *uid = activeTagUid();
    if (uid[0]) patchSpoolTag(newId, uid);
    querySpoolmanById(newId);
    srv.send(200, "application/json", String("{\"ok\":true,\"id\":") + newId + "}");
  });
}

const WebPage PAGE_SCALE_LIVE = {
  "/scale", label, GATE_OPEN, nullptr,
  body, routes
};
