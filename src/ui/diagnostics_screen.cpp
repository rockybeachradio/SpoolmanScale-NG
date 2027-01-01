#include "diagnostics_screen.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_system.h>
#include <lvgl.h>
#include <math.h>
#include <stdio.h>

#include "app/app_state.h"
#include "app_config.h"
#include "hardware/nfc.h"
#include "hardware/scale.h"
#include "hardware/sd_logger.h"
#include "lang.h"
#include "navigation.h"
#include "services/backend.h"
#include "services/backend_http.h"
#include "services/user_options.h"
#include "services/wifi_manager.h"
#include "system_screen.h"
#include "theme.h"
#include "ui_common.h"

namespace {

lv_obj_t *s_scr = nullptr;
lv_timer_t *s_timer = nullptr;

struct DiagRow {
  lv_obj_t *dot;
  lv_obj_t *badge;
  lv_obj_t *sub;
};

DiagRow s_row_scale   = {};
DiagRow s_row_nfc     = {};
DiagRow s_row_wifi    = {};
DiagRow s_row_backend = {};
DiagRow s_row_mem     = {};
DiagRow s_row_sys     = {};
lv_obj_t *s_limit = nullptr;
lv_obj_t *s_requests = nullptr;
uint32_t s_requests_at = 0;
uint32_t s_requests_hash = 0;

const char *resetReasonShort(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "PowerOn";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "Panic";
    case ESP_RST_INT_WDT:  return "IntWDT";
    case ESP_RST_TASK_WDT: return "TaskWDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_DEEPSLEEP:return "DeepSleep";
    case ESP_RST_BROWNOUT: return "Brownout";
    case ESP_RST_EXT:      return "Ext";
    default:               return "Other";
  }
}

void setRow(DiagRow &r, uint32_t col, const char *badge, const char *sub) {
  if (r.dot)   lv_obj_set_style_bg_color(r.dot, lv_color_hex(col), 0);
  if (r.badge) {
    lv_label_set_text(r.badge, badge);
    lv_obj_set_style_text_color(r.badge, lv_color_hex(col), 0);
  }
  if (r.sub) lv_label_set_text(r.sub, sub);
}

DiagRow makeDiagRow(lv_obj_t *parent, const char *title) {
  lv_obj_t *card = lv_obj_create(parent);
  lv_obj_set_size(card, 456, 40);
  lv_obj_set_style_bg_color(card, lv_color_hex(UI_COL_SURFACE), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(card, lv_color_hex(UI_COL_LINE), 0);
  lv_obj_set_style_border_width(card, 1, 0);
  lv_obj_set_style_radius(card, 8, 0);
  lv_obj_set_style_pad_all(card, 0, 0);
  lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *dot = lv_obj_create(card);
  lv_obj_remove_style_all(dot);
  lv_obj_set_size(dot, 6, 6);
  lv_obj_set_pos(dot, 12, 11);
  lv_obj_set_style_bg_color(dot, lv_color_hex(UI_COL_INK_SOFT), 0);
  lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);

  lv_obj_t *lbl_t = lv_label_create(card);
  lv_label_set_text(lbl_t, title);
  lv_obj_set_style_text_font(lbl_t, &lv_font_montserrat_ext_14, 0);
  lv_obj_set_style_text_color(lbl_t, lv_color_hex(UI_COL_INK), 0);
  lv_obj_set_pos(lbl_t, 26, 5);

  lv_obj_t *lbl_b = lv_label_create(card);
  lv_label_set_text(lbl_b, "...");
  lv_obj_set_style_text_font(lbl_b, &lv_font_montserrat_ext_12, 0);
  lv_obj_set_style_text_color(lbl_b, lv_color_hex(UI_COL_INK_SOFT), 0);
  lv_obj_align(lbl_b, LV_ALIGN_TOP_RIGHT, -12, 6);

  lv_obj_t *lbl_s = lv_label_create(card);
  lv_label_set_text(lbl_s, "");
  lv_obj_set_style_text_font(lbl_s, &lv_font_montserrat_ext_12, 0);
  lv_obj_set_style_text_color(lbl_s, lv_color_hex(UI_COL_INK_SOFT), 0);
  lv_obj_set_width(lbl_s, 418);
  lv_label_set_long_mode(lbl_s, LV_LABEL_LONG_DOT);
  lv_obj_set_pos(lbl_s, 26, 22);

  return { dot, lbl_b, lbl_s };
}

void refreshDiagnostics() {
  if (!s_scr) return;
  char badge[32];
  char sub[96];

  // 1. Scale
  if (!g_scale_fitted) {
    setRow(s_row_scale, UI_COL_INK_SOFT, "Disabled", "Load cell disabled in settings");
  } else if (scale_ready) {
    const long est_raw = (long)zero_offset + lroundf(scale_weight_g * cal_factor);
    snprintf(badge, sizeof(badge), "%s OK", scaleHardwareName());
    snprintf(sub, sizeof(sub), "Net %.1f g  ·  Raw %ld  ·  Cal %.2f",
             (double)scale_weight_g, est_raw, (double)cal_factor);
    setRow(s_row_scale, UI_COL_GOOD, badge, sub);
  } else {
    snprintf(badge, sizeof(badge), "%s", scaleHardwareName());
    snprintf(sub, sizeof(sub), "Not ready  ·  Zero %ld  ·  Cal %.2f",
             (long)zero_offset, (double)cal_factor);
    setRow(s_row_scale, UI_COL_BAD, badge, sub);
  }

  // 2. NFC Reader
  const char *uid = g_tag.uid_str[0] ? g_tag.uid_str
                  : (spoolman_queried_uid[0] ? spoolman_queried_uid : "—");
  snprintf(badge, sizeof(badge), "%s", nfcChipName());
  snprintf(sub, sizeof(sub), "%s  ·  Last UID: %s", nfc_ok ? "Ready" : "Offline", uid);
  setRow(s_row_nfc, nfc_ok ? UI_COL_GOOD : UI_COL_BAD, badge, sub);

  // 3. WiFi
  if (wifi_ok && WiFi.status() == WL_CONNECTED) {
    const int rssi = WiFi.RSSI();
    const uint32_t wcol = (rssi >= -68) ? UI_COL_GOOD : (rssi >= -80 ? UI_COL_WARN : UI_COL_BAD);
    snprintf(badge, sizeof(badge), "%d dBm", rssi);
    snprintf(sub, sizeof(sub), "%s  ·  %s",
             WiFi.SSID().c_str(), wifiManagerLocalIP().toString().c_str());
    setRow(s_row_wifi, wcol, badge, sub);
  } else {
    setRow(s_row_wifi, UI_COL_BAD, "Offline",
           cfg_wifi_ssid[0] ? cfg_wifi_ssid : "Not configured");
  }

  // 4. Backend
  if (!backendIsConfigured()) {
    setRow(s_row_backend, UI_COL_INK_SOFT, "Unset", "No backend server configured");
  } else {
    const char *host = backendHost();
    snprintf(badge, sizeof(badge), "%s", sm_reachable ? "Online" : "Offline");
    snprintf(sub, sizeof(sub), "%s  ·  %s", backendName(), (host && host[0]) ? host : "—");
    setRow(s_row_backend, sm_reachable ? UI_COL_GOOD : UI_COL_BAD, badge, sub);
  }

  if (s_limit) {
    const bool limited = backendRequestLimitReached();
    char line[128];
    snprintf(line, sizeof(line), "%s: %s", T(STR_REQ_LIMIT),
             T(limited ? STR_REQ_LIMIT_REACHED : STR_REQ_LIMIT_OK));
    if (strcmp(lv_label_get_text(s_limit), line) != 0) lv_label_set_text(s_limit, line);
    lv_obj_set_style_text_color(s_limit, lv_color_hex(limited ? UI_COL_WARN : UI_COL_INK_SOFT), 0);
  }

  // 5. Memory
  const uint32_t free_heap = ESP.getFreeHeap() / 1024U;
  const uint32_t min_heap  = ESP.getMinFreeHeap() / 1024U;
  const uint32_t free_ps   = ESP.getFreePsram();
  snprintf(badge, sizeof(badge), "%u KB", (unsigned)free_heap);
  if (free_ps > 0) {
    snprintf(sub, sizeof(sub), "Free Heap %u KB (min %u)  ·  PSRAM %.1f MB",
             (unsigned)free_heap, (unsigned)min_heap, (double)free_ps / (1024.0 * 1024.0));
  } else {
    snprintf(sub, sizeof(sub), "Free Heap %u KB (min %u KB)",
             (unsigned)free_heap, (unsigned)min_heap);
  }
  setRow(s_row_mem, (free_heap >= 40) ? UI_COL_ACCENT : UI_COL_WARN, badge, sub);

  // 6. System
  const uint32_t sec = millis() / 1000U;
  const uint32_t d = sec / 86400U;
  const uint32_t h = (sec % 86400U) / 3600U;
  const uint32_t m = (sec % 3600U) / 60U;
  const uint32_t s = sec % 60U;
  if (d > 0) snprintf(badge, sizeof(badge), "%ud %uh", (unsigned)d, (unsigned)h);
  else if (h > 0) snprintf(badge, sizeof(badge), "%uh %um", (unsigned)h, (unsigned)m);
  else snprintf(badge, sizeof(badge), "%um %us", (unsigned)m, (unsigned)s);
  snprintf(sub, sizeof(sub), "%s  ·  %u MHz  ·  Reset: %s",
           FW_VERSION, (unsigned)ESP.getCpuFreqMHz(), resetReasonShort(esp_reset_reason()));
  setRow(s_row_sys, UI_COL_INK_SOFT, badge, sub);
struct RequestText { String text; };
  // Backend request counters, local data only.
  if (s_requests && (s_requests_at == 0 || millis() - s_requests_at >= 3000U)) {
    s_requests_at = millis() ? millis() : 1;
    RequestText rt;
    backendRequestStatsVisit([](const BackendRequestStat &r, void *ctx) {
      String &t = static_cast<RequestText *>(ctx)->text;
      if (t.length()) t += '\n';
      t += r.endpoint;
      t += "   ";
      t += String(r.count);
      t += "   ";
      t += r.last < 0 ? String("Error ") + r.last : r.last == 0 ? String("...") : String("HTTP ") + r.last;
    }, &rt);
    if (!rt.text.length()) rt.text = "—";
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < rt.text.length(); ++i) hash = (hash ^ (uint8_t)rt.text[i]) * 16777619U;
    if (hash != s_requests_hash) {
      s_requests_hash = hash;
      lv_label_set_text(s_requests, rt.text.c_str());
    }
  }
}

void diagTimerCb(lv_timer_t *) {
  if (!s_scr || lv_obj_has_flag(s_scr, LV_OBJ_FLAG_HIDDEN)) return;
  refreshDiagnostics();
}

}  // namespace

void closeDiagnosticsScreen() {
  if (s_timer) {
    lv_timer_del(s_timer);
    s_timer = nullptr;
  }
  releaseScreen(&s_scr);
  s_limit = nullptr;
  s_row_scale = s_row_nfc = s_row_wifi = s_row_backend = s_row_mem = s_row_sys = {};
}

void showDiagnosticsScreen() {
  logSD("UI: System -> Diagnostics");
  hideAllOverlays();
  closeDiagnosticsScreen();

  s_scr = buildOverlayScreen();
  buildSubHeader(s_scr, T(STR_DIAG_TITLE), [](lv_event_t *) {
    logSD("BTN: Diagnostics -> System");
    closeDiagnosticsScreen();
    if (!scr_system) buildSystemScreen();
    lv_obj_clear_flag(scr_system, LV_OBJ_FLAG_HIDDEN);
  });

  // Live indicator pill next to close button
  lv_obj_t *pill = lv_obj_create(s_scr);
  lv_obj_set_size(pill, 66, 26);
  lv_obj_set_pos(pill, 354, 11);
  lv_obj_set_style_bg_color(pill, lv_color_hex(UI_COL_SURFACE), 0);
  lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(pill, lv_color_hex(UI_COL_LINE), 0);
  lv_obj_set_style_border_width(pill, 1, 0);
  lv_obj_set_style_radius(pill, 13, 0);
  lv_obj_set_style_pad_all(pill, 0, 0);
  lv_obj_clear_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

  lv_obj_t *pdot = lv_obj_create(pill);
  lv_obj_remove_style_all(pdot);
  lv_obj_set_size(pdot, 8, 8);
  lv_obj_align(pdot, LV_ALIGN_LEFT_MID, 10, 0);
  lv_obj_set_style_bg_color(pdot, lv_color_hex(UI_COL_GOOD), 0);
  lv_obj_set_style_bg_opa(pdot, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(pdot, LV_RADIUS_CIRCLE, 0);

  lv_obj_t *plbl = lv_label_create(pill);
  lv_label_set_text(plbl, "Live");
  lv_obj_set_style_text_font(plbl, &lv_font_montserrat_ext_12, 0);
  lv_obj_set_style_text_color(plbl, lv_color_hex(UI_COL_INK), 0);
  lv_obj_align(plbl, LV_ALIGN_LEFT_MID, 24, 0);

  lv_obj_t *list = lv_obj_create(s_scr);
  lv_obj_set_size(list, 480, 266);
  lv_obj_set_pos(list, 0, 54);
  lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(list, 0, 0);
  lv_obj_set_style_pad_left(list, 12, 0);
  lv_obj_set_style_pad_right(list, 12, 0);
  lv_obj_set_style_pad_top(list, 0, 0);
  lv_obj_set_style_pad_bottom(list, 6, 0);
  lv_obj_set_style_pad_row(list, 4, 0);
  lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
  lv_obj_clear_flag(list, LV_OBJ_FLAG_SCROLL_ELASTIC);

  s_row_scale   = makeDiagRow(list, "Scale");
  s_row_nfc     = makeDiagRow(list, "NFC Reader");
  s_row_wifi    = makeDiagRow(list, "WiFi");
  s_row_backend = makeDiagRow(list, "Backend");
  {
    // One more line inside the existing Backend row.
    lv_obj_t *card = lv_obj_get_parent(s_row_backend.sub);
    lv_obj_set_height(card, 57);
    s_limit = lv_label_create(card);
    lv_obj_set_style_text_font(s_limit, &lv_font_montserrat_ext_12, 0);
    lv_obj_set_style_text_color(s_limit, lv_color_hex(UI_COL_INK_SOFT), 0);
    lv_obj_set_width(s_limit, 418);
    lv_label_set_long_mode(s_limit, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(s_limit, 26, 38);
    lv_label_set_text(s_limit, "");
  }
  s_row_mem     = makeDiagRow(list, "Memory");
  s_row_sys     = makeDiagRow(list, "System");

  lv_obj_t *req_title = lv_label_create(list);
  lv_label_set_text(req_title, g_lang == LANG_DE ? "Backend-Anfragen (letzte 10 Min.)\nEndpunkt   Anzahl   Letztes Ergebnis" :
                    g_lang == LANG_FR ? "Requêtes backend (10 dernières min)\nEndpoint   Nombre   Dernier résultat" :
                                        "Backend requests (last 10 min)\nEndpoint   Count   Last result");
  lv_obj_set_width(req_title, 456);
  lv_obj_set_style_text_font(req_title, &lv_font_montserrat_ext_14, 0);
  lv_obj_set_style_text_color(req_title, lv_color_hex(UI_COL_INK), 0);
  s_requests = lv_label_create(list);
  lv_obj_set_width(s_requests, 456);
  lv_label_set_long_mode(s_requests, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(s_requests, &lv_font_montserrat_ext_12, 0);
  lv_obj_set_style_text_color(s_requests, lv_color_hex(UI_COL_INK_SOFT), 0);
  lv_label_set_text(s_requests, "");
  s_requests_at = 0;
  s_requests_hash = 0;

  refreshDiagnostics();
  s_timer = lv_timer_create(diagTimerCb, 1000, nullptr);
  // buildOverlayScreen() hands the screen back hidden. Without this the new
  // screen stayed invisible, hideAllOverlays() had already hidden System, and
  // the tap on "Diagnostics" dropped straight back to the main screen.
  lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_HIDDEN);
}
