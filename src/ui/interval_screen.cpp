#include "interval_screen.h"

#include <Arduino.h>
#include <stdio.h>
#include <stdlib.h>

#include "app/app_state.h"
#include "hardware/sd_logger.h"
#include "lang.h"
#include "services/backend_intervals.h"
#include "ui_common.h"
#include "num_pad.h"
#include "theme.h"

namespace {

lv_obj_t* s_scr = nullptr;
lv_obj_t* s_rows[BG_INTERVAL_COUNT] = {};
lv_obj_t* s_from = nullptr;   // options screen underneath
BackendInterval s_edit = BG_HEALTH;
bool s_rebuild_pending = false;
bool s_close_pending = false;

const StringID NAMES[BG_INTERVAL_COUNT] = { STR_BG_HEALTH, STR_BG_HEARTBEAT, STR_BG_AMS };

void formatValue(BackendInterval w, char* out, size_t n) {
  const uint16_t set = backendIntervalSeconds(w);
  if (w == BG_AMS) {
    // Effective value: the presence check slows down while no AMS is found.
    const uint32_t eff = backendAmsEffectiveMs() / 1000U;
    if (eff != set) {
      snprintf(out, n, T(STR_BG_EFFECTIVE_FMT), (unsigned)set, (unsigned)eff);
      return;
    }
  }
  snprintf(out, n, T(STR_BG_SECONDS_FMT), (unsigned)set);
}

void refreshRows() {
  for (uint8_t i = 0; i < BG_INTERVAL_COUNT; ++i) {
    if (!s_rows[i]) continue;
    char v[64];
    formatValue((BackendInterval)i, v, sizeof(v));
    lv_obj_t* sub = lv_obj_get_child(s_rows[i], 2);
    if (sub) lv_label_set_text(sub, v);
  }
}

void closeScreen() {
  releaseScreen(&s_scr);
  for (auto& r : s_rows) r = nullptr;
  if (s_from) lv_obj_clear_flag(s_from, LV_OBJ_FLAG_HIDDEN);
  s_from = nullptr;
}

bool onDone(const char* text) {
  const long v = atol(text ? text : "");
  if (v < (long)backendIntervalMin(s_edit) || v > (long)backendIntervalMax(s_edit)) {
    char hint[64];
    snprintf(hint, sizeof(hint), T(STR_BG_RANGE_FMT), (unsigned)backendIntervalMin(s_edit),
             (unsigned)backendIntervalMax(s_edit));
    numPadSetHint(hint, true);
    return false;
  }
  backendIntervalSet(s_edit, (uint32_t)v);
  logSDf("Settings: %s interval %ld s", backendIntervalKey(s_edit), v);
  refreshRows();
  return true;
}

void openPad(BackendInterval w) {
  s_edit = w;
  char initial[8];
  snprintf(initial, sizeof(initial), "%u", (unsigned)backendIntervalSeconds(w));
  static char hint[96];
  snprintf(hint, sizeof(hint), T(STR_BG_RANGE_FMT), (unsigned)backendIntervalMin(w),
           (unsigned)backendIntervalMax(w));
  NumPadSpec spec = {};
  spec.title = T(NAMES[w]);
  spec.hint = hint;
  spec.unit = "s";
  spec.primary = T(STR_BTN_SAVE);
  spec.initial = initial;
  spec.max_chars = 4;
  spec.help_title = -1;
  spec.on_done = onDone;
  spec.popup = true;
  showNumPad(spec);
}

void build() {
  releaseScreen(&s_scr);
  s_scr = buildOverlayScreen();
  buildSubHeader(s_scr, T(STR_BG_TITLE), [](lv_event_t*) {
    logSD("BTN: Intervals -> Back");
    s_close_pending = true;
  });
  lv_obj_t* list = buildOptionList(s_scr);
  for (uint8_t i = 0; i < BG_INTERVAL_COUNT; ++i) {
    char v[64];
    formatValue((BackendInterval)i, v, sizeof(v));
    lv_obj_t* row = makeListBtn(list, LV_SYMBOL_REFRESH, T(NAMES[i]), v);
    s_rows[i] = row;
    lv_obj_add_event_cb(row, [](lv_event_t* e) {
      openPad((BackendInterval)(intptr_t)lv_event_get_user_data(e));
    }, LV_EVENT_CLICKED, (void*)(intptr_t)i);
  }
  // buildOverlayScreen() returns a hidden screen.
  lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_HIDDEN);
}

}  // namespace

void addIntervalRow(lv_obj_t* list) {
  if (!list) return;
  lv_obj_t* row = makeListBtn(list, LV_SYMBOL_REFRESH, T(STR_BG_TITLE), T(STR_BG_SUB));
  lv_obj_add_event_cb(row, [](lv_event_t* e) {
    logSD("BTN: Options -> Background intervals");
    lv_obj_t* from = lv_obj_get_parent(lv_obj_get_parent(lv_event_get_target(e)));
    (void)from;
    s_rebuild_pending = true;
  }, LV_EVENT_CLICKED, nullptr);
}

void intervalScreenTick() {
  if (s_close_pending) {
    s_close_pending = false;
    closeScreen();
  }
  if (s_rebuild_pending) {
    s_rebuild_pending = false;
    s_from = nullptr;
    if (scr_filaman_options && !lv_obj_has_flag(scr_filaman_options, LV_OBJ_FLAG_HIDDEN)) s_from = scr_filaman_options;
    else if (scr_spoolman_options && !lv_obj_has_flag(scr_spoolman_options, LV_OBJ_FLAG_HIDDEN)) s_from = scr_spoolman_options;
    else if (scr_bambuddy_options && !lv_obj_has_flag(scr_bambuddy_options, LV_OBJ_FLAG_HIDDEN)) s_from = scr_bambuddy_options;
    if (s_from) lv_obj_add_flag(s_from, LV_OBJ_FLAG_HIDDEN);
    build();
  }
  static uint32_t last = 0;
  if (s_scr && millis() - last > 2000U) { last = millis(); refreshRows(); }
}

void intervalScreenDismiss() {
  s_rebuild_pending = false;
  s_close_pending = false;
  releaseScreen(&s_scr);
  for (auto& r : s_rows) r = nullptr;
  s_from = nullptr;
}
