
int BackendCaptureStream::available() {
  if (replay) return body && body->len > pos ? (int)(body->len - pos) : 0;
  return in ? in->available() : 0;
}
int BackendCaptureStream::read() {
  if (replay) return body && pos < body->len ? body->data[pos++] : -1;
  if (!in) return -1;
  int c = in->read();
  if (c >= 0) { uint8_t b = (uint8_t)c; bodyAppend(body, &b, 1); }
  return c;
}
int BackendCaptureStream::peek() {
  if (replay) return body && pos < body->len ? body->data[pos] : -1;
  return in ? in->peek() : -1;
}
size_t BackendCaptureStream::readBytes(char* buffer, size_t length) {
  if (replay) {
    size_t n = body && body->len > pos ? body->len - pos : 0;
    if (n > length) n = length;
    if (n) memcpy(buffer, body->data + pos, n);
    pos += n;
    return n;
  }
  if (!in) return 0;
  size_t n = in->readBytes(buffer, length);
  bodyAppend(body, buffer, n);
  return n;
}

bool BackendHttp::takeSerial() {
  if (serial_held_) return true;
  SemaphoreHandle_t m = serialMutex();
  if (!m) return false;
  const uint32_t t0 = millis();
  const uint32_t wait = onLoopTask() ? 20000UL : 30000UL;
  if (xSemaphoreTakeRecursive(m, pdMS_TO_TICKS(wait)) != pdTRUE) {
    logSD("Backend: request queue still busy, request postponed");
    return false;
  }
  if (onLoopTask()) s_loop_net_ms += (uint32_t)(millis() - t0);
  serial_held_ = true;
  return true;
}
void BackendHttp::giveSerial() {
  if (!serial_held_) return;
  serial_held_ = false;
  xSemaphoreGiveRecursive(serialMutex());
}
uint64_t BackendHttp::cacheKey() {
  uint64_t h = hashText(url_.c_str());
  h = hashText(_headers.c_str(), h);
  h = hashText(_base64Authorization.c_str(), h);
  h = hashText(_authorizationType.c_str(), h);
  const uint8_t ext = external_client_ ? 1 : 0;
  return hash64(&ext, 1, h);
}

void BackendHttp::discardReplay() {
  CentralLock l;
  if (capture_stream_.body) bodyRelease(capture_stream_.body);
  capture_stream_.body = nullptr;
  capture_stream_.in = nullptr;
  capture_stream_.replay = false;
  capture_stream_.pos = 0;
  capture_stream_.full = false;
  capture_active_ = false;
}

void BackendHttp::storeResult(int code, CachedBody* body) {
  CentralLock l;
  if (!cacheReady()) return;
  const uint32_t now = millis();
  CacheEntry* slot = nullptr;
  for (size_t i = 0; i < CACHE_ENTRIES; ++i)
    if (s_cache[i].used && s_cache[i].key == capture_key_) { slot = &s_cache[i]; break; }

  uint8_t failures = 0;
  if (slot) failures = slot->failures;
  // Find the previous failure count separately: keep it on the endpoint rules.
  const bool failed = code < 200 || (code >= 300 && code != 304);
  uint32_t ttl = BACKEND_MIN_INTERVAL_MS;
  bool persistent = false;
  if (failed) {
    failures = 1;
    portENTER_CRITICAL(&s_guard_mux);
    for (auto& e : s_endpoints)
      if (e.key == endpoint_key_ && e.failures) { failures = e.failures; break; }
    portEXIT_CRITICAL(&s_guard_mux);
    if (endpoint_db_ && (code == 404 || code == 405)) {
      ttl = 600000U;
      persistent = true;
    } else {
      ttl = backendBackoffMs(5000U, failures, 60000U);
    }
  } else if (body && emptyBody(body)) {
    ttl = BACKEND_EMPTY_CACHE_MS;
    failures = 0;
  } else {
    failures = 0;
  }

  if (!slot) {
    for (size_t i = 0; i < CACHE_ENTRIES; ++i) {
      if (!s_cache[i].used || !cacheLive(s_cache[i], now)) { slot = &s_cache[i]; break; }
    }
  }
  if (!slot) {
    slot = &s_cache[0];
    for (size_t i = 1; i < CACHE_ENTRIES; ++i) {
      CacheEntry& e = s_cache[i];
      if ((slot->persistent && !e.persistent) ||
          (slot->persistent == e.persistent && (uint32_t)(now-e.at) > (uint32_t)(now-slot->at)))
        slot = &e;
    }
  }
  cacheDrop(*slot);

  size_t need = body ? body->len : 0;
  for (;;) {
    size_t total = 0;
    CacheEntry* victim = nullptr;
    for (size_t i = 0; i < CACHE_ENTRIES; ++i) {
      CacheEntry& e = s_cache[i];
      if (!e.used) continue;
      if (e.body) total += e.body->len;
      if (e.body && (!victim || (uint32_t)(now-e.at) > (uint32_t)(now-victim->at))) victim = &e;
    }
    if (total + need <= CACHE_TOTAL_MAX || !victim) break;
    cacheDrop(*victim);
  }

  slot->used = true;
  slot->key = capture_key_;
  slot->url = endpoint_key_;
  slot->gen = capture_gen_;
  slot->at = millis();
  slot->ttl = ttl;
  slot->code = code;
  slot->size = body ? (int)body->len : 0;
  slot->persistent = persistent;
  slot->failures = failures;
  slot->body = body;
  if (body) ++body->refs;
  slot->header_count = 0;
  for (const auto& h : _currentHeaders) {
    if (slot->header_count >= 7) break;
    CachedHeader& c = slot->headers[slot->header_count++];
    snprintf(c.name, sizeof(c.name), "%s", h.key.c_str());
    snprintf(c.value, sizeof(c.value), "%s", h.value.c_str());
  }
}

void BackendHttp::finishCapture() {
  if (!capture_active_) return;
  CachedBody* b = capture_stream_.body;
  const int code = capture_code_;
  bool complete = false;
  if (code < 200 || (code >= 300 && code != 0)) {
    // An unread error body does not change the error itself.
    complete = code < 0 || code == 304 || code >= 300;
  } else if (b && !b->failed) {
    if (capture_stream_.full) complete = true;
    else if (_transferEncoding != HTTPC_TE_CHUNKED && _size >= 0)
      complete = b->len == (size_t)_size;
    else if (_transferEncoding == HTTPC_TE_CHUNKED && streamed_ && chunked_.done())
      complete = true;
    else complete = completeJson(b->data, b->len);
  }
  // Health checks consume only the status code.
  if (code == 200 && (!b || b->len == 0) && url_.endsWith("/health")) complete = true;
  if (endpoint_db_ && (code == 404 || code == 405)) complete = true;

  // A large download is never kept as a partial successful answer.
  const bool firmware = external_client_ && url_.indexOf("/releases/download/") >= 0;
  if (firmware && code >= 200 && code < 400) complete = false;

  if (complete && !no_pool_ && capture_gen_ == backendGeneration() &&
      capture_seq_ == s_write_seq) {
    if ((b && b->failed) || (!b && code >= 200 && code < 300)) {
      if (code < 200 || code >= 300 || url_.endsWith("/health")) storeResult(code, nullptr);
    } else storeResult(code, b);
  }
  capture_active_ = false;
}
