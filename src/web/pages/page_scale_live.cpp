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
#include "services/time_service.h"
#include "services/user_options.h"
#include "ui/date_display.h"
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
  doc["stable"]       = scaleIsStable();
  doc["raw"]          = (long)scaleLastRaw();
  doc["spreadG"]      = roundf(scaleSpreadG() * 100.0f) / 100.0f;
  doc["calFactor"]    = cal_factor;
  doc["canDried"]     = backendCanPatchLastDried();
  doc["canTareSpool"] = backendCanTareSpool();
  doc["grossG"]       = roundf(scale_weight_g * 10.0f) / 10.0f;
  doc["netG"]         = roundf(currentNetWeight() * 10.0f) / 10.0f;
  doc["bagG"]         = roundf(bag_weight_g * 10.0f) / 10.0f;
  doc["autoWeight"]   = g_auto_weight;
  doc["tagPresent"]   = tag_present;
  doc["tagUid"]       = activeTagUid();
  doc["lookupBusy"]   = lookupPending();
  doc["backendConfigured"] = backendIsConfigured();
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
    sp["lastDried"]   = sm_last_dried;
  }
  String out;
  serializeJson(doc, out);
  return out;
}

static String body() {
  String h;
  h.reserve(16000);
  h += F("<style>"
         ".ng-stage{background:var(--ground);border:1px solid var(--line);border-radius:18px;padding:16px;"
         "box-shadow:0 12px 32px rgba(0,0,0,.45)}"
         ".ng-grid{display:grid;grid-template-columns:1fr 1fr;gap:14px;align-items:stretch}"
         "@media(max-width:740px){.ng-grid{grid-template-columns:1fr}}"
         ".ng-card{border-radius:14px;padding:20px 22px;min-height:270px;display:flex;flex-direction:column;"
         "justify-content:space-between;background:var(--surface);border:1px solid var(--line);color:var(--ink);"
         "cursor:pointer;transition:border-color .15s,transform .1s;user-select:none}"
         ".ng-card:hover{border-color:var(--accent)}"
         ".ng-card.sel{border-color:var(--accent);box-shadow:0 0 0 2px color-mix(in srgb,var(--accent) 35%,transparent)}"
         ".ng-top{display:flex;align-items:center;justify-content:space-between;gap:8px}"
         ".ng-kick{font-size:12px;font-weight:700;letter-spacing:.08em;text-transform:uppercase;color:var(--ink-soft)}"
         ".ng-stab{display:inline-flex;align-items:center;gap:6px;padding:3px 9px;border-radius:999px;"
         "font-size:11.5px;font-weight:600;background:var(--surface-2);border:1px solid var(--line);color:var(--ink-soft)}"
         ".ng-stab i{width:7px;height:7px;border-radius:50%;display:inline-block;background:var(--ink-soft)}"
         ".ng-stab.ok{color:var(--good);border-color:color-mix(in srgb,var(--good) 35%,transparent);background:color-mix(in srgb,var(--good) 12%,transparent)}"
         ".ng-stab.ok i{background:var(--good)}"
         ".ng-stab.mv{color:var(--warn);border-color:color-mix(in srgb,var(--warn) 35%,transparent);background:color-mix(in srgb,var(--warn) 12%,transparent)}"
         ".ng-stab.mv i{background:var(--warn)}"
         ".ng-sp-main{margin:auto 0;display:flex;flex-direction:column;gap:4px}"
         ".ng-sp-line{font-size:22px;font-weight:700;line-height:1.22}"
         ".ng-sp-sub{font-size:14.5px;opacity:.88;margin-top:4px}"
         ".ng-sp-foot{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-top:14px}"
         ".ng-pill{display:inline-flex;align-items:center;padding:4px 10px;border-radius:999px;"
         "font-size:12px;font-weight:600;background:rgba(0,0,0,.28);border:1px solid rgba(255,255,255,.18)}"
         ".ng-tap{font-size:12px;opacity:.75}"
         ".ng-wt-val{font-size:54px;font-weight:700;line-height:1.02;letter-spacing:-.02em;margin:14px 0 6px;color:var(--ink)}"
         ".ng-wt-val small{font-size:22px;font-weight:500;color:var(--ink-soft);margin-left:5px}"
         ".ng-bar{height:10px;border-radius:999px;background:var(--surface-2);overflow:hidden;margin:14px 0 8px}"
         ".ng-bar i{display:block;height:100%;width:0;background:var(--accent);border-radius:999px;transition:width .25s}"
         ".ng-pct{font-size:20px;font-weight:600;color:var(--ink);margin-bottom:14px}"
         ".ng-save{width:100%;padding:12px 16px;border-radius:999px;font-size:15px;font-weight:700;"
         "background:var(--good);border:1px solid var(--good);color:#052e16;cursor:pointer}"
         ".ng-save:hover:not(:disabled){filter:brightness(1.06)}"
         ".ng-save:disabled{opacity:.4;cursor:not-allowed}"
         // No spool recognised: the pill is the display's hint ("Tap to Tare"),
         // tapping the card tares. Muted text like the display hint, not faded.
         ".ng-save.hint{background:var(--surface-2);border-color:var(--line);color:var(--ink-soft);opacity:1;cursor:pointer;font-weight:600;pointer-events:none}"
         // .ng-fb is the third child of the two-column .ng-grid, so it must span both columns.
         ".ng-fb{grid-column:1/-1;display:grid;grid-template-columns:1fr 1fr;gap:14px;margin-top:8px}"
         ".ng-fb .msg{grid-column:2;display:block;text-align:right;padding-right:6px}"
         "@media(max-width:740px){.ng-fb{grid-template-columns:1fr}.ng-fb .msg{grid-column:1}}"
         ".ng-drawer{margin-top:16px;display:none}"
         ".ng-drawer.open{display:block}"
         ".ng-dhead{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:12px}"
         ".ng-dhead h2{margin:0}"
         ".ng-menu{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:10px;margin-bottom:14px}"
         ".ng-mbtn{text-align:left;padding:12px 14px;border-radius:12px;background:var(--surface-2);"
         "border:1px solid var(--line);color:var(--ink);cursor:pointer;display:flex;flex-direction:column;gap:3px}"
         ".ng-mbtn:hover{border-color:var(--accent)}"
         ".ng-mbtn b{font-size:14px}.ng-mbtn span{font-size:12px;color:var(--ink-soft)}"
         ".ng-inline{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}"
         ".ng-banner{display:none;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;"
         "padding:12px 16px;margin-bottom:14px;border-radius:14px;"
         "background:rgba(239,68,68,.14);border:1px solid rgba(239,68,68,.45);color:#fca5a5;font-size:13.5px}"
         ".ng-banner b{color:#fef2f2}"
         ".ng-banner a{color:#ffffff;background:color-mix(in srgb,var(--bad) 28%,transparent);border:1px solid color-mix(in srgb,var(--bad) 55%,transparent);"
         "padding:6px 12px;border-radius:9px;text-decoration:none;font-weight:600;font-size:12.5px;white-space:nowrap}"
         ".ng-pick-head{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:12px;flex-wrap:wrap}"
         ".ng-pick-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(175px,1fr));gap:8px;max-height:320px;overflow-y:auto;padding-right:2px}"
         ".ng-pick-btn{display:flex;align-items:center;gap:10px;padding:10px 12px;border-radius:12px;text-align:left;"
         "background:var(--surface-2);border:1px solid var(--line);color:var(--ink);cursor:pointer;font:inherit}"
         ".ng-pick-btn:hover{border-color:var(--accent);background:var(--hover)}"
         ".ng-sw{width:18px;height:18px;border-radius:50%;flex:none;border:1px solid rgba(255,255,255,.25)}"
         ".ng-pick-meta{min-width:0;display:flex;flex-direction:column;gap:2px}"
         ".ng-pick-meta b{font-size:13.5px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
         ".ng-pick-meta span{font-size:11.5px;color:var(--ink-soft)}"
         ".ng-sum{display:flex;align-items:center;gap:12px;padding:12px 14px;border-radius:12px;"
         "background:var(--surface-2);border:1px solid var(--line);margin-bottom:14px}"
         // The save pill's label: dark on NG Dark's bright green (unchanged), light on
         // the darker greens of the light themes.
         ":root[data-theme=light] .ng-save:not(.hint),:root[data-theme$=_light] .ng-save:not(.hint){color:#ffffff}"
         // The backend banner's pale red and near-white text is made for dark
         // grounds; on the light themes it takes the theme's red and ink.
         ":root[data-theme=light] .ng-banner,:root[data-theme$=_light] .ng-banner{color:var(--bad)}"
         ":root[data-theme=light] .ng-banner b,:root[data-theme$=_light] .ng-banner b,:root[data-theme=light] .ng-banner a,:root[data-theme$=_light] .ng-banner a{color:var(--ink)}"
         "</style>");

  // 1:1 NG 2-Card Display Stage
  h += F("<div class='ng-stage'>"
         "<div class='ng-banner' id='ng-be-warn'><div><b id='ng-be-t'></b> <span id='ng-be-s'></span></div>"
         "<a href='/config#sec-backend' id='ng-be-a'></a></div>"
         "<div class='ng-grid'>"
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
  h += F("</button></div>"
         // Tare / save feedback sits directly under the right (weight) card,
         // right-aligned with it (same two-column grid as the cards).
         "<div class='ng-fb'><span class='msg' id='sc-msg'></span></div></div></div>");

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
    h += F("noSpool:'Keine Spule',placeSpool:'Spule auf die Waage legen',tapTare:'Tippen zum Tarieren',"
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
           "on:'Ein',off:'Aus',tareOk:'Tara auf 0 g gesetzt',beDown:'Keine Verbindung zum Backend',beDownSub:'Server / Netzwerk prüfen',beOpen:'Backend-Einstellungen',pickVendor:'1. Hersteller wählen',pickFil:'2. Filament wählen',pickConf:'3. Spule anlegen',back:'Zurück',search:'Suchen…',loading:'Lade Filamente…',noFils:'Keine Filamente gefunden',price:'Preis',filCount:'Filamente',refresh:'Aktualisieren',saveLbl:'GEWICHT SPEICHERN',dried:'Heute getrocknet',lastDried:'Zuletzt getrocknet',chgLoc:'Ändern',clrLoc:'Kein Lagerort',reactivate:'Reaktivieren',saveTareW:'Speichern'};");
  } else if (g_lang == LANG_FR) {
    h += F("noSpool:'Aucune bobine',placeSpool:'Poser une bobine sur la balance',tapTare:'Toucher pour tarer',"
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
           "on:'Activé',off:'Désactivé',tareOk:'Tare réglée à 0 g',beDown:'Serveur backend inaccessible',beDownSub:'Vérifiez le serveur / réseau',beOpen:'Paramètres backend',pickVendor:'1. Choisir un fabricant',pickFil:'2. Choisir un filament',pickConf:'3. Créer la bobine',back:'Retour',search:'Rechercher…',loading:'Chargement des filaments…',noFils:'Aucun filament trouvé',price:'Prix',filCount:'filaments',refresh:'Actualiser',saveLbl:'ENREGISTRER LE POIDS',dried:'Séchée aujourd\\'hui',lastDried:'Dernier séchage',chgLoc:'Modifier',clrLoc:'Aucun emplacement',reactivate:'Réactiver',saveTareW:'Enregistrer'};");
  } else {
    h += F("noSpool:'No spool',placeSpool:'Place a spool on the scale',tapTare:'Tap to Tare',"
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
           "on:'On',off:'Off',tareOk:'Scale tared to 0 g',beDown:'Backend unreachable',beDownSub:'Please check server / network',beOpen:'Backend Settings',pickVendor:'1. Choose Manufacturer',pickFil:'2. Choose Filament',pickConf:'3. Create Spool',back:'Back',search:'Search…',loading:'Loading filaments…',noFils:'No filaments found',price:'Price',filCount:'filaments',refresh:'Refresh',saveLbl:'TAP TO SAVE WEIGHT',dried:'Dried today',lastDried:'Last dried',chgLoc:'Change',clrLoc:'No location',reactivate:'Reactivate',saveTareW:'Save'};");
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
  const tareCtrl=D.canTareSpool
    ?('<input type="number" id="mi-tw" min="0" max="2000" step="1" value="'+Math.round(s.spoolWeightG)+'" style="width:82px"> g '
      +'<button type="button" class="quiet" style="padding:4px 10px" onclick="doTareWeight()">'+L.saveTareW+'</button>')
    :(Math.round(s.spoolWeightG)+' g');
  const html='<div class="rows">'
    +'<div class="row"><span class="k">'+L.vendor+'</span><span class="v">'+esc(s.vendor||'—')+'</span></div>'
    +'<div class="row"><span class="k">'+L.material+'</span><span class="v">'+esc(s.material||'—')+' · '+esc(s.name||'—')+'</span></div>'
    +'<div class="row"><span class="k">'+L.location+'</span><span class="v">'+esc(s.location||'—')
      +' <button type="button" class="quiet" style="padding:4px 10px;margin-left:6px" onclick="openLocPicker()">'+L.chgLoc+'</button></span></div>'
    +'<div id="mi-locbox" style="display:none;margin:8px 0;padding:10px;border-radius:10px;background:var(--surface-2);border:1px solid var(--line)"></div>'
    +'<div class="row"><span class="k">'+L.lastDried+'</span><span class="v">'+esc(s.lastDried||'—')+'</span></div>'
    +'<div class="row"><span class="k">'+L.stored+'</span><span class="v">'+Math.round(s.remainingG)+' / '+Math.round(s.totalG)+' g</span></div>'
    +'<div class="row"><span class="k">'+L.tareW+'</span><span class="v">'+tareCtrl+'</span></div></div>'
    +'<label class="check" style="margin:12px 0"><input type="checkbox" id="mi-free" checked><span>'+L.freeTag+'</span></label>'
    +'<div class="ng-inline">'
    +(D.canDried&&!D.archived?'<button type="button" class="quiet" onclick="doDried()">'+L.dried+'</button>':'')
    +(D.archived?'<button type="button" onclick="doReactivate()">'+L.reactivate+'</button>':'')
    +'<button type="button" class="quiet" onclick="doUnlink()">'+L.unlink+'</button>'
    +(!D.archived?'<button type="button" class="danger" onclick="doArchive()">'+L.archive+'</button>':'')
    +(s.pageUrl?'<a class="quiet" style="text-decoration:none;display:inline-flex;align-items:center;padding:8px 14px;border-radius:10px;border:1px solid var(--line)" href="'+esc(s.pageUrl)+'" target="_blank" rel="noopener">'+esc(D.backendName||'Backend')+' &#8599;</a>':'')
    +'</div>';
  showDrawer('info',L.moreInfo+' · #'+s.id,html);
}
function doDried(){post('/api/scale/dried','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);if(r.ok)poll();});}
function doReactivate(){post('/api/scale/reactivate','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);if(r.ok){closeDrawer();poll();}});}
function doTareWeight(){const w=parseFloat(($('mi-tw')||{}).value||'');if(!isFinite(w)||w<0||w>2000){flash('dr-msg',WS.err,true,3000);return;}post('/api/scale/tare-weight',JSON.stringify({spoolWeight:w})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);if(r.ok)poll();});}
function openLocPicker(){
  const box=$('mi-locbox');if(!box)return;
  if(box.style.display==='block'){box.style.display='none';return;}
  box.style.display='block';box.innerHTML='<p class="hint">'+L.loading+'</p>';
  fetch('/api/scale/locations',{cache:'no-store'}).then(r=>r.json()).then(d=>{
    const items=(d&&d.items)||[];
    let h='<div class="ng-inline" style="margin-bottom:8px">'
      +'<input type="text" id="mi-loc-in" value="'+esc((D&&D.spool&&D.spool.location)||'')+'" placeholder="'+L.location+'" style="flex:1;min-width:140px">'
      +'<button type="button" onclick="saveLoc($(\'mi-loc-in\').value)">'+L.saveTareW+'</button>'
      +'<button type="button" class="quiet" onclick="saveLoc(\'\')">'+L.clrLoc+'</button></div>';
    if(items.length){
      h+='<div class="ng-inline">';
      items.forEach(loc=>{h+='<button type="button" class="quiet" style="padding:5px 10px" data-loc="'+esc(loc)+'" onclick="saveLoc(this.dataset.loc)">'+esc(loc)+'</button>';});
      h+='</div>';
    }
    box.innerHTML=h;
  }).catch(()=>{box.innerHTML='<p class="hint">'+WS.err+'</p>';});
}
function saveLoc(loc){post('/api/scale/location',JSON.stringify({location:loc||''})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);if(r.ok){const b=$('mi-locbox');if(b)b.style.display='none';poll();}});}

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
let FILS=null,PICK_V='',PICK_F=null;
function assignFormsHtml(showNewCopyMenu){
  let m='';
  if(showNewCopyMenu){
    m='<div class="ng-menu">'
      +'<button type="button" class="ng-mbtn" onclick="openFilPicker()"><b>'+L.newFromFil+'</b><span>'+L.vendor+' &#8594; Filament &#8594; '+L.create+'</span></button>'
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
    +'<button type="button" onclick="openFilPicker()">'+L.vendor+' &#8594; Filament &#8594; '+L.create+'</button></div></div></div>';
}
function openFilPicker(forceReload){
  PICK_V='';PICK_F=null;
  showDrawer('newcopy',L.newFromFil+' · '+L.pickVendor,'<p class="hint">'+L.loading+'</p>');
  if(FILS&&!forceReload){renderVendorStep();return;}
  fetch('/api/scale/filaments',{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(!d||!d.ok){$('dr-body').innerHTML='<p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    FILS=d.items||[];renderVendorStep();
  }).catch(()=>{$('dr-body').innerHTML='<p class="hint">'+WS.err+'</p>';});
}
function renderVendorStep(q){
  $('dr-title').textContent=L.newFromFil+' · '+L.pickVendor;
  const counts={};
  (FILS||[]).forEach(f=>{const v=f.vendor||'—';counts[v]=(counts[v]||0)+1;});
  const qq=(q||'').trim().toLowerCase();
  const vs=Object.keys(counts).sort((a,b)=>a.localeCompare(b)).filter(v=>!qq||v.toLowerCase().includes(qq));
  let h='<div class="ng-pick-head">'
    +'<input type="text" id="fp-q" value="'+esc(q||'')+'" placeholder="'+L.search+'" oninput="renderVendorStep(this.value)" style="flex:1;min-width:160px">'
    +'<button type="button" class="quiet" onclick="openFilPicker(true)">'+L.refresh+'</button></div>';
  if(!vs.length){h+='<p class="hint">'+L.noFils+'</p>';}
  else{
    h+='<div class="ng-pick-grid">';
    vs.forEach(v=>{
      h+='<button type="button" class="ng-pick-btn" onclick="pickVendor(this.dataset.v)" data-v="'+esc(v)+'">'
        +'<div class="ng-pick-meta"><b>'+esc(v)+'</b><span>'+counts[v]+' '+L.filCount+'</span></div></button>';
    });
    h+='</div>';
  }
  $('dr-body').innerHTML=h;
  const inp=$('fp-q');if(inp&&q){inp.focus();inp.setSelectionRange(q.length,q.length);}
}
function pickVendor(v){PICK_V=v;renderFilStep();}
function renderFilStep(){
  $('dr-title').textContent=L.newFromFil+' · '+L.pickFil;
  const list=(FILS||[]).filter(f=>(f.vendor||'—')===PICK_V).sort((a,b)=>(a.name||'').localeCompare(b.name||''));
  let h='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="renderVendorStep()">&#8592; '+L.back+'</button>'
    +'<span class="pill">'+esc(PICK_V)+'</span></div><div class="ng-pick-grid">';
  list.forEach((f,i)=>{
    const col=(f.color||'3B82F6').replace('#','');
    h+='<button type="button" class="ng-pick-btn" onclick="pickFil('+i+')">'
      +'<i class="ng-sw" style="background:#'+esc(col)+'"></i>'
      +'<div class="ng-pick-meta"><b>'+esc(f.name||'—')+'</b>'
      +'<span>'+esc(f.material||'—')+(f.weight?(' · '+Math.round(f.weight)+' g'):'')+'</span></div></button>';
  });
  h+='</div>';
  window._fpList=list;
  $('dr-body').innerHTML=h;
}
function pickFil(idx){
  const f=(window._fpList||[])[idx];if(!f)return;
  PICK_F=f;
  $('dr-title').textContent=L.newFromFil+' · '+L.pickConf;
  const col=(f.color||'3B82F6').replace('#','');
  const w=f.weight>0?Math.round(f.weight):1000;
  const sw=f.spoolWeight>0?Math.round(f.spoolWeight):0;
  const pr=f.price>0?f.price:'';
  $('dr-body').innerHTML='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="renderFilStep()">&#8592; '+L.back+'</button></div>'
    +'<div class="ng-sum"><i class="ng-sw" style="width:28px;height:28px;background:#'+esc(col)+'"></i>'
    +'<div class="ng-pick-meta"><b>'+esc(f.vendor||'—')+' · '+esc(f.name||'—')+'</b>'
    +'<span>'+esc(f.material||'—')+(f.id?' · #'+f.id:'')+'</span></div></div>'
    +'<div class="grid" style="margin-bottom:14px">'
    +'<div class="field"><label>'+L.initW+'</label><input type="number" id="cr-wt" min="1" value="'+w+'"></div>'
    +'<div class="field"><label>'+L.tareW+' (g)</label><input type="number" id="cr-tare" min="0" value="'+sw+'"></div>'
    +'<div class="field"><label>'+L.price+'</label><input type="number" id="cr-pr" min="0" step="0.01" value="'+esc(pr)+'" placeholder="0"></div></div>'
    +'<button type="button" id="cr-go" onclick="doCreate()">'+L.create+'</button>';
}
function doTare(){post('/api/scale/tare','').then(r=>{flash('sc-msg',r.ok?L.tareOk:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);poll();});}
function doSave(){post('/api/scale/save','').then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doFull(){post('/api/scale/full','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doUnlink(){post('/api/scale/unlink','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doArchive(defFree){const cb=$('mi-free');const free=cb?cb.checked:(defFree!==false);post('/api/scale/archive',JSON.stringify({freeTag:free})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doAssign(){const id=+$('as-id').value;if(!id){flash('dr-msg','Enter a valid Spool ID',true,3000);return;}post('/api/scale/assign',JSON.stringify({id:id})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doCreate(){if(!PICK_F){flash('dr-msg',WS.err,true,3000);return;}const wt=+$('cr-wt').value||1000,sw=+$('cr-tare').value||0,pr=+$('cr-pr').value||0;const btn=$('cr-go');if(btn)btn.disabled=true;post('/api/scale/create',JSON.stringify({filamentId:PICK_F.id||0,templateSpoolId:PICK_F.tpl||0,initialWeight:wt,spoolWeight:sw,price:pr})).then(r=>{if(btn)btn.disabled=false;flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function render(d){
  D=d;const st=stateOf(d);
  const bw=$('ng-be-warn');
  if(d.backendConfigured&&!d.backendOk){
    bw.style.display='flex';
    $('ng-be-t').textContent=L.beDown+(d.backendName?(' ('+d.backendName+')'):'');
    $('ng-be-s').textContent='— '+L.beDownSub;
    $('ng-be-a').textContent=L.beOpen;
  }else{bw.style.display='none';}
  const lc=$('ng-left'),sid=$('sp-id'),l1=$('sp-l1'),l2=$('sp-l2'),sub=$('sp-sub'),mat=$('sp-mat'),hint=$('sp-hint');
  if(st==='spool'){
    const s=d.spool,hex=(s.colorHex||'3B82F6').replace('#',''),fg=fgFor(hex);
    lc.style.background='#'+hex;lc.style.color=fg;lc.style.borderColor='rgba(255,255,255,.15)';
    $('sp-kick').style.color=fg;sid.style.display='inline-flex';sid.textContent='#'+s.id;
    l1.textContent=s.vendor||'—';l2.style.display='block';l2.textContent=s.name||'—';
    sub.textContent=s.location||'';mat.style.display='inline-flex';mat.textContent=s.material||'—';
    hint.textContent=L.tapInfo;
  }else{
    lc.style.background='var(--surface)';lc.style.color='var(--ink)';lc.style.borderColor='var(--line)';
    $('sp-kick').style.color='';sid.style.display='none';l2.style.display='none';mat.style.display='none';
    if(st==='unknown_tag'){l1.textContent=L.unkTag;sub.textContent='UID: '+(d.tagUid||'—');hint.textContent=L.tapNew;}
    else if(st==='no_tag'){l1.textContent=L.noTag;sub.textContent=L.noTagSub;hint.textContent=L.tapId;}
    else{l1.textContent=L.noSpool;sub.textContent=L.placeSpool;hint.textContent='';}
  }
  const wtReady=d.scaleFitted&&d.scaleReady;
  const val=st==='spool'?d.netG:d.grossG;
  $('wt-kick').textContent=(st==='spool')?L.netW:L.grossW;
  $('wt-num').textContent=wtReady?Math.round(val):'---';
  const stab=$('wt-stab'),stxt=$('wt-stab-t');
  if(wtReady&&d.stable){stab.style.display='inline-flex';stxt.textContent=L.stable;}
  else{stab.style.display='none';}
  let pct=0;if(st==='spool'&&d.spool.totalG>0){pct=Math.max(0,Math.min(100,Math.round(d.netG*100/d.spool.totalG)));}
  $('wt-bar').style.width=(st==='spool'&&wtReady?pct:0)+'%';
  $('wt-pct').textContent=(st==='spool'&&wtReady)?(pct+' %'):'-- %';
  const canSave=(st==='spool'&&wtReady);
  const sb=$('btn-save');
  sb.disabled=!canSave;
  // Without a recognised spool a tap on the right card tares, so the pill
  // shows the display's tare hint instead of "Tap to save weight".
  if(st==='spool'){sb.textContent=L.saveLbl;sb.classList.remove('hint');}
  else{sb.textContent=L.tapTare;sb.classList.add('hint');}
}
function poll(){fetch('/api/scale/live',{cache:'no-store'}).then(r=>r.json()).then(render).catch(()=>{});}
poll();setInterval(poll,900);
$('dr-close').addEventListener('click',closeDrawer);
$('btn-save').addEventListener('click',e=>{e.stopPropagation();doSave();});
$('ng-left').addEventListener('click',()=>{
  const st=stateOf(D);
  if(st==='spool'){if(openPanel==='info')closeDrawer();else openMoreInfo();}
  else if(st==='unknown_tag'){if(openPanel==='newcopy')closeDrawer();else showDrawer('newcopy',L.newCopy,assignFormsHtml(true));}
  else if(st==='no_tag'){if(openPanel==='id')closeDrawer();else showDrawer('id',L.spoolById,assignFormsHtml(false));}
  // No spool on the scale: a tap on the left card does nothing.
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

  srv.on("/api/scale/filaments", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!backendIsConfigured()) {
      srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Backend not configured\"}");
      return;
    }
    JsonDocument filter;
    filter[0]["id"] = true;
    filter[0]["filament"]["id"] = true;
    filter[0]["filament"]["name"] = true;
    filter[0]["filament"]["material"] = true;
    filter[0]["filament"]["color_hex"] = true;
    filter[0]["filament"]["weight"] = true;
    filter[0]["filament"]["spool_weight"] = true;
    filter[0]["filament"]["price"] = true;
    filter[0]["filament"]["vendor"]["name"] = true;

    JsonDocument raw;
    const int code = backendGetSpoolListJson(cfg_spoolman_base, true, raw, 8000, &filter);
    if (code < 200 || code >= 300 || !raw.is<JsonArray>()) {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Backend HTTP ") + code + "\"}");
      return;
    }

    JsonDocument out;
    out["ok"] = true;
    JsonArray items = out["items"].to<JsonArray>();
    static const int MAX_FILS = 250;
    int seenIds[MAX_FILS];
    int seenCount = 0;
    for (JsonObject sp : raw.as<JsonArray>()) {
      if (seenCount >= MAX_FILS) break;
      JsonObject fil = sp["filament"];
      if (fil.isNull()) continue;
      const int fid = fil["id"] | 0;
      const int tpl = sp["id"] | 0;
      if (fid > 0) {
        bool dup = false;
        for (int i = 0; i < seenCount; i++) {
          if (seenIds[i] == fid) { dup = true; break; }
        }
        if (dup) continue;
        seenIds[seenCount++] = fid;
      } else {
        seenIds[seenCount++] = -tpl;
      }
      JsonObject it = items.add<JsonObject>();
      it["id"]          = fid;
      it["tpl"]         = tpl;
      it["vendor"]      = fil["vendor"]["name"] | "—";
      it["name"]        = fil["name"] | "—";
      it["material"]    = fil["material"] | "";
      it["color"]       = fil["color_hex"] | "3B82F6";
      it["weight"]      = fil["weight"] | 1000.0f;
      it["spoolWeight"] = fil["spool_weight"] | 0.0f;
      it["price"]       = fil["price"] | 0.0f;
    }
    String json;
    serializeJson(out, json);
    srv.send(200, "application/json", json);
  });

  srv.on("/api/scale/create", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const int fid    = doc["filamentId"] | 0;
    const int tplId  = doc["templateSpoolId"] | 0;
    const float initW  = doc["initialWeight"] | 1000.0f;
    const float spoolW = doc["spoolWeight"] | 0.0f;
    const float price  = doc["price"] | 0.0f;
    if (fid <= 0 && tplId <= 0) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid filament\"}");
      return;
    }
    int newId = 0;
    float rem = initW;
    if (scale_ready) {
      const float tare = spoolW > 0.0f ? spoolW : g_spool_offset_g;
      rem = scale_weight_g - tare - bag_weight_g;
      if (rem < 0.0f) rem = 0.0f;
    }
    const int code = backendCreateSpool(cfg_spoolman_base, tplId, fid, initW, spoolW, rem, &newId, 8000);
    if (code < 200 || code >= 300 || newId <= 0) {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Create failed (HTTP ") + code + ")\"}");
      return;
    }
    if (price > 0.0f) backendPatchSpoolPrice(newId, price, initW);
    const char *uid = activeTagUid();
    if (uid[0]) patchSpoolTag(newId, uid);
    querySpoolmanById(newId);
    srv.send(200, "application/json", String("{\"ok\":true,\"id\":") + newId + "}");
  });

  srv.on("/api/scale/dried", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!sm_found || sm_archived || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No active spool\"}");
      return;
    }
    if (!backendCanPatchLastDried()) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"Backend does not support last dried\"}");
      return;
    }
    char iso[32];
    if (!nowIsoUtc(iso, sizeof(iso))) {
      srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Time not synced\"}");
      return;
    }
    const int code = backendPatchSpoolLastDried(cfg_spoolman_base, sm_id, iso, 5000);
    if (code >= 200 && code < 300) {
      char today[11], de_date[12];
      isoDayLocal(iso, today, sizeof(today));
      isoToDe(today, de_date, sizeof(de_date));
      strncpy(sm_last_dried, de_date, sizeof(sm_last_dried) - 1);
      sm_last_dried[sizeof(sm_last_dried) - 1] = '\0';
      srv.send(200, "application/json", String("{\"ok\":true,\"lastDried\":\"") + jsonEsc(sm_last_dried) + "\"}");
    } else {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Backend HTTP ") + code + "\"}");
    }
  });

  srv.on("/api/scale/locations", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!backendIsConfigured()) {
      srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Backend not configured\"}");
      return;
    }
    JsonDocument raw;
    const int code = backendGetLocationsJson(cfg_spoolman_base, raw, 5000);
    if (code < 200 || code >= 300) {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Backend HTTP ") + code + "\"}");
      return;
    }
    JsonDocument out;
    out["ok"] = true;
    JsonArray items = out["items"].to<JsonArray>();
    if (raw.is<JsonArray>()) {
      for (JsonVariant v : raw.as<JsonArray>()) {
        const char* name = v.is<const char*>() ? v.as<const char*>() : (v["name"] | "");
        if (name && name[0]) items.add(name);
      }
    }
    String resp;
    serializeJson(out, resp);
    srv.send(200, "application/json", resp);
  });

  srv.on("/api/scale/location", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if ((!sm_found && !sm_archived) || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No spool selected\"}");
      return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const char* loc = doc["location"] | "";
    const int code = backendPatchSpoolLocation(cfg_spoolman_base, sm_id, loc, 5000);
    if (code >= 200 && code < 300) {
      strncpy(sm_location_name, loc, sizeof(sm_location_name) - 1);
      sm_location_name[sizeof(sm_location_name) - 1] = '\0';
      srv.send(200, "application/json", "{\"ok\":true}");
    } else {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Backend HTTP ") + code + "\"}");
    }
  });

  srv.on("/api/scale/tare-weight", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if ((!sm_found && !sm_archived) || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No spool selected\"}");
      return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const float w = doc["spoolWeight"] | -1.0f;
    if (!isfinite(w) || w < 0.0f || w > 2000.0f) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid weight\"}");
      return;
    }
    patchSpoolWeight(w);
    sm_spool_weight = w;
    srv.send(200, "application/json", String("{\"ok\":true,\"spoolWeightG\":") + String(w, 1) + "}");
  });

  srv.on("/api/scale/reactivate", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!sm_archived || sm_id <= 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No archived spool\"}");
      return;
    }
    if (!reactivateSpool(currentNetWeight())) {
      srv.send(502, "application/json", "{\"ok\":false,\"error\":\"Reactivate failed\"}");
      return;
    }
    srv.send(200, "application/json", "{\"ok\":true}");
  });
}
const WebPage PAGE_SCALE_LIVE = {
  "/", label, GATE_OPEN, nullptr,
  body, routes
};
