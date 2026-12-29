#pragma once
#include <stdint.h>

// Pure rules of the global backend guard, tested on the host.
// Token bucket: a burst allows a full paged inventory scan; the refill is the
// sustained rate. BamBuddy may report a moving weight up to once a second,
// so the sustained rate leaves room for that and its other periodic calls.
constexpr uint32_t BACKEND_GUARD_PER_MINUTE = 120;
constexpr uint32_t BACKEND_GUARD_BURST      = 60;
// Reads stop this many tokens before the bucket is empty, so a weight save or
// a heartbeat still goes out.
constexpr uint32_t BACKEND_GUARD_RESERVE    = 8;

struct BackendBucket {
  uint32_t credit_milli = BACKEND_GUARD_BURST * 60000U;
  uint32_t last_ms = 0;
  bool started = false;

  // credit unit: one token = 60000, so one ms adds PER_MINUTE units.
  void refill(uint32_t now) {
    if (!started) { started = true; last_ms = now; return; }
    const uint32_t dt = now - last_ms;
    last_ms = now;
    const uint32_t cap = BACKEND_GUARD_BURST * 60000U;
    if (dt >= 60000U) { credit_milli = cap; return; }
    const uint32_t add = dt * BACKEND_GUARD_PER_MINUTE;
    credit_milli = (cap - credit_milli < add) ? cap : credit_milli + add;
  }
  bool available(uint32_t now, bool write) {
    refill(now);
    const uint32_t need = write ? 1 : BACKEND_GUARD_RESERVE + 1;
    return credit_milli >= need * 60000U;
  }
  bool take(uint32_t now, bool write) {
    if (!available(now, write)) return false;
    credit_milli -= 60000U;
    return true;
  }
};

// 1st failure: base, then double each time, up to max.
inline uint32_t backendBackoffMs(uint32_t base, uint8_t failures, uint32_t max_ms) {
  if (failures <= 1) return base < max_ms ? base : max_ms;
  uint32_t v = base;
  for (uint8_t i = 1; i < failures && v < max_ms; ++i) v *= 2;
  return v < max_ms ? v : max_ms;
}

#define BACKEND_HEAP_TLS_FREE       24000U
#define BACKEND_HEAP_TLS_BLOCK       8192U
#define BACKEND_HEAP_PLAIN_FREE     16000U
#define BACKEND_HEAP_PLAIN_BLOCK     6144U
// Background polling is the first to give way.
#define BACKEND_HEAP_BG_TLS_FREE    30000U
#define BACKEND_HEAP_BG_TLS_BLOCK   10240U
#define BACKEND_HEAP_BG_PLAIN_FREE  20000U
#define BACKEND_HEAP_BG_PLAIN_BLOCK  6144U

inline bool backendHeapAllows(uint32_t free_bytes, uint32_t largest, bool tls, bool background) {
  if (tls)
    return free_bytes >= (background ? BACKEND_HEAP_BG_TLS_FREE : BACKEND_HEAP_TLS_FREE) &&
           largest >= (background ? BACKEND_HEAP_BG_TLS_BLOCK : BACKEND_HEAP_TLS_BLOCK);
  return free_bytes >= (background ? BACKEND_HEAP_BG_PLAIN_FREE : BACKEND_HEAP_PLAIN_FREE) &&
         largest >= (background ? BACKEND_HEAP_BG_PLAIN_BLOCK : BACKEND_HEAP_PLAIN_BLOCK);
}

constexpr uint32_t BACKEND_LOOP_CONNECT_MS = 3000;
constexpr uint32_t BACKEND_LOOP_READ_MS    = 8000;
constexpr uint32_t BACKEND_WORKER_READ_MS  = 15000;

// One circuit per server (the backend, an AMS beside it, a filament database).
struct BackendCircuit {
  uint32_t key = 0;
  uint32_t last_ms = 0;
  uint32_t opened_ms = 0;
  uint32_t pause_ms = 0;
  uint8_t failures = 0;
  bool paused = false;

  bool blocked(uint32_t now) const {
    return paused && (uint32_t)(now - opened_ms) < pause_ms;
  }
  // Returns true when this result opened or reopened the circuit.
  bool note(uint32_t now, bool failed) {
    last_ms = now;
    if (!failed) { failures = 0; paused = false; pause_ms = 0; return false; }
    if (failures < 255) failures++;
    if (failures < 3) return false;
    paused = true;
    opened_ms = now;
    pause_ms = backendBackoffMs(15000U, (uint8_t)(failures - 2), 180000U);
    return true;
  }
};
