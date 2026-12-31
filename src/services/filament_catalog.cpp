#include "services/backend_request_class.h"
#include "services/filament_catalog.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <atomic>

#include "app/app_state.h"
#include "app/backend_switch.h"
#include "hardware/sd_logger.h"
#include "services/backend.h"
#include "services/backend_api.h"
#include "services/backend_guard_rules.h"
#include "services/backend_http.h"
#include "services/filaman_api.h"
#include "services/spoolman_api.h"
#include "services/spool_tare.h"
#include "services/text_util.h"
#include "services/worker_heap.h"

namespace {
constexpr int MAX_ROWS = 600;
constexpr int PAGE = 100;
constexpr int MAX_PAGES = 12;
constexpr uint32_t TTL = 5UL * 60UL * 1000UL;

struct Alloc : ArduinoJson::Allocator {
  void* allocate(size_t n) override {
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(n);
  }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override {
    void* q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM);
    return q ? q : realloc(p, n);
  }
} alloc;

void* grow(void* p, size_t n) {
  void* q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM);
  if (!q && heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) > n + 40000U)
    q = realloc(p, n);
  return q;
}

template <typename T>
struct Table {
  T* data = nullptr;
  int count = 0;
  int cap = 0;
  T* add() {
    if (count >= MAX_ROWS) return nullptr;
    if (count == cap) {
      int next = cap ? cap * 2 : 16;
      if (next > MAX_ROWS) next = MAX_ROWS;
      T* p = (T*)grow(data, sizeof(T) * next);
      if (!p) return nullptr;
      data = p; cap = next;
    }
    T* row = &data[count++];
    memset(row, 0, sizeof(T));
    return row;
  }
  void clear() {
    free(data); data = nullptr; count = cap = 0;
  }
};

struct Vendor {
  int id;
  char name[48];
  float empty_weight;
};

Table<CatalogFilament> rows;
std::atomic<bool> busy{false};
volatile bool async_running = false;
bool valid = false;
bool fallback = false;
uint32_t at = 0, ttl = 0, gen = 0;
uint8_t failures = 0;
int result = 0;
char cached_base[128] = "";

void cut(char* dst, size_t n, const char* src) {
  utf8Cut(src ? src : "", n - 1, dst, n);
}

bool current() {
  return valid && gen == backendGeneration() &&
         strcmp(cached_base, backendBaseUrl()) == 0 &&
         (uint32_t)(millis() - at) < ttl;
}

bool supported() {
  return backendMode() == BACKEND_FILAMAN || backendMode() == BACKEND_SPOOLMAN;
}

bool heapOk() {
  return backendExternalHeapReady(backendUrlIsHttps(backendBaseUrl()));
}

JsonArrayConst listOf(JsonDocument& d, bool fm) {
  if (fm) {
    if (d.is<JsonArray>()) return d.as<JsonArrayConst>();
    return d["items"].as<JsonArrayConst>();
  }
  return d.as<JsonArrayConst>();
}

int get(JsonDocument& d, JsonDocument& filter, const String& path, bool fm) {
  if (!heapOk()) return -8;
  const char* base = backendBaseUrl();
  if (fm) return filamanGetJson(base, filamanApiKey(), path.c_str(), d, filter, 10000);
  return spoolmanGetJson(base, path.c_str(), d, 10000, &filter);
}

String pagePath(bool fm, bool vendors, int page) {
  if (fm)
    return String(vendors ? "/api/v1/manufacturers" : "/api/v1/filaments") +
           "?page_size=" + PAGE + "&page=" + (page + 1);
  if (vendors) return String("/api/v1/vendor");
  return String("/api/v1/filament?limit=") + PAGE + "&offset=" + (page * PAGE);
}

int loadVendors(Table<Vendor>& vendors, bool fm) {
  JsonDocument filter;
  JsonObject f;
  if (fm) f = filter["items"].to<JsonArray>().add<JsonObject>();
  else f = filter.to<JsonArray>().add<JsonObject>();
  f["id"] = true;
  f["name"] = true;
  if (fm) f["empty_spool_weight_g"] = true;
  else f["empty_spool_weight"] = true;

  for (int page = 0; page < MAX_PAGES; ++page) {
    JsonDocument d(&alloc);
    int code = get(d, filter, pagePath(fm, true, page), fm);
    if (code != 200) return code;
    // Accept both shapes for FilaMan when a filter was built for items.
    if (fm && d["items"].isNull() && !d.is<JsonArray>()) return -2;
    if (!fm && !d.is<JsonArray>()) return -2;
    JsonArrayConst a = listOf(d, fm);
    int added = 0;
    for (JsonObjectConst v : a) {
      const int id = v["id"] | 0;
      bool dup = false;
      for (int i = 0; i < vendors.count; ++i)
        if (vendors.data[i].id == id) { dup = true; break; }
      if (dup) continue;
      Vendor* row = vendors.add();
      if (!row) break;
      row->id = id;
      cut(row->name, sizeof(row->name), v["name"] | "");
      row->empty_weight = fm ? (v["empty_spool_weight_g"] | 0.0f)
                             : (v["empty_spool_weight"] | 0.0f);
      added++;
    }
    if (!fm || (int)a.size() < PAGE || added == 0 || vendors.count >= MAX_ROWS) return 200;
  }
  return 200;
}

int loadPrimary(bool fm) {
  Table<Vendor> vendors;
  const int vc = loadVendors(vendors, fm);
  if (vc != 200)
    logSDf("Filament catalogue: vendor list HTTP %d, using names embedded in filaments", vc);

  JsonDocument filter;
  JsonObject f;
  if (fm) {
    f = filter["items"].to<JsonArray>().add<JsonObject>();
    for (const char* k : {"id", "designation", "material_type", "manufacturer_id",
                          "raw_material_weight_g", "default_spool_weight_g", "price"})
      f[k] = true;
    f["manufacturer"]["name"] = true;
    f["manufacturer"]["empty_spool_weight_g"] = true;
    f["colors"].to<JsonArray>().add<JsonObject>()["color"]["hex_code"] = true;
  } else {
    f = filter.to<JsonArray>().add<JsonObject>();
    for (const char* k : {"id", "name", "material", "color_hex", "weight", "spool_weight", "price"})
      f[k] = true;
    f["vendor"]["id"] = true;
    f["vendor"]["name"] = true;
    f["vendor"]["empty_spool_weight"] = true;
  }

  int code = 200;
  for (int page = 0; page < MAX_PAGES; ++page) {
    JsonDocument d(&alloc);
    code = get(d, filter, pagePath(fm, false, page), fm);
    if (code != 200) break;
    if ((fm && d["items"].isNull() && !d.is<JsonArray>()) || (!fm && !d.is<JsonArray>() ) ||
        d.overflowed()) { code = -2; break; }
    JsonArrayConst a = listOf(d, fm);
    int added = 0;
    for (JsonObjectConst fil : a) {
      const int id = fil["id"] | 0;
      if (id <= 0) continue;
      bool dup = false;
      for (int i = 0; i < rows.count; ++i)
        if (rows.data[i].id == id) { dup = true; break; }
      if (dup) continue;
      CatalogFilament* r = rows.add();
      if (!r) {
        if (rows.count >= MAX_ROWS) {
          logSD("Filament catalogue: row limit reached");
          break;
        }
        code = -8;
        break;
      }
      r->id = id;
      const int vid = fm ? (fil["manufacturer_id"] | 0) : (fil["vendor"]["id"] | 0);
      const Vendor* v = nullptr;
      for (int i = 0; i < vendors.count; ++i)
        if (vendors.data[i].id == vid && vid > 0) { v = &vendors.data[i]; break; }
      const char* embedded = fm ? (fil["manufacturer"]["name"] | "")
                                : (fil["vendor"]["name"] | "");
      cut(r->vendor, sizeof(r->vendor), v && v->name[0] ? v->name : embedded);
      cut(r->name, sizeof(r->name), fm ? (fil["designation"] | "") : (fil["name"] | ""));
      cut(r->material, sizeof(r->material), fm ? (fil["material_type"] | "") : (fil["material"] | ""));
      const char* color = fm ? (fil["colors"][0]["color"]["hex_code"] | "")
                             : (fil["color_hex"] | "");
      if (color[0] == '#') color++;
      cut(r->color, sizeof(r->color), color[0] ? color : "3B82F6");
      r->weight = fm ? (fil["raw_material_weight_g"] | 0.0f) : (fil["weight"] | 0.0f);
      if (r->weight <= 0) r->weight = 1000;
      r->spool_weight = fm ? (fil["default_spool_weight_g"] | 0.0f) : (fil["spool_weight"] | 0.0f);
      if (r->spool_weight <= 0)
        r->spool_weight = fm ? (fil["manufacturer"]["empty_spool_weight_g"] | 0.0f)
                             : (fil["vendor"]["empty_spool_weight"] | 0.0f);
      if (r->spool_weight <= 0 && v) r->spool_weight = v->empty_weight;
      r->price = fil["price"] | 0.0f;
      added++;
    }
    if (code != 200 || (int)a.size() < PAGE || added == 0 || rows.count >= MAX_ROWS) break;
  }
  vendors.clear();
  return code;
}

int loadFallback() {
  rows.clear();
  JsonDocument filter;
  JsonObject f = filter.to<JsonArray>().add<JsonObject>();
  f["id"] = true;
  f["spool_weight"] = true;
  f["filament"]["id"] = true;
  f["filament"]["name"] = true;
  f["filament"]["material"] = true;
  f["filament"]["color_hex"] = true;
  f["filament"]["weight"] = true;
  f["filament"]["spool_weight"] = true;
  f["filament"]["price"] = true;
  f["filament"]["vendor"]["name"] = true;
  f["filament"]["vendor"]["empty_spool_weight"] = true;

  JsonDocument raw(&alloc);
  if (!heapOk()) return -8;
  const int code = backendGetSpoolListJson(cfg_spoolman_base, true, raw, 10000, &filter);
  if (code < 200 || code >= 300 || !raw.is<JsonArray>())
    return (code < 200 || code >= 300) && code != 0 ? code : -2;

  for (JsonObjectConst sp : raw.as<JsonArrayConst>()) {
    JsonObjectConst fil = sp["filament"];
    if (fil.isNull()) continue;
    const int fid = fil["id"] | 0;
    const int sid = sp["id"] | 0;
    if (fid <= 0 && sid <= 0) continue;
    bool dup = false;
    if (fid > 0)
      for (int i = 0; i < rows.count; ++i)
        if (rows.data[i].id == fid) { dup = true; break; }
    if (dup) continue;
    CatalogFilament* r = rows.add();
    if (!r) break;
    r->id = fid;
    r->template_id = sid;
    cut(r->vendor, sizeof(r->vendor), fil["vendor"]["name"] | "");
    cut(r->name, sizeof(r->name), fil["name"] | "");
    cut(r->material, sizeof(r->material), fil["material"] | "");
    const char* color = fil["color_hex"] | "3B82F6";
    if (color[0] == '#') color++;
    cut(r->color, sizeof(r->color), color);
    r->weight = fil["weight"] | 1000.0f;
    r->spool_weight = spoolTare(sp);
    r->price = fil["price"] | 0.0f;
  }
  return 200;
}

// Caller holds busy.
int loadLocked() {
  if (current()) return result;
  rows.clear();
  valid = false;
  if (gen != backendGeneration() || strcmp(cached_base, backendBaseUrl()) != 0) failures = 0;
  gen = backendGeneration();
  snprintf(cached_base, sizeof(cached_base), "%s", backendBaseUrl());
  fallback = false;

  int code;
  if (!supported()) {
    code = BACKEND_NOT_SUPPORTED;
  } else if (!heapOk()) {
    code = -8;
  } else {
    code = loadPrimary(backendIsFilaMan());
  }

  if (code != 200) {
    rows.clear();
    if (failures < 255) failures++;
    ttl = backendBackoffMs(15000U, failures, TTL);
    // Only a failed catalogue falls back to existing spools.
    if (code != -8 && heapOk()) {
      logSDf("Filament catalogue: HTTP %d, falling back to existing spools", code);
      const int fc = loadFallback();
      if (fc == 200) {
        fallback = true;
        code = 200;
      } else {
        rows.clear();
        code = fc;
      }
    }
  } else {
    failures = 0;
    ttl = TTL;   // an empty catalogue is a valid answer too
  }

  if (gen != backendGeneration()) {
    rows.clear();
    valid = false;
    result = -2;
    return result;
  }
  valid = true;
  at = millis();
  result = code;
  logSDf("Filament catalogue: code=%d, %d filaments%s", code, rows.count,
         fallback ? " (from existing spools)" : "");
  return code;
}

static volatile bool s_started_background = false;
void worker(void*) {
  backendTaskClassAdopt(s_started_background);
  loadLocked();
  async_running = false;
  busy.store(false);
  vTaskDelete(nullptr);
}
}  // namespace

bool filamentCatalogSupported() { return supported(); }

bool filamentCatalogCached() {
  if (busy.load()) return false;
  return current();
}

int filamentCatalogLoad() {
  bool expected = false;
  if (!busy.compare_exchange_strong(expected, true)) return -91;
  const int code = loadLocked();
  busy.store(false);
  return code;
}

bool filamentCatalogStartAsync() {
  bool expected = false;
  if (!busy.compare_exchange_strong(expected, true)) return async_running;
  if (current()) { busy.store(false); return false; }
  static LogGate gate{};
  if (!workerHeapReady("Filament catalogue", workerFloorBackend(), 12288, &gate)) {
    rows.clear();
    fallback = false;
    if (failures < 255) failures++;
    valid = true;
    gen = backendGeneration();
    snprintf(cached_base, sizeof(cached_base), "%s", backendBaseUrl());
    at = millis();
    ttl = backendBackoffMs(15000U, failures, TTL);
    result = -8;
    busy.store(false);
    return false;
  }
  async_running = true;
  s_started_background = backendTaskClassBackground();
  if (xTaskCreatePinnedToCore(worker, "filcatalog", 12288, nullptr, 1, nullptr, 0) != pdPASS) {
    async_running = false;
    busy.store(false);
    return false;
  }
  return true;
}

bool filamentCatalogBusy() { return busy.load(); }

bool filamentCatalogFallback() { return !busy.load() && fallback; }
int filamentCatalogCount() { return !busy.load() && valid && result == 200 ? rows.count : 0; }
const CatalogFilament* filamentCatalogAt(int i) {
  return i >= 0 && i < filamentCatalogCount() ? &rows.data[i] : nullptr;
}

void filamentCatalogTick() {
  bool expected = false;
  if (!busy.compare_exchange_strong(expected, true)) return;
  if (valid && !current()) {
    rows.clear();
    valid = false;
  }
  busy.store(false);
}
