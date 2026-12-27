// Headless / Remote Display Scale page (/scale): mirrors the NG two-card main
// screen (Spool card + Live Net Weight card) so the scale can be operated fully
// from any browser even without a display or if the display is damaged.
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
  h.reserve(11000);
  h += F("<style>"
         ".sc-grid{display:grid;grid-template-columns:1fr 1fr;gap:16px;align-items:stretch}"
         "@media(max-width:760px){.sc-grid{grid-template-columns:1fr}}"
         ".sc-card{border-radius:16px;padding:22px;display:flex;flex-direction:column;justify-content:space-between;"
         "min-height:290px;border:1px solid var(--line);background:var(--surface);position:relative;overflow:hidden}"
         ".sc-spool{cursor:pointer;transition:transform .12s,border-color .15s}"
         ".sc-spool:hover{border-color:var(--accent)}"
         ".sc-kicker{font-size:12px;font-weight:700;letter-spacing:.08em;text-transform:uppercase;opacity:.8}"
         ".sc-title{font-size:26px;font-weight:700;line-height:1.18;margin:8px 0 4px}"
         ".sc-sub{font-size:16px;opacity:.92;line-height:1.35}"
         ".sc-meta{display:flex;flex-wrap:wrap;gap:8px;margin-top:14px}"
         ".sc-chip{display:inline-flex;align-items:center;padding:4px 10px;border-radius:999px;"
         "font-size:12.5px;font-weight:600;background:rgba(0,0,0,.28);border:1px solid rgba(255,255,255,.16)}"
         ".sc-wt-val{font-size:56px;font-weight:700;line-height:1;letter-spacing:-.02em;margin:12px 0 6px;color:var(--ink)}"
         ".sc-wt-val small{font-size:24px;font-weight:500;color:var(--ink-soft);margin-left:4px}"
         ".sc-bar{height:10px;border-radius:999px;background:var(--surface-2);border:1px solid var(--line-soft);overflow:hidden;margin:14px 0 6px}"
         ".sc-bar i{display:block;height:100%;width:0;background:#3B82F6;border-radius:999px;transition:width .25s}"
         ".sc-pct{font-size:18px;font-weight:600;color:var(--ink-2);margin-bottom:16px}"
         ".sc-save{width:100%;padding:13px 16px;border-radius:12px;font-size:15px;font-weight:700;"
         "background:#22C55E;border-color:#22C55E;color:#052e16}"
         ".sc-save:hover:not(:disabled){filter:brightness(1.06)}"
         ".sc-save:disabled{opacity:.45;cursor:not-allowed}"
         ".sc-actions{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px}"
         ".sc-panel{margin-top:16px;display:none}"
         ".sc-panel.open{display:block}"
         ".sc-modal-bg{position:fixed;inset:0;background:rgba(0,0,0,.65);display:none;align-items:center;"
         "justify-content:center;z-index:40;padding:16px}"
         ".sc-modal-bg.open{display:flex}"
         ".sc-modal{background:var(--surface);border:1px solid var(--line);border-radius:16px;"
         "max-width:480px;width:100%;padding:20px;box-shadow:0 16px 40px rgba(0,0,0,.5)}"
         "</style>");

  h += F("<div class='sc-grid'>"
         // Left card: Spool
         "<div class='sc-card sc-spool' id='sc-spool'>"
         "<div><div class='sc-kicker' id='sp-kick'>");
  h += (g_lang == LANG_DE) ? F("SPULE") : (g_lang == LANG_FR ? F("BOBINE") : F("SPOOL"));
  h += F("</div><div class='sc-title' id='sp-vendor'>");
  h += T(STR_SLIM_NO_SPOOL);
  h += F("</div><div class='sc-sub' id='sp-name'>");
  h += T(STR_SLIM_NO_SPOOL_SUB);
  h += F("</div><div class='sc-meta' id='sp-meta'></div></div>"
         "<div class='sc-actions'>"
         "<button type='button' class='quiet' id='btn-info' disabled>");
  h += (g_lang == LANG_DE) ? F("Mehr Infos") : (g_lang == LANG_FR ? F("Plus d'infos") : F("More Info"));
  h += F("</button><button type='button' class='quiet' id='btn-pick'>");
  h += (g_lang == LANG_DE) ? F("Spule zuweisen / neu") : (g_lang == LANG_FR ? F("Assigner / Créer") : F("Assign / New Spool"));
  h += F("</button></div></div>"

         // Right card: Live Net Weight
         "<div class='sc-card'>"
         "<div><div class='sc-kicker' id='wt-kick'>");
  h += T(STR_SLIM_NET_WEIGHT);
  h += F("</div><div class='sc-wt-val'><span id='wt-num'>---</span><small>g</small></div>"
         "<div class='sc-bar'><i id='wt-bar'></i></div>"
         "<div class='sc-pct' id='wt-pct'>-- %</div></div>"
         "<div><button type='button' class='sc-save' id='btn-save' disabled>");
  h += T(STR_SLIM_SAVE_WEIGHT);
  h += F("</button><div class='sc-actions'>"
         "<button type='button' class='quiet' id='btn-tare'>");
  h += (g_lang == LANG_DE) ? F("Tara (0 g)") : (g_lang == LANG_FR ? F("Tare (0 g)") : F("Tare (0 g)"));
  h += F("</button><button type='button' class='quiet' id='btn-full' disabled>");
  h += (g_lang == LANG_DE) ? F("Als volle Spule") : (g_lang == LANG_FR ? F("Bobine pleine") : F("Set Full Spool"));
  h += F("</button></div><span class='msg' id='sc-msg'></span></div></div></div>");

  // Unknown tag / Assign / Create panel
  h += F("<div class='card wide sc-panel' id='pnl-assign'><h2>");
  h += (g_lang == LANG_DE) ? F("Spule laden, zuweisen oder anlegen")
     : (g_lang == LANG_FR ? F("Charger, assigner ou créer une bobine")
                          : F("Load, Assign or Create Spool"));
  h += F("</h2><p class='hint' id='as-hint' style='margin-bottom:12px'></p>"
         "<div class='grid'>"
         "<div class='field'><label>");
  h += (g_lang == LANG_DE) ? F("Bestehende Spule per ID laden / NFC-Tag zuweisen")
     : (g_lang == LANG_FR ? F("Charger / lier une bobine existante par ID")
                          : F("Load / Assign existing spool by ID"));
  h += F("</label><div class='inrow'>"
         "<input type='number' id='as-id' min='1' placeholder='Spool ID (e.g. 42)'>"
         "<button type='button' id='btn-as-go'>");
  h += (g_lang == LANG_DE) ? F("Zuweisen / Laden") : (g_lang == LANG_FR ? F("Assigner / Charger") : F("Assign / Load"));
  h += F("</button></div></div>"
         "<div class='field'><label>");
  h += (g_lang == LANG_DE) ? F("Neue Spule anlegen (Filament-ID &amp; Startgewicht g)")
     : (g_lang == LANG_FR ? F("Créer une nouvelle bobine (ID filament &amp; poids g)")
                          : F("Create new spool (Filament ID &amp; Initial weight g)"));
  h += F("</label><div class='inrow' style='flex-wrap:wrap;gap:8px'>"
         "<input type='number' id='cr-fid' min='1' placeholder='Filament ID' style='max-width:140px'>"
         "<input type='number' id='cr-wt' min='0' step='10' value='1000' placeholder='Initial g' style='max-width:130px'>"
         "<button type='button' id='btn-cr-go'>");
  h += (g_lang == LANG_DE) ? F("Anlegen") : (g_lang == LANG_FR ? F("Créer") : F("Create"));
  h += F("</button></div></div></div><span class='msg' id='as-msg'></span></div>");

  // More Info / Unlink / Archive modal
  h += F("<div class='sc-modal-bg' id='sc-modal'><div class='sc-modal'>"
         "<h2 id='mi-title' style='margin-top:0'>");
  h += (g_lang == LANG_DE) ? F("Spulen-Details") : (g_lang == LANG_FR ? F("Détails de la bobine") : F("Spool Details"));
  h += F("</h2><div class='rows' id='mi-rows' style='margin-bottom:14px'></div>"
         "<label class='check' style='margin-bottom:12px'>"
         "<span class='switch'><input type='checkbox' id='mi-free' checked><i></i></span><b>");
  h += (g_lang == LANG_DE) ? F("NFC-Tag beim Archivieren freigeben")
     : (g_lang == LANG_FR ? F("Libérer le tag NFC lors de l'archivage")
                          : F("Free NFC tag for reuse when archiving"));
  h += F("</b></label><div class='inrow' style='flex-wrap:wrap;gap:8px'>"
         "<button type='button' class='quiet' id='btn-unlink'>");
  h += (g_lang == LANG_DE) ? F("Tag trennen (Unlink)") : (g_lang == LANG_FR ? F("Délier le tag") : F("Unlink Tag"));
  h += F("</button><button type='button' class='quiet' id='btn-arch' style='border-color:var(--warn);color:var(--warn)'>");
  h += (g_lang == LANG_DE) ? F("Archivieren") : (g_lang == LANG_FR ? F("Archiver") : F("Archive"));
  h += F("</button><button type='button' id='btn-mi-close' style='margin-left:auto'>");
  h += (g_lang == LANG_DE) ? F("Schließen") : (g_lang == LANG_FR ? F("Fermer") : F("Close"));
  h += F("</button></div><span class='msg' id='mi-msg'></span></div></div>");

  h += F("<script>");
  h += webShellJsStrings();
  h += F("let LAST=null;"
         "function hexLum(hex){"
         "hex=(hex||'3B82F6').replace('#','');if(hex.length!==6)return 0.2;"
         "const r=parseInt(hex.slice(0,2),16),g=parseInt(hex.slice(2,4),16),b=parseInt(hex.slice(4,6),16);"
         "return(0.299*r+0.587*g+0.114*b)/255;}"
         "function paint(d){"
         "LAST=d;"
         "const card=$('sc-spool'),v=$('sp-vendor'),n=$('sp-name'),m=$('sp-meta'),k=$('sp-kick');"
         "if(d.hasSpool&&d.spool){"
         "const sp=d.spool,hex='#'+(sp.colorHex||'3B82F6').replace('#','');"
         "const darkText=hexLum(sp.colorHex)>0.62;"
         "card.style.background=hex;card.style.color=darkText?'#111827':'#F9FAFB';"
         "k.textContent=(sp.material||'SPOOL')+(d.archived?' · ARCHIVED':'');"
         "v.textContent=sp.vendor||('Spool #'+sp.id);"
         "n.textContent=sp.name||'';"
         "const chipBg=darkText?'rgba(255,255,255,.35)':'rgba(0,0,0,.32)';"
         "const chips=['#'+sp.id,sp.material,sp.location,'DB: '+Math.round(sp.remainingG)+' g'].filter(Boolean);"
         "m.innerHTML=chips.map(c=>'<span class=\"sc-chip\" style=\"background:'+chipBg+'\">'+c+'</span>').join('');"
         "$('btn-info').disabled=false;$('btn-save').disabled=!d.scaleReady||!d.backendOk;"
         "$('btn-full').disabled=!d.scaleReady||!d.backendOk;"
         "}else{"
         "card.style.background='';card.style.color='';"
         "k.textContent=d.tagPresent&&d.tagUid?'NFC TAG: '+d.tagUid:'SPOOL';"
         "v.textContent=d.lookupBusy?'Checking NFC...':(d.tagPresent?'Unknown NFC Tag':'No Spool');"
         "n.textContent=d.tagPresent?'Assign an existing spool ID or create a new spool below.':'Place a spool on the scale or pick one by ID.';"
         "m.innerHTML='';"
         "$('btn-info').disabled=true;$('btn-save').disabled=true;$('btn-full').disabled=true;"
         "if(d.tagPresent&&!d.lookupBusy)$('pnl-assign').classList.add('open');"
         "}"
         "const asHint=$('as-hint');"
         "if(asHint)asHint.textContent=d.tagUid?('Active NFC Tag UID: '+d.tagUid+' — assigning will link this tag to the spool.'):'No NFC tag detected — entering an ID loads the spool for manual weighing.';"
         "$('wt-num').textContent=d.scaleReady?Math.round(d.netG):'---';"
         "let pct=0;if(d.hasSpool&&d.spool&&d.spool.totalG>0){pct=Math.max(0,Math.min(100,Math.round(d.netG*100/d.spool.totalG)));}"
         "$('wt-bar').style.width=pct+'%';"
         "$('wt-pct').textContent=(d.hasSpool&&d.spool&&d.spool.totalG>0)?(pct+' % ('+Math.round(d.netG)+' / '+Math.round(d.spool.totalG)+' g)'):('Gross: '+(d.scaleReady?Math.round(d.grossG)+' g':'---'));"
         "}"
         "function poll(){if(document.hidden)return;"
         "fetch('/api/scale/live',{cache:'no-store'}).then(r=>r.json()).then(paint).catch(()=>{});}"
         "poll();setInterval(poll,750);document.addEventListener('visibilitychange',poll);"
         "function openInfo(){"
         "if(!LAST||!LAST.hasSpool||!LAST.spool)return;const sp=LAST.spool;"
         "const rows=[['ID','#'+sp.id],['Vendor',sp.vendor||'—'],['Name',sp.name||'—'],['Material',sp.material||'—'],"
         "['Location',sp.location||'—'],['Remaining',Math.round(sp.remainingG)+' / '+Math.round(sp.totalG)+' g'],"
         "['Empty Spool',Math.round(sp.spoolWeightG)+' g'],['Tag UID',LAST.tagUid||'—']];"
         "$('mi-rows').innerHTML=rows.map(r=>'<div class=\"row\"><span class=\"k\">'+r[0]+'</span><span class=\"v\">'+r[1]+'</span></div>').join('');"
         "$('sc-modal').classList.add('open');}"
         "$('btn-info').addEventListener('click',e=>{e.stopPropagation();openInfo();});"
         "$('sc-spool').addEventListener('click',()=>{if(LAST&&LAST.hasSpool)openInfo();});"
         "$('btn-mi-close').addEventListener('click',()=>$('sc-modal').classList.remove('open'));"
         "$('btn-pick').addEventListener('click',e=>{e.stopPropagation();$('pnl-assign').classList.toggle('open');});"
         "$('btn-save').addEventListener('click',()=>{"
         "post('/api/scale/save','').then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});});"
         "$('btn-tare').addEventListener('click',()=>{"
         "post('/api/scale/tare','').then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3000);poll();});});"
         "$('btn-full').addEventListener('click',()=>{"
         "post('/api/scale/full','').then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});});"
         "$('btn-unlink').addEventListener('click',()=>{"
         "post('/api/scale/unlink','').then(r=>{flash('mi-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok)setTimeout(()=>{$('sc-modal').classList.remove('open');poll();},600);});});"
         "$('btn-arch').addEventListener('click',()=>{"
         "const free=$('mi-free').checked;"
         "post('/api/scale/archive',JSON.stringify({freeTag:free})).then(r=>{flash('mi-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok)setTimeout(()=>{$('sc-modal').classList.remove('open');poll();},600);});});"
         "$('btn-as-go').addEventListener('click',()=>{"
         "const id=+$('as-id').value;if(!id){flash('as-msg','Enter a valid Spool ID',true,3000);return;}"
         "post('/api/scale/assign',JSON.stringify({id:id})).then(r=>{flash('as-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok)poll();});});"
         "$('btn-cr-go').addEventListener('click',()=>{"
         "const fid=+$('cr-fid').value,wt=+$('cr-wt').value||1000;if(!fid){flash('as-msg','Enter a Filament ID',true,3000);return;}"
         "post('/api/scale/create',JSON.stringify({filamentId:fid,initialWeight:wt})).then(r=>{flash('as-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok)poll();});});"
         "</script>");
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
