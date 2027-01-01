
// ---- central response cache, serialization and request statistics --------
static SemaphoreHandle_t centralMutex() {
  static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutex();
  return m;
}
static SemaphoreHandle_t serialMutex() {
  static SemaphoreHandle_t m = xSemaphoreCreateRecursiveMutex();
  return m;
}
struct CentralLock {
  bool ok;
  CentralLock() : ok(false) {
    SemaphoreHandle_t m = centralMutex();
    if (m) ok = xSemaphoreTakeRecursive(m, portMAX_DELAY) == pdTRUE;
  }
  ~CentralLock() { if (ok) xSemaphoreGiveRecursive(centralMutex()); }
};

static constexpr size_t CACHE_ENTRIES = 16;
static constexpr size_t CACHE_BODY_MAX = 384U * 1024U;
static constexpr size_t CACHE_TOTAL_MAX = 768U * 1024U;
static constexpr int STAT_ENTRIES = 40;
static constexpr int STAT_EVENTS = 1024;

struct CachedHeader { char name[24]; char value[96]; };

struct CacheEntry {
  bool used;
  uint64_t key;
  uint32_t url;
  uint32_t gen;
  uint32_t at;
  uint32_t ttl;
  int code;
  int size;
  bool persistent;
  uint8_t failures;
  CachedBody* body;
  CachedHeader headers[7];
  uint8_t header_count;
};
static CacheEntry* s_cache = nullptr;

struct StatEntry {
  bool used;
  uint32_t key;
  char name[112];
  int last;
  uint32_t last_at;
  uint32_t suppressed;
  BackendEndpointRate rate;
  bool rate_refused;
};
struct StatEvent { uint32_t at; int16_t idx; };
struct Stats {
  StatEntry entries[STAT_ENTRIES];
  StatEvent events[STAT_EVENTS];
  uint16_t next;
  uint16_t count;
};
static Stats* s_stats = nullptr;

static void bodyRelease(CachedBody* b) {
  if (!b) return;
  if (--b->refs <= 0) { free(b->data); free(b); }
}
static CachedBody* bodyNew(size_t initial) {
  CachedBody* b = (CachedBody*)heap_caps_calloc(1, sizeof(CachedBody), MALLOC_CAP_SPIRAM);
  if (!b) return nullptr;
  b->refs = 1;
  if (initial) {
    b->data = (uint8_t*)heap_caps_malloc(initial + 1, MALLOC_CAP_SPIRAM);
    if (!b->data) { free(b); return nullptr; }
    b->cap = initial;
    b->data[0] = 0;
  }
  return b;
}
static void bodyAppend(CachedBody* b, const void* data, size_t n) {
  if (!b || b->failed || !n) return;
  if (b->len + n > CACHE_BODY_MAX) { b->failed = true; return; }
  if (b->len + n > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 512;
    while (cap < b->len + n) cap *= 2;
    if (cap > CACHE_BODY_MAX) cap = CACHE_BODY_MAX;
    void* p = heap_caps_realloc(b->data, cap + 1, MALLOC_CAP_SPIRAM);
    if (!p) { b->failed = true; return; }
    b->data = (uint8_t*)p;
    b->cap = cap;
  }
  memcpy(b->data + b->len, data, n);
  b->len += n;
  b->data[b->len] = 0;
}

static bool cacheReady() {
  if (!s_cache)
    s_cache = (CacheEntry*)heap_caps_calloc(CACHE_ENTRIES, sizeof(CacheEntry), MALLOC_CAP_SPIRAM);
  return s_cache != nullptr;
}
static void cacheDrop(CacheEntry& e) {
  bodyRelease(e.body);
  memset(&e, 0, sizeof(e));
}
static bool cacheLive(const CacheEntry& e, uint32_t now) {
  return e.used && e.gen == backendGeneration() && (uint32_t)(now - e.at) < e.ttl;
}
static void cacheClear(bool keepLongMisses) {
  CentralLock l;
  if (!s_cache) return;
  for (size_t i = 0; i < CACHE_ENTRIES; ++i) {
    if (s_cache[i].used && !(keepLongMisses && s_cache[i].persistent))
      cacheDrop(s_cache[i]);
  }
}
static bool cacheHasUrl(uint32_t url) {
  CentralLock l;
  if (!s_cache) return false;
  const uint32_t now = millis();
  for (size_t i = 0; i < CACHE_ENTRIES; ++i)
    if (cacheLive(s_cache[i], now) && s_cache[i].url == url) return true;
  return false;
}
static CacheEntry* cacheFind(uint64_t key) {
  if (!s_cache) return nullptr;
  const uint32_t now = millis();
  for (size_t i = 0; i < CACHE_ENTRIES; ++i)
    if (s_cache[i].key == key && cacheLive(s_cache[i], now)) return &s_cache[i];
  return nullptr;
}

static uint64_t hash64(const void* p, size_t n, uint64_t h = 1469598103934665603ULL) {
  const uint8_t* b = (const uint8_t*)p;
  for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ULL;
  return h;
}
static uint64_t hashText(const char* p, uint64_t h = 1469598103934665603ULL) {
  if (!p) p = "";
  h = hash64(p, strlen(p), h);
  const uint8_t sep = 0xff;
  return hash64(&sep, 1, h);
}

// Removes identifiers from the path; query strings are never logged or shown
// because they can contain tag identifiers.
static void endpointName(const char* type, const char* url, char* out, size_t cap) {
  const char* p = strstr(url ? url : "", "://");
  p = p ? p + 3 : (url ? url : "");
  const char* path = p;
  while (*path && *path != '/' && *path != '?' && *path != '#') ++path;
  snprintf(out, cap, "%s ", type ? type : "?");
  size_t n = strlen(out);
  auto put = [&](const char* s, size_t len) {
    for (size_t i = 0; i < len && n + 1 < cap; ++i) {
      unsigned char c = (unsigned char)s[i];
      out[n++] = (c < 32 || c == '"' || c == '<' || c == '>' || c == '&') ? '_' : (char)c;
    }
    out[n] = 0;
  };
  // External services are recognizable by host.
  static const char* const external[] = {"api.github.com", "github.com", "raw.githubusercontent.com"};
  for (const char* h : external) {
    size_t len = strlen(h);
    if ((size_t)(path - p) == len && strncmp(p, h, len) == 0) { put(h, len); break; }
  }
  if (*path != '/') { put("/", 1); return; }
  const char* q = path;
  while (*q && *q != '?' && *q != '#') {
    put("/", 1);
    ++q;
    const char* start = q;
    while (*q && *q != '/' && *q != '?' && *q != '#') ++q;
    size_t len = (size_t)(q - start);
    bool numeric = len > 0;
    for (const char* a = start; a < q; ++a) if (*a < '0' || *a > '9') numeric = false;
    if (numeric) put("{id}", 4);
    else put(start, len);
    if (*q != '/') break;
  }
}

static Stats* statsReady() {
  if (!s_stats)
    s_stats = (Stats*)heap_caps_calloc(1, sizeof(Stats), MALLOC_CAP_SPIRAM);
  return s_stats;
}
static int statsIndex(const char* type, const char* url) {
  Stats* s = statsReady();
  if (!s) return -1;
  char name[112];
  endpointName(type, url, name, sizeof(name));
  uint32_t h = fullUrlHash(name);
  // Separate identical paths on different servers.
  h = (h ^ guardHash(url)) * 16777619U;
  if (!h) h = 1;
  int oldest = 0;
  const uint32_t now = millis();
  for (int i = 0; i < STAT_ENTRIES; ++i) {
    if (s->entries[i].used && s->entries[i].key == h) return i;
  }
  for (int i = 0; i < STAT_ENTRIES; ++i) {
    if (!s->entries[i].used) { oldest = i; break; }
    if ((uint32_t)(now - s->entries[i].last_at) >
        (uint32_t)(now - s->entries[oldest].last_at)) oldest = i;
  }
  for (int e = 0; e < s->count; ++e)
    if (s->events[e].idx == oldest) s->events[e].idx = -1;
  memset(&s->entries[oldest], 0, sizeof(StatEntry));
  s->entries[oldest].used = true;
  s->entries[oldest].key = h;
  snprintf(s->entries[oldest].name, sizeof(s->entries[oldest].name), "%s", name);
  s->entries[oldest].last_at = now;
  return oldest;
}

static void statsSent(int idx) {
  CentralLock l;
  if (!s_stats || idx < 0) return;
  const uint32_t now = millis();
  StatEntry& e = s_stats->entries[idx];
  e.rate.add(now);
  e.last_at = now;
  s_stats->events[s_stats->next] = {now, (int16_t)idx};
  s_stats->next = (uint16_t)((s_stats->next + 1) % STAT_EVENTS);
  if (s_stats->count < STAT_EVENTS) ++s_stats->count;
}
static void statsResult(int idx, int code) {
  CentralLock l;
  if (s_stats && idx >= 0) s_stats->entries[idx].last = code;
}

bool backendRequestLimitReached() {
  const uint32_t now = millis();
  BackendBucket bucket;
  portENTER_CRITICAL(&s_guard_mux);
  bucket = s_bucket;
  portEXIT_CRITICAL(&s_guard_mux);
  if (bucket.started && !bucket.available(now, false)) return true;
  CentralLock l;
  if (s_stats) {
    for (auto& e : s_stats->entries) {
      if (!e.used || !e.rate_refused) continue;
      if (e.rate.recent(now) >= BACKEND_ENDPOINT_LIMIT) return true;
      e.rate_refused = false;
    }
  }
  return false;
}

void backendRequestStatsVisit(void (*visit)(const BackendRequestStat&, void*), void* ctx) {
  if (!visit) return;
  BackendRequestStat* rows = (BackendRequestStat*)heap_caps_calloc(STAT_ENTRIES, sizeof(BackendRequestStat), MALLOC_CAP_SPIRAM);
  if (!rows) return;
  int n = 0;
  {
    CentralLock l;
    if (s_stats) {
      const uint32_t now = millis();
      uint16_t counts[STAT_ENTRIES] = {};
      for (int e = 0; e < s_stats->count; ++e) {
        const StatEvent& ev = s_stats->events[e];
        if (ev.idx >= 0 && ev.idx < STAT_ENTRIES && (uint32_t)(now-ev.at) < 600000U)
          ++counts[ev.idx];
      }
      for (int i = 0; i < STAT_ENTRIES; ++i) {
        const StatEntry& e = s_stats->entries[i];
        if (!e.used || !counts[i]) continue;
        BackendRequestStat& r = rows[n++];
        snprintf(r.endpoint, sizeof(r.endpoint), "%s", e.name);
        r.count = counts[i]; r.last = e.last; r.suppressed = e.suppressed;
      }
    }
  }
  for (int i = 1; i < n; ++i) {
    BackendRequestStat t = rows[i];
    int j = i-1;
    while (j >= 0 && rows[j].count < t.count) { rows[j+1] = rows[j]; --j; }
    rows[j+1] = t;
  }
  for (int i = 0; i < n; ++i) visit(rows[i], ctx);
  free(rows);
}

// Complete JSON is enough to know a chunked answer ended, even when the
// parser stopped before reading the final chunk marker.
static bool completeJson(const uint8_t* p, size_t n) {
  if (!p || !n) return false;
  int depth = 0;
  bool quoted = false, escaped = false, started = false, ended = false;
  for (size_t i = 0; i < n; ++i) {
    char c = (char)p[i];
    if (ended) {
      if (c != ' ' && c != '\n' && c != '\r' && c != '\t') return false;
      continue;
    }
    if (!started) {
      if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
      if (c != '{' && c != '[') return false;
      started = true;
    }
    if (quoted) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') quoted = false;
    } else if (c == '"') quoted = true;
    else if (c == '{' || c == '[') ++depth;
    else if (c == '}' || c == ']') {
      if (--depth == 0) ended = true;
      if (depth < 0) return false;
    }
  }
  return ended;
}
static bool emptyBody(const CachedBody* b) {
  if (!b || b->len == 0) return true;
  char text[64];
  size_t n = 0;
  if (b->len >= sizeof(text)) {
    // Empty paginated responses can carry a few metadata fields.
  }
  for (size_t i = 0; i < b->len && n + 1 < sizeof(text); ++i) {
    char c = (char)b->data[i];
    if (c != ' ' && c != '\n' && c != '\r' && c != '\t') text[n++] = c;
  }
  text[n] = 0;
  if (!n || strcmp(text, "[]") == 0 || strcmp(text, "{}") == 0 || strcmp(text, "null") == 0)
    return true;
  if (b->len < 256) {
    char small[256];
    size_t k = 0;
    for (size_t i = 0; i < b->len; ++i) {
      char c = (char)b->data[i];
      if (c != ' ' && c != '\n' && c != '\r' && c != '\t') small[k++] = c;
    }
    small[k] = 0;
    if (strstr(small, "\"items\":[]")) return true;
  }
  return false;
}
