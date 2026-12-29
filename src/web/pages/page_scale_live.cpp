// Headless / Remote Display Scale page (/): 1:1 mirror of the NG two-card
// display (Spool card + Live Net Weight card) with context-dependent action
// panel directly below the cards (never a modal overlay).
#include "web/pages/page_scale_live.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <math.h>
#include <esp_heap_caps.h>
#include "app/backend_switch.h"
#include "services/backend_guard_rules.h"
#include "services/backend_http.h"
#include <string.h>

#include "app/app_state.h"
#include "app/id_spool.h"
#include "app/spool_hold.h"
#include "hardware/scale.h"
#include "hardware/scale_state.h"
#include "hardware/sd_logger.h"
#include "services/auto_weight_state.h"
#include "services/backend.h"
#include "services/backend_api.h"
#include "services/filament_db.h"
#include "services/spoolman_actions.h"
#include "services/tag_create.h"
#include "services/time_service.h"
#include "services/user_options.h"
#include "ui/date_display.h"
#include "ui/main_screen.h"
#include "ui/spoolman_lookup.h"
#include "ui/tag_display.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() macro vs ArduinoJson template parameter T
#include "lang.h"

static char s_fdb_entries_maker[32] = "";
static char s_fdb_entries_mat[17]   = "";
static uint32_t s_fdb_entries_ms = 0;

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

// Short-lived answers for the Scale page's lists, in PSRAM only. Empty lists
// and errors are kept too; errors wait longer each time the backend fails.
struct ScaleWebCache {
  char* data = nullptr;
  size_t len = 0;
  int status = 0;
  uint32_t at = 0;
  uint32_t ttl = 0;
  uint32_t gen = 0;
  uint32_t writes = 0;
  uint8_t failures = 0;
  bool valid = false;
  bool unstored = false;
};
enum { SWC_ACTIVE, SWC_ARCHIVED, SWC_FILAMENTS, SWC_LOCATIONS, SWC_COUNT };
static ScaleWebCache s_web_cache[SWC_COUNT];
static constexpr size_t SWC_MAX_BYTES = 128 * 1024;

struct ScaleWebAllocator : ArduinoJson::Allocator {
  void* allocate(size_t n) override {
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(n);
  }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override {
    void* q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM);
    return q ? q : realloc(p, n);
  }
};
static ScaleWebAllocator s_web_alloc;

static void scaleCacheFree(ScaleWebCache& c) {
  if (c.data) heap_caps_free(c.data);
  c.data = nullptr;
  c.len = 0;
}

void scaleWebCacheTick() {
  // Expired lists give their memory back even if nobody asks again.
  for (auto& c : s_web_cache) {
    if (c.valid && (uint32_t)(millis() - c.at) >= c.ttl) {
      scaleCacheFree(c);
      c.valid = false;
    }
  }
}

static bool scaleCacheSend(WebServer& srv, int slot) {
  ScaleWebCache& c = s_web_cache[slot];
  if (c.gen != backendGeneration()) {
    scaleCacheFree(c);
    c.valid = false;
    c.failures = 0;
    c.gen = backendGeneration();
  }
  if (!c.valid) return false;
  const uint32_t age = millis() - c.at;
  // A successful write makes a good list stale, but never sooner than 2 s.
  const bool written = c.status == 200 && c.writes != backendWriteSequence() && age >= 2000;
  if (age >= c.ttl || written) {
    scaleCacheFree(c);
    c.valid = false;
    return false;
  }
  if (c.unstored) {
    srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Please try again in a moment\"}");
    return true;
  }
  srv.send(c.status, "application/json", c.data ? c.data : "{}");
  return true;
}

static void scaleCacheStore(WebServer& srv, int slot, int code, const String& json) {
  ScaleWebCache& c = s_web_cache[slot];
  scaleCacheFree(c);
  c.gen = backendGeneration();
  c.writes = backendWriteSequence();
  c.at = millis();
  c.valid = true;
  c.status = code ? 502 : 200;
  String bodyText;
  const char* text = json.c_str();
  size_t len = json.length();
  if (code) {
    if (c.failures < 255) c.failures++;
    c.ttl = backendBackoffMs(10000U, c.failures, 180000U);
    bodyText = String("{\"ok\":false,\"error\":\"Backend HTTP ") + code + "\"}";
    text = bodyText.c_str();
    len = bodyText.length();
  } else {
    c.failures = 0;
    c.ttl = slot == SWC_LOCATIONS ? 60000U : 15000U;
  }
  c.unstored = true;
  if (len <= SWC_MAX_BYTES) {
    c.data = (char*)heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c.data) {
      memcpy(c.data, text, len + 1);
      c.len = len;
      c.unstored = false;
    }
  }
  srv.send(c.status, "application/json", text);
  if (c.unstored) {
    // Too large or no PSRAM: do not refuse a user who reloads a large list
    // with a false error, but still pace the requests.
    c.ttl = code ? c.ttl : 5000U;
  }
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
  doc["lookupBusy"]   = lookupUiChecking();
  doc["liftedMs"]     = (unsigned long)spoolLiftedRemainingMs();
  doc["fdbOffered"]   = fdbOffered();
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
  h.reserve(20000);
  h += F("<style>"
         ".ng-stage{background:var(--ground);border:1px solid var(--line);border-radius:18px;padding:16px;"
         "box-shadow:0 12px 32px rgba(0,0,0,.45)}"
         ".ng-grid{display:grid;grid-template-columns:1fr 1fr;gap:14px;align-items:stretch}"
         "@media(max-width:740px){.ng-grid{grid-template-columns:1fr}}"
         ".ng-card{border-radius:14px;padding:20px 22px;min-height:270px;display:flex;flex-direction:column;"
         "justify-content:space-between;background:var(--surface);border:1px solid var(--line);color:var(--ink);"
         "cursor:pointer;transition:transform .12s,border-color .15s,box-shadow .15s;position:relative;overflow:hidden}"
         ".ng-card:hover{border-color:var(--accent);transform:translateY(-1px)}"
         ".ng-card.sel{box-shadow:0 0 0 2px var(--accent)}"
         ".ng-card.static{cursor:default}"
         ".ng-card.static:hover{border-color:var(--line);transform:none}"
         ".ng-top{display:flex;justify-content:space-between;align-items:center;gap:8px;margin-bottom:10px}"
         ".ng-kick{font-size:11px;font-weight:700;letter-spacing:.09em;text-transform:uppercase;color:var(--ink-soft)}"
         ".ng-pill{display:inline-flex;align-items:center;gap:6px;padding:3px 10px;border-radius:999px;"
         "font-size:11.5px;font-weight:600;background:var(--surface-2);border:1px solid var(--line-soft);color:var(--ink)}"
         ".ng-sp-line{font-size:21px;font-weight:650;line-height:1.25;word-break:break-word}"
         ".ng-sp-sub{font-size:13.5px;opacity:.85;margin-top:6px}"
         ".ng-sp-foot{display:flex;justify-content:space-between;align-items:center;gap:8px;margin-top:16px}"
         ".ng-tap{font-size:11.5px;opacity:.75}"
         ".ng-wt-val{display:flex;align-items:baseline;gap:8px;margin:8px 0 14px}"
         ".ng-wt-val span{font-size:58px;font-weight:750;line-height:1;letter-spacing:-.03em;font-variant-numeric:tabular-nums}"
         ".ng-wt-val small{font-size:22px;color:var(--ink-soft);font-weight:600}"
         ".ng-bar{height:10px;border-radius:999px;background:var(--surface-2);overflow:hidden;border:1px solid var(--line-soft)}"
         ".ng-bar i{display:block;height:100%;width:0%;background:var(--accent);border-radius:999px;transition:width .2s}"
         ".ng-pct{font-size:18px;font-weight:650;color:var(--ink-2);margin-top:10px;font-variant-numeric:tabular-nums}"
         ".ng-save{width:100%;margin-top:16px;padding:12px 16px;border-radius:999px;border:0;font-weight:700;"
         "font-size:14.5px;background:var(--good);color:var(--ground);cursor:pointer;transition:opacity .15s,background .15s}"
         ".ng-save:disabled{opacity:.38;cursor:default}"
         ".ng-save.hint{background:var(--surface-2);color:var(--ink);border:1px solid var(--line);font-weight:600;opacity:1}"
         ".ng-save.hint:hover:not(:disabled){border-color:var(--accent);background:var(--hover)}"
         ".ng-stab{display:none;align-items:center;gap:5px;font-size:11.5px;font-weight:600;color:var(--good)}"
         ".ng-stab i{width:7px;height:7px;border-radius:50%;background:var(--good)}"
         ".ng-drawer{margin-top:16px;display:none}"
         ".ng-drawer.open{display:block}"
         ".ng-dhead{display:flex;justify-content:space-between;align-items:center;gap:12px;margin-bottom:14px}.ng-dhead h2{flex:1;min-width:0}.ng-dhead.has-back h2{text-align:center}#dr-back{flex:0 0 auto}"
         ".ng-dhead h2{margin:0;font-size:14px;letter-spacing:.06em;text-transform:uppercase;color:var(--ink-soft)}"
         ".ng-menu{display:grid;grid-template-columns:repeat(auto-fit,minmax(210px,1fr));gap:10px;margin-bottom:6px}"
         ".ng-mbtn{display:flex;flex-direction:column;align-items:flex-start;gap:3px;padding:12px 14px;"
         "border-radius:12px;border:1px solid var(--line);background:var(--surface-2);color:var(--ink);"
         "cursor:pointer;text-align:left;transition:border-color .15s,background .15s}"
         ".ng-mbtn:hover{border-color:var(--accent);background:var(--hover)}"
         ".ng-mbtn b{font-size:13.5px;font-weight:600;color:var(--ink)}"
         ".ng-mbtn span{font-size:12px;color:var(--ink-soft)}"
         ".ng-inline{display:flex;flex-wrap:wrap;gap:8px;align-items:center}"
         ".ng-actions{display:flex;flex-wrap:wrap;gap:8px;align-items:center;width:100%}"
         ".ng-actions-r{margin-left:auto;display:flex;flex-wrap:wrap;gap:8px;align-items:center}"
         ".ng-pick-head{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin-bottom:12px}"
         ".ng-pick-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(210px,1fr));gap:8px;max-height:360px;overflow:auto;padding-right:2px}"
         ".ng-pick-btn{display:flex;align-items:center;gap:10px;padding:10px 12px;border-radius:10px;border:1px solid var(--line);"
         "background:var(--surface-2);color:var(--ink);cursor:pointer;text-align:left;transition:border-color .15s,background .15s}"
         ".ng-pick-btn:hover{border-color:var(--accent);background:var(--hover)}"
         ".ng-sw{width:18px;height:18px;border-radius:6px;flex:0 0 18px;border:1px solid rgba(255,255,255,.2)}"
         ".ng-pick-meta{min-width:0;display:flex;flex-direction:column;gap:2px}"
         ".ng-pick-meta b{font-size:13px;font-weight:600;color:var(--ink);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
         ".ng-pick-meta span{font-size:11.5px;color:var(--ink-soft);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
         ".ng-sum{display:flex;align-items:center;gap:12px;padding:12px 14px;border-radius:12px;background:var(--surface-2);"
         "border:1px solid var(--line);margin-bottom:14px}"
         ".ng-be-warn{display:none;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;"
         "margin-bottom:12px;padding:10px 14px;border-radius:12px;background:var(--warn-bg);border:1px solid var(--warn-line);"
         "color:var(--warn);font-size:13px}"
         ".ng-be-warn b{color:var(--ink)}"
         ".ng-be-warn a{color:var(--accent);font-weight:600;text-decoration:none;white-space:nowrap}"
         ".ng-be-warn a:hover{text-decoration:underline}"
         ".ng-lift{display:none;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;"
         "margin-bottom:12px;padding:10px 14px;border-radius:12px;background:var(--surface-2);border:1px solid var(--line);"
         "color:var(--ink-2);font-size:13px}"
         ".ng-fb{grid-column:2;text-align:right;min-height:1.2em}"
         "@media(max-width:740px){.ng-fb{grid-column:1;text-align:left}}"
         "</style>");

  h += F("<div class='ng-stage'>"
         "<div class='ng-be-warn' id='ng-be-warn'><span><b id='ng-be-t'></b> <span id='ng-be-s'></span></span>"
         "<a href='/config#sec-backend' id='ng-be-a'></a></div>"
         "<div class='ng-lift' id='ng-lift'><span id='ng-lift-t'></span>"
         "<button type='button' class='quiet' style='padding:5px 12px' id='ng-lift-b'></button></div>"
         "<div class='ng-grid'>"

         // Left Card: Spool
         "<div class='ng-card' id='ng-left' role='button' tabindex='0'>"
         "<div><div class='ng-top'><span class='ng-kick' id='sp-kick'>");
  h += (g_lang == LANG_DE) ? F("SPULE") : (g_lang == LANG_FR ? F("BOBINE") : F("SPOOL"));
  h += F("</span><span class='ng-pill' id='sp-id' style='display:none'></span></div>"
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
         "<div class='ng-fb'><span class='msg' id='sc-msg'></span></div></div></div>");

  // Context-dependent action panel directly BELOW the two cards (NO modal overlay)
  h += F("<div class='card wide ng-drawer' id='ng-pick'><div class='ng-dhead'><h2 id='pick-title'></h2></div><div id='pick-body'></div><span class='msg' id='pick-msg'></span></div><div class='card wide ng-drawer' id='ng-drawer'>"
         "<div class='ng-dhead'><button type='button' class='quiet' id='dr-back' hidden></button><h2 id='dr-title'></h2>"
         "<button type='button' class='quiet' id='dr-close'>&#10005;</button></div>"
         "<div id='dr-body'></div>"
         "<span class='msg' id='dr-msg'></span></div>");

  // Localized UI strings + Live polling & context-dependent drawer JS
  h += F("<script>"
         "const L={");
  if (g_lang == LANG_DE) {
    h += F("noSpool:'Keine Spule',placeSpool:'Spule auf die Waage legen',tapTare:'Tippen zum Tarieren',"
           "unkTag:'Unbekannter Tag',checking:'Prüfe NFC...',noTag:'Spule ohne Tag',noTagSub:'Tippen zum Zuweisen',"
           "tapInfo:'Mehr Infos',tapNew:'Tippen für Neu / Zuweisen',tapId:'Tippen für Neu / Zuweisen',"
           "netW:'NETTOGEWICHT',grossW:'BRUTTOGEWICHT',stable:'Stabil',saveLbl:'Tippen zum Speichern',"
           "moreInfo:'Mehr Infos',weightOpts:'Gewichts-Optionen',newCopy:'Neu / Kopieren',spoolById:'Spule zuweisen',"
           "vendor:'Hersteller',material:'Material',location:'Lagerort',lastDried:'Zuletzt getrocknet',stored:'Gespeichert',"
           "tareW:'Leergewicht',freeTag:'NFC-Tag ebenfalls lösen',unlink:'Tag lösen',archive:'Archivieren',"
           "dried:'Heute getrocknet',reactivate:'Reaktivieren',chgLoc:'Ändern',clrLoc:'Leeren',saveTareW:'Speichern',"
           "save:'Gewicht speichern',full:'Als voll speichern (100%)',tare:'Tarieren (0 g)',"
           "bagW:'Beutelgewicht',autoW:'Auto-Wiegen',on:'Ein',off:'Aus',"
           "newFromFil:'Neu aus Filament',enterId:'Per Spulen-ID verknüpfen',selExist:'Vorhandene Spule wählen',selViaId:'Per Spulen-ID auswählen',loadAssign:'Laden / Zuweisen',"
           "activeSp:'Aktive Spule',archSp:'Archivierte Spule',fromDb:'Neu aus Datenbank',"
           "activeSub:'Vorhandene Spule wählen',archSub:'Archivierte Spule wählen',fromDbSub:'Aus Filament-Datenbank erstellen',"
           "initW:'Anfangsgewicht (g)',price:'Preis (optional)',create:'Spule anlegen',tareOk:'Waage auf 0 g tariert',"
           "pickVendor:'Hersteller wählen',pickFil:'Filament wählen',pickMat:'Material wählen',pickConf:'Spule anlegen',"
           "search:'Suchen…',back:'Zurück',loading:'Lade…',noFils:'Keine Filamente gefunden',noSpools:'Keine Spulen gefunden',"
           "filCount:'Filamente',refresh:'Aktualisieren',idHint:'Spulen-ID eingeben und laden oder verknüpfen',"
           "lifted:'Spule entfernt — Rückkehr in ',backHome:'Zurück zum Start',"
           "beDown:'Backend nicht erreichbar',beDownSub:'Verbindung prüfen',beOpen:'Backend öffnen →'");
  } else if (g_lang == LANG_FR) {
    h += F("noSpool:'Aucune bobine',placeSpool:'Poser une bobine sur la balance',tapTare:'Appuyer pour tarer',"
           "unkTag:'Tag inconnu',checking:'Vérification NFC...',noTag:'Bobine sans tag',noTagSub:'Appuyer pour attribuer',"
           "tapInfo:'Plus d\x27infos',tapNew:'Appuyer pour Nouveau / Attribuer',tapId:'Appuyer pour Nouveau / Attribuer',"
           "netW:'POIDS NET',grossW:'POIDS BRUT',stable:'Stable',saveLbl:'Appuyer pour enregistrer',"
           "moreInfo:'Plus d\x27infos',weightOpts:'Options de poids',newCopy:'Nouveau / Copier',spoolById:'Attribuer une bobine',"
           "vendor:'Fabricant',material:'Matériau',location:'Emplacement',lastDried:'Dernier séchage',stored:'Enregistré',"
           "tareW:'Poids à vide',freeTag:'Libérer aussi le tag NFC',unlink:'Délier le tag',archive:'Archiver',"
           "dried:'Séché aujourd\x27hui',reactivate:'Réactiver',chgLoc:'Modifier',clrLoc:'Effacer',saveTareW:'Enregistrer',"
           "save:'Enregistrer le poids',full:'Marquer pleine (100%)',tare:'Tarer (0 g)',"
           "bagW:'Poids du sac',autoW:'Pesée auto',on:'Activé',off:'Désactivé',"
           "newFromFil:'Nouveau depuis filament',enterId:'Lier par ID de bobine',selExist:'Choisir une bobine existante',selViaId:'Choisir par ID de bobine',loadAssign:'Charger / Attribuer',"
           "activeSp:'Bobine active',archSp:'Bobine archivée',fromDb:'Nouveau depuis la base',"
           "activeSub:'Choisir une bobine active',archSub:'Choisir une bobine archivée',fromDbSub:'Créer depuis la base filaments',"
           "initW:'Poids initial (g)',price:'Prix (optionnel)',create:'Créer bobine',tareOk:'Balance tarée à 0 g',"
           "pickVendor:'Choisir le fabricant',pickFil:'Choisir le filament',pickMat:'Choisir le matériau',pickConf:'Créer la bobine',"
           "search:'Rechercher…',back:'Retour',loading:'Chargement…',noFils:'Aucun filament trouvé',noSpools:'Aucune bobine trouvée',"
           "filCount:'filaments',refresh:'Actualiser',idHint:'Entrer un ID de bobine pour charger ou lier',"
           "lifted:'Bobine retirée — retour dans ',backHome:'Retour accueil',"
           "beDown:'Backend inaccessible',beDownSub:'Vérifier la connexion',beOpen:'Ouvrir Backend →'");
  } else {
    h += F("noSpool:'No spool',placeSpool:'Place a spool on the scale',tapTare:'Tap to Tare',"
           "unkTag:'Unknown tag',checking:'Checking NFC...',noTag:'Spool without tag',noTagSub:'Tap to assign',"
           "tapInfo:'More Info',tapNew:'Tap for New / Assign',tapId:'Tap for New / Assign',"
           "netW:'NET WEIGHT',grossW:'GROSS WEIGHT',stable:'Stable',saveLbl:'Tap to save weight',"
           "moreInfo:'More Info',weightOpts:'Weight Options',newCopy:'New / Copy',spoolById:'Assign Spool',"
           "vendor:'Manufacturer',material:'Material',location:'Location',lastDried:'Last dried',stored:'Stored',"
           "tareW:'Empty spool',freeTag:'Also release NFC tag',unlink:'Unlink tag',archive:'Archive',"
           "dried:'Dried today',reactivate:'Reactivate',chgLoc:'Change',clrLoc:'Clear',saveTareW:'Save',"
           "save:'Save weight',full:'Save as full (100%)',tare:'Tare (0 g)',"
           "bagW:'Bag weight',autoW:'Auto weight',on:'On',off:'Off',"
           "newFromFil:'New from Filament',enterId:'Link by Spool ID',selExist:'Select existing spool',selViaId:'Select via spool ID',loadAssign:'Load / Assign',"
           "activeSp:'Active Spool',archSp:'Archived Spool',fromDb:'New from Database',"
           "activeSub:'Pick an existing active spool',archSub:'Pick an archived spool',fromDbSub:'Create from filament database',"
           "initW:'Initial weight (g)',price:'Price (optional)',create:'Create spool',tareOk:'Scale tared to 0 g',"
           "pickVendor:'Select manufacturer',pickFil:'Select filament',pickMat:'Select material',pickConf:'Create spool',"
           "search:'Search…',back:'Back',loading:'Loading…',noFils:'No filaments found',noSpools:'No spools found',"
           "filCount:'filaments',refresh:'Refresh',idHint:'Enter a spool ID to load or link',"
           "lifted:'Spool removed — returning home in ',backHome:'Back to home',"
           "beDown:'Backend unreachable',beDownSub:'Check connection',beOpen:'Open Backend →'");
  }
  h += F("};");

  h += F(R"JS(
let D=null,openPanel='',infoDismissedId=0,lastInfoSpoolId=0,assignDismissed='',pickOpen=false;
function esc(s){return String(s==null?'':s).replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function fgFor(hex){const n=parseInt((hex||'3B82F6').replace('#',''),16)||0x3B82F6;const r=(n>>16)&255,g=(n>>8)&255,b=n&255;return (0.299*r+0.587*g+0.114*b)>160?'#111827':'#F9FAFB';}
function stateOf(d){if(!d)return 'empty';if(d.hasSpool&&d.spool)return 'spool';if(d.tagPresent)return 'unknown_tag';if(d.scaleFitted&&d.scaleReady&&d.grossG>=15)return 'no_tag';return 'empty';}
function blurBox(box){if(!box)return;const ae=document.activeElement;if(ae&&box.contains(ae)&&ae.blur)ae.blur();}
function assignKey(st){if(st==='unknown_tag')return 'tag:'+((D&&D.tagUid)||'');if(st==='no_tag')return 'notag';return '';}
function closeDrawer(byUser){
  blurBox($('ng-drawer'));
  if(byUser&&openPanel==='info'&&D&&D.spool)infoDismissedId=D.spool.id;
  if(byUser&&openPanel==='assign')assignDismissed=assignKey(stateOf(D));
  openPanel='';lastInfoSpoolId=0;
  $('ng-drawer').classList.remove('open');
  $('ng-left').classList.remove('sel');$('ng-right').classList.remove('sel');
}
function showDrawer(kind,title,html){
  openPanel=kind;$('dr-title').textContent=title;$('dr-body').innerHTML=html;$('dr-msg').textContent='';syncDrawerBack();
  $('ng-drawer').classList.add('open');
  $('ng-left').classList.toggle('sel',kind==='info'||kind==='assign');
  $('ng-right').classList.toggle('sel',kind==='weight');
}

function openMoreInfo(){
  if(!D||!D.spool)return;const s=D.spool;
  lastInfoSpoolId=s.id;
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
    +'<div class="ng-actions">'
    +(D.canDried&&!D.archived?'<button type="button" class="quiet" onclick="doDried()">'+L.dried+'</button>':'')
    +(D.archived?'<button type="button" onclick="doReactivate()">'+L.reactivate+'</button>':'')
    +(s.pageUrl?'<a class="quiet" style="text-decoration:none;display:inline-flex;align-items:center;padding:8px 14px;border-radius:10px;border:1px solid var(--line)" href="'+esc(s.pageUrl)+'" target="_blank" rel="noopener">'+esc(D.backendName||'Backend')+' &#8599;</a>':'')
    +'<div class="ng-actions-r">'
    +'<button type="button" class="quiet" onclick="doUnlink()">'+L.unlink+'</button>'
    +(!D.archived?'<button type="button" class="quiet" onclick="doArchive()">'+L.archive+'</button>':'')
    +'</div></div>';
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
    +'<div class="ng-actions">'
    +'<button type="button" onclick="doSave()">'+L.save+'</button>'
    +'<button type="button" class="quiet" onclick="doFull()">'+L.full+'</button>'
    +'<button type="button" class="quiet" onclick="doTare()">'+L.tare+'</button>'
    +'<div class="ng-actions-r"><button type="button" class="quiet" onclick="doArchive(true)">'+L.archive+'</button></div></div>';
  showDrawer('weight',L.weightOpts,html);
}

// Unified spool-assignment menu (identical nice button layout for unknown_tag and no_tag, no duplicates)
let FILS=null,PICK_V='',PICK_F=null,SP_LIST=null,SP_ARCH=false;
let FDB_MAKERS=null,FDB_M='',FDB_MAT='',FDB_ENTRIES=null,FDB_E=null;
function openAssignMenu(){
  const st=stateOf(D);
  const title=L.newCopy;
  let m='<div class="ng-menu">'
    +'<button type="button" class="ng-mbtn" onclick="openFilPicker()"><b>'+L.newFromFil+'</b><span>'+L.vendor+' &#8594; Filament &#8594; '+L.create+'</span></button>'
    +'<button type="button" class="ng-mbtn" onclick="openIdEntry()"><b>'+L.enterId+'</b><span>'+L.loadAssign+'</span></button>'
    +'<button type="button" class="ng-mbtn" onclick="openSpoolList(false)"><b>'+L.activeSp+'</b><span>'+L.activeSub+'</span></button>'
    +'<button type="button" class="ng-mbtn" onclick="openSpoolList(true)"><b>'+L.archSp+'</b><span>'+L.archSub+'</span></button>';
  if(!D||D.fdbOffered!==false){
    m+='<button type="button" class="ng-mbtn" onclick="openDbPicker()"><b>'+L.fromDb+'</b><span>'+L.fromDbSub+'</span></button>';
  }
  m+='</div>';
  showDrawer('assign',title,m);
}

// New by Spool ID (collapsed until clicked, with Back button)
function openIdEntry(){
  const h='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div>'
    +'<p class="hint" style="margin-bottom:10px">'+L.idHint+'</p>'
    +'<div class="inrow"><input type="number" id="as-id" min="1" placeholder="ID" style="max-width:160px">'
    +'<button type="button" onclick="doAssign()">'+L.loadAssign+'</button></div>';
  showDrawer('assign',L.enterId,h);
  const inp=$('as-id');if(inp){inp.focus();inp.addEventListener('keydown',e=>{if(e.key==='Enter')doAssign();});}
}

// New from Filament (Manufacturer -> Filament -> Create Spool; step 1 has Back button!)
function openFilPicker(forceReload){
  PICK_V='';PICK_F=null;
  showDrawer('assign',L.newFromFil+' · '+L.pickVendor,'<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+L.loading+'</p>');
  if(FILS&&!forceReload){renderVendorStep();return;}
  fetch('/api/scale/filaments',{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    FILS=d.items||[];renderVendorStep();
  }).catch(()=>{$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+WS.err+'</p>';});
}
function renderVendorStep(q){
  $('dr-title').textContent=L.newFromFil+' · '+L.pickVendor;
  const counts={};
  (FILS||[]).forEach(f=>{const v=f.vendor||'—';counts[v]=(counts[v]||0)+1;});
  const qq=(q||'').trim().toLowerCase();
  const vs=Object.keys(counts).sort((a,b)=>a.localeCompare(b)).filter(v=>!qq||v.toLowerCase().includes(qq));
  let h='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button>'
    +'<input type="text" id="fp-q" value="'+esc(q||'')+'" placeholder="'+L.search+'" oninput="renderVendorStep(this.value)" style="flex:1;min-width:140px">'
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

// Inline Active Spool / Archived Spool picker (keeps top two cards visible)
function openSpoolList(archived,forceReload){
  SP_ARCH=!!archived;
  const title=SP_ARCH?L.archSp:L.activeSp;
  showDrawer('assign',title,'<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+L.loading+'</p>');
  fetch('/api/scale/spools?archived='+(SP_ARCH?'1':'0'),{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    SP_LIST=d.items||[];renderSpoolList('');
  }).catch(()=>{$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+WS.err+'</p>';});
}
function renderSpoolList(q){
  const qq=(q||'').trim().toLowerCase();
  const list=(SP_LIST||[]).filter(s=>!qq||('#'+s.id+' '+(s.vendor||'')+' '+(s.name||'')+' '+(s.material||'')).toLowerCase().includes(qq));
  let h='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button>'
    +'<input type="text" id="sp-q" value="'+esc(q||'')+'" placeholder="'+L.search+'" oninput="renderSpoolList(this.value)" style="flex:1;min-width:140px">'
    +'<button type="button" class="quiet" onclick="openSpoolList(SP_ARCH,true)">'+L.refresh+'</button></div>';
  if(!list.length){h+='<p class="hint">'+L.noSpools+'</p>';}
  else{
    h+='<div class="ng-pick-grid">';
    list.forEach(s=>{
      const col=(s.color||'3B82F6').replace('#','');
      h+='<button type="button" class="ng-pick-btn" onclick="doAssignId('+s.id+')">'
        +'<i class="ng-sw" style="background:#'+esc(col)+'"></i>'
        +'<div class="ng-pick-meta"><b>#'+s.id+' · '+esc(s.vendor||'—')+'</b>'
        +'<span>'+esc(s.name||'—')+' · '+esc(s.material||'—')+' · '+Math.round(s.remainingG||0)+' g</span></div></button>';
    });
    h+='</div>';
  }
  $('dr-body').innerHTML=h;
  const inp=$('sp-q');if(inp&&q){inp.focus();inp.setSelectionRange(q.length,q.length);}
}

// Inline New from Database picker (keeps top two cards visible)
function openDbPicker(){
  FDB_M='';FDB_MAT='';FDB_ENTRIES=null;FDB_E=null;
  showDrawer('assign',L.fromDb+' · '+L.pickVendor,'<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+L.loading+'</p>');
  pollDbMakers();
}
function pollDbMakers(){
  if(openPanel!=='assign')return;
  fetch('/api/scale/fdb',{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    if(d.loading){setTimeout(pollDbMakers,800);return;}
    FDB_MAKERS=d.makers||[];renderDbMakers('');
  }).catch(()=>{$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+WS.err+'</p>';});
}
function renderDbMakers(q){
  $('dr-title').textContent=L.fromDb+' · '+L.pickVendor;
  const qq=(q||'').trim().toLowerCase();
  const ms=(FDB_MAKERS||[]).filter(m=>!qq||m.name.toLowerCase().includes(qq));
  let h='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button>'
    +'<input type="text" id="db-q" value="'+esc(q||'')+'" placeholder="'+L.search+'" oninput="renderDbMakers(this.value)" style="flex:1;min-width:140px"></div>';
  if(!ms.length){h+='<p class="hint">'+L.noFils+'</p>';}
  else{
    h+='<div class="ng-pick-grid">';
    ms.forEach(m=>{
      h+='<button type="button" class="ng-pick-btn" data-m="'+esc(m.name)+'" onclick="pickDbMaker(this.dataset.m)">'
        +'<div class="ng-pick-meta"><b>'+esc(m.name)+'</b><span>'+m.count+' '+L.filCount+'</span></div></button>';
    });
    h+='</div>';
  }
  $('dr-body').innerHTML=h;
  const inp=$('db-q');if(inp&&q){inp.focus();inp.setSelectionRange(q.length,q.length);}
}
function pickDbMaker(m){
  FDB_M=m;
  $('dr-title').textContent=L.fromDb+' · '+L.pickMat;
  $('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="renderDbMakers(\'\')">&#8592; '+L.back+'</button><span class="pill">'+esc(m)+'</span></div><p class="hint">'+L.loading+'</p>';
  pollDbMats();
}
function pollDbMats(){
  if(openPanel!=='assign'||!FDB_M)return;
  fetch('/api/scale/fdb?maker='+encodeURIComponent(FDB_M),{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="renderDbMakers(\'\')">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    if(d.loading){setTimeout(pollDbMats,800);return;}
    const mats=d.materials||[];
    let h='<div class="ng-pick-head"><button type="button" class="quiet" onclick="renderDbMakers(\'\')">&#8592; '+L.back+'</button><span class="pill">'+esc(FDB_M)+'</span></div>';
    if(!mats.length){h+='<p class="hint">'+L.noFils+'</p>';}
    else{
      h+='<div class="ng-pick-grid">';
      mats.forEach(x=>{
        h+='<button type="button" class="ng-pick-btn" data-mat="'+esc(x.name)+'" onclick="pickDbMat(this.dataset.mat)">'
          +'<div class="ng-pick-meta"><b>'+esc(x.name)+'</b><span>'+x.count+' '+L.filCount+'</span></div></button>';
      });
      h+='</div>';
    }
    $('dr-body').innerHTML=h;
  }).catch(()=>{$('dr-body').innerHTML='<p class="hint">'+WS.err+'</p>';});
}
function pickDbMat(mat){
  FDB_MAT=mat;
  $('dr-title').textContent=L.fromDb+' · '+L.pickFil;
  $('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="pickDbMaker(FDB_M)">&#8592; '+L.back+'</button><span class="pill">'+esc(FDB_M)+' · '+esc(mat)+'</span></div><p class="hint">'+L.loading+'</p>';
  pollDbEntries();
}
function pollDbEntries(){
  if(openPanel!=='assign'||!FDB_M||!FDB_MAT)return;
  fetch('/api/scale/fdb?maker='+encodeURIComponent(FDB_M)+'&material='+encodeURIComponent(FDB_MAT),{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="pickDbMaker(FDB_M)">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    if(d.loading){setTimeout(pollDbEntries,800);return;}
    FDB_ENTRIES=d.items||[];renderDbEntries('');
  }).catch(()=>{$('dr-body').innerHTML='<p class="hint">'+WS.err+'</p>';});
}
function renderDbEntries(q){
  const qq=(q||'').trim().toLowerCase();
  const list=(FDB_ENTRIES||[]).filter(e=>!qq||e.name.toLowerCase().includes(qq));
  let h='<div class="ng-pick-head"><button type="button" class="quiet" onclick="pickDbMaker(FDB_M)">&#8592; '+L.back+'</button>'
    +'<span class="pill">'+esc(FDB_M)+' · '+esc(FDB_MAT)+'</span>'
    +'<input type="text" id="dbe-q" value="'+esc(q||'')+'" placeholder="'+L.search+'" oninput="renderDbEntries(this.value)" style="flex:1;min-width:140px"></div>';
  if(!list.length){h+='<p class="hint">'+L.noFils+'</p>';}
  else{
    h+='<div class="ng-pick-grid">';
    list.forEach(e=>{
      const col=(e.hex||'3B82F6').replace('#','');
      h+='<button type="button" class="ng-pick-btn" onclick="pickDbEntry('+e.idx+')">'
        +'<i class="ng-sw" style="background:#'+esc(col)+'"></i>'
        +'<div class="ng-pick-meta"><b>'+esc(e.name)+'</b>'
        +'<span>'+(e.weightG?e.weightG+' g':'—')+(e.spoolWeightG?(' · '+L.tareW+' '+e.spoolWeightG+' g'):'')+'</span></div></button>';
    });
    h+='</div>';
  }
  $('dr-body').innerHTML=h;
  const inp=$('dbe-q');if(inp&&q){inp.focus();inp.setSelectionRange(q.length,q.length);}
}
function pickDbEntry(idx){
  const e=(FDB_ENTRIES||[]).find(x=>x.idx===idx);if(!e)return;
  FDB_E=e;
  $('dr-title').textContent=L.fromDb+' · '+L.pickConf;
  const col=(e.hex||'3B82F6').replace('#','');
  const w=e.weightG>0?e.weightG:1000;
  const sw=e.spoolWeightG>0?e.spoolWeightG:0;
  $('dr-body').innerHTML='<div class="ng-pick-head">'
    +'<button type="button" class="quiet" onclick="renderDbEntries(\'\')">&#8592; '+L.back+'</button></div>'
    +'<div class="ng-sum"><i class="ng-sw" style="width:28px;height:28px;background:#'+esc(col)+'"></i>'
    +'<div class="ng-pick-meta"><b>'+esc(FDB_M)+' · '+esc(e.name)+'</b>'
    +'<span>'+esc(FDB_MAT)+'</span></div></div>'
    +'<div class="grid" style="margin-bottom:14px">'
    +'<div class="field"><label>'+L.initW+'</label><input type="number" id="db-wt" min="1" value="'+w+'"></div>'
    +'<div class="field"><label>'+L.tareW+' (g)</label><input type="number" id="db-tare" min="0" value="'+sw+'"></div></div>'
    +'<button type="button" id="db-go" onclick="doDbCreate()">'+L.create+'</button>';
}
function doDbCreate(){
  if(!FDB_E)return;
  const wt=+$('db-wt').value||1000,sw=+$('db-tare').value||0;
  const btn=$('db-go');if(btn)btn.disabled=true;
  post('/api/scale/fdb-create',JSON.stringify({maker:FDB_M,material:FDB_MAT,idx:FDB_E.idx,initialWeight:wt,spoolWeight:sw})).then(r=>{
    if(btn)btn.disabled=false;
    flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);
    if(r.ok){closeDrawer();poll();}
  });
}

function doTare(){post('/api/scale/tare','').then(r=>{flash('sc-msg',r.ok?L.tareOk:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);poll();});}
function doSave(){post('/api/scale/save','').then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doFull(){post('/api/scale/full','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doUnlink(){post('/api/scale/unlink','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doArchive(defFree){const cb=$('mi-free');const free=cb?cb.checked:(defFree!==false);post('/api/scale/archive',JSON.stringify({freeTag:free})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doAssign(){const id=+$('as-id').value;if(!id){flash('dr-msg','Enter a valid Spool ID',true,3000);return;}doAssignId(id);}
function doAssignId(id){post('/api/scale/assign',JSON.stringify({id:id})).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doCreate(){if(!PICK_F){flash('dr-msg',WS.err,true,3000);return;}const wt=+$('cr-wt').value||1000,sw=+$('cr-tare').value||0,pr=+$('cr-pr').value||0;const btn=$('cr-go');if(btn)btn.disabled=true;post('/api/scale/create',JSON.stringify({filamentId:PICK_F.id||0,templateSpoolId:PICK_F.tpl||0,initialWeight:wt,spoolWeight:sw,price:pr})).then(r=>{if(btn)btn.disabled=false;flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
function doClearLifted(){post('/api/scale/clear','').then(()=>{closeDrawer();poll();});}

function hidePick(){
  const box=$('ng-pick'); if(!box)return;
  blurBox(box); box.classList.remove('open'); pickOpen=false;
}
function showPickCard(){
  const box=$('ng-pick'); if(!box)return;
  $('pick-title').textContent=L.selExist;
  if(!pickOpen){
    $('pick-body').innerHTML='<div class="ng-menu"><button type="button" class="ng-mbtn" id="pick-id-btn"><b>'+L.selViaId+'</b><span>'+L.loadAssign+'</span></button></div>';
    $('pick-id-btn').onclick=revealPickId;
  }
  box.classList.add('open');
}
function revealPickId(){
  pickOpen=true;
  $('pick-body').innerHTML='<p class="hint" style="margin-bottom:10px">'+L.idHint+'</p>'
    +'<div class="inrow"><input type="number" id="pick-id" min="1" placeholder="ID" style="max-width:160px">'
    +'<button type="button" id="pick-go">'+L.loadAssign+'</button></div>';
  const inp=$('pick-id');
  const go=()=>{const id=parseInt((inp&&inp.value)||'',10); if(!id||id<1){flash('pick-msg',WS.err,true,2500);return;} doAssignId(id);};
  $('pick-go').onclick=go;
  if(inp){inp.focus(); inp.addEventListener('keydown',e=>{if(e.key==='Enter')go();});}
}
function syncPick(st){
  if(st==='no_tag') showPickCard();
  else hidePick();
}


function syncDrawerBack(){
  const head=document.querySelector('#ng-drawer .ng-dhead');
  if(!head)return;
  const title=$('dr-title');
  const found=[...document.querySelectorAll('#dr-body button')].find(b=>b.closest('.ng-pick-head') && b.textContent.indexOf(L.back)>=0);
  const prev=$('dr-back');
  if(!found){
    if(prev && prev.parentNode===head && !syncDrawerBack.moved){prev.remove();head.classList.remove('has-back');}
    return;
  }
  if(prev && prev.parentNode===head) prev.remove();
  found.id='dr-back';
  found.hidden=false;
  syncDrawerBack.moved=true;
  head.insertBefore(found, title);
  head.classList.add('has-back');
  setTimeout(()=>{syncDrawerBack.moved=false;},0);
}
let prevScaleState='';
function render(d){
  const stNow=stateOf(d);
  try{renderScale(d,stNow);}finally{prevScaleState=stNow;}
}
function renderScale(d,st){
  D=d;
  const bw=$('ng-be-warn');
  if(d.backendConfigured&&!d.backendOk){
    bw.style.display='flex';
    $('ng-be-t').textContent=L.beDown+(d.backendName?(' ('+d.backendName+')'):'');
    $('ng-be-s').textContent='— '+L.beDownSub;
    $('ng-be-a').textContent=L.beOpen;
  }else{bw.style.display='none';}

  const lb=$('ng-lift');
  if(st==='spool'&&d.liftedMs>0){
    const s=Math.ceil(d.liftedMs/1000);
    lb.style.display='flex';
    $('ng-lift-t').textContent=L.lifted+s+' s';
    $('ng-lift-b').textContent=L.backHome;
  }else{lb.style.display='none';}

  const lc=$('ng-left'),rc=$('ng-right'),sid=$('sp-id'),l1=$('sp-l1'),l2=$('sp-l2'),sub=$('sp-sub'),mat=$('sp-mat'),hint=$('sp-hint');
  lc.classList.toggle('static',st==='empty');
  rc.classList.toggle('static',st!=='spool');
  if(st==='spool'){
    const s=d.spool,hex=(s.colorHex||'3B82F6').replace('#',''),fg=fgFor(hex);
    lc.style.background='#'+hex;lc.style.color=fg;lc.style.borderColor='rgba(255,255,255,.15)';
    $('sp-kick').style.color=fg;sid.style.display='inline-flex';sid.textContent='#'+s.id;
    l1.textContent=s.vendor||'—';l2.style.display='block';l2.textContent=s.name||'—';
    sub.textContent=s.location||'';mat.style.display='inline-flex';mat.textContent=s.material||'—';
    hint.textContent=L.tapInfo;
    // A spool that became known replaces the cards for an unidentified one.
    syncPick(st);
    if(prevScaleState&&prevScaleState!=='spool'&&openPanel!==''&&openPanel!=='info'&&openPanel!=='weight'){
      closeDrawer();
    }
    // Automatically show More Info card below when a spool is placed
    if(openPanel===''&&infoDismissedId!==s.id){
      openMoreInfo();
    }else if(openPanel==='info'&&lastInfoSpoolId!==s.id){
      openMoreInfo();
    }
  }else{
    infoDismissedId=0;
    if(openPanel==='info'||openPanel==='weight')closeDrawer();
    const assignable=(st==='unknown_tag'&&!d.lookupBusy)||st==='no_tag';
    if(assignable){
      const key=assignKey(st);
      if(openPanel===''&&assignDismissed!==key) openAssignMenu();
    }else if(openPanel==='assign'&&st!=='unknown_tag'&&st!=='no_tag'){
      closeDrawer();
    }
    if(st==='empty') assignDismissed='';
    syncPick(st);
    lc.style.background='var(--surface)';lc.style.color='var(--ink)';lc.style.borderColor='var(--line)';
    $('sp-kick').style.color='';sid.style.display='none';l2.style.display='none';mat.style.display='none';
    if(st==='unknown_tag'){const chk=!!d.lookupBusy;l1.textContent=chk?L.checking:L.unkTag;sub.textContent='UID: '+(d.tagUid||'—');hint.textContent=chk?'':L.tapNew;}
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
  const sb=$('btn-save');
  if(st==='spool'){
    sb.disabled=!wtReady;
    sb.textContent=L.saveLbl;
    sb.classList.remove('hint');
  }else{
    // Only clicking this "Tap to Tare" button triggers tare (not the whole card)
    sb.disabled=!wtReady;
    sb.textContent=L.tapTare;
    sb.classList.add('hint');
  }
}
function poll(){fetch('/api/scale/live',{cache:'no-store'}).then(r=>r.json()).then(render).catch(()=>{});}
poll();setInterval(poll,900);
new MutationObserver(()=>{if(!syncDrawerBack._busy){syncDrawerBack._busy=true;try{syncDrawerBack();}finally{syncDrawerBack._busy=false;}}}).observe($('dr-body'),{childList:true,subtree:true});
$('dr-close').addEventListener('click',()=>closeDrawer(true));
$('ng-lift-b').addEventListener('click',doClearLifted);
$('btn-save').addEventListener('click',e=>{
  e.stopPropagation();
  const st=stateOf(D);
  if(st==='spool')doSave();
  else doTare();
});
$('ng-left').addEventListener('click',()=>{
  const st=stateOf(D);
  if(st==='spool'){if(openPanel==='info')closeDrawer(true);else{infoDismissedId=0;openMoreInfo();}}
  else if(st==='unknown_tag'||st==='no_tag'){if(openPanel==='assign')closeDrawer(true);else{assignDismissed='';openAssignMenu();}}
});
$('ng-right').addEventListener('click',()=>{
  const st=stateOf(D);
  if(st==='spool'){if(openPanel==='weight')closeDrawer();else openWeightOpts();}
  // Without a spool on the scale, clicking the card body does nothing; only #btn-save tares.
});
</script>)JS");
  return h;
}

static void routes(WebServer &srv) {
  srv.on("/api/scale/live", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_OPEN, label())) return;
    srv.send(200, "application/json", scaleLiveJson());
  });

  srv.on("/api/scale/clear", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (spoolLiftedRemainingMs() > 0) {
      spoolLiftedEndNow();
    } else if (!tag_present && (sm_found || sm_archived)) {
      clearTagDisplay();
    }
    srv.send(200, "application/json", "{\"ok\":true}");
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
      querySpoolmanById(id);
    } else if (!tag_present) {
      // Tagless spool: register with idSpool so lifting it off the pad returns to home
      idSpoolAdopt(id);
    } else {
      querySpoolmanById(id);
    }
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/scale/spools", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!backendIsConfigured()) {
      srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Backend not configured\"}");
      return;
    }
    const bool wantArchived = (srv.arg("archived") == "1");
    const int cacheSlot = wantArchived ? SWC_ARCHIVED : SWC_ACTIVE;
    if (scaleCacheSend(srv, cacheSlot)) return;
    JsonDocument filter;
    filter[0]["id"] = true;
    filter[0]["archived"] = true;
    filter[0]["remaining_weight"] = true;
    filter[0]["location"] = true;
    filter[0]["filament"]["name"] = true;
    filter[0]["filament"]["material"] = true;
    filter[0]["filament"]["color_hex"] = true;
    filter[0]["filament"]["weight"] = true;
    filter[0]["filament"]["vendor"]["name"] = true;

    JsonDocument raw(&s_web_alloc);
    const int code = backendGetSpoolListJson(cfg_spoolman_base, wantArchived, raw, 8000, &filter, nullptr, wantArchived);
    if (code < 200 || code >= 300 || !raw.is<JsonArray>()) {
      scaleCacheStore(srv, cacheSlot, (code < 200 || code >= 300) && code != 0 ? code : -2, String());
      return;
    }
    JsonDocument out(&s_web_alloc);
    out["ok"] = true;
    JsonArray items = out["items"].to<JsonArray>();
    for (JsonObject sp : raw.as<JsonArray>()) {
      const bool arch = sp["archived"] | false;
      if (arch != wantArchived) continue;
      JsonObject it = items.add<JsonObject>();
      it["id"]         = sp["id"] | 0;
      it["remainingG"] = roundf((sp["remaining_weight"] | 0.0f) * 10.0f) / 10.0f;
      it["location"]   = sp["location"] | "";
      JsonObject fil = sp["filament"];
      it["name"]     = fil["name"] | "";
      it["material"] = fil["material"] | "";
      it["color"]    = fil["color_hex"] | "3B82F6";
      it["vendor"]   = fil["vendor"]["name"] | "";
    }
    String json;
    serializeJson(out, json);
    scaleCacheStore(srv, cacheSlot, 0, json);
  });

  srv.on("/api/scale/fdb", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!fdbOffered()) {
      srv.send(200, "application/json", "{\"ok\":false,\"error\":\"Filament database not supported\"}");
      return;
    }
    static uint8_t fdb_failures = 0;
    static uint32_t fdb_failed_ms = 0;
    static uint32_t fdb_gen = 0;
    if (fdb_gen != backendGeneration()) { fdb_gen = backendGeneration(); fdb_failures = 0; }
    if (fdbState() == FDB_DONE) {
      const int fc = fdbResultCode();
      if (fc >= 200 && fc < 300) fdb_failures = 0;
      else {
        if (fdb_failures < 255) fdb_failures++;
        fdb_failed_ms = millis();
      }
      fdbTake();
    }
    if (fdbState() == FDB_RUNNING) {
      srv.send(200, "application/json", "{\"ok\":true,\"loading\":true}");
      return;
    }
    if (fdb_failures &&
        (uint32_t)(millis() - fdb_failed_ms) < backendBackoffMs(10000U, fdb_failures, 180000U)) {
      srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Filament database unavailable, try again later\"}");
      return;
    }
    if (!fdbIndexReady()) {
      if (!fdbStartIndex()) {
        srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Database busy\"}");
        return;
      }
      srv.send(200, "application/json", "{\"ok\":true,\"loading\":true}");
      return;
    }
    const String maker = srv.arg("maker");
    const String mat   = srv.arg("material");
    if (!maker.length()) {
      JsonDocument out;
      out["ok"] = true;
      out["loading"] = false;
      JsonArray arr = out["makers"].to<JsonArray>();
      const int n = fdbMakerCount();
      for (int i = 0; i < n; i++) {
        const FdbMaker *m = fdbMaker(i);
        if (!m) continue;
        JsonObject o = arr.add<JsonObject>();
        o["name"]  = m->name;
        o["count"] = m->count;
        o["owned"] = m->owned;
      }
      String json;
      serializeJson(out, json);
      srv.send(200, "application/json", json);
      return;
    }
    int mIdx = -1;
    for (int i = 0; i < fdbMakerCount(); i++) {
      const FdbMaker *m = fdbMaker(i);
      if (m && strcasecmp(m->name, maker.c_str()) == 0) { mIdx = i; break; }
    }
    if (mIdx < 0) {
      srv.send(404, "application/json", "{\"ok\":false,\"error\":\"Manufacturer not found\"}");
      return;
    }
    if (!mat.length()) {
      if (!fdbMakerHasPairs(mIdx)) {
        if (!fdbStartPairs(maker.c_str())) {
          srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Database busy\"}");
          return;
        }
        srv.send(200, "application/json", "{\"ok\":true,\"loading\":true}");
        return;
      }
      uint16_t pairs[FDB_MAKER_PAIRS_MAX];
      const int np = fdbPairsOf(mIdx, pairs, FDB_MAKER_PAIRS_MAX);
      JsonDocument out;
      out["ok"] = true;
      out["loading"] = false;
      JsonArray arr = out["materials"].to<JsonArray>();
      for (int i = 0; i < np; i++) {
        const FdbPair *p = fdbPair(pairs[i]);
        if (!p) continue;
        JsonObject o = arr.add<JsonObject>();
        o["name"]  = p->material;
        o["count"] = p->count;
      }
      String json;
      serializeJson(out, json);
      srv.send(200, "application/json", json);
      return;
    }
    // An empty result is an answer too: keep it for a minute instead of
    // asking again on every poll.
    if (strcasecmp(s_fdb_entries_maker, maker.c_str()) != 0 ||
        strcasecmp(s_fdb_entries_mat, mat.c_str()) != 0 ||
        (fdbEntryCount() == 0 && (uint32_t)(millis() - s_fdb_entries_ms) >= 60000UL)) {
      s_fdb_entries_ms = millis();
      snprintf(s_fdb_entries_maker, sizeof(s_fdb_entries_maker), "%s", maker.c_str());
      snprintf(s_fdb_entries_mat, sizeof(s_fdb_entries_mat), "%s", mat.c_str());
      if (!fdbStartEntries(maker.c_str(), mat.c_str())) {
        srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Database busy\"}");
        return;
      }
      srv.send(200, "application/json", "{\"ok\":true,\"loading\":true}");
      return;
    }
    JsonDocument out;
    out["ok"] = true;
    out["loading"] = false;
    JsonArray arr = out["items"].to<JsonArray>();
    const int ne = fdbEntryCount();
    char dname[FDB_NAME_MAX];
    for (int i = 0; i < ne && i < 200; i++) {
      const FdbEntry *e = fdbEntry(i);
      if (!e) continue;
      fdbEntryDisplayName(*e, maker.c_str(), mat.c_str(), dname, sizeof(dname));
      JsonObject o = arr.add<JsonObject>();
      o["idx"]          = i;
      o["name"]         = dname[0] ? dname : e->name;
      o["hex"]          = e->ncolors ? e->hex[0] : "3B82F6";
      o["weightG"]      = e->weight_g;
      o["spoolWeightG"] = e->spool_weight_g;
    }
    String json;
    serializeJson(out, json);
    srv.send(200, "application/json", json);
  });

  srv.on("/api/scale/fdb-create", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const char *maker = doc["maker"] | "";
    const char *mat   = doc["material"] | "";
    const int idx     = doc["idx"] | -1;
    const float initW = doc["initialWeight"] | 1000.0f;
    const float spW   = doc["spoolWeight"] | 0.0f;
    if (!maker[0] || !mat[0] || idx < 0 || idx >= fdbEntryCount()) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid database entry\"}");
      return;
    }
    const FdbEntry *e = fdbEntry(idx);
    if (!e) {
      srv.send(404, "application/json", "{\"ok\":false,\"error\":\"Entry not found\"}");
      return;
    }
    TagCreateInput in{};
    fdbEntryToInput(*e, maker, mat, &in);
    const char *uid = activeTagUid();
    if (uid[0]) snprintf(in.link_id, sizeof(in.link_id), "%s", uid);
    backendFdbCompleteInput(&in);

    TagFilamentPlan plan{};
    backendPlanTagFilament(in, &plan);
    TagSpoolValues vals{};
    vals.label_weight  = (int)roundf((initW > 0.0f) ? initW : 1000.0f);
    vals.chosen_tare_g = (int)roundf((spW >= 0.0f) ? spW : 0.0f);
    if (scale_ready && scale_weight_g >= ID_SPOOL_LOAD_MIN_G) {
      float rem = scale_weight_g - (float)vals.chosen_tare_g - bag_weight_g;
      if (rem < 0.0f) rem = 0.0f;
      vals.remaining = rem;
    } else {
      vals.remaining = (float)vals.label_weight;
    }
    TagCreateResult res{};
    const int code = backendCreateFromTag(in, plan, vals, &res);
    if (code < 200 || code >= 300 || res.spool_id <= 0) {
      srv.send(502, "application/json", String("{\"ok\":false,\"error\":\"Create failed (HTTP ") + code + ")\"}");
      return;
    }
    if (uid[0]) {
      patchSpoolTag(res.spool_id, uid);
      querySpoolmanById(res.spool_id);
    } else if (!tag_present) {
      idSpoolAdopt(res.spool_id);
    } else {
      querySpoolmanById(res.spool_id);
    }
    srv.send(200, "application/json", String("{\"ok\":true,\"id\":") + res.spool_id + "}");
  });

  srv.on("/api/scale/filaments", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!backendIsConfigured()) {
      srv.send(503, "application/json", "{\"ok\":false,\"error\":\"Backend not configured\"}");
      return;
    }
    const int cacheSlot = SWC_FILAMENTS;
    if (scaleCacheSend(srv, cacheSlot)) return;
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

    JsonDocument raw(&s_web_alloc);
    const int code = backendGetSpoolListJson(cfg_spoolman_base, true, raw, 8000, &filter);
    if (code < 200 || code >= 300 || !raw.is<JsonArray>()) {
      scaleCacheStore(srv, cacheSlot, (code < 200 || code >= 300) && code != 0 ? code : -2, String());
      return;
    }
    JsonDocument out(&s_web_alloc);
    out["ok"] = true;
    JsonArray items = out["items"].to<JsonArray>();
    int seen[192];
    int seenCount = 0;
    for (JsonObject sp : raw.as<JsonArray>()) {
      JsonObject fil = sp["filament"];
      if (fil.isNull()) continue;
      const int fid = fil["id"] | 0;
      const int sid = sp["id"] | 0;
      if (fid <= 0 && sid <= 0) continue;
      bool dup = false;
      if (fid > 0) {
        for (int i = 0; i < seenCount; i++) {
          if (seen[i] == fid) { dup = true; break; }
        }
        if (dup) continue;
        if (seenCount < 192) seen[seenCount++] = fid;
      }
      JsonObject it = items.add<JsonObject>();
      it["id"]          = fid;
      it["tpl"]         = sid;
      it["vendor"]      = fil["vendor"]["name"] | "";
      it["name"]        = fil["name"] | "";
      it["material"]    = fil["material"] | "";
      it["color"]       = fil["color_hex"] | "3B82F6";
      it["weight"]      = fil["weight"] | 1000.0f;
      it["spoolWeight"] = fil["spool_weight"] | 0.0f;
      it["price"]       = fil["price"] | 0.0f;
    }
    String json;
    serializeJson(out, json);
    scaleCacheStore(srv, cacheSlot, 0, json);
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
    if (uid[0]) {
      patchSpoolTag(newId, uid);
      querySpoolmanById(newId);
    } else if (!tag_present) {
      idSpoolAdopt(newId);
    } else {
      querySpoolmanById(newId);
    }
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
    const int cacheSlot = SWC_LOCATIONS;
    if (scaleCacheSend(srv, cacheSlot)) return;
    JsonDocument raw(&s_web_alloc);
    const int code = backendGetLocationsJson(cfg_spoolman_base, raw, 5000);
    if (code < 200 || code >= 300) {
      scaleCacheStore(srv, cacheSlot, (code < 200 || code >= 300) && code != 0 ? code : -2, String());
      return;
    }
    JsonDocument out(&s_web_alloc);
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
    scaleCacheStore(srv, cacheSlot, 0, resp);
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
