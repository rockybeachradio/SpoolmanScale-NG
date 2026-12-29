#include "ota_state.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include <Arduino.h>

#include "app_config.h"
#include "hardware/sd_logger.h"
#include "services/prefs_store.h"

bool update_available = false;
bool gh_prerelease = false;

char gh_latest_version[40] = "";
char gh_latest_sha[65]     = "";
char gh_latest_sha_tag[40] = "";

const char* otaExpectedSha(const char *tag) {
  if (!tag || !tag[0] || !gh_latest_sha[0]) return "";
  return (strcmp(tag, gh_latest_sha_tag) == 0) ? gh_latest_sha : "";
}

void otaRememberSha(const char *tag, const char *sha) {
  if (!tag || !tag[0] || !sha || !sha[0]) return;
  snprintf(gh_latest_sha, sizeof(gh_latest_sha), "%s", sha);
  snprintf(gh_latest_sha_tag, sizeof(gh_latest_sha_tag), "%s", tag);
}

volatile bool gh_flash_active = false;

bool g_upd_autocheck = true;
uint32_t g_upd_last_epoch = 0;
bool g_upd_auto_install = false;
uint8_t g_upd_sched_days = 0x7F;   // Mon..Sun (daily, matching legacy 24h cadence)
uint16_t g_upd_sched_min = 180;    // 03:00 local time
static bool s_ota_prefs_loaded = false;

void otaPrefsLoad() {
  if (s_ota_prefs_loaded) return;
  s_ota_prefs_loaded = true;
  g_upd_auto_install = prefsGetBool("upd_autoinst", false);
  g_upd_autocheck = prefsGetBool("upd_check", true);
  const int d = prefsGetInt("upd_days", 0x7F);
  g_upd_sched_days = (d >= 0 && d <= 0x7F) ? (uint8_t)d : 0x7F;
  const int m = prefsGetInt("upd_time", 180);
  g_upd_sched_min = (m >= 0 && m < 1440) ? (uint16_t)m : 180;
}

void otaPrefsSave(bool auto_install, uint8_t days, uint16_t minutes, bool auto_check) {
  s_ota_prefs_loaded = true;
  g_upd_autocheck = auto_check;
  prefsPutBool("upd_check", g_upd_autocheck);
  g_upd_auto_install = auto_install;
  g_upd_sched_days   = (uint8_t)(days & 0x7F);
  g_upd_sched_min    = (minutes < 1440) ? minutes : 180;
  prefsPutBool("upd_autoinst", g_upd_auto_install);
  prefsPutInt("upd_days", g_upd_sched_days);
  prefsPutInt("upd_time", g_upd_sched_min);
}

static uint32_t fw_since  = 0;
static bool     fw_stamped = false;

uint32_t firmwareInstalledAt() { return fw_since; }

void firmwareStampTick() {
  if (fw_stamped) return;
  const time_t now = time(nullptr);
  struct tm t;
  gmtime_r(&now, &t);
  // Before NTP the clock reads 1970, and a date from then is worse than none.
  if (t.tm_year + 1900 < 2024) return;
  fw_stamped = true;

  if (prefsGetString("fw_ver", "") == FW_VERSION) {
    fw_since = prefsGetUInt("fw_since", 0);
    return;
  }
  fw_since = (uint32_t)now;
  prefsPutString("fw_ver", FW_VERSION);
  prefsPutUInt("fw_since", fw_since);
  logSDf("Firmware %s recorded as installed", FW_VERSION);
}

static void fmtBytes(char* buf, size_t len, uint32_t bytes) {
  if (bytes >= 1048576UL) snprintf(buf, len, "%.2f MB", bytes / 1048576.0f);
  else                    snprintf(buf, len, "%lu KB", (unsigned long)(bytes / 1024UL));
}

void otaProgressLine(char* buf, size_t len, uint32_t done, uint32_t total) {
  char d[16];
  fmtBytes(d, sizeof(d), done);
  if (!total) { snprintf(buf, len, "%s", d); return; }
  char t[16];
  fmtBytes(t, sizeof(t), total);
  // The browser path measures the whole multipart body, so done can edge past
  // total by the envelope. Clamped, because 101 % reads as a fault.
  uint32_t pct = (uint32_t)((uint64_t)done * 100 / total);
  if (pct > 100) pct = 100;
  snprintf(buf, len, "%s / %s - %lu %%", d, t, (unsigned long)pct);
}
