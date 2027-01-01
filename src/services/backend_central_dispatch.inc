
bool BackendHttp::begin(NetworkClient& client, const String& url) {
  finishCapture();
  discardReplay();
  external_client_ = &client;
  begin_external_ = true;
  return beginCentral(url);
}
bool BackendHttp::begin(const String& url) {
  finishCapture();
  discardReplay();
  if (begin_external_) external_client_ = nullptr;
  begin_external_ = false;
  return beginCentral(url);
}

bool BackendHttp::beginCentral(const String& url) {
  url_ = url;
  deferred_ = false;
  cache_replayed_ = false;
  guard_key_ = guardHash(url.c_str());
  guard_tls_ = backendUrlIsHttps(url.c_str());
  endpoint_key_ = fullUrlHash(url.c_str());
  endpoint_db_ = url.indexOf("/filamentdb/") >= 0;
  priority_ = url.endsWith("/heartbeat");
  live_weight_ = url.indexOf("scale-reading") >= 0 || url.indexOf("/weight/live") >= 0;
  postponed_ = false;
  interactive_ = backendRequestInteractive();
  if (!takeSerial()) {
    // Another request held the queue for too long. Nothing was asked of the
    // server, so this is "postponed", not "connection refused".
    postponed_ = true;
    deferred_ = true;
    guard_refused_ = 0;
    return true;
  }
  // A cached answer needs neither DNS nor a connection. Headers are added
  // after begin(), so the exact cache entry is selected when sending.
  if (!no_pool_ && cacheHasUrl(endpoint_key_)) {
    noteRefusal();
    settle();
    newAnswer();
    deferred_ = true;
    guard_refused_ = 0;
    if (!collecting_) collectHeaders(nullptr, 0);
    return true;
  }
  const bool ok = openCentral();
  if (!ok) giveSerial();
  return ok;
}

bool BackendHttp::openCentral() {
  const String& url = url_;
  queue_failed_ = false;
  guard_refused_ = guardEvaluate(guard_key_, guard_tls_, true, false, priority_, interactive_);
  if (guard_tls_ && guard_refused_ == HTTPC_ERROR_TOO_LESS_RAM && backendHttpsBusy())
    guard_refused_ = 0;
  if (guard_refused_) {
    if (guard_refused_ == BACKEND_HTTP_DEFERRED) {
      // A background limit: answer later from the send, without a connection.
      noteRefusal();
      settle();
      newAnswer();
      postponed_ = true;
      deferred_ = true;
      guard_refused_ = 0;
      if (!collecting_) collectHeaders(nullptr, 0);
      return true;
    }
    noteRefusal();
    settle();
    newAnswer();
    _returnCode = guard_refused_;
    return false;
  }
  bool ok;
  if (begin_external_ && external_client_) {
    noteRefusal();
    settle();
    newAnswer();
    if (!collecting_) collectHeaders(nullptr, 0);
    begun_ = true;
    ok = ensureMux();
    if (ok) {
      const uint32_t wait = onLoopTask() ? 20000UL : 30000UL;
      if (xSemaphoreGetMutexHolder(s_mux) == xTaskGetCurrentTaskHandle()) {
        if (s_owner && s_owner != this) s_owner->detachTls();
        exclusive_ = true;
      } else if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(wait)) == pdTRUE) {
        exclusive_ = true;
      } else {
        queue_failed_ = true;
        ok = false;
      }
    }
    if (ok) {
      s_owner = this;
      if (s_pool && s_pool->connected()) s_pool->stop();
      ok = Http::begin(*external_client_, url);
      if (!ok) releaseTls();
    }
  } else {
    ok = beginInner(url);
  }
  if (!ok) {
    if (queue_failed_) {
      // Waited too long for the connection another request holds.
      postponed_ = true;
      deferred_ = true;
      guard_refused_ = 0;
      return true;
    }
    guardRecord(guard_key_, HTTPC_ERROR_CONNECTION_REFUSED);
    guard_refused_ = HTTPC_ERROR_CONNECTION_REFUSED;
  }
  return ok;
}

int BackendHttp::centralDispatch(const char* type, uint8_t* payload, Stream* stream,
                                 size_t size, bool fromStream) {
  if (postponed_) {
    postponed_ = false;
    deferred_ = false;
    _returnCode = BACKEND_HTTP_DEFERRED;
    return _returnCode;
  }
  if (!takeSerial()) { _returnCode = BACKEND_HTTP_DEFERRED; return _returnCode; }
  finishCapture();
  discardReplay();
  cache_replayed_ = false;
  const bool read = type && strcmp(type, "GET") == 0;
  capture_key_ = cacheKey();
  capture_gen_ = backendGeneration();
  capture_seq_ = s_write_seq;

  int idx;
  {
    CentralLock l;
    idx = statsIndex(type, url_.c_str());
    if (read && !no_pool_) {
      CacheEntry* c = cacheFind(capture_key_);
      // A user action asks the server again instead of repeating a stored
      // failure or "not found".
      if (c && interactive_ && (c->code < 200 || c->code >= 300)) c = nullptr;
      if (c) {
        capture_stream_.replay = true;
        capture_stream_.body = c->body;
        if (c->body) ++c->body->refs;
        capture_stream_.pos = 0;
        cache_replayed_ = true;
        _size = c->size;
        _transferEncoding = HTTPC_TE_IDENTITY;
        for (auto& current : _currentHeaders) {
          current.value = "";
          for (int i = 0; i < c->header_count; ++i)
            if (current.key.equalsIgnoreCase(c->headers[i].name))
              current.value = c->headers[i].value;
        }
        _returnCode = c->code;
        if (idx >= 0) ++s_stats->entries[idx].suppressed;
        if (sd_verbose) logSDf("Backend: %s -> cached HTTP %d", idx >= 0 ? s_stats->entries[idx].name : type, c->code);
        return c->code;
      }
    }
  }

  if (deferred_) {
    deferred_ = false;
    // Opening the connection must preserve request headers added by caller.
    const String saved = _headers;
    const bool ok = openCentral();
    if (_headers.length() == 0) _headers = saved;
    if (!ok) { _returnCode = guard_refused_; return guard_refused_; }
    if (postponed_) {
      postponed_ = false;
      _returnCode = BACKEND_HTTP_DEFERRED;
      return _returnCode;
    }
  }

  // Throttle reads and nonessential telemetry. User writes and heartbeats
  // retain the global limiter's reserved capacity.
  const bool safety = read || live_weight_;
  bool throttle = false, warn = false;
  char name[112] = "";
  int attempted = 0;
  bool warnWrite = false;
  {
    CentralLock l;
    if (idx >= 0 && s_stats) {
      StatEntry& e = s_stats->entries[idx];
      const uint32_t now = millis();
      const bool allowed = e.rate.allow(now, warn);
      attempted = e.rate.count + 1;
      snprintf(name, sizeof(name), "%s", e.name);
      if (!allowed && safety && !interactive_) {
        throttle = true;
        e.rate_refused = true;
        ++e.suppressed;
      } else if (!allowed && warn) warnWrite = true;
    }
  }
  if (warn) {
    if (safety) logSDf("Backend: %s called %d times in 60 s, throttled", name, attempted);
    else if (warnWrite) logSDf("Backend: %s called %d times in 60 s, high write rate", name, attempted);
  }
  if (throttle) {
    logSDf("Backend: %s postponed by the background limit, tried again later", name);
    _returnCode = BACKEND_HTTP_DEFERRED;
    return _returnCode;
  }

  const uint16_t originalTimeout = _tcpTimeout;
  const int32_t originalConnect = _connectTimeout;
  const int refused = guardBefore(type);
  if (refused) return refused;
  if (begin_external_) {
    // Preserve the external download's own read timeout.
    if (originalTimeout) setTimeout(originalTimeout);
    if (originalConnect > 0 && originalConnect < (int32_t)BACKEND_TLS_CONNECT_MS)
      setConnectTimeout(BACKEND_TLS_CONNECT_MS);
  }

  statsSent(idx);
  const uint32_t t0 = millis();
  const int code = fromStream ? Http::sendRequest(type, stream, size)
                              : Http::sendRequest(type, payload, size);
  const uint32_t elapsed = (uint32_t)(millis() - t0);
  if (onLoopTask()) s_loop_net_ms += elapsed;
  guardAfter(code);
  statsResult(idx, code);
  // A real failure of the backend asks for a health check right away.
  if (code < 0 && code != BACKEND_HTTP_DEFERRED && !priority_ &&
      sameServerAddress(backendBaseUrl(), _host.c_str(), _port))
    backendHealthCheckSoon();
  if (!name[0]) endpointName(type, url_.c_str(), name, sizeof(name));
  logSDf("Backend: %s -> HTTP %d (%u ms)", name, code, (unsigned)elapsed);

  if (!read) {
    // Invalidate reads after every mutation attempt: even a lost answer may
    // have changed the inventory.
    if (!priority_ && !live_weight_) {
      portENTER_CRITICAL(&s_guard_mux);
      if (!(code >= 200 && code < 300)) s_write_seq = s_write_seq + 1;
      portEXIT_CRITICAL(&s_guard_mux);
      cacheClear(true);
    }
    return code;
  }

  if (!no_pool_) {
    CentralLock l;
    capture_active_ = true;
    capture_code_ = code;
    const bool firmware = begin_external_ && url_.indexOf("/releases/download/") >= 0;
    if (!firmware && code > 0 && (_size < 0 || (size_t)_size <= CACHE_BODY_MAX)) {
      size_t initial = _size > 0 ? (size_t)_size : 0;
      capture_stream_.body = bodyNew(initial);
      // Empty bodies still need a body object to distinguish them.
      if (!capture_stream_.body && !initial) capture_stream_.body = bodyNew(0);
    }
    if (code < 0) {
      storeResult(code, nullptr);
      capture_active_ = false;
    }
  }
  return code;
}

int BackendHttp::sendRequest(const char* type, uint8_t* payload, size_t size) {
  return centralDispatch(type, payload, nullptr, size, false);
}
int BackendHttp::sendRequest(const char* type, Stream* stream, size_t size) {
  return centralDispatch(type, nullptr, stream, size, true);
}
