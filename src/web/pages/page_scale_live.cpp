#include "services/backend_request_class.h"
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
#include "services/uid_index.h"
#include "app/id_spool.h"
#include "app/spool_hold.h"
#include "hardware/scale.h"
#include "hardware/scale_state.h"
#include "hardware/sd_logger.h"
#include "services/auto_weight_state.h"
#include "services/backend.h"
#include "services/backend_api.h"
#include "services/filament_db.h"
#include "services/filament_catalog.h"
#include "services/spoolman_actions.h"
#include "services/filaman_api.h"
#include "services/tag_field.h"
#include "services/spool_color.h"
#include "services/spool_tare.h"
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

// As on the display: the net weight keeps the bag unless the user chooses
// the button that subtracts it.
static float currentNetWeight(bool subtractBag = false) {
  float tare = (sm_found || sm_archived) ? sm_spool_weight : g_spool_offset_g;
  if (tare < 0.0f) tare = 0.0f;
  float net = scale_weight_g - tare - (subtractBag ? bag_weight_g : 0.0f);
  if (net < 0.0f) net = 0.0f;
  return net;
}

// Reads the choice sent by the WebUI. An empty body means without the bag.
static bool webBagChoice(WebServer& srv, bool& subtractBag) {
  subtractBag = false;
  const String body = srv.arg("plain");
  if (body.length() == 0) return true;
  JsonDocument doc;
  if (deserializeJson(doc, body) != DeserializationError::Ok) {
    srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
    return false;
  }
  subtractBag = doc["subtractBag"] | false;
  if (subtractBag && bag_weight_g <= 0.0f) {
    srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No bag weight set\"}");
    return false;
  }
  if (!doc["spoolId"].isNull() && (doc["spoolId"] | 0) != sm_id) {
    srv.send(409, "application/json", "{\"ok\":false,\"error\":\"The spool has changed\"}");
    return false;
  }
  return true;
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
  doc["netBagG"]      = roundf(currentNetWeight(true) * 10.0f) / 10.0f;
  doc["spoolOffsetG"] = roundf(g_spool_offset_g * 10.0f) / 10.0f;
  doc["autoWeight"]   = g_auto_weight;
  doc["tagPresent"]   = tag_present;
  doc["tagUid"]       = activeTagUid();
  doc["lookupBusy"]   = lookupUiChecking();
  doc["liftedMs"]     = (unsigned long)spoolLiftedRemainingMs();
  doc["fdbOffered"]   = fdbOffered();
  doc["fdbInactive"]  = fdbInactive();
  if (fdbInactive()) {
    doc["fdbInactiveMsg"] = backendIsFilaMan()
      ? (g_lang == LANG_DE ? "FilamentDB-Plugin ist in FilaMan nicht aktiv"
         : g_lang == LANG_FR ? "Plugin FilamentDB non actif dans FilaMan"
         : "FilamentDB plugin not active in FilaMan")
      : (g_lang == LANG_DE ? "Filament-Datenbank auf diesem Server nicht verfügbar"
         : g_lang == LANG_FR ? "Base de filaments indisponible sur ce serveur"
         : "Filament database not available on this server");
  }
  doc["backendConfigured"] = backendIsConfigured();
  doc["backendOk"]    = backendIsConfigured() && sm_reachable;
  doc["backendName"]  = backendName();
  doc["backendBase"]  = cfg_spoolman_base;

  const bool hasSpool = (sm_found || sm_archived) && sm_id > 0;
  doc["hasSpool"]     = hasSpool;
  doc["archived"]     = sm_archived;
  doc["recognized"]   = sm_found && sm_id > 0;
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
    SpoolColor server_col = {};
    spoolColorParse(sm_color_global, &server_col);
    const SpoolColor resolved = spoolColorResolve(g_tag.color, server_col);
    char display_col[8] = "";
    if (resolved.valid) snprintf(display_col, sizeof(display_col), "%06lx", (unsigned long)(resolved.rgb & 0xFFFFFF));
    sp["displayColor"] = String(display_col);
    sp["displayVendor"] = String(sm_vendor_g[0] ? sm_vendor_g : (g_tag.vendor[0] ? g_tag.vendor : ""));
    sp["displayMaterial"] = String(sm_material_global[0] ? sm_material_global : (g_tag.material[0] ? g_tag.material : "-"));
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
         ".ng-dhead{display:flex;justify-content:space-between;align-items:center;gap:12px;margin-bottom:14px}.ng-dhead h2{flex:1;min-width:0}.ng-dhead.has-back h2{text-align:center}#dr-back{flex:0 0 auto}#dr-close[hidden]{display:none!important}"
         "#pick-body .ng-menu{grid-template-columns:repeat(auto-fill,minmax(210px,1fr))}"
         ".ng-mbtn:disabled{opacity:.6;cursor:not-allowed;white-space:normal}"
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
         ".ng-mi-actions{margin-top:22px}"
         ".ng-tare-row{display:grid;grid-template-columns:minmax(0,1fr) auto;gap:4px 12px;align-items:center}.ng-tare-row .v{grid-column:2;grid-row:1;display:flex;align-items:center;justify-content:flex-end;gap:4px;white-space:nowrap}.ng-tare-row input{box-sizing:border-box;width:68px!important;min-width:0}.ng-tare-row button{flex:none;white-space:nowrap}"
         ".ng-tare-hint{grid-column:1/-1;grid-row:2;display:block;font-size:11.5px;font-weight:400;color:var(--ink-soft);line-height:1.3}@media(max-width:480px){.ng-tare-row{grid-template-columns:1fr}.ng-tare-row .v{grid-column:1;grid-row:2;justify-content:flex-start}.ng-tare-hint{grid-row:3}}"
         ".ng-preview{display:flex;flex-direction:column;align-items:stretch;text-align:left;box-sizing:border-box;min-height:270px;padding:16px 18px;border-radius:14px;border:1px solid var(--line);margin-bottom:12px;max-width:100%;overflow:hidden}"
         ".ng-preview .pv-vendor{font-size:20px;line-height:1.2;color:var(--sp-sub,inherit);opacity:.85;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
         ".ng-preview .pv-mat{display:block;font-size:54px;line-height:1.1;font-weight:500;margin-top:10px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;min-height:59px}"
         ".ng-preview .pv-name{font-size:20px;line-height:1.25;margin-top:4px;overflow:hidden;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;max-height:50px}"
         ".ng-preview .pv-id{display:inline-flex;align-self:flex-start;margin-top:12px;padding:5px 11px;border-radius:8px;background:var(--sp-id-bg,#1a1d24);color:var(--sp-id-ink,#ffffff);font-size:15px;border:0}"
         ".ng-preview .pv-sub{margin-top:auto;padding-bottom:8px;font-size:15px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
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
         ".ng-details{display:grid;grid-template-columns:1fr 1fr;gap:14px;align-items:start}.ng-details>*{min-width:0}.ng-details>:not(.open)~*{grid-column:auto}.ng-details>#ng-drawer.open~#ng-weight.open{grid-column:2}@media(min-width:741px){.ng-details:has(>#ng-drawer.open):has(>#ng-weight.open)>#ng-drawer{grid-column:1}}"
         "#ng-left{box-sizing:border-box;position:relative;min-width:0;padding:0;overflow:hidden;min-height:270px;justify-content:flex-start}"
         ".ng-left-view{position:absolute;inset:0;display:none;box-sizing:border-box;padding:16px 18px}"
         ".ng-left-view.active{display:flex;flex-direction:column;align-items:center;text-align:center}"
         "#sp-known.active{align-items:stretch;text-align:left}"
         "#sp-l1{font-size:20px;line-height:1.2;color:var(--sp-sub,var(--ink-soft));white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
         "#sp-mat{display:block;font-size:54px;line-height:1.1;font-weight:500;margin-top:10px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;min-height:59px}"
         "#sp-l2{font-size:20px;line-height:1.25;margin-top:4px;overflow:hidden;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;max-height:50px}"
         "#sp-id{display:inline-flex;align-self:flex-start;margin-top:12px;padding:5px 11px;border-radius:8px;background:var(--sp-id-bg);color:var(--sp-id-ink);font-size:15px;border:0}"
         "#sp-sub{margin-top:auto;padding-bottom:8px;font-size:15px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
         ".ng-state-icon{height:77px;display:flex;align-items:center;justify-content:center;color:var(--ink-soft);margin-top:24px;margin-bottom:18px}"
         ".ng-state-icon svg{width:62px;height:77px;fill:none;stroke:currentColor;stroke-width:2;opacity:.7}"
         "#sp-notag .ng-state-icon{height:65px;margin-top:20px}#sp-notag .ng-state-icon svg{width:66px;height:65px}"
         ".ng-state-title{font-size:22px;line-height:1.2;color:var(--ink);max-width:100%;overflow-wrap:anywhere}"
         "#sp-empty .ng-state-title{font-size:25px;color:var(--ink-soft)}"
         ".ng-state-action{margin-top:16px;min-width:65%;max-width:90%;padding:8px 14px;border-radius:999px;background:var(--accent-dim);color:var(--accent);font-size:13px;box-sizing:border-box}"
         ".ng-state-action.warn{background:var(--warn-bg);color:var(--warn)}"
         ".ng-state-sub{margin-top:18px;color:var(--ink-soft);font-size:13px;white-space:pre-line}"
         ".ng-unknown-icon{width:46px;height:46px;border:2px solid var(--warn);border-radius:10px;color:var(--warn);display:flex;align-items:center;justify-content:center;font-size:25px}"
         "#sp-unknown .ng-state-uid{position:absolute;bottom:16px;left:16px;right:16px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;color:var(--ink-soft);font-size:13px}"
         "#ng-right.static{cursor:default}#ng-right.static:hover{transform:none}"
         "@media(max-width:740px){.ng-details{display:flex;flex-direction:column;align-items:stretch}}"
         ".ng-actions-r{flex-wrap:wrap;justify-content:flex-end;gap:8px 12px}"
         ".ng-save-meta{margin-top:14px}.ng-save-meta[hidden],.ng-save-pair[hidden],#ng-bag-info[hidden]{display:none!important}"
         ".ng-save-name{font-size:16px;font-weight:600;color:var(--ink);overflow-wrap:anywhere;margin-bottom:5px}"
         ".ng-save-change{display:flex;justify-content:space-between;flex-wrap:wrap;gap:4px 12px;font-size:18px;color:var(--ink-2)}"
         ".ng-save-change.warn,.ng-save-name.warn{color:var(--warn,#e6b450)}"
         "#ng-bag-info{font-size:13px;color:var(--ink-soft);margin-top:6px}"
         ".ng-save-pair{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:8px;margin:16px 0 0;width:100%}"
         ".ng-save-pair.single{grid-template-columns:minmax(0,1fr)}"
         ".ng-save-pair>button{box-sizing:border-box;width:100%;min-width:0;white-space:normal;overflow-wrap:anywhere}"
         ".ng-save-pair.single>button,#btn-save.hint{grid-column:1/-1}"
         ".ng-save-pair .ng-save{margin-top:0;padding:10px 8px;border-radius:14px}"
         ".ng-choice-label{display:block;font-size:13px;line-height:1.3}"
         ".ng-choice-value{display:block;font-size:18px;font-weight:700;line-height:1.3;margin-top:3px}"
         ".ng-choice-value.ng-nobag{font-size:12px;font-weight:400}"
         "#wo-body .ng-save-pair,.ng-extra-choice{margin-bottom:12px}"
         "</style>");

  h += F("<div class='ng-stage'>"
         "<div class='ng-be-warn' id='ng-be-warn'><span><b id='ng-be-t'></b> <span id='ng-be-s'></span></span>"
         "<a href='/config#sec-backend' id='ng-be-a'></a></div>"
         "<div class='ng-lift' id='ng-lift'><span id='ng-lift-t'></span>"
         "<button type='button' class='quiet' style='padding:5px 12px' id='ng-lift-b'></button></div>"
         "<div class='ng-grid'>"

         // Left Card: Spool - mirrors the display's NG left card
         "<div class='ng-card' id='ng-left' role='button' tabindex='0' style='--sp-id-bg:#1a1d24;--sp-id-ink:#ffffff;--sp-dark:#111418;--sp-dark-sub:#3d4652;--sp-light:#ffffff;--sp-light-sub:#d8e0ea'>"
         "<div class='ng-left-view active' id='sp-empty'>"
         "<div class='ng-state-icon'><svg viewBox='0 0 58 72' aria-hidden='true'><ellipse cx='18' cy='36' rx='17' ry='35'/><ellipse cx='40' cy='36' rx='17' ry='35'/><ellipse cx='40' cy='36' rx='5' ry='12'/></svg></div>"
         "<div class='ng-state-title'>");
  h += htmlEsc(T(STR_SLIM_NO_SPOOL));
  h += F("</div><div class='ng-state-sub'>");
  h += htmlEsc(T(STR_SLIM_NO_SPOOL_SUB));
  h += F("</div></div>"
         "<div class='ng-left-view' id='sp-notag'>"
         "<div class='ng-state-icon'><svg viewBox='0 0 48 48' aria-hidden='true' style='opacity:1'><rect x='3' y='12' width='42' height='25' rx='4'/><path d='M9 19h3m5 0h3m5 0h3m5 0h3M9 25h3m5 0h3m5 0h3m5 0h3M13 31h22'/></svg></div>"
         "<div class='ng-state-title'>");
  h += htmlEsc(T(STR_SLIM_NO_NFC));
  h += F("</div><div class='ng-state-action'>&#9776; &nbsp;");
  h += htmlEsc(T(STR_SLIM_PICK_ID));
  h += F("</div><div class='ng-state-sub'>");
  h += htmlEsc(T(STR_SLIM_NO_NFC_SUB));
  h += F("</div></div>"
         "<div class='ng-left-view' id='sp-unknown'>"
         "<div class='ng-state-icon'><div class='ng-unknown-icon'>?</div></div>"
         "<div class='ng-state-title' id='sp-unk-title'></div>"
         "<div class='ng-state-action warn' id='sp-unk-action'>");
  h += htmlEsc(T(STR_SLIM_CREATE_SPOOL));
  h += F("</div><div class='ng-state-uid' id='sp-unk-uid'></div></div>"
         "<div class='ng-left-view' id='sp-known'>"
         "<div id='sp-l1'></div><div id='sp-mat'></div><div id='sp-l2'></div>"
         "<span id='sp-id'></span><div id='sp-sub'></div>"
         "</div></div>"

         // Right Card: Net Weight
         "<div class='ng-card' id='ng-right' role='button' tabindex='0'>"
         "<div><div class='ng-top'><span class='ng-kick' id='wt-kick'>");
  h += T(STR_SLIM_NET_WEIGHT);
  h += F("</span><span class='ng-stab' id='wt-stab'><i></i><span id='wt-stab-t'>---</span></span></div>"
         "<div class='ng-wt-val'><span id='wt-num'>---</span><small>g</small></div>"
         "<div class='ng-bar'><i id='wt-bar'></i></div>"
         "<div class='ng-pct' id='wt-pct'>-- %</div>"
         "<div id='ng-bag-info' hidden></div>"
         "<div class='ng-save-meta' id='ng-save-meta' hidden></div></div>"
         "<div class='ng-save-pair single' id='ng-save-pair'>"
         "<button type='button' class='ng-save' id='btn-save' disabled>");
  h += T(STR_SLIM_SAVE_WEIGHT);
  h += F("</button><button type='button' class='ng-save' id='btn-save-bag' hidden disabled></button></div>"
         "<div class='ng-fb'><span class='msg' id='sc-msg'></span></div></div></div>");

  // Context-dependent action panel directly BELOW the two cards (NO modal overlay)
  h += F("<div class='card wide ng-drawer' id='ng-pick'><div class='ng-dhead'><h2 id='pick-title'></h2></div><div id='pick-body'></div><span class='msg' id='pick-msg'></span></div><div class='ng-details'><div class='card wide ng-drawer' id='ng-drawer'>"
         "<div class='ng-dhead'><button type='button' class='quiet' id='dr-back' hidden></button><h2 id='dr-title'></h2>"
         "<button type='button' class='quiet' id='dr-close'>&#10005;</button></div>"
         "<div id='dr-body'></div>"
         "<span class='msg' id='dr-msg'></span></div>"
         "<div class='card wide ng-drawer' id='ng-weight'><div class='ng-dhead'><h2 id='wo-title'></h2></div>"
         "<div id='wo-body'></div><span class='msg' id='wo-msg'></span></div></div>");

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
           "tareW:'Leergewicht',tareWLong:'Leerspulengewicht',tareHint:'Gewicht der leeren Spule, wird zur Berechnung des restlichen Filaments verwendet.',freeTag:'NFC-Tag ebenfalls lösen',unlink:'Tag lösen',archive:'Archivieren',"
           "dried:'Heute getrocknet',reactivate:'Reaktivieren',chgLoc:'Ändern',clrLoc:'Leeren',saveTareW:'Speichern',"
           "save:'Gewicht speichern',full:'Als voll speichern (100%)',tare:'Tarieren (0 g)',"
           "bagW:'Beutelgewicht',autoW:'Auto-Wiegen',on:'Ein',off:'Aus',"
           "newFromFil:'Neu aus Filament',enterId:'Per Spulen-ID verknüpfen',selExist:'Vorhandene Spule wählen',selViaId:'Per Spulen-ID auswählen',loadAssign:'Laden / Zuweisen',"
           "copyId:'Per Spulen-ID kopieren',copyIdHint:'Neue Spule als Kopie einer vorhandenen Spule',activeSp:'Aktive Spule kopieren',archSp:'Archivierte Spule kopieren',fromDb:'Neu aus Datenbank',"
           "activeSub:'Neue Spule aus einer aktiven Spule',archSub:'Neue Spule aus einer archivierten Spule',fromDbSub:'Aus Filament-Datenbank erstellen',fdbOff:'FilamentDB-Plugin ist in FilaMan nicht aktiv',"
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
           "tareW:'Poids à vide',tareWLong:'Poids de la bobine vide',tareHint:'Poids de la bobine vide, utilisé pour calculer le filament restant.',freeTag:'Libérer aussi le tag NFC',unlink:'Délier le tag',archive:'Archiver',"
           "dried:'Séché aujourd\x27hui',reactivate:'Réactiver',chgLoc:'Modifier',clrLoc:'Effacer',saveTareW:'Enregistrer',"
           "save:'Enregistrer le poids',full:'Marquer pleine (100%)',tare:'Tarer (0 g)',"
           "bagW:'Poids du sac',autoW:'Pesée auto',on:'Activé',off:'Désactivé',"
           "newFromFil:'Nouveau depuis filament',enterId:'Lier par ID de bobine',selExist:'Choisir une bobine existante',selViaId:'Choisir par ID de bobine',loadAssign:'Charger / Attribuer',"
           "copyId:'Copier par ID de bobine',copyIdHint:'Nouvelle bobine copiée depuis une bobine existante',activeSp:'Copier une bobine active',archSp:'Copier une bobine archivée',fromDb:'Nouveau depuis la base',"
           "activeSub:'Nouvelle bobine depuis une bobine active',archSub:'Nouvelle bobine depuis une bobine archivée',fromDbSub:'Créer depuis la base filaments',fdbOff:'Plugin FilamentDB non actif dans FilaMan',"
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
           "tareW:'Empty spool',tareWLong:'Empty spool weight',tareHint:'Weight of the empty spool, used to calculate the remaining filament.',freeTag:'Also release NFC tag',unlink:'Unlink tag',archive:'Archive',"
           "dried:'Dried today',reactivate:'Reactivate',chgLoc:'Change',clrLoc:'Clear',saveTareW:'Save',"
           "save:'Save weight',full:'Save as full (100%)',tare:'Tare (0 g)',"
           "bagW:'Bag weight',autoW:'Auto weight',on:'On',off:'Off',"
           "newFromFil:'New from Filament',enterId:'Link by Spool ID',selExist:'Select existing spool',selViaId:'Select via spool ID',loadAssign:'Load / Assign',"
           "copyId:'Copy by Spool ID',copyIdHint:'New spool copied from an existing spool',activeSp:'Copy active spool',archSp:'Copy archived spool',fromDb:'New from Database',"
           "activeSub:'New spool from an active spool',archSub:'New spool from an archived spool',fromDbSub:'Create from filament database',fdbOff:'FilamentDB plugin not active in FilaMan',"
           "initW:'Initial weight (g)',price:'Price (optional)',create:'Create spool',tareOk:'Scale tared to 0 g',"
           "pickVendor:'Select manufacturer',pickFil:'Select filament',pickMat:'Select material',pickConf:'Create spool',"
           "search:'Search…',back:'Back',loading:'Loading…',noFils:'No filaments found',noSpools:'No spools found',"
           "filCount:'filaments',refresh:'Refresh',idHint:'Enter a spool ID to load or link',"
           "lifted:'Spool removed — returning home in ',backHome:'Back to home',"
           "beDown:'Backend unreachable',beDownSub:'Check connection',beOpen:'Open Backend →'");
  }
  h += F("};");

  {
    struct DisplayText { const char *key; int id; };
    const DisplayText texts[] = {
      {"dUnknown", STR_SLIM_UNKNOWN_TAG}, {"dChecking", STR_SLIM_CHECKING},
      {"dDb", STR_SLIM_DB_WEIGHT}, {"dDbArch", STR_SLIM_DB_ARCH},
      {"dDbNone", STR_SLIM_DB_WEIGHT_NONE}
    };
    h += F("const DL={");
    for (size_t i = 0; i < sizeof(texts)/sizeof(texts[0]); ++i) {
      if (i) h += ',';
      h += texts[i].key; h += ':'; h += '"'; h += jsonEsc(T(texts[i].id)); h += '"';
    }
    h += F("};");
  }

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
  openPanel='';lastInfoSpoolId=0;
  $('ng-drawer').classList.remove('open');
  $('ng-left').classList.remove('sel');$('ng-right').classList.remove('sel');
}
let drawerSeq=0;
function showDrawer(kind,title,html){
  drawerSeq++;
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
    +'<div class="row ng-tare-row"><span class="k">'+L.tareWLong+'</span><span class="v">'+tareCtrl+'</span><small class="ng-tare-hint">'+L.tareHint+'</small></div></div>'
    +'<div class="ng-actions ng-mi-actions">'
    +(D.canDried&&!D.archived?'<button type="button" class="quiet" onclick="doDried()">'+L.dried+'</button>':'')
    +(D.archived?'<button type="button" id="dr-reactivate" onclick="doReactivate()">'+L.reactivate+'</button>':'')
    +(s.pageUrl?'<a class="quiet" style="text-decoration:none;display:inline-flex;align-items:center;padding:8px 14px;border-radius:10px;border:1px solid var(--line)" href="'+esc(s.pageUrl)+'" target="_blank" rel="noopener">'+esc(D.backendName||'Backend')+' &#8599;</a>':'')
    +'<div class="ng-actions-r">'
    +'<button type="button" class="quiet" onclick="doUnlink()">'+L.unlink+'</button>'
    +(!D.archived?'<button type="button" class="quiet" onclick="doArchive()">'+L.archive+'</button>':'')
    +'</div></div>';
  showDrawer('info',L.moreInfo+' · #'+s.id,html);
}
function doDried(){post('/api/scale/dried','').then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);if(r.ok)poll();});}
function doReactivate(inBag){
if(typeof inBag!=='boolean'&&D&&askBagChoice('dr-reactivate',Number(D.netG),v=>doReactivate(v)))return;
if(inBag===true&&!(D&&D.bagG>0))return;
post('/api/scale/reactivate',bagPayload(inBag,true)).then(r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);if(r.ok){closeDrawer();poll();}});}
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

function bagText(en,de,fr){return L.archive==='Archivieren'?de:L.archive==='Archiver'?fr:en;}
function bagGnum(v){return String(Math.round(Number(v)||0));}
function bagChoiceHtml(inBag,base,bag,disabled,archived){
 const label=inBag?bagText('Weighed in the bag','Im Beutel gewogen','Pesée dans le sachet')
                  :bagText('Save without bag','Ohne Beutel speichern','Enregistrer sans sachet');
 let value;
 const none=inBag&&!(bag>0);
 if(none)value=bagText('no bag weight set','kein Beutelgewicht','aucun poids de sachet');
 else{
   const v=Math.max(0,base-(inBag?bag:0));
   if(archived)value=bagText('Reactivate','Reaktivieren','Réactiver')+': '+bagGnum(v)+' g';
   else if(inBag)value=bagGnum(v)+' g';
   else value=bagGnum(v)+' g';
 }
 return '<span class="ng-choice-label">'+esc(label)+'</span><span class="ng-choice-value'+(none?' ng-nobag':'')+'">'+esc(value)+'</span>';
}
function saveMetaHtml(d){
 const s=d.spool;if(!s)return '';
 const vendor=s.vendor||'';
 return '<div class="ng-save-name">#'+Number(s.id)+'  '+esc(s.name||'')+(vendor?' - '+esc(vendor):'')+'</div>'
   +'<div class="ng-save-change"><span>'+esc(d.backendName||'Backend')+'  '+bagGnum(s.remainingG)+' g → '+bagGnum(d.netG)+' g</span>'
   +(d.archived?'':'<span>'+(Math.round(d.netG-s.remainingG)>=0?'+':'')+bagGnum(d.netG-s.remainingG)+' g</span>')+'</div>';
}
function bagPayload(inBag,spool){
 const b={subtractBag:inBag===true};
 if(spool&&D&&D.spool)b.spoolId=D.spool.id;
 return JSON.stringify(b);
}
// Secondary actions that also record a weighed value offer the same choice
// inline when a bag weight is configured.
function askBagChoice(anchor,base,callback,measured){
 if(measured===false||!D||!(D.bagG>0))return false;
 const a=$(anchor);if(!a)return false;
 document.querySelectorAll('.ng-extra-choice').forEach(e=>e.remove());
 const box=document.createElement('div');
 box.className='ng-save-pair ng-extra-choice';
 [false,true].forEach(inBag=>{
   const b=document.createElement('button');b.type='button';
   b.innerHTML=bagChoiceHtml(inBag,base,Number(D.bagG),false,false);
   b.addEventListener('click',()=>{box.remove();callback(inBag);});
   box.appendChild(b);
 });
 const parent=a.parentElement;
 if(parent&&parent.classList.contains('ng-actions'))parent.insertAdjacentElement('afterend',box);
 else a.insertAdjacentElement('afterend',box);
 a.addEventListener('focus',()=>{}, {once:true});
 box.scrollIntoView({behavior:'smooth',block:'nearest'});
 return true;
}

let weightKey='',weightSpool=0;
function openWeightOpts(){
  const visible=D&&D.recognized&&D.hasSpool&&D.spool&&!(D.liftedMs>0);
  const box=$('ng-weight');
  if(!visible){
    if(box.classList.contains('open')){box.classList.remove('open');$('wo-body').innerHTML='';$('wo-msg').textContent='';}
    weightKey='';weightSpool=0;return;
  }
  const saveDisabled=!(D.scaleFitted&&D.scaleReady&&D.stable);
  const html='<div class="ng-save-meta" style="margin-top:0">'+saveMetaHtml(D)+'</div>'
    +'<div class="ng-save-pair">'
    +'<button type="button" id="wo-save" onclick="doSave(false)"'+(saveDisabled?' disabled':'')+'>'+bagChoiceHtml(false,Number(D.netG),Number(D.bagG||0),saveDisabled,false)+'</button>'
    +'<button type="button" id="wo-save-bag" onclick="doSave(true)"'+(saveDisabled||!(D.bagG>0)?' disabled':'')+'>'+bagChoiceHtml(true,Number(D.netG),Number(D.bagG||0),saveDisabled,false)+'</button></div>'
    +'<div class="rows" style="margin-bottom:12px">'
    +'<div class="row"><span class="k">'+L.bagW+'</span><span class="v">'+Math.round(D.bagG||0)+' g</span></div>'
    +'<div class="row"><span class="k">'+L.autoW+'</span><span class="v">'+(D.autoWeight?L.on:L.off)+'</span></div></div>'
    +'<div class="ng-actions">'
    +'<button type="button" class="quiet" id="wo-full" onclick="doFull()">'+L.full+'</button>'
    +'<button type="button" class="quiet" onclick="doTare()">'+L.tare+'</button>'
    +'<div class="ng-actions-r"><button type="button" class="quiet" onclick="doArchive()">'+L.archive+'</button></div></div>';
  if(weightSpool!==D.spool.id){$('wo-msg').textContent='';weightSpool=D.spool.id;}
  if(weightKey!==html){$('wo-body').innerHTML=html;weightKey=html;}
  $('wo-title').textContent=L.weightOpts;
  box.classList.add('open');
}
function renderLeftCard(d,st){
  const lc=$('ng-left');
  const views={empty:'sp-empty',no_tag:'sp-notag',unknown_tag:'sp-unknown',spool:'sp-known'};
  Object.keys(views).forEach(k=>$(views[k]).classList.toggle('active',k===st));
  if(st==='spool'){
    const s=d.spool;
    const hex=String(s.displayColor!==undefined?s.displayColor:(s.colorHex||'')).replace('#','').slice(0,6);
    const valid=/^[0-9a-fA-F]{6}$/.test(hex);
    let light=false,lum=0;
    if(valid){
      const n=parseInt(hex,16);
      const lin=v=>{v/=255;return v<=0.03928?v/12.92:Math.pow((v+0.055)/1.055,2.4);};
      lum=.2126*lin((n>>16)&255)+.7152*lin((n>>8)&255)+.0722*lin(n&255);
      light=lum>.40;
    }
    lc.style.background=valid?'#'+hex:'var(--surface)';
    lc.style.color=light?'var(--sp-dark)':'var(--sp-light)';
    lc.style.setProperty('--sp-sub',light?'var(--sp-dark-sub)':'var(--sp-light-sub)');
    lc.style.borderColor=(!valid||light||lum<.04)?'var(--line)':'#'+hex;
    const material=s.displayMaterial||s.material||'-';
    $('sp-l1').textContent=s.displayVendor!==undefined?s.displayVendor:(s.vendor||'');
    const mat=$('sp-mat');mat.textContent=material;
    mat.style.fontSize=material.length<=4?'54px':material.length<=8?'32px':'25px';
    $('sp-l2').textContent=s.name||'';
    $('sp-id').textContent='ID: #'+s.id;
    const remaining=Number(s.remainingG);
    $('sp-sub').textContent=d.archived?DL.dDbArch.replace('%d',String(Math.round(remaining)))
      :remaining>=0?DL.dDb.replace('%d',String(Math.round(remaining))):DL.dDbNone;
  }else{
    lc.style.background='var(--surface)';lc.style.color='var(--ink)';lc.style.borderColor='var(--line)';
    if(st==='unknown_tag'){
      const chk=!!d.lookupBusy;
      $('sp-unk-title').textContent=chk?DL.dChecking:DL.dUnknown;
      $('sp-unk-action').style.display=chk?'none':'';
      $('sp-unk-uid').textContent=d.tagUid?'UID: '+d.tagUid:'';
    }
  }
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
    +'<button type="button" class="ng-mbtn" onclick="openCopyIdEntry()"><b>'+L.copyId+'</b><span>'+L.copyIdHint+'</span></button>'
    +'<button type="button" class="ng-mbtn" onclick="openSpoolList(false)"><b>'+L.activeSp+'</b><span>'+L.activeSub+'</span></button>'
    +'<button type="button" class="ng-mbtn" onclick="openSpoolList(true)"><b>'+L.archSp+'</b><span>'+L.archSub+'</span></button>';
  if(!D||D.fdbOffered!==false){
    m+='<button type="button" class="ng-mbtn" id="db-menu-btn" onclick="openDbPicker()"><b>'+L.fromDb+'</b><span>'+L.fromDbSub+'</span></button>';
  }
  m+='</div>';
  showDrawer('assign',title,m);
  syncDbAvailability();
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

// Active / archived spools: manufacturer -> filament -> spools.
let SP_VENDORS=[],SP_VENDOR=null,SP_FILS=[],SP_FIL=null,SP_CHOSEN=null,SP_BY_ID=false;
function scTr(en,de,fr){return L.archive==='Archivieren'?de:L.archive==='Archiver'?fr:en;}
function spVendor(s){return (s.vendor||'').trim().toLowerCase();}
function spColor(s){return String(s.color||'3B82F6').replace('#','').toUpperCase();}
function spFilKey(s){return s.filamentId>0?'id:'+s.filamentId:JSON.stringify([spVendor(s),s.name||'',s.material||'',spColor(s)]);}
function spCount(n){return n+' '+scTr(n===1?'spool':'spools',n===1?'Spule':'Spulen',n===1?'bobine':'bobines');}
function spTitle(){return SP_ARCH?L.archSp:L.activeSp;}
function spHead(back,extra){return '<div class="ng-pick-head"><button type="button" class="quiet" onclick="'+esc(back)+'">&#8592; '+L.back+'</button>'+(extra||'')+'</div>';}
function spSearch(q,fn){return '<input type="text" id="sp-q" value="'+esc(q||'')+'" placeholder="'+L.search+'" oninput="'+fn+'(this.value)" style="flex:1;min-width:140px">';}
function spSet(title,h,q){$('dr-title').textContent=title;$('dr-body').innerHTML=h;const inp=$('sp-q');if(inp&&q){inp.focus();inp.setSelectionRange(q.length,q.length);}}
function openSpoolList(archived,forceReload){
  SP_ARCH=!!archived;
  const keep=!!forceReload;
  if(!keep){SP_VENDOR=null;SP_FIL=null;}
  showDrawer('assign',spTitle(),spHead('openAssignMenu()')+'<p class="hint">'+L.loading+'</p>');
  const seq=drawerSeq;
  const fail=()=>{if(seq===drawerSeq)$('dr-body').innerHTML=spHead('openAssignMenu()')+'<p class="hint">'+WS.err+'</p>';};
  fetch('/api/scale/spools?archived='+(SP_ARCH?'1':'0'),{cache:'no-store'}).then(r=>r.json()).then(d=>{
    if(seq!==drawerSeq)return;
    if(!d||!d.ok){fail();return;}
    SP_LIST=d.items||[];
    if(keep&&SP_FIL)renderSpoolList('');
    else if(keep&&SP_VENDOR)renderSpoolFilaments();
    else renderSpoolVendors('');
  }).catch(fail);
}
const spRefresh=()=>'<button type="button" class="quiet" onclick="openSpoolList(SP_ARCH,true)">'+L.refresh+'</button>';
function renderSpoolVendors(q){
  SP_VENDOR=null;SP_FIL=null;
  const groups=new Map();
  (SP_LIST||[]).forEach(s=>{
    const k=spVendor(s);
    if(!groups.has(k))groups.set(k,{key:k,name:(s.vendor||'').trim()||'—',filaments:new Set(),count:0});
    const g=groups.get(k);g.filaments.add(spFilKey(s));g.count++;
  });
  SP_VENDORS=Array.from(groups.values()).sort((a,b)=>a.name.localeCompare(b.name));
  const qq=(q||'').trim().toLowerCase();
  let h=spHead('openAssignMenu()',spSearch(q,'renderSpoolVendors')+spRefresh())+'<div class="ng-pick-grid">';
  let shown=0;
  SP_VENDORS.forEach((v,i)=>{
    if(qq&&!v.name.toLowerCase().includes(qq))return;
    shown++;
    h+='<button type="button" class="ng-pick-btn" onclick="pickSpoolVendor('+i+')"><div class="ng-pick-meta"><b>'+esc(v.name)+'</b><span>'
      +v.filaments.size+' '+esc(L.filCount)+' · '+spCount(v.count)+'</span></div></button>';
  });
  h+='</div>'+(shown?'':'<p class="hint">'+L.noSpools+'</p>');
  spSet(spTitle()+' · '+L.pickVendor,h,q);
}
function pickSpoolVendor(i){const v=SP_VENDORS[i];if(!v)return;SP_VENDOR=v;renderSpoolFilaments();}
function renderSpoolFilaments(){
  if(!SP_VENDOR){renderSpoolVendors('');return;}
  SP_FIL=null;
  const groups=new Map();
  (SP_LIST||[]).forEach(s=>{
    if(spVendor(s)!==SP_VENDOR.key)return;
    const k=spFilKey(s);
    if(!groups.has(k))groups.set(k,{key:k,row:s,count:0});
    groups.get(k).count++;
  });
  SP_FILS=Array.from(groups.values()).sort((a,b)=>(a.row.name||'').localeCompare(b.row.name||''));
  let h=spHead('renderSpoolVendors()','<span class="pill">'+esc(SP_VENDOR.name)+'</span>')+'<div class="ng-pick-grid">';
  SP_FILS.forEach((f,i)=>{
    const s=f.row,col=spColor(s);
    h+='<button type="button" class="ng-pick-btn" onclick="pickSpoolFilament('+i+')">'
      +'<i class="ng-sw" style="background:#'+esc(col)+'"></i><div class="ng-pick-meta"><b>'+esc(s.name||'—')+'</b>'
      +'<span>'+esc(s.material||'—')+' · #'+esc(col)+' · '+spCount(f.count)+'</span></div></button>';
  });
  h+='</div>'+(SP_FILS.length?'':'<p class="hint">'+L.noSpools+'</p>');
  spSet(spTitle()+' · '+L.pickFil,h);
}
function pickSpoolFilament(i){SP_FIL=SP_FILS[i]||null;if(SP_FIL)renderSpoolList('');}
function renderSpoolList(q){
  if(!SP_FIL){renderSpoolFilaments();return;}
  const qq=(q||'').trim().toLowerCase();
  const list=(SP_LIST||[]).filter(s=>spVendor(s)===SP_VENDOR.key&&spFilKey(s)===SP_FIL.key)
    .filter(s=>!qq||('#'+s.id+' '+(s.vendor||'')+' '+(s.name||'')+' '+(s.material||'')).toLowerCase().includes(qq));
  let h=spHead('renderSpoolFilaments()',spSearch(q,'renderSpoolList')+spRefresh());
  if(!list.length)h+='<p class="hint">'+L.noSpools+'</p>';
  else{
    h+='<div class="ng-pick-grid">';
    list.forEach(s=>{
      h+='<button type="button" class="ng-pick-btn" onclick="openSpoolChoice('+Number(s.id)+')">'
        +'<i class="ng-sw" style="background:#'+esc(spColor(s))+'"></i>'
        +'<div class="ng-pick-meta"><b>#'+Number(s.id)+' · '+esc(s.vendor||'—')+'</b>'
        +'<span>'+esc(s.name||'—')+' · '+esc(s.material||'—')+' · '+Math.round(s.remainingG||0)+' g</span></div></button>';
    });
    h+='</div>';
  }
  spSet(spTitle()+' · '+(SP_FIL.row.name||SP_FIL.row.material||'—'),h,q);
}
function openCopyIdEntry(){
  const title=L.copyId;
  const h=spHead('openAssignMenu()')+'<p class="hint" style="margin-bottom:10px">'+L.copyIdHint+'</p>'
    +'<div class="inrow"><input type="number" id="copy-id" min="1" placeholder="ID" style="max-width:160px">'
    +'<button type="button" onclick="doCopyIdLookup()">'+L.copyId+'</button></div>';
  showDrawer('assign',title,h);
  const inp=$('copy-id');if(inp){inp.focus();inp.addEventListener('keydown',e=>{if(e.key==='Enter')doCopyIdLookup();});}
}
function previewCard(s){
  const hex=String(spColor(s)||'').replace('#','').slice(0,6);
  const valid=/^[0-9a-fA-F]{6}$/.test(hex);
  let light=false,lum=0;
  if(valid){
    const n=parseInt(hex,16);
    const lin=v=>{v/=255;return v<=0.03928?v/12.92:Math.pow((v+0.055)/1.055,2.4);};
    lum=.2126*lin((n>>16)&255)+.7152*lin((n>>8)&255)+.0722*lin(n&255);
    light=lum>.40;
  }
  const bg=valid?'#'+hex:'var(--surface)';
  const ink=light?'#111418':'#ffffff';
  const sub=light?'#3d4652':'#d8e0ea';
  const border=(!valid||light||lum<.04)?'var(--line)':'#'+hex;
  const material=s.material||'—';
  const matSize=material.length<=4?'54px':material.length<=8?'32px':'25px';
  const rem=Math.round(Number(s.remainingG)||0);
  const total=Math.round(Number(s.weight)||0);
  const left=$('ng-left');
  const size=left&&left.offsetWidth>0?('width:'+left.offsetWidth+'px;height:'+left.offsetHeight+'px;'):'';
  return '<div class="ng-preview" style="'+size+'background:'+bg+';color:'+ink+';border-color:'+border+';--sp-sub:'+sub+'">'
    +'<div class="pv-vendor">'+esc(s.vendor||'—')+'</div>'
    +'<div class="pv-mat" style="font-size:'+matSize+'">'+esc(material)+'</div>'
    +'<div class="pv-name">'+esc(s.name||'—')+'</div>'
    +'<span class="pv-id">ID: #'+Number(s.id)+'</span>'
    +'<div class="pv-sub">'+rem+' / '+total+' g</div></div>';
}
let LINK_PREVIEW_ID=0;
async function previewSpoolId(id,copy){
  const seq=drawerSeq;
  let d=null;
  try{const r=await fetch('/api/scale/spool?id='+id,{cache:'no-store'});d=await r.json();}catch(e){}
  if(seq!==drawerSeq)return;
  if(!d||!d.ok||!d.spool){flash('dr-msg',d&&d.error?d.error:WS.err,true,4000);return;}
  if(copy){SP_CHOSEN=d.spool;SP_BY_ID=true;renderSpoolChoice();return;}
  LINK_PREVIEW_ID=Number(d.spool.id)||id;
  const h='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openIdEntry()">&#8592; '+L.back+'</button></div>'
    +previewCard(d.spool)
    +'<div class="ng-actions"><button type="button" id="pv-link" onclick="doAssignId(LINK_PREVIEW_ID)">'+scTr('Link','Verknüpfen','Lier')+'</button></div>';
  showDrawer('assign',L.enterId,h);
}
async function doCopyIdLookup(){
  const id=Number($('copy-id')&&$('copy-id').value);
  if(!Number.isInteger(id)||id<1){flash('dr-msg',scTr('Enter a valid Spool ID','Gültige Spulen-ID eingeben','Saisir un ID de bobine valide'),true,3000);return;}
  await previewSpoolId(id,true);
}
function openSpoolChoice(id){
  SP_CHOSEN=(SP_LIST||[]).find(s=>s.id===id)||null;
  if(!SP_CHOSEN)return;
  SP_BY_ID=false;renderSpoolChoice();
}
function renderSpoolChoice(){
  const s=SP_CHOSEN;if(!s)return;
  const w=s.weight>0?s.weight:1000,sw=s.spoolWeight>0?s.spoolWeight:0;
  const back=SP_BY_ID?'openCopyIdEntry()':'renderSpoolList()';
  let h=(SP_BY_ID?('<div class="ng-pick-head"><button type="button" class="quiet" onclick="openCopyIdEntry()">&#8592; '+L.back+'</button></div>'+previewCard(s)):(spHead(back)+'<div class="ng-sum"><i class="ng-sw" style="width:28px;height:28px;background:#'+esc(spColor(s))+'"></i>'
    +'<div class="ng-pick-meta"><b>#'+Number(s.id)+' · '+esc(s.vendor||'—')+' · '+esc(s.name||'—')+'</b>'
    +'<span>'+esc(s.material||'—')+' · '+Math.round(s.remainingG||0)+' g</span></div></div>'))
    +'<p class="hint">'+(D&&D.tagUid?scTr('Create a new spool from this spool and link the present tag.','Neue Spule aus dieser Spule erstellen und den vorhandenen Tag verknüpfen.','Créer une nouvelle bobine à partir de celle-ci et lier le tag présent.')
      :scTr('Create a new spool from this spool.','Neue Spule aus dieser Spule erstellen.','Créer une nouvelle bobine à partir de celle-ci.'))+'</p>'
    +'<div class="grid" style="margin-bottom:14px">'
    +'<div class="field"><label>'+L.initW+'</label><input type="number" id="cp-wt" min="0" value="'+esc(w)+'"></div>'
    +'<div class="field"><label>'+L.tareW+'</label><input type="number" id="cp-sw" min="0" value="'+esc(sw)+'"></div></div>'
    +'<div class="ng-actions"><button type="button" id="cp-go" onclick="doCopySpool()">'+(SP_BY_ID?scTr('Copy','Kopieren','Copier'):scTr('Create copy','Kopie erstellen','Créer la copie'))+'</button>'
    +(!SP_BY_ID?'<button type="button" class="quiet" onclick="linkChosenSpool()">'+(D&&D.tagUid?scTr('Link tag to this spool','Tag mit dieser Spule verknüpfen','Lier le tag à cette bobine'):L.loadAssign)+'</button>':'')
    +'</div>';
  spSet(spTitleForChoice(),h);
}
function spTitleForChoice(){return SP_BY_ID?L.copyId:spTitle();}
async function doCopySpool(inBag){
  const s=SP_CHOSEN;if(!s)return;
  const btn=$('cp-go');if(btn&&btn.disabled)return;
  if(typeof inBag!=='boolean'&&D){
    const t=Number($('cp-sw').value)||Number(D.spoolOffsetG)||0;
    if(askBagChoice('cp-go',Number(D.grossG)-t,v=>doCopySpool(v),!!(D.scaleFitted&&D.scaleReady)))return;
  }
  if(btn)btn.disabled=true;
  const uid=(D&&D.tagUid)||'';
  const body={filamentId:s.filamentId||0,templateSpoolId:s.id,initialWeight:Number($('cp-wt').value)||1000,spoolWeight:Number($('cp-sw').value)||0,price:0,uid:uid,subtractBag:inBag===true};
  const r=await post('/api/scale/create',JSON.stringify(body));
  if(btn)btn.disabled=false;
  if(r.ok){flash('sc-msg',WS.ok,false,4000);closeDrawer();poll();}
  else flash('dr-msg',r.d&&r.d.error?r.d.error:WS.err,true,4000);
}
function linkChosenSpool(){if(SP_CHOSEN)doAssignId(SP_CHOSEN.id);}

// Inline New from Database picker (keeps top two cards visible)
function syncDbAvailability(){
  const b=$('db-menu-btn');
  if(!b){return;}
  const off=!!(D&&D.fdbInactive);
  b.disabled=off;
  const sub=b.querySelector('span');
  const text=off?(D.fdbInactiveMsg||L.fdbOff):L.fromDbSub;
  if(sub&&sub.textContent!==text)sub.textContent=text;
}
function markDbResult(d){
  if(d&&d.inactive&&D){D.fdbInactive=true;D.fdbInactiveMsg=d.error||L.fdbOff;}
}
function openDbPicker(){
  if(D&&D.fdbInactive){syncDbAvailability();return;}
  FDB_M='';FDB_MAT='';FDB_ENTRIES=null;FDB_E=null;
  showDrawer('assign',L.fromDb+' · '+L.pickVendor,'<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+L.loading+'</p>');
  pollDbMakers();
}
function pollDbMakers(){
  if(openPanel!=='assign')return;
  const seq=drawerSeq;
  fetch('/api/scale/fdb',{cache:'no-store'}).then(r=>r.json()).then(d=>{if(seq!==drawerSeq||openPanel!=='assign')return;markDbResult(d);
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    if(d.loading){setTimeout(pollDbMakers,800);return;}
    FDB_MAKERS=d.makers||[];renderDbMakers('');
  }).catch(()=>{if(seq!==drawerSeq||openPanel!=='assign')return;$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="openAssignMenu()">&#8592; '+L.back+'</button></div><p class="hint">'+WS.err+'</p>';});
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
  drawerSeq++;
  FDB_M=m;
  $('dr-title').textContent=L.fromDb+' · '+L.pickMat;
  $('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="renderDbMakers(\'\')">&#8592; '+L.back+'</button><span class="pill">'+esc(m)+'</span></div><p class="hint">'+L.loading+'</p>';
  pollDbMats();
}
function pollDbMats(){
  if(openPanel!=='assign'||!FDB_M)return;
  const seq=drawerSeq;
  fetch('/api/scale/fdb?maker='+encodeURIComponent(FDB_M),{cache:'no-store'}).then(r=>r.json()).then(d=>{if(seq!==drawerSeq||openPanel!=='assign')return;markDbResult(d);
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
  }).catch(()=>{if(seq!==drawerSeq||openPanel!=='assign')return;$('dr-body').innerHTML='<p class="hint">'+WS.err+'</p>';});
}
function pickDbMat(mat){
  drawerSeq++;
  FDB_MAT=mat;
  $('dr-title').textContent=L.fromDb+' · '+L.pickFil;
  $('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="pickDbMaker(FDB_M)">&#8592; '+L.back+'</button><span class="pill">'+esc(FDB_M)+' · '+esc(mat)+'</span></div><p class="hint">'+L.loading+'</p>';
  pollDbEntries();
}
function pollDbEntries(){
  if(openPanel!=='assign'||!FDB_M||!FDB_MAT)return;
  const seq=drawerSeq;
  fetch('/api/scale/fdb?maker='+encodeURIComponent(FDB_M)+'&material='+encodeURIComponent(FDB_MAT),{cache:'no-store'}).then(r=>r.json()).then(d=>{if(seq!==drawerSeq||openPanel!=='assign')return;markDbResult(d);
    if(!d||!d.ok){$('dr-body').innerHTML='<div class="ng-pick-head"><button type="button" class="quiet" onclick="pickDbMaker(FDB_M)">&#8592; '+L.back+'</button></div><p class="hint">'+(d&&d.error?esc(d.error):WS.err)+'</p>';return;}
    if(d.loading){setTimeout(pollDbEntries,800);return;}
    FDB_ENTRIES=d.items||[];renderDbEntries('');
  }).catch(()=>{if(seq!==drawerSeq||openPanel!=='assign')return;$('dr-body').innerHTML='<p class="hint">'+WS.err+'</p>';});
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
function doDbCreate(inBag){
  if(!FDB_E)return;
  const wt=+$('db-wt').value||1000,sw=+$('db-tare').value||0;
  if(typeof inBag!=='boolean'&&D&&askBagChoice('db-go',Number(D.grossG)-sw,v=>doDbCreate(v),!!(D.scaleFitted&&D.scaleReady&&D.grossG>=15)))return;
  const btn=$('db-go');if(btn)btn.disabled=true;
  post('/api/scale/fdb-create',JSON.stringify({maker:FDB_M,material:FDB_MAT,idx:FDB_E.idx,initialWeight:wt,spoolWeight:sw,subtractBag:inBag===true})).then(r=>{
    if(btn)btn.disabled=false;
    flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);
    if(r.ok){closeDrawer();poll();}
  });
}

function doTare(){post('/api/scale/tare','').then(r=>{flash('sc-msg',r.ok?L.tareOk:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,3500);poll();});}
function doSave(inBag){if(!D||!D.hasSpool||!D.scaleFitted||!D.scaleReady||!D.stable)return;if(inBag===true&&!(D.bagG>0))return;post('/api/scale/save',bagPayload(inBag,true)).then(r=>{flash('sc-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
function doFull(inBag){
if(typeof inBag!=='boolean'&&D&&askBagChoice('wo-full',Number(D.netG),v=>doFull(v)))return;
post('/api/scale/full',bagPayload(inBag,true)).then(r=>{flash('wo-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);poll();});}
let destructivePending=false;
function askArchiveTag(text,release,keep,cancel){
  if(typeof ASK!=='undefined'&&ASK&&ASK.done)ASK.done(false);
  return new Promise(resolve=>{
    const prev=document.activeElement;
    const b=document.createElement('div');b.className='ask open';
    const ac=document.createElement('div');ac.className='ac';ac.style.maxWidth='480px';
    ac.setAttribute('role','dialog');ac.setAttribute('aria-modal','true');ac.setAttribute('aria-describedby','archive-askt');
    const p=document.createElement('p');p.id='archive-askt';p.textContent=text;ac.appendChild(p);
    const row=document.createElement('div');row.className='inrow';
    row.style.display='flex';row.style.flexDirection='column';row.style.alignItems='stretch';row.style.gap='8px';
    function done(v){if(!b.isConnected)return;b.remove();if(prev&&prev.focus){try{prev.focus();}catch(x){}}resolve(v);}
    [[release,'release',''],[keep,'keep','quiet'],[cancel,'cancel','quiet']].forEach(o=>{
      const btn=document.createElement('button');btn.type='button';btn.textContent=o[0];btn.className=o[2];
      btn.addEventListener('click',()=>done(o[1]));row.appendChild(btn);
    });
    ac.appendChild(row);b.appendChild(ac);document.body.appendChild(b);
    const bs=Array.from(row.querySelectorAll('button'));
    b.addEventListener('click',e=>{if(e.target===b)done('cancel');});
    b.addEventListener('keydown',e=>{
      if(e.key==='Escape'){e.preventDefault();done('cancel');}
      else if(e.key==='Tab'){
        e.preventDefault();const i=bs.indexOf(document.activeElement);
        bs[(i+(e.shiftKey?bs.length-1:1))%bs.length].focus();
      }
    });
    bs[2].focus();
  });
}
async function confirmSpoolAction(archive){
  if(destructivePending||!D||!D.spool)return;
  const s=D.spool,id=s.id,uid=D.tagUid||'';
  const de=L.archive==='Archivieren',fr=L.archive==='Archiver';
  const tr=(en,d,f)=>de?d:fr?f:en;
  const name='#'+id+' '+[s.vendor,s.name].filter(Boolean).join(' ');
  const tag=uid||tr('no tag on the reader','kein Tag auf dem Lesegerät','aucune étiquette sur le lecteur');
  const linked=(s.boundUids||0)>0||!!(D.tagPresent&&uid);
  destructivePending=true;
  try{
    let ok=false,free=false;
    if(archive){
      const text=tr('Archive spool ','Spule archivieren: ','Archiver la bobine : ')+name+'?';
      if(linked){
        const question=text+'\n\n'+tr('Also release the NFC/RFID tag? All tags of this spool will be unlinked.','Auch den NFC-/RFID-Tag freigeben? Alle Tags werden von der Spule getrennt.','Libérer aussi le tag NFC/RFID ? Tous les tags de cette bobine seront dissociés.')+(uid?'\n'+tr('Tag UID: ','Tag-UID: ','UID du tag : ')+uid:'');
        const choice=await askArchiveTag(question,
          tr('Archive and release tag','Archivieren und Tag freigeben','Archiver et libérer le tag'),
          tr('Archive, keep tag','Archivieren, Tag behalten','Archiver, conserver le tag'),
          tr('Cancel','Abbrechen','Annuler'));
        ok=choice==='release'||choice==='keep';free=choice==='release';
      }else ok=await ask(text,L.archive,true,'');
    }else{
      let text=tr('Unlink tag from spool ','Tag von Spule lösen: ','Dissocier l’étiquette de la bobine : ')+name+'?'
        +'\n'+tr('Tag UID: ','Tag-UID: ','UID de l’étiquette : ')+tag;
      if((s.boundUids||0)>1)text+='\n'+tr('All tags linked to this spool will be unlinked.','Alle verknüpften Tags dieser Spule werden gelöst.','Toutes les étiquettes liées à cette bobine seront dissociées.');
      ok=await ask(text,L.unlink,true,'');
    }
    if(!ok)return;
    if(!D||!D.spool||D.spool.id!==id||(D.tagUid||'')!==uid){
      flash('sc-msg',tr('The spool or tag has changed. Action cancelled.','Die Spule oder der Tag hat sich geändert. Aktion abgebrochen.','La bobine ou l’étiquette a changé. Action annulée.'),true,4000);
      return;
    }
    const payload=archive?{id:id,uid:uid,freeTag:free}:{id:id,uid:uid};
    const r=await post(archive?'/api/scale/archive':'/api/scale/unlink',JSON.stringify(payload));
    flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);
    if(r.ok){closeDrawer();poll();}
  }finally{destructivePending=false;}
}
function doUnlink(){return confirmSpoolAction(false);}
function doArchive(){return confirmSpoolAction(true);}
function doAssign(){const id=+$('as-id').value;if(!id||id<1){flash('dr-msg','Enter a valid Spool ID',true,3000);return;}previewSpoolId(id,false);}
async function doAssignId(id){
  const uid=(D&&D.tagUid)||'';
  const done=r=>{flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}};
  const payload={id:id};
  if(D)payload.uid=uid;
  let r=await post('/api/scale/assign',JSON.stringify(payload));
  if(!r.ok&&r.d&&r.d.conflictSpool){
    const from=Number(r.d.conflictSpool);
    const text=scTr('This tag is linked to spool #'+from+'. Move it to spool #'+id+'?',
      'Dieser Tag ist mit Spule #'+from+' verknüpft. Zu Spule #'+id+' verschieben?',
      'Cette étiquette est liée à la bobine #'+from+'. La déplacer vers la bobine #'+id+' ?')+'\nUID: '+uid;
    const yes=await ask(text,scTr('Move tag','Tag verschieben','Déplacer l’étiquette'),true,'');
    if(!yes)return;
    if(!D||(D.tagUid||'')!==uid){
      flash('dr-msg',scTr('The tag has changed. Action cancelled.','Der Tag hat sich geändert. Aktion abgebrochen.','L’étiquette a changé. Action annulée.'),true,4000);
      return;
    }
    r=await post('/api/scale/assign',JSON.stringify({id:id,uid:uid,moveFrom:from}));
  }
  done(r);
}
function doCreate(inBag){if(!PICK_F){flash('dr-msg',WS.err,true,3000);return;}const wt=+$('cr-wt').value||1000,sw=+$('cr-tare').value||0,pr=+$('cr-pr').value||0;
if(typeof inBag!=='boolean'&&D&&askBagChoice('cr-go',Number(D.grossG)-(sw>0?sw:Number(D.spoolOffsetG)||0),v=>doCreate(v),!!(D.scaleFitted&&D.scaleReady)))return;
const btn=$('cr-go');if(btn)btn.disabled=true;post('/api/scale/create',JSON.stringify({filamentId:PICK_F.id||0,templateSpoolId:PICK_F.tpl||0,initialWeight:wt,spoolWeight:sw,price:pr,subtractBag:inBag===true})).then(r=>{if(btn)btn.disabled=false;flash('dr-msg',r.ok?WS.ok:(r.d&&r.d.error?r.d.error:WS.err),!r.ok,4000);if(r.ok){closeDrawer();poll();}});}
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
  const close=$('dr-close');
  if(close)close.hidden=(openPanel==='assign'||openPanel==='info'||openPanel==='weight');
  const found=[...document.querySelectorAll('#dr-body button')].find(b=>b.closest('.ng-pick-head') && b.textContent.indexOf(L.back)>=0);
  const prev=$('dr-back');
  if(found){
    if(prev && prev.parentNode===head) prev.remove();
    found.id='dr-back';
    found.hidden=false;
    head.insertBefore(found, title);
    head.classList.add('has-back');
    return;
  }
  if(openPanel!=='assign'||$('dr-body').querySelector('.ng-menu')){
    if(prev && prev.parentNode===head) prev.remove();
    head.classList.remove('has-back');
    return;
  }
  // Every subview of New / Copy must remain navigable, including after an error.
  if(!prev){
    const b=document.createElement('button');
    b.type='button';b.className='quiet';b.id='dr-back';
    b.textContent='← '+L.back;
    b.onclick=()=>openAssignMenu();
    head.insertBefore(b,title);
  }
  head.classList.add('has-back');
}
let prevScaleState='';
function render(d){
  const stNow=stateOf(d);
  try{renderScale(d,stNow);syncDbAvailability();}finally{prevScaleState=stNow;}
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

  const lc=$('ng-left'),rc=$('ng-right');
  lc.classList.toggle('static',st==='empty');
  rc.classList.add('static');
  renderLeftCard(d,st);
  openWeightOpts();
  if(st==='spool'){
    const s=d.spool;
    // A spool that became known replaces the cards for an unidentified one.
    syncPick(st);
    if(prevScaleState&&prevScaleState!=='spool'&&openPanel!==''&&openPanel!=='info'&&openPanel!=='weight'){
      closeDrawer();
    }
    // A recognised spool always shows More Info from the live data already
    // received. Opening it sends no request; locations load only on Change.
    infoDismissedId=0;
    if(d.liftedMs>0){
      if(openPanel==='info')closeDrawer();
    }else if(openPanel===''||openPanel==='assign'){
      openMoreInfo();
    }else if(openPanel==='info'&&(lastInfoSpoolId!==s.id||!$('ng-drawer').classList.contains('open'))){
      openMoreInfo();
    }
  }else{
    infoDismissedId=0;
    if(openPanel==='info'||openPanel==='weight')closeDrawer();
    const assignable=(st==='unknown_tag'&&!d.lookupBusy)||st==='no_tag';
    if(assignable){
      // Always shown for an unknown tag and for a spool without a tag.
      if(openPanel==='') openAssignMenu();
    }else if(openPanel==='assign'&&st!=='unknown_tag'&&st!=='no_tag'){
      closeDrawer();
    }
    syncPick(st);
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
  const sb=$('btn-save'),bb=$('btn-save-bag');
  const bagInfo=$('ng-bag-info'),meta=$('ng-save-meta'),pair=$('ng-save-pair');
  bagInfo.hidden=!(st==='spool'&&wtReady&&d.bagG>0);
  if(!bagInfo.hidden)bagInfo.textContent=bagText('Without bag','Ohne Beutel','Sans sachet')+' (-'+bagGnum(d.bagG)+' g): '+bagGnum(d.netBagG)+' g';
  meta.hidden=st!=='spool';
  pair.classList.toggle('single',st!=='spool');
  bb.hidden=st!=='spool';
  if(st==='spool'){
    const mh=saveMetaHtml(d);if(meta.innerHTML!==mh)meta.innerHTML=mh;
    sb.disabled=!wtReady||!d.stable;
    bb.disabled=sb.disabled||!(d.bagG>0);
    const h1=bagChoiceHtml(false,Number(d.netG),Number(d.bagG||0),sb.disabled,!!d.archived);
    const h2=bagChoiceHtml(true,Number(d.netG),Number(d.bagG||0),bb.disabled,!!d.archived);
    if(sb.innerHTML!==h1)sb.innerHTML=h1;
    if(bb.innerHTML!==h2)bb.innerHTML=h2;
    sb.classList.remove('hint');
  }else{
    // Only clicking this "Tap to Tare" button triggers tare (not the whole card)
    sb.disabled=!wtReady;
    if(sb.textContent!==L.tapTare||sb.children.length)sb.textContent=L.tapTare;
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
  if(st==='spool'){if(D.archived)doReactivate(false);else doSave(false);}
  else doTare();
});
$('btn-save-bag').addEventListener('click',e=>{
  e.stopPropagation();
  if(!D||stateOf(D)!=='spool'||!(D.bagG>0))return;
  if(D.archived)doReactivate(true);else doSave(true);
});
$('ng-left').addEventListener('click',()=>{
  const st=stateOf(D);
  if(st==='spool'){infoDismissedId=0;if(openPanel!=='info'&&!(D&&D.liftedMs>0))openMoreInfo();}
  else if(st==='unknown_tag'||st==='no_tag'){if(openPanel!=='assign')openAssignMenu();}
});
// The right card no longer toggles a panel. Saving and taring use their buttons only.
</script>)JS");
  return h;
}

static bool scaleActionMatches(WebServer &srv) {
  if (srv.arg("plain").length() == 0) return true;
  JsonDocument expected;
  if (deserializeJson(expected, srv.arg("plain")) != DeserializationError::Ok) {
    srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid request\"}");
    return false;
  }
  if (!expected["id"].isNull() && (expected["id"] | 0) != sm_id) {
    srv.send(409, "application/json", "{\"ok\":false,\"error\":\"The spool on the scale has changed\"}");
    return false;
  }
  if (!expected["uid"].isNull()) {
    const char *uid = expected["uid"] | "";
    if (strcmp(uid, activeTagUid()) != 0) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"The tag on the reader has changed\"}");
      return false;
    }
  }
  return true;
}

static void scaleLinkConflict(WebServer& srv, int holder) {
  JsonDocument out;
  out["ok"] = false;
  out["conflictSpool"] = holder;
  out["error"] = String("The tag is linked to spool #") + String(holder);
  String json;
  serializeJson(out, json);
  srv.send(409, "application/json", json);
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
    bool subtractBag = false;
    if (!webBagChoice(srv, subtractBag)) return;
    const float net = currentNetWeight(subtractBag);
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
    bool subtractBag = false;
    if (!webBagChoice(srv, subtractBag)) return;
    const float net = currentNetWeight(subtractBag);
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
    if (!scaleActionMatches(srv)) return;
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
    const bool bound = smBoundUidCount() > 0;
    if (!scaleActionMatches(srv)) return;
    if (!patchArchiveSpool()) {
      srv.send(502, "application/json", "{\"ok\":false,\"error\":\"Archive failed\"}");
      return;
    }
    if (freeTag && (activeTagUid()[0] || bound)) {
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
    if (!doc["uid"].isNull()) {
      const char *expected = doc["uid"] | "";
      if (strcmp(expected, uid) != 0) {
        srv.send(409, "application/json", R"json({"ok":false,"error":"The tag on the reader has changed"})json");
        return;
      }
    }
    const int moveFrom = doc["moveFrom"] | 0;
    if (uid[0] && backendIsFilaMan()) {
      int status = 0;
      const int holder = filamanFindTagHolder(backendBaseUrl(), filamanApiKey(), uid, &status);
      // Same as the display: a check that could not be made does not refuse
      // the link, FilaMan reports a conflict itself.
      if (status != 200 && !backendIsDeferred(status) && status != -2) {
        srv.send(502, "application/json", R"json({"ok":false,"error":"Could not check the tag"})json");
        return;
      }
      if (holder > 0 && holder != id) {
        if (moveFrom != holder) {
          scaleLinkConflict(srv, holder);
          return;
        }
        const int released = filamanReleaseTagFrom(backendBaseUrl(), filamanApiKey(), holder, uid);
        if (released < 200 || released >= 300) {
          srv.send(502, "application/json", R"json({"ok":false,"error":"Could not move the tag"})json");
          return;
        }
      }
    } else if (uid[0] && moveFrom > 0) {
      // The user confirmed moving a tag that Spoolman reported on another spool.
      const int released = backendUnlinkTag(cfg_spoolman_base, moveFrom, tagNativeUid(uid));
      if (released < 200 || released >= 300) {
        srv.send(502, "application/json", R"json({"ok":false,"error":"Could not move the tag"})json");
        return;
      }
    }
    if (uid[0]) {
      if (!patchSpoolTag(id, uid)) {
        if (!backendIsFilaMan() && moveFrom <= 0 && sm_tag_conflict_spool > 0) {
          scaleLinkConflict(srv, sm_tag_conflict_spool);
          return;
        }
        srv.send(409, "application/json", "{\"ok\":false,\"error\":\"Could not link tag\"}");
        return;
      }
      {
        const char* linked[3] = { uid, tagNativeUid(uid), uid };
        uidIndexNote(linked, 3);
      }
      tagLookupForget();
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
    filter[0]["filament"]["id"] = true;
    filter[0]["filament"]["spool_weight"] = true;
    filter[0]["spool_weight"] = true;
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
      it["filamentId"] = fil["id"] | 0;
      it["weight"] = fil["weight"] | 1000.0f;
      it["spoolWeight"] = spoolTare(sp);
      it["vendor"]   = fil["vendor"]["name"] | "";
    }
    String json;
    serializeJson(out, json);
    scaleCacheStore(srv, cacheSlot, 0, json);
  });

  srv.on("/api/scale/spool", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    const int id = srv.arg("id").toInt();
    if (id <= 0) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid spool ID\"}");
      return;
    }
    JsonDocument raw(&s_web_alloc);
    DeserializationError err = DeserializationError::Ok;
    const int code = backendGetSpoolJson(cfg_spoolman_base, id, raw, 8000, &err);
    if (code != 200 || err) {
      srv.send(code == 404 ? 404 : 502, "application/json",
               code == 404 ? "{\"ok\":false,\"error\":\"Spool not found\"}"
                           : "{\"ok\":false,\"error\":\"Could not read spool\"}");
      return;
    }
    JsonDocument out;
    out["ok"] = true;
    JsonObject it = out["spool"].to<JsonObject>();
    JsonObjectConst sp = raw.as<JsonObjectConst>();
    JsonObjectConst fil = sp["filament"];
    it["id"] = id;
    it["filamentId"] = fil["id"] | 0;
    it["remainingG"] = sp["remaining_weight"] | 0.0f;
    it["name"] = fil["name"] | "";
    it["material"] = fil["material"] | "";
    it["color"] = fil["color_hex"] | "";
    it["vendor"] = fil["vendor"]["name"] | "";
    it["weight"] = fil["weight"] | 1000.0f;
    it["spoolWeight"] = spoolTare(raw.as<JsonVariantConst>());
    String json;
    serializeJson(out, json);
    srv.send(200, "application/json", json);
  });

  srv.on("/api/scale/fdb", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, label())) return;
    if (!fdbOffered()) {
      srv.send(200, "application/json", "{\"ok\":false,\"error\":\"Filament database not supported\"}");
      return;
    }
    if (fdbState() == FDB_DONE) fdbTake();
    if (fdbState() == FDB_RUNNING) {
      srv.send(200, "application/json", "{\"ok\":true,\"loading\":true}");
      return;
    }
    {
      const String maker = srv.arg("maker");
      const String mat = srv.arg("material");
      const FdbJob job = !maker.length() ? FDB_JOB_INDEX : (!mat.length() ? FDB_JOB_PAIRS : FDB_JOB_ENTRIES);
      const int failed = fdbCachedFailure(job, maker.c_str(), mat.c_str());
      if (failed) {
        JsonDocument out;
        out["ok"] = false;
        const bool inactive = fdbInactive();
        out["inactive"] = inactive;
        if (inactive) {
          out["error"] = backendIsFilaMan()
            ? (g_lang == LANG_DE ? "FilamentDB-Plugin ist in FilaMan nicht aktiv"
               : g_lang == LANG_FR ? "Plugin FilamentDB non actif dans FilaMan"
               : "FilamentDB plugin not active in FilaMan")
            : (g_lang == LANG_DE ? "Filament-Datenbank auf diesem Server nicht verfügbar"
               : g_lang == LANG_FR ? "Base de filaments indisponible sur ce serveur"
               : "Filament database not available on this server");
        } else {
          out["error"] = g_lang == LANG_DE ? "Filament-Datenbank nicht verfügbar, bitte später erneut versuchen"
            : g_lang == LANG_FR ? "Base de filaments indisponible, réessayez plus tard"
            : "Filament database unavailable, try again later";
        }
        String json;
        serializeJson(out, json);
        srv.send(inactive ? 200 : 503, "application/json", json);
        return;
      }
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
        (fdbEntryCount() == 0 && (uint32_t)(millis() - s_fdb_entries_ms) >= 600000UL)) {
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
    if ((doc["subtractBag"] | false) && bag_weight_g <= 0.0f) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No bag weight set\"}");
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
      float rem = scale_weight_g - (float)vals.chosen_tare_g - ((doc["subtractBag"] | false) ? bag_weight_g : 0.0f);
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
    if (filamentCatalogSupported()) {
      const int code = filamentCatalogLoad();
      if (code != 200) {
        JsonDocument err;
        err["ok"] = false;
        err["error"] = code == -8 ? String("Not enough memory, try again later")
                     : code == -91 ? String("Filament list is loading, try again in a moment")
                     : String("Filament list unavailable (") + code + ")";
        String json;
        serializeJson(err, json);
        srv.send(503, "application/json", json);
        return;
      }
      JsonDocument out(&s_web_alloc);
      out["ok"] = true;
      out["fallback"] = filamentCatalogFallback();
      JsonArray items = out["items"].to<JsonArray>();
      for (int i = 0; i < filamentCatalogCount(); ++i) {
        const CatalogFilament* c = filamentCatalogAt(i);
        if (!c) break;
        JsonObject it = items.add<JsonObject>();
        it["id"] = c->id;
        it["tpl"] = c->template_id;
        it["vendor"] = String(c->vendor);
        it["name"] = String(c->name);
        it["material"] = String(c->material);
        it["color"] = String(c->color);
        it["weight"] = c->weight;
        it["spoolWeight"] = c->spool_weight;
        it["price"] = c->price;
      }
      String json;
      serializeJson(out, json);
      srv.send(200, "application/json", json);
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
    if ((doc["subtractBag"] | false) && bag_weight_g <= 0.0f) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"No bag weight set\"}");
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
    if (!doc["uid"].isNull()) {
      const char *expected = doc["uid"] | "";
      if (strcmp(expected, activeTagUid()) != 0) {
        srv.send(409, "application/json", R"json({"ok":false,"error":"The tag on the reader has changed"})json");
        return;
      }
    }
    int newId = 0;
    float rem = initW;
    if (scale_ready) {
      const float tare = spoolW > 0.0f ? spoolW : g_spool_offset_g;
      rem = scale_weight_g - tare - ((doc["subtractBag"] | false) ? bag_weight_g : 0.0f);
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
    bool subtractBag = false;
    if (!webBagChoice(srv, subtractBag)) return;
    if (!reactivateSpool(currentNetWeight(subtractBag))) {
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
