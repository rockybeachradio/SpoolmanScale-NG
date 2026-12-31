#include "services/backend_intervals.h"
#include "services/prefs_store.h"

namespace {
struct Limit { uint16_t def; uint16_t min; uint16_t max; const char* key; };
const Limit LIMITS[BG_INTERVAL_COUNT] = {
  { 300, 60, 3600, "bg_health" },
  {  60, 30,  120, "bg_hb" },
  { 300, 60, 3600, "bg_ams" },
};
uint16_t s_values[BG_INTERVAL_COUNT] = { 300, 60, 300 };
volatile bool s_health_soon = false;
uint8_t s_ams_misses = 0;

uint16_t clampValue(BackendInterval w, uint32_t v) {
  const Limit& l = LIMITS[w];
  if (v < l.min) return l.min;
  if (v > l.max) return l.max;
  return (uint16_t)v;
}
}

void backendIntervalsLoad() {
  for (uint8_t i = 0; i < BG_INTERVAL_COUNT; ++i)
    s_values[i] = clampValue((BackendInterval)i, prefsGetUInt(LIMITS[i].key, LIMITS[i].def));
}
uint16_t backendIntervalSeconds(BackendInterval w) { return s_values[w]; }
uint16_t backendIntervalMin(BackendInterval w) { return LIMITS[w].min; }
uint16_t backendIntervalMax(BackendInterval w) { return LIMITS[w].max; }
uint16_t backendIntervalDefault(BackendInterval w) { return LIMITS[w].def; }
const char* backendIntervalKey(BackendInterval w) { return LIMITS[w].key; }
void backendIntervalSet(BackendInterval w, uint32_t seconds) {
  s_values[w] = clampValue(w, seconds);
  prefsPutUInt(LIMITS[w].key, s_values[w]);
}

uint32_t backendHealthIntervalMs() { return (uint32_t)s_values[BG_HEALTH] * 1000U; }
uint32_t backendHeartbeatIntervalMs() { return (uint32_t)s_values[BG_HEARTBEAT] * 1000U; }
uint32_t backendAmsIntervalMs() { return (uint32_t)s_values[BG_AMS] * 1000U; }

uint32_t backendAmsWaitMs(uint8_t misses) {
  uint32_t wait = backendAmsIntervalMs();
  const uint32_t cap = wait > 3600000UL ? wait : 3600000UL;
  for (uint8_t i = 0; i < misses && wait < cap; i++) wait *= 2;
  return wait < cap ? wait : cap;
}

void backendHealthCheckSoon() { s_health_soon = true; }
bool backendHealthCheckSoonTake() {
  if (!s_health_soon) return false;
  s_health_soon = false;
  return true;
}

uint32_t backendAmsEffectiveMs() { return backendAmsWaitMs(s_ams_misses); }
void backendAmsNoteMisses(uint8_t misses) { s_ams_misses = misses; }
