#include "backend_http.h"

#include <Network.h>
#include <string.h>
#include <strings.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "app/app_state.h"
#include "hardware/sd_logger.h"
#include "services/backend.h"
#include "app/backend_switch.h"
#include "services/github_release.h"
#include "services/host_lookup.h"
#include "services/prefs_store.h"
#include "services/server_refusal.h"
#include "services/worker_heap.h"
#include "services/backend_guard_rules.h"
#include "services/backend_request_class.h"
#include "services/backend_intervals.h"
#include "services/server_refusal_rules.h"
#include "services/loop_task.h"
#include <esp_heap_caps.h>
#include "lwip/netdb.h"

// Opening the connection ahead of time is a task of its own: the handshake
// would otherwise stand the loop still for 0.6 s. The stack is the update
// check's, for the same TLS handshake; it comes from the heap only while the
// task runs, and only when the heap can spare it.
#define WARM_STACK_BYTES     14336
#define WARM_PRIORITY        1
#define WARM_CORE            0
// A request that finds the connection being opened waits this long for it:
// longer than a handshake, shorter than doing a second one beside it.
#define WARM_WAIT_MS         3000
// What counts as a spool arriving on the pad, and as the pad being cleared.
#define WARM_WEIGHT_G        50.0f
#define WARM_CLEAR_G         20.0f
#define KEEP_MINUTES_DEFAULT 5
// The connect timeout of the ahead-of-time open: the 5 s HTTPClient gives
// every backend request, so a server that is gone holds the kept connection
// - and every request waiting for it - no longer than a request of its own
// would. The TLS client's own default is 30 s. The handshake is bounded
// by BackendTls itself, as for every request.
#define WARM_CONNECT_MS      8000
// What is left of an answer nobody read is read and dropped before the kept
// connection serves the next request: up to this much, waiting this long for
// it. A write's answer is the spool written or an error; a Spoolman spool
// runs to 550 - 1050 bytes in the simulator's fixtures, so 1 kB would have
// closed the connection after some of them. A rest that is larger or slower
// closes it instead.
#define DRAIN_MAX_BYTES      2048
#define DRAIN_WAIT_MS        100
#define DRAIN_POLL_MS        2

static bool s_insecure = false;
static uint8_t s_keep_min = KEEP_MINUTES_DEFAULT;

// The kept connection. Only touched while holding s_mux.
static BackendTls*       s_pool          = nullptr;
static bool              s_pool_insecure = false;   // the trust it was set up with
static String            s_pool_host;
static uint16_t          s_pool_port     = 0;
static SemaphoreHandle_t s_mux           = nullptr;
static volatile bool     s_warming       = false;
static BackendHttp*      s_owner         = nullptr;
static volatile unsigned long s_last_used = 0;

bool backendUrlIsHttps(const char* url) {
  return url && strncasecmp(url, "https://", 8) == 0;
}

bool backendTlsInsecure() { return s_insecure; }

void backendSetTlsInsecure(bool on) {
  s_insecure = on;
  prefsPutBool("tls_insec", on);
  backendConnClose();   // set up with the old trust
}

uint8_t backendKeepMinutes() { return s_keep_min; }

void backendSetKeepMinutes(uint8_t minutes) {
  if (minutes != 1 && minutes != 5 && minutes != 30) minutes = KEEP_MINUTES_DEFAULT;
  s_keep_min = minutes;
  prefsPutUChar("tls_keep", minutes);
}

void backendTlsLoad() {
  s_insecure = prefsGetBool("tls_insec", false);
  const uint8_t k = prefsGetUChar("tls_keep", KEEP_MINUTES_DEFAULT);
  s_keep_min = (k == 1 || k == 5 || k == 30) ? k : KEEP_MINUTES_DEFAULT;
}

// "https://host:8443/path" -> host, port; 443 without a port.
static bool splitHost(const char* url, String& host, uint16_t& port) {
  if (!backendUrlIsHttps(url)) return false;
  const char* p = url + 8;
  const char* end = p;
  while (*end && *end != '/' && *end != ':') end++;
  if (end == p) return false;
  host = String(p).substring(0, end - p);
  port = 443;
  if (*end == ':') port = (uint16_t)atoi(end + 1);
  return port != 0;
}

int BackendTls::connect(const char *host, uint16_t port) {
  return connect(host, port, (int32_t)_timeout);
}

int BackendTls::connect(const char *host, uint16_t port, int32_t timeout) {
  if (!host || !host[0]) return 0;
  IPAddress literal;
  if (literal.fromString(host) || host[0] == '[') return Base::connect(host, port, timeout);

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_INET;
  struct addrinfo *res = nullptr;
  if (lwip_getaddrinfo(host, "0", &hints, &res) == 0 && res) {
    struct sockaddr_in *v4 = (struct sockaddr_in *)res->ai_addr;
    IPAddress ip(v4->sin_addr.s_addr);
    lwip_freeaddrinfo(res);
    _timeout = timeout;
    // Same call the stock connect makes after its own lookup.
    if (_pskIdent && _psKey) return Base::connect(host, port, timeout);
    return WiFiClientSecure::connect(ip, port, host, _CA_cert, _cert, _private_key) ? 1 : 0;
  }
  if (res) lwip_freeaddrinfo(res);
  // No A record: fall back to the stock path (IPv6-only servers).
  return Base::connect(host, port, timeout);
}

// Looked up with the very call the client makes in its connect(), so a name
// that resolves there - mDNS ".local" included, lwIP asks for it itself -
// resolves here as well, and the second lookup comes out of lwIP's cache.
// Network.hostByName() answers 1 on success and an lwIP error code otherwise,
// and core 3's connect() tests it with "!", so a failure went on to 0.0.0.0.
// A name that failed is answered at once from then on: lwIP takes 7 s to give
// up on a ".local" server that is gone, see services/host_lookup.h.
static bool hostResolves(const String& host) {
  return hostLookupOk(host.c_str());
}

// The host of an http or https address: no scheme, user, port or path.
static bool urlResolves(const String& url) {
  int p = url.indexOf("://");
  p = (p < 0) ? 0 : p + 3;
  int end = p;
  while (end < (int)url.length() && url[end] != '/' && url[end] != '?' && url[end] != '#') end++;
  String host = url.substring(p, end);
  const int at = host.lastIndexOf('@');
  if (at >= 0) host = host.substring(at + 1);
  if (host.length() && host[0] != '[') {
    const int colon = host.indexOf(':');
    if (colon >= 0) host = host.substring(0, colon);
  }
  return hostResolves(host);
}

static bool ensureMux() {
  if (!s_mux) s_mux = xSemaphoreCreateMutex();
  return s_mux != nullptr;
}

// Holding s_mux: the kept client, set up for this host and the current trust.
static bool poolFor(const String& host, uint16_t port) {
  if (s_pool && s_pool_insecure != s_insecure) {
    s_pool->stop();
    delete s_pool;
    s_pool = nullptr;
  }
  if (!s_pool) {
    s_pool = new BackendTls();
    if (!s_pool) return false;
    s_pool_insecure = s_insecure;
    if (s_insecure) s_pool->setInsecure();
    else            githubTrust(*s_pool);
  }
  if (host != s_pool_host || port != s_pool_port) {
    s_pool->stop();   // a socket open to another server must not be reused
    s_pool_host = host;
    s_pool_port = port;
  }
  return true;
}

// ---- chunked transfer ------------------------------------------

int ChunkedStream::nextByte() {
  char c;
  return (in_ && in_->readBytes(&c, 1) == 1) ? (uint8_t)c : -1;
}

bool ChunkedStream::nextChunk() {
  // The CRLF that ends the chunk before, then "<hex size>[;ext]\r\n".
  long size = 0;
  int digits = 0;
  bool ext = false;
  for (int guard = 0; guard < 80; guard++) {
    const int c = nextByte();
    if (c < 0) return false;
    if (c == '\n') {
      if (digits == 0) continue;            // the CRLF after the previous chunk
      break;
    }
    if (c == '\r' || ext) continue;
    if (c == ';') { ext = true; continue; }
    int v = -1;
    if (c >= '0' && c <= '9') v = c - '0';
    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
    if (v < 0) return false;
    size = size * 16 + v;
    digits++;
  }
  if (digits == 0) return false;
  left_ = size;
  if (size == 0) {
    // The last chunk; its trailer ends with an empty line. Read as far as it
    // is already there, so a kept connection starts clean; finish() waits
    // for the rest.
    last_ = true;
    for (int guard = 0; guard < 4 && !clean_ && in_->available() > 0; guard++) {
      trailerByte(nextByte());
    }
    done_ = true;
    return false;
  }
  return true;
}

void ChunkedStream::trailerByte(int c) {
  if (c < 0 || c == '\r') return;
  if (c == '\n') {
    if (line_ == 0) clean_ = true;   // the empty line: the answer is over
    line_ = 0;
    return;
  }
  if (line_ < 255) line_++;
}

bool ChunkedStream::finish(size_t max_bytes, uint32_t wait_ms) {
  if (!in_) return false;
  // Every byte read here waits no longer than the whole drain may take.
  const unsigned long keep = in_->getTimeout();
  in_->setTimeout(wait_ms);
  const unsigned long t0 = millis();
  for (size_t n = 0; !clean_ && n < max_bytes && millis() - t0 < wait_ms; n++) {
    if (!last_) {
      if (done_) break;              // ended on data that made no sense
      read();
    } else {
      const int c = nextByte();
      if (c < 0) break;
      trailerByte(c);
    }
  }
  in_->setTimeout(keep);
  return clean_;
}

int ChunkedStream::read() {
  if (peeked_ >= 0) { const int c = peeked_; peeked_ = -1; return c; }
  if (done_) return -1;
  if (left_ <= 0 && !nextChunk()) { done_ = true; return -1; }
  const int c = nextByte();
  if (c < 0) { done_ = true; return -1; }
  left_--;
  return c;
}

int ChunkedStream::peek() {
  if (peeked_ < 0) peeked_ = read();
  return peeked_;
}

int ChunkedStream::available() {
  if (peeked_ >= 0) return 1;
  if (done_ || !in_) return 0;
  const int raw = in_->available();
  if (left_ > 0) return raw < left_ ? raw : (int)left_;
  return raw > 0 ? 1 : 0;   // a size line is waiting; read() will tell
}



struct CachedBody {
  uint8_t* data;
  size_t len;
  size_t cap;
  int refs;
  bool failed;
};
static void bodyAppend(CachedBody* b, const void* data, size_t n);
static bool completeJson(const uint8_t* p, size_t n);
static SemaphoreHandle_t serialMutex();
static void cacheClear(bool keepLongMisses);

Stream& BackendHttp::getStream() {
  if (cache_replayed_) return capture_stream_;
  if (capture_active_ && capture_stream_.body && streamed_) return capture_stream_;
  streamed_ = true;
  Stream* underlying = nullptr;
  if (_transferEncoding == HTTPC_TE_CHUNKED) {
    chunked_.reset(&Http::getStream());
    chunked_.setTimeout(_tcpTimeout);
    underlying = &chunked_;
  } else if (pooled_) {
    counted_.reset(&Http::getStream());
    counted_.setTimeout(_tcpTimeout);
    underlying = &counted_;
  } else {
    underlying = &Http::getStream();
  }
  if (capture_active_ && capture_stream_.body) {
    capture_stream_.in = underlying;
    capture_stream_.setTimeout(_tcpTimeout);
    return capture_stream_;
  }
  return *underlying;
}

String BackendHttp::getString() {
  if (cache_replayed_) {
    CachedBody* b = capture_stream_.body;
    if (!b || capture_stream_.pos >= b->len) return String();
    String out;
    size_t n = b->len - capture_stream_.pos;
    out.concat((const char*)b->data + capture_stream_.pos, n);
    capture_stream_.pos = b->len;
    return out;
  }
  String s = Http::getString();
  if (capture_active_ && capture_stream_.body) {
    bodyAppend(capture_stream_.body, s.c_str(), s.length());
    capture_stream_.full = (_size >= 0) ? (s.length() == (size_t)_size)
                                       : completeJson((const uint8_t*)s.c_str(), s.length());
  }
  // HTTPClient read the body itself - all of it when the text is as long as
  // the answer said. After the last chunk it leaves the trailer behind.
  if (pooled_ && _size >= 0 && s.length() == (size_t)_size) {
    if (_transferEncoding == HTTPC_TE_CHUNKED) {
      chunked_.resetAtTrailer(&Http::getStream());
      streamed_ = true;
    } else {
      counted_.count = _size;
    }
  }
  return s;
}

int BackendHttp::getSize() {
  if (cache_replayed_) return _size;
  return Http::getSize();
}
String BackendHttp::header(const char* name) { return Http::header(name); }
bool BackendHttp::connected() {
  if (cache_replayed_) return capture_stream_.available() > 0;
  return Http::connected();
}
int BackendHttp::writeToStream(Stream* out) {
  if (!out) return HTTPC_ERROR_NO_STREAM;
  if (!cache_replayed_ && !(capture_active_ && capture_stream_.body))
    return Http::writeToStream(out);
  Stream& in = getStream();
  uint8_t buf[512];
  int total = 0;
  const int expected = _size;
  uint32_t last = millis();
  while (expected < 0 || total < expected) {
    int avail = in.available();
    if (avail > 0) {
      size_t want = (size_t)avail < sizeof(buf) ? (size_t)avail : sizeof(buf);
      if (expected >= 0 && (int)want > expected-total) want = (size_t)(expected-total);
      size_t n = in.readBytes(buf, want);
      if (n) {
        if (out->write(buf, n) != n) return HTTPC_ERROR_STREAM_WRITE;
        total += (int)n;
        last = millis();
        continue;
      }
    }
    if (capture_stream_.replay) break;
    if (_transferEncoding == HTTPC_TE_CHUNKED && chunked_.done()) break;
    if (!Http::connected() && in.available() <= 0) {
      if (expected > total) return HTTPC_ERROR_CONNECTION_LOST;
      break;
    }
    if ((uint32_t)(millis()-last) >= (_tcpTimeout ? _tcpTimeout : 10000))
      return HTTPC_ERROR_READ_TIMEOUT;
    delay(1);
  }
  if (capture_active_) capture_stream_.full = true;
  return total;
}

void BackendHttp::newAnswer() {
  settled_  = false;
  streamed_ = false;
  counted_.reset(nullptr);
  counted_.count = 0;
  chunked_.reset(nullptr);
}

// Whether the answer on the kept connection has been read to its end, reading
// what is left of it where that is small and arrives quickly.
bool BackendHttp::answerRead() {
  // No answer, or one that has no body by definition.
  if (_returnCode <= 0) return true;
  if (_returnCode < 200 || _returnCode == 204 || _returnCode == 304) return true;
  if (_transferEncoding == HTTPC_TE_CHUNKED) {
    if (!streamed_) chunked_.reset(&Http::getStream());
    return chunked_.finish(DRAIN_MAX_BYTES, DRAIN_WAIT_MS);
  }
  if (_size < 0) return false;   // the body ends where the server closes
  long left = (long)_size - counted_.count;
  if (left <= 0) return true;
  if (left > DRAIN_MAX_BYTES) return false;
  uint8_t buf[64];
  const unsigned long t0 = millis();
  while (left > 0) {
    const int r = s_pool->read(buf, left < (long)sizeof(buf) ? (size_t)left : sizeof(buf));
    if (r < 0) return false;   // closed
    if (r == 0) {
      if (millis() - t0 >= DRAIN_WAIT_MS) return false;
      delay(DRAIN_POLL_MS);
      continue;
    }
    left -= r;
  }
  return true;
}

// Holding s_mux, before HTTPClient forgets the answer's length: whether the
// kept connection can serve the next request, or is closed.
void BackendHttp::settle() {
  if (!pooled_ || settled_) return;
  settled_ = true;
  // Begun again on another host, the object fell back to a client of its
  // own: this answer is not on the kept connection.
  if (!s_pool || _client != s_pool || !s_pool->connected()) return;
  if (_returnCode > 0 && (!_canReuse || !answerRead())) {
    s_pool->stop();
    return;
  }
  // Anything beyond the end of the answer belongs to no request.
  if (s_pool->available() > 0) s_pool->stop();
}

// Here because this is the one place that sees the header, whichever backend
// and whichever request it was. Only for the backend's own address: GitHub says
// 403 for its rate limit, which is no verdict on the key entered for the server.
void BackendHttp::noteRefusal() {
  if (serverRefusalOf(_returnCode) == REFUSAL_NONE) return;
  if (!sameServerAddress(backendBaseUrl(), _host.c_str(), _port)) return;
  serverRefusalRecord(_returnCode, Http::header("Retry-After").c_str());
}

void BackendHttp::collectHeaders(const char* keys[], size_t count) {
  static constexpr size_t COLLECT_MAX = 6;
  const char* all[COLLECT_MAX];
  size_t n = 0;
  for (; n < count && n + 1 < COLLECT_MAX; n++) all[n] = keys[n];
  all[n++] = "Retry-After";
  Http::collectHeaders(all, n);
  collecting_ = true;
}

void BackendHttp::detachTls() {
  if (pooled_) {
    settle();
    if (s_pool && _client == s_pool && s_pool->available() > 0) s_pool->stop();
  } else if (exclusive_) {
    if (tls) tls->stop();
  }
  if (pooled_ || exclusive_) _client = nullptr;
  pooled_ = false;
  exclusive_ = false;
}

void BackendHttp::releaseTls() {
  if (!pooled_ && !exclusive_) return;
  detachTls();
  s_owner = nullptr;
  s_last_used = millis();
  xSemaphoreGive(s_mux);
}

void BackendHttp::end() {
  finishCapture();
  if (cache_replayed_) {
    discardReplay();
    cache_replayed_ = false;
    if (!serial_held_) return;
    // No request was sent, but an earlier request on this object may still
    // hold the connection.
  } else {
    discardReplay();
  }
  noteRefusal();
  settle();
  Http::end();
  // The caller has finished with this answer: let the next request use the
  // connection now, even if this object lives a little longer.
  if (begin_external_ && external_client_) {
    external_client_->stop();
    _client = nullptr;
  }
  if (pooled_ || exclusive_) releaseTls();
  deferred_ = false;
  giveSerial();
}

// ---- global request guard -------------------------------------
static portMUX_TYPE s_guard_mux = portMUX_INITIALIZER_UNLOCKED;
static BackendBucket s_bucket;
static BackendCircuit s_circuits[4];
static bool s_low_heap_logged = false;
static bool s_rate_logged = false;
static uint32_t s_rate_log_ms = 0;
static uint32_t s_rate_dropped = 0;
// Loop task only: network time spent in the current loop pass.
static uint32_t s_loop_net_ms = 0;
static bool s_loop_budget_logged = false;
static bool s_loop_budget_active = false;
#define BACKEND_LOOP_PASS_BUDGET_MS 30000UL
static BackendEndpoint s_endpoints[24];
static uint32_t s_endpoint_write_seq_seen = 0;
static bool s_dedup_logged = false;
static uint32_t s_dedup_log_ms = 0;

static uint32_t fullUrlHash(const char* url) {
  uint32_t h = 2166136261U;
  for (; url && *url; ++url) h = (h ^ (uint8_t)*url) * 16777619U;
  return h ? h : 1;
}

bool backendHttpsBusy() {
  {
    TaskHandle_t holder = xSemaphoreGetMutexHolder(serialMutex());
    if (holder != nullptr && holder != xTaskGetCurrentTaskHandle()) return true;
  }
  if (!s_mux) return false;
  TaskHandle_t holder = xSemaphoreGetMutexHolder(s_mux);
  return holder != nullptr && holder != xTaskGetCurrentTaskHandle();
}

static uint32_t guardHash(const char* url) {
  // Scheme, host and port identify the server.
  uint32_t h = 2166136261U;
  const char* p = strstr(url, "://");
  const char* q = p ? p + 3 : url;
  const char* end = q;
  while (*end && *end != '/' && *end != '?' && *end != '#') end++;
  const char* start = q;
  for (const char* a = q; a < end; a++) if (*a == '@') start = a + 1;
  bool has_port = false;
  if (*start == '[') {
    for (const char* a = start; a < end; a++) if (a[0] == ']' && a + 1 < end && a[1] == ':') has_port = true;
  } else {
    for (const char* a = start; a < end; a++) if (*a == ':') has_port = true;
  }
  const bool tls = backendUrlIsHttps(url);
  h = (h ^ (tls ? 1U : 2U)) * 16777619U;
  for (const char* a = start; a < end; a++) {
    char c = *a;
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    h = (h ^ (uint8_t)c) * 16777619U;
  }
  if (!has_port) {
    for (const char* a = tls ? ":443" : ":80"; *a; a++) h = (h ^ (uint8_t)*a) * 16777619U;
  }
  return h ? h : 1;
}

// Holding s_guard_mux.
static BackendCircuit* circuitFor(uint32_t key) {
  BackendCircuit* oldest = &s_circuits[0];
  for (auto& c : s_circuits) {
    if (c.key == key) return &c;
    if (!c.key) { oldest = &c; break; }
    if ((uint32_t)(c.last_ms) < (uint32_t)(oldest->last_ms)) oldest = &c;
  }
  *oldest = BackendCircuit{};
  oldest->key = key;
  return oldest;
}

static volatile uint32_t s_write_seq = 0;


static bool heapCheck(bool tls, bool background) {
  const uint32_t free_bytes = (uint32_t)ESP.getFreeHeap();
  const uint32_t largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  const bool ok = backendHeapAllows(free_bytes, largest, tls, background);
  bool log_low = false, log_ok = false;
  portENTER_CRITICAL(&s_guard_mux);
  if (!ok && !s_low_heap_logged) { s_low_heap_logged = true; log_low = true; }
  // Recover with a margin, so memory moving around the floor logs once.
  if (ok && s_low_heap_logged && free_bytes >= BACKEND_HEAP_BG_TLS_FREE + 6000U &&
      largest >= BACKEND_HEAP_BG_TLS_BLOCK + 4096U) {
    s_low_heap_logged = false;
    log_ok = true;
  }
  portEXIT_CRITICAL(&s_guard_mux);
  if (log_low)
    logSDf("Backend: low heap (%u free, largest block %u), network requests postponed",
           (unsigned)free_bytes, (unsigned)largest);
  if (log_ok)
    logSDf("Backend: heap recovered (%u free, largest block %u)", (unsigned)free_bytes, (unsigned)largest);
  return ok;
}

void backendGuardLoopStart() {
  s_loop_budget_active = true;
  s_loop_net_ms = 0;
  s_loop_budget_logged = false;
}

static void guardResetCircuits() {
  portENTER_CRITICAL(&s_guard_mux);
  for (auto& c : s_circuits) c = BackendCircuit{};
  for (auto& e : s_endpoints) e = BackendEndpoint{};
  portEXIT_CRITICAL(&s_guard_mux);
}

bool backendExternalHeapReady(bool tls) { return heapCheck(tls, true); }

bool backendBackgroundReady(const char* url) {
  if (!url) url = backendBaseUrl();
  if (!url || !url[0]) return true;
  if (!heapCheck(backendUrlIsHttps(url), true)) return false;
  const uint32_t key = guardHash(url);
  const uint32_t now = millis();
  bool ok;
  portENTER_CRITICAL(&s_guard_mux);
  ok = !circuitFor(key)->blocked(now) && s_bucket.available(now, false);
  portEXIT_CRITICAL(&s_guard_mux);
  return ok;
}

// Returns 0 when the request may go; otherwise the error to give the caller.
static int guardEvaluate(uint32_t key, bool tls, bool write, bool consume, bool priority = false,
                         bool interactive = true) {
  const uint32_t now = millis();
  if (!heapCheck(tls, false)) return HTTPC_ERROR_TOO_LESS_RAM;
  int result = 0;
  bool log_rate = false;
  uint32_t dropped = 0;
  bool log_budget = false;
  portENTER_CRITICAL(&s_guard_mux);
  BackendCircuit* c = circuitFor(key);
  if (c->blocked(now) && !priority && !interactive) {
    // Paused locally after earlier failures: nothing was asked now, so this
    // is postponed, not a fresh "connection refused".
    result = BACKEND_HTTP_DEFERRED;
  } else if (!interactive && !write && s_loop_budget_active && onLoopTask() && s_loop_net_ms >= BACKEND_LOOP_PASS_BUDGET_MS) {
    result = BACKEND_HTTP_DEFERRED;
    if (!s_loop_budget_logged) { s_loop_budget_logged = true; log_budget = true; }
  } else {
    const bool ok = consume ? s_bucket.take(now, write) : s_bucket.available(now, write);
    if (!ok && interactive) {
      // User actions are never held back by the global limit.
    } else if (!ok) {
      result = BACKEND_HTTP_DEFERRED;
      if (consume) {
        s_rate_dropped++;
        if (!s_rate_logged || (uint32_t)(now - s_rate_log_ms) >= 60000UL) {
          s_rate_logged = true;
          s_rate_log_ms = now;
          dropped = s_rate_dropped;
          s_rate_dropped = 0;
          log_rate = true;
        }
      }
    }
  }
  portEXIT_CRITICAL(&s_guard_mux);
  if (log_rate)
    logSDf("Backend: request limit reached (%u/min, burst %u), %u request(s) not sent",
           (unsigned)BACKEND_GUARD_PER_MINUTE, (unsigned)BACKEND_GUARD_BURST, (unsigned)dropped);
  if (log_budget)
    logSD("Backend: this loop pass already waited long enough for the network, further reads postponed");
  return result;
}

static void guardRecord(uint32_t key, int code) {
  const bool failed = code == HTTPC_ERROR_CONNECTION_REFUSED ||
                      code == HTTPC_ERROR_SEND_HEADER_FAILED ||
                      code == HTTPC_ERROR_SEND_PAYLOAD_FAILED ||
                      code == HTTPC_ERROR_NOT_CONNECTED ||
                      code == HTTPC_ERROR_CONNECTION_LOST ||
                      code == HTTPC_ERROR_NO_HTTP_SERVER ||
                      code == HTTPC_ERROR_READ_TIMEOUT ||
                      code == 500 || code == 502 || code == 503 || code == 504;
  if (!failed && code <= 0) return;
  uint32_t pause = 0;
  bool opened = false;
  portENTER_CRITICAL(&s_guard_mux);
  BackendCircuit* c = circuitFor(key);
  opened = c->note(millis(), failed);
  pause = c->pause_ms;
  portEXIT_CRITICAL(&s_guard_mux);
  if (opened) logSDf("Backend: server failing (HTTP %d), pausing requests for %u s", code, (unsigned)(pause / 1000));
}

int BackendHttp::guardBefore(const char* type) {
  const bool write = !(type && strcmp(type, "GET") == 0);
  guard_write_ = write;
  const bool reserved = write && !live_weight_;
  int refused = guard_refused_;
  if (!refused && !interactive_ && !write && endpoint_key_) {
    portENTER_CRITICAL(&s_guard_mux);
    const uint32_t now = millis();
    for (auto& e : s_endpoints) {
      if (e.key == endpoint_key_ && e.blocked(now)) {
        // Remembered failure, not asked again: postponed for the caller.
        refused = BACKEND_HTTP_DEFERRED;
        break;
      }
    }
    bool log = false;
    if (refused && (!s_dedup_logged || (uint32_t)(now - s_dedup_log_ms) >= 60000UL)) {
      s_dedup_logged = true; s_dedup_log_ms = now; log = true;
    }
    portEXIT_CRITICAL(&s_guard_mux);
    if (log) logSDf("Backend: repeated GET suppressed during endpoint backoff (HTTP %d)", refused);
  }
  if (!refused) {
    // A worker paging through a list can wait briefly for the next token.
    if (!onLoopTask()) {
      const uint32_t t0 = millis();
      while ((uint32_t)(millis() - t0) < 4000UL) {
        portENTER_CRITICAL(&s_guard_mux);
        const bool ready = s_bucket.available(millis(), reserved) ||
                           circuitFor(guard_key_)->blocked(millis());
        portEXIT_CRITICAL(&s_guard_mux);
        if (ready) break;
        vTaskDelay(pdMS_TO_TICKS(100));
      }
    }
    refused = guardEvaluate(guard_key_, guard_tls_, reserved, true, priority_, interactive_);
  }
  if (refused) { _returnCode = refused; return refused; }
  if (guard_tls_) {
    // TLS through a reverse proxy needs time for both TCP connect and the
    // handshake. Callers' shorter defaults must not cut this down.
    setConnectTimeout(BACKEND_TLS_CONNECT_MS);
    if (_tcpTimeout < BACKEND_TLS_READ_MS) setTimeout(BACKEND_TLS_READ_MS);
    const uint32_t maxRead = onLoopTask() ? BACKEND_TLS_READ_MS : BACKEND_WORKER_READ_MS;
    if (_tcpTimeout > maxRead) setTimeout(maxRead);
    if (pooled_ && s_pool) s_pool->setTimeout(_tcpTimeout);
    else if (tls) tls->setTimeout(_tcpTimeout);
  } else if (onLoopTask()) {
    if (_connectTimeout <= 0 || _connectTimeout > (int32_t)BACKEND_LOOP_CONNECT_MS)
      setConnectTimeout(BACKEND_LOOP_CONNECT_MS);
    if (_tcpTimeout == 0 || _tcpTimeout > BACKEND_LOOP_READ_MS) setTimeout(BACKEND_LOOP_READ_MS);
  } else {
    if (_connectTimeout <= 0 || _connectTimeout > 5000) setConnectTimeout(5000);
    if (_tcpTimeout == 0 || _tcpTimeout > BACKEND_WORKER_READ_MS) setTimeout(BACKEND_WORKER_READ_MS);
  }
  if (_redirectLimit > 3) setRedirectLimit(3);
  return 0;
}


uint32_t backendWriteSequence() { return s_write_seq; }

int BackendHttp::guardAfter(int code) {
  if (guard_write_ && code >= 200 && code < 300 &&
      _uri.indexOf("heartbeat") < 0 && _uri.indexOf("scale-reading") < 0 &&
      _uri.indexOf("/weight/live") < 0) {
    portENTER_CRITICAL(&s_guard_mux);
    s_write_seq = s_write_seq + 1;
    // Inventory changed: a previously missing tag or spool may exist now.
    for (auto& e : s_endpoints) {
      if (!(e.code == 404 || e.code == 405) || e.wait != 600000U) e = BackendEndpoint{};
    }
    portEXIT_CRITICAL(&s_guard_mux);
  }
  if (!guard_write_ && endpoint_key_ && code != 0) {
    portENTER_CRITICAL(&s_guard_mux);
    BackendEndpoint* slot = nullptr;
    for (auto& e : s_endpoints) if (e.key == endpoint_key_) { slot = &e; break; }
    const bool failed = code < 0 || code == 404 || code == 405 || code == 429 || code >= 500;
    if (!slot && failed) {
      const uint32_t now = millis();
      slot = &s_endpoints[0];
      for (auto& e : s_endpoints) {
        if (!e.key) { slot = &e; break; }
        // Keep active entries longer than expired ones.
        const bool a = e.blocked(now), b = slot->blocked(now);
        if ((b && !a) || (a == b && (uint32_t)(now-e.at) > (uint32_t)(now-slot->at))) slot = &e;
      }
      *slot = BackendEndpoint{};
      slot->key = endpoint_key_;
    }
    if (slot) slot->note(millis(), code, endpoint_db_);
    portEXIT_CRITICAL(&s_guard_mux);
  }
  guardRecord(guard_key_, code);
  _returnCode = code;
  return code;
}

int BackendHttp::GET() { return sendRequest("GET"); }
int BackendHttp::POST(uint8_t* p, size_t n) { return sendRequest("POST", p, n); }
int BackendHttp::PATCH(uint8_t* p, size_t n) { return sendRequest("PATCH", p, n); }
int BackendHttp::PUT(uint8_t* p, size_t n) { return sendRequest("PUT", p, n); }

bool BackendHttp::beginInner(const String& url) {
  // Begun again on the same object: the answer before is done with.
  noteRefusal();
  settle();
  newAnswer();
  if (!collecting_) collectHeaders(nullptr, 0);
  const bool first = !begun_;
  begun_ = true;

  if (!backendUrlIsHttps(url.c_str())) {
    if (first && !urlResolves(url)) return false;
    return Http::begin(url);
  }

  String host;
  uint16_t port = 0;
  // Begun again on the same object - a list read page by page - while it
  // still holds the kept connection.
  if (pooled_ && splitHost(url.c_str(), host, port) && poolFor(host, port)) {
    _host = host;
    return Http::begin(*s_pool, url);
  }

  if (!exclusive_) {
    if (!ensureMux()) { queue_failed_ = true; return false; }
    bool acquired = false;
    if (xSemaphoreGetMutexHolder(s_mux) == xTaskGetCurrentTaskHandle()) {
      // The same task kept an earlier request object alive. Hand its
      // connection over instead of waiting for itself or opening a second one.
      if (s_owner && s_owner != this) {
        s_owner->detachTls();
        acquired = true;
      }
    } else {
      const uint32_t t0 = millis();
      const uint32_t wait = onLoopTask() ? 20000UL : 30000UL;
      acquired = xSemaphoreTake(s_mux, pdMS_TO_TICKS(wait)) == pdTRUE;
      if (onLoopTask()) s_loop_net_ms += (uint32_t)(millis() - t0);
    }
    if (!acquired) {
      queue_failed_ = true;
      logSD("Backend https: connection still busy, request postponed");
      return false;
    }
    s_owner = this;
    exclusive_ = true;
  }

  if (!no_pool_ && s_keep_min && splitHost(url.c_str(), host, port)) {
    if (poolFor(host, port)) {
      // An open connection needs no lookup; a new one does.
      if (!s_pool->connected() && !hostResolves(host)) {
        releaseTls();
        return false;
      }
      exclusive_ = false;
      pooled_ = true;
      setReuse(true);
      // HTTPClient drops an open connection when the host it last used
      // differs from the new one - and a fresh object has used none, so
      // every request closed the kept connection (beta.15, reuse 600 ms
      // instead of 16). It is the same server: say so before begin().
      _host = host;
      return Http::begin(*s_pool, url);
    }
    releaseTls();
    return false;
  }

  // Diagnostic connection: close the idle kept one so only one TLS session
  // occupies internal heap.
  if (s_pool && s_pool->connected()) s_pool->stop();
  if (first && !urlResolves(url)) { releaseTls(); return false; }
  if (!tls) {
    tls.reset(new BackendTls());
    if (!tls) { releaseTls(); return false; }
    if (s_insecure) tls->setInsecure();
    else            githubTrust(*tls);
  }
  return Http::begin(*tls, url);
}

BackendHttp::~BackendHttp() {
  finishCapture();
  discardReplay();
  noteRefusal();   // end() clears the code, so an answer is only ever noted once
  if (begin_external_ && external_client_) {
    Http::end();
    external_client_->stop();
    _client = nullptr;
  }
  releaseTls();
  giveSerial();
}

void backendConnClose() {
  guardResetCircuits();
  cacheClear(false);
  if (!s_mux) return;
  if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(WARM_WAIT_MS)) != pdTRUE) return;
  if (s_pool) s_pool->stop();
  s_pool_host = "";
  s_pool_port = 0;
  xSemaphoreGive(s_mux);
}

static void warmTask(void*) {
  if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(10000)) == pdTRUE) {
    String host;
    uint16_t port = 0;
    if (splitHost(backendBaseUrl(), host, port) && poolFor(host, port) && !s_pool->connected() &&
        hostResolves(host)) {
      const unsigned long t0 = millis();
      const int ok = s_pool->connect(host.c_str(), port, WARM_CONNECT_MS);
      logSDf("Backend https: connection opened ahead of time, %s, %lu ms",
             ok ? "ok" : "failed", (unsigned long)(millis() - t0));
    }
    s_last_used = millis();
    xSemaphoreGive(s_mux);
  }
  s_warming = false;
  vTaskDelete(NULL);
}

static void warmStart() {
  if (s_warming || !ensureMux()) return;
  if (!backendBackgroundReady(backendBaseUrl())) return;
  {
    static uint32_t last_warm = 0;
    static bool warmed = false;
    if (warmed && millis() - last_warm < 10000UL) return;
    warmed = true;
    last_warm = millis();
  }
  // Silent: the warm-up is a nicety, the request after it handshakes anyway.
  if (!workerHeapReady(nullptr, workerFloorBackend(), WARM_STACK_BYTES, nullptr)) return;
  s_warming = true;
  if (xTaskCreatePinnedToCore(warmTask, "tlswarm", WARM_STACK_BYTES, nullptr,
                              WARM_PRIORITY, nullptr, WARM_CORE) != pdPASS) {
    s_warming = false;
  }
}

void backendConnTick() {
  // Idle: closed once the chosen time has passed since the last request.
  if (s_pool && s_mux && !s_warming &&
      millis() - s_last_used > (unsigned long)s_keep_min * 60000UL &&
      xSemaphoreTake(s_mux, 0) == pdTRUE) {
    if (s_pool->connected()) {
      s_pool->stop();
      logSDf("Backend https: connection closed after %u min idle", (unsigned)s_keep_min);
    }
    xSemaphoreGive(s_mux);
  }

  if (!s_keep_min || !wifi_ok || !backendUrlIsHttps(backendBaseUrl())) return;

  // A spool arriving on the pad, or a tag being read: a request is coming.
  static bool loaded = false;
  static char last_uid[sizeof(g_tag.uid_str)] = "";
  bool coming = false;
  if (scale_weight_g > WARM_WEIGHT_G) {
    if (!loaded) { loaded = true; coming = true; }
  } else if (scale_weight_g < WARM_CLEAR_G) {
    loaded = false;
  }
  if (g_tag.uid_str[0] && strcmp(last_uid, g_tag.uid_str) != 0) {
    snprintf(last_uid, sizeof(last_uid), "%s", g_tag.uid_str);
    coming = true;
  } else if (!g_tag.uid_str[0]) {
    last_uid[0] = '\0';
  }
  if (coming) warmStart();
}

bool backendExternalRequestReady() {
  if (!heapCheck(true, false)) return false;
  portENTER_CRITICAL(&s_guard_mux);
  const bool ok = s_bucket.available(millis(), false);
  portEXIT_CRITICAL(&s_guard_mux);
  return ok;
}

#include "services/backend_central.inc"
#include "services/backend_central_io.inc"
#include "services/backend_central_dispatch.inc"
