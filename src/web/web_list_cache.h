#pragma once
#include <Arduino.h>
#include <esp_heap_caps.h>
#include "app/backend_switch.h"
#include "services/backend_guard_rules.h"
#include "services/backend_http.h"

// One cached WebUI answer, kept in PSRAM and freed when it expires.
struct WebListCache {
  char* data = nullptr;
  uint32_t at = 0, ttl = 0, gen = 0, writes = 0;
  uint8_t failures = 0;

  void clear() {
    if (data) heap_caps_free(data);
    data = nullptr;
  }
  void expire() {
    if (!data) return;
    const uint32_t age = millis() - at;
    if (gen != backendGeneration() || age >= ttl ||
        (failures == 0 && writes != backendWriteSequence() && age >= 2000)) clear();
  }
  void store(const char* text, bool ok, uint32_t ok_ttl) {
    clear();
    if (ok) { failures = 0; ttl = ok_ttl; }
    else {
      if (failures < 255) failures++;
      ttl = backendBackoffMs(10000U, failures, 180000U);
    }
    at = millis();
    gen = backendGeneration();
    writes = backendWriteSequence();
    const size_t n = strlen(text);
    if (n > 128 * 1024) return;
    data = (char*)heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data) memcpy(data, text, n + 1);
  }
};
inline WebListCache& tagSpoolsWebCache() { static WebListCache c; return c; }
inline WebListCache& ghNotesWebCache() { static WebListCache c; return c; }
inline String& ghNotesWebTag() { static String t; return t; }
