#pragma once
#include <stdint.h>

// Background intervals, in seconds. NVS keys bg_health, bg_hb, bg_ams.
// FilaMan marks a device offline after 180 s without a heartbeat
// (backend/app/models/device.py, is_online: delta < 180), so the heartbeat
// interval stays at or below 120 s.
enum BackendInterval : uint8_t { BG_HEALTH = 0, BG_HEARTBEAT = 1, BG_AMS = 2, BG_INTERVAL_COUNT = 3 };

void     backendIntervalsLoad();
uint16_t backendIntervalSeconds(BackendInterval which);
uint16_t backendIntervalMin(BackendInterval which);
uint16_t backendIntervalMax(BackendInterval which);
uint16_t backendIntervalDefault(BackendInterval which);
// Clamps to the limits. Applies at once, no reboot.
void     backendIntervalSet(BackendInterval which, uint32_t seconds);
const char* backendIntervalKey(BackendInterval which);

uint32_t backendHealthIntervalMs();
uint32_t backendHeartbeatIntervalMs();
uint32_t backendAmsIntervalMs();
// Wait of the AMS presence check after consecutive misses, doubling from the
// configured interval up to one hour (never below the configured interval).
uint32_t backendAmsWaitMs(uint8_t misses);
// Current wait of the AMS presence check, backoff included.
uint32_t backendAmsEffectiveMs();
void     backendAmsNoteMisses(uint8_t misses);

// A failed request or heartbeat asks for a health check right away.
void backendHealthCheckSoon();
bool backendHealthCheckSoonTake();
