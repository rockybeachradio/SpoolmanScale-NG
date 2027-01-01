#include "weight_popup.h"

#include <Arduino.h>
#include <lvgl.h>
#include <cstdio>
#include <cstdint>
#include <math.h>

#include "app/app_state.h"
#include "app/deferred_actions.h"
#include "app/id_spool.h"
#include "hardware/sd_logger.h"
#include "services/auto_weight_state.h"
#include "services/backend.h"
#include "services/backend_api.h"
#include "confirm_popup.h"
#include "spool_options_popup.h"
#include "services/spoolman_actions.h"
#include "tare_entry.h"
#include "weight_button.h"
#include "lang.h"
#include "theme.h"
#include "ui_common.h"

// Redesign of 26.10.2026 (mock-ups on the canvas "Gewicht-Popup Redesign").
// The popup it replaces gave seven buttons nearly the same weight; sending
// the weight, which is what it is opened for almost every time, was 14 px
// taller than archiving. Now one large button sends, the two switches that
// change what it sends sit under it, and the rare things move to Options.
//
// One screen's coordinates, inside the box's content area (456 wide).
#define WP_BOX_W        460
#define WP_X             10
#define WP_INNER_W      436
#define WP_PRIMARY_Y     54
#define WP_PRIMARY_H     76
#define WP_PRIMARY_SUB_DY 20
#define WP_ROW_Y0       138
#define WP_ROW_H         46
#define WP_ROW_STEP      52
#define WP_SWITCH_ROWS_MAX 2  // keeps the popup one height
#define WP_BOTTOM_H      46
#define WP_BOX_EXTRA     12    // the margin under the last row, and the border
#define WP_ARCHIVE_W    120
#define WP_GAP            8
// What the close X in the top right corner takes from the header lines.
#define WP_X_CLEAR      (UI_TOUCH_MIN + UI_CLOSE_X_INSET + WP_GAP)
#define WP_HEAD_W       (WP_INNER_W + WP_X - WP_X_CLEAR)
// Four rows and Back under the X, within the screen's height: full spool,
// weigh, type, pick the empty spool.
#define WP_OPT_TITLE_Y   14
#define WP_OPT_ROW_Y0    52
#define WP_OPT_ROW_H     46
#define WP_OPT_ROW_STEP  50
#define WP_OPT_BACK_H    44
#define WP_OPT_ROWS_TARE 4
#define WP_OPT_BOX_EXTRA 10

static lv_obj_t *s_popup = nullptr;   // level 1
static lv_obj_t *s_opts  = nullptr;   // level 2, Options
// The empty spool lists stand over the Options (spool_options_popup.h).
static bool       s_list_open = false;
static SpoolChoice s_list_choice;

// What level 1 repaints in place when a switch changes. Rebuilding would
// delete the switch from inside its own callback.
struct WpView {
  lv_obj_t *line1, *change, *diff;
  lv_obj_t *primary, *main_lbl, *main_sub;
  lv_obj_t *bag_btn, *bag_lbl, *bag_sub;
  lv_obj_t *auto_row, *auto_state;
};
static WpView s_v = {};

// The reading when the popup opened. Every number on it and every write it
// makes comes from this one value, so what the user read is what lands.
static float s_gross_g = 0.0f;
// The bag weight when the popup opened. Each save button says which of the
// two results it writes.
static float s_bag_g = 0.0f;
// The spool those numbers were read for. Another spool loaded under an open
// popup would otherwise take this popup's weight (weightPopupTick()).
static int   s_spool_id = 0;

static float bagValueG() {
  const float g = s_gross_g - (float)sm_spool_weight - s_bag_g;
  return g < 0.0f ? 0.0f : g;
}

// Default weight without subtracting the bag, also used by Options.
static float newG() {
  const float g = s_gross_g - (float)sm_spool_weight;
  return g < 0.0f ? 0.0f : g;
}

// The same test the automatic weighing applies before it writes.
static bool risen() {
  return !sm_archived && newG() - sm_remaining > AUTO_WEIGHT_RISE_G;
}

void closeWeightPopups() {
  if (s_list_open) { s_list_open = false; closeSpoolOptions(); }
  releaseScreen(&s_popup);
  releaseScreen(&s_opts);
  s_v = {};
}

bool isWeightPopupOpen() {
  return s_popup != nullptr || s_opts != nullptr;
}

void weightPopupTick() {
  // The lists were closed by someone else (navigation, a card): the Options
  // under them were hidden and would stay so.
  if (s_list_open && !spoolOptionsOpen()) {
    s_list_open = false;
    closeWeightPopups();
    return;
  }
  if (!isWeightPopupOpen() || sm_id == s_spool_id) return;
  logSDf("UI: weight popup for spool %d closed unsent, spool %d is loaded now", s_spool_id, sm_id);
  closeWeightPopups();
}

// ---------------------------------------------------------------------------
//  Building blocks
// ---------------------------------------------------------------------------

static lv_obj_t* wpLabel(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t col) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_text(l, text);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
  return l;
}

static lv_obj_t* wpButton(lv_obj_t *box, int x, int y, int w, int h) {
  lv_obj_t *b = lv_btn_create(box);
  lv_obj_set_size(b, w, h);
  lv_obj_set_pos(b, x, y);
  lv_obj_set_style_bg_color(b, lv_color_hex(UI_COL_ROW), 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(UI_COL_ROW_PRESS_FILL), LV_STATE_PRESSED);
  lv_obj_set_style_border_width(b, 1, 0);
  lv_obj_set_style_border_color(b, lv_color_hex(UI_COL_ROW_PRESSED), 0);
  lv_obj_set_style_radius(b, UI_RADIUS_BTN, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 0, 0);
  return b;
}

// A switch in the look of the settings lists: the whole row is the button,
// ON or OFF on its right, the border in the accent while it is on. No
// slider: one would invite a tap on itself while the row is what answers.
struct WpSwitch { lv_obj_t *row, *sub, *state; };

static WpSwitch wpSwitchRow(lv_obj_t *box, int y, const char *icon, int title_id) {
  WpSwitch s;
  s.row = wpButton(box, WP_X, y, WP_INNER_W, WP_ROW_H);
  lv_obj_align(wpLabel(s.row, icon, UI_FONT_BODY, UI_COL_ACCENT), LV_ALIGN_LEFT_MID, 14, 0);
  lv_obj_align(wpLabel(s.row, T(title_id), UI_FONT_BODY, UI_COL_INK), LV_ALIGN_LEFT_MID, 44, -9);
  s.sub = wpLabel(s.row, "", UI_FONT_CAPTION, UI_COL_CAPTION);
  lv_obj_align(s.sub, LV_ALIGN_LEFT_MID, 44, 11);
  s.state = wpLabel(s.row, "", UI_FONT_SMALL, UI_COL_CAPTION);
  lv_obj_align(s.state, LV_ALIGN_RIGHT_MID, -14, 0);
  return s;
}

// line: 0 for the usual border, or a colour that overrides it.
static void wpPaintSwitch(lv_obj_t *row, lv_obj_t *state, bool on, uint32_t line) {
  lv_label_set_text(state, T(on ? STR_ON : STR_OFF));
  lv_obj_set_style_text_color(state, lv_color_hex(on ? UI_COL_ACCENT : UI_COL_CAPTION), 0);
  if (!line) line = on ? UI_COL_ACCENT : UI_COL_ROW_PRESSED;
  lv_obj_set_style_border_color(row, lv_color_hex(line), 0);
}

// ---------------------------------------------------------------------------
//  Level 1: painting
// ---------------------------------------------------------------------------

static void wpPaintHeader(float g, bool rise) {
  char buf[96];
  if (rise) {
    snprintf(buf, sizeof(buf), T(STR_WP_RISE_LINE), backendName());
  } else {
    const char *tail = sm_archived ? T(STR_ARCHIVED) : sm_vendor_g;
    snprintf(buf, sizeof(buf), tail[0] ? "#%d  %s - %s" : "#%d  %s", sm_id, sm_filament_name, tail);
  }
  lv_label_set_text(s_v.line1, buf);
  lv_obj_set_style_text_color(s_v.line1, lv_color_hex(rise ? UI_COL_WARN
                              : sm_archived ? UI_COL_ARCHIVE_TEXT : UI_COL_INK_SOFT), 0);

  snprintf(buf, sizeof(buf), "%s  %.0f g   " LV_SYMBOL_RIGHT "   %.0f g",
           backendName(), sm_remaining, g);
  lv_label_set_text(s_v.change, buf);
  snprintf(buf, sizeof(buf), "%+.0f g", g - sm_remaining);
  lv_label_set_text(s_v.diff, sm_archived ? "" : buf);
  lv_obj_set_style_text_color(s_v.diff, lv_color_hex(rise ? UI_COL_WARN : UI_COL_INK_SOFT), 0);

  // Keep the backend change clear of the delta on the right.
  lv_obj_update_layout(s_v.diff);
  int w = WP_HEAD_W;
  if (!sm_archived) w -= lv_obj_get_width(s_v.diff) + WP_GAP;
  lv_obj_set_width(s_v.change, w > 0 ? w : 1);
}

static void wpPaintChoice(lv_obj_t *btn, lv_obj_t *title, lv_obj_t *value, bool in_bag) {
  const bool disabled = in_bag && s_bag_g <= 0.0f;
  const float g = in_bag ? bagValueG() : newG();
  const bool rise = !disabled && !sm_archived && g - sm_remaining > AUTO_WEIGHT_RISE_G;
  char t[64], v[64];
  uint32_t bg = UI_COL_OK_BG, line = UI_COL_OK_BG_PRESSED, ink = UI_COL_OK_TEXT;

  if (in_bag) snprintf(t, sizeof(t), "%s", T(STR_WP_BAG_ROW));
  else        snprintf(t, sizeof(t), "%s", T(STR_WP_SAVE_NO_BAG));

  if (disabled) {
    snprintf(v, sizeof(v), "%s", T(STR_WP_NO_BAG_SET));
    bg = UI_COL_SURFACE; line = UI_COL_LINE; ink = UI_COL_CAPTION;
    lv_obj_add_state(btn, LV_STATE_DISABLED);
  } else {
    lv_obj_clear_state(btn, LV_STATE_DISABLED);
    if (sm_archived) {
      snprintf(v, sizeof(v), "%s: %.0f g", T(STR_WP_REACTIVATE), g);
      bg = UI_COL_GO_BG; line = UI_COL_ACCENT; ink = UI_COL_ACCENT;
    } else if (in_bag) {
      snprintf(v, sizeof(v), T(STR_WP_BAG_MINUS), g);
      if (rise) {
        bg = UI_COL_ROW; line = UI_COL_LINE; ink = UI_COL_INK_2;
      }
    } else {
      if (rise) {
        snprintf(v, sizeof(v), T(STR_WP_SEND_ANYWAY), g);
        bg = UI_COL_ROW; line = UI_COL_LINE; ink = UI_COL_INK_2;
      } else {
        snprintf(v, sizeof(v), "%.0f g", g);
      }
    }
  }
  lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
  lv_obj_set_style_border_color(btn, lv_color_hex(line), 0);
  lv_label_set_text(title, t);
  lv_label_set_text(value, v);
  lv_obj_set_style_text_color(title, lv_color_hex(ink), 0);
  lv_obj_set_style_text_color(value, lv_color_hex(ink), 0);

  const bool active = !disabled && !sm_archived;
  lv_obj_set_style_text_font(title, active || disabled ? UI_FONT_BODY : UI_FONT_SMALL, 0);
  lv_obj_set_style_text_font(value, active ? UI_FONT_TITLE : UI_FONT_SMALL, 0);
  // Use a smaller font only if a long translation or number would not fit.
  auto fit = [](lv_obj_t *l, const char *text) {
    const lv_font_t *fonts[] = {UI_FONT_TITLE, UI_FONT_BODY, UI_FONT_SMALL};
    const lv_font_t *cur = lv_obj_get_style_text_font(l, LV_PART_MAIN);
    int start = 0;
    while (start < 2 && fonts[start] != cur) start++;
    for (int i = start; i < 3; i++) {
      lv_point_t size;
      lv_txt_get_size(&size, text, fonts[i], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
      cur = fonts[i];
      if (size.x <= (WP_INNER_W - WP_GAP) / 2 - 12) break;
    }
    lv_obj_set_style_text_font(l, cur, 0);
  };
  fit(title, t);
  fit(value, v);
  lv_obj_set_height(title, lv_font_get_line_height(lv_obj_get_style_text_font(title, LV_PART_MAIN)));
  lv_obj_set_height(value, lv_font_get_line_height(lv_obj_get_style_text_font(value, LV_PART_MAIN)));
  lv_obj_set_style_text_opa(title, disabled ? LV_OPA_60 : LV_OPA_COVER, 0);
  lv_obj_set_style_text_opa(value, disabled ? LV_OPA_60 : LV_OPA_COVER, 0);
  lv_obj_align(title, LV_ALIGN_CENTER, 0, -14);
  lv_obj_align(value, LV_ALIGN_CENTER, 0, 13);
}

static void wpRefresh() {
  if (!s_popup) return;
  const float g = newG();
  const bool rise = risen();
  wpPaintHeader(g, rise);
  wpPaintChoice(s_v.primary, s_v.main_lbl, s_v.main_sub, false);
  wpPaintChoice(s_v.bag_btn, s_v.bag_lbl, s_v.bag_sub, true);
  if (s_v.auto_row) wpPaintSwitch(s_v.auto_row, s_v.auto_state, g_auto_weight, 0);
}

// ---------------------------------------------------------------------------
//  Level 1: building
// ---------------------------------------------------------------------------

static void wpPrimaryClicked(lv_event_t *e) {
  // A tap in the pass the spool changed in, before the tick took the popup down.
  if (sm_id != s_spool_id) { closeWeightPopups(); return; }
  const bool in_bag = lv_event_get_user_data(e) != nullptr;
  if (in_bag && s_bag_g <= 0.0f) return;
  const float g = in_bag ? bagValueG() : newG();
  if (sm_archived) {
    logSDf("UI: weight popup -> reactivate spool %d at %.0f g", sm_id, g);
    // Deferred like every other network call reached from a callback.
    reactivate_weight_g = g;
    reactivate_pending  = true;
  } else {
    logSDf("UI: weight popup -> send %.0f g for spool %d (bag %s)", g, sm_id, in_bag ? "on" : "off");
    confirmQueueWeight(g, s_gross_g - (in_bag ? s_bag_g : 0.0f));
    // Sent by hand: the automatic weighing must not send this spool again.
    // The button says what happened once the queued write has an answer
    // (confirm_popup.cpp, CJ_WEIGHT), not before.
    if (g_auto_weight) auto_weight_done = true;
  }
  closeWeightPopups();
}

static void wpBuildHeaderAndPrimary(lv_obj_t *box) {
  s_v.line1 = wpLabel(box, "", UI_FONT_BODY, UI_COL_INK_SOFT);
  labelDotLine(s_v.line1, WP_HEAD_W);
  lv_obj_set_pos(s_v.line1, WP_X, 4);
  s_v.change = wpLabel(box, "", UI_FONT_TITLE, UI_COL_INK_2);
  labelDotLine(s_v.change, WP_HEAD_W);
  lv_obj_set_pos(s_v.change, WP_X, 26);
  s_v.diff = wpLabel(box, "", UI_FONT_TITLE, UI_COL_INK_SOFT);
  lv_obj_align(s_v.diff, LV_ALIGN_TOP_RIGHT, -WP_X_CLEAR, 26);
  uiPopupCloseX(box, [](lv_event_t *e) { logSD("BTN: WeightPopup -> Close"); closeWeightPopups(); }, NULL);

  const int w = (WP_INNER_W - WP_GAP) / 2;
  s_v.primary = wpButton(box, WP_X, WP_PRIMARY_Y, w, WP_PRIMARY_H);
  lv_obj_set_style_radius(s_v.primary, UI_RADIUS_BOX, 0);
  s_v.main_lbl = wpLabel(s_v.primary, "", UI_FONT_BODY, UI_COL_OK_TEXT);
  s_v.main_sub = wpLabel(s_v.primary, "", UI_FONT_TITLE, UI_COL_OK_TEXT);
  lv_obj_add_event_cb(s_v.primary, wpPrimaryClicked, LV_EVENT_CLICKED, NULL);

  s_v.bag_btn = wpButton(box, WP_X + w + WP_GAP, WP_PRIMARY_Y, w, WP_PRIMARY_H);
  lv_obj_set_style_radius(s_v.bag_btn, UI_RADIUS_BOX, 0);
  s_v.bag_lbl = wpLabel(s_v.bag_btn, "", UI_FONT_BODY, UI_COL_OK_TEXT);
  s_v.bag_sub = wpLabel(s_v.bag_btn, "", UI_FONT_TITLE, UI_COL_OK_TEXT);
  lv_obj_add_event_cb(s_v.bag_btn, wpPrimaryClicked, LV_EVENT_CLICKED, (void *)(intptr_t)1);
  for (lv_obj_t *l : {s_v.main_lbl, s_v.main_sub, s_v.bag_lbl, s_v.bag_sub}) {
    labelDotLine(l, w - 12);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  }
}

static void wpBuildSwitches(lv_obj_t *box) {
  const int y = WP_ROW_Y0;
  // A spool shown by its id is never weighed on its own, so the switch
  // would have nothing to switch.
  if (!idSpoolActive()) {
    const WpSwitch s = wpSwitchRow(box, y, LV_SYMBOL_REFRESH, STR_WP_AUTO_ROW);
    s_v.auto_row = s.row; s_v.auto_state = s.state;
    lv_label_set_text(s.sub, T(STR_WP_AUTO_SUB));
    lv_obj_add_event_cb(s.row, [](lv_event_t *e) {
      autoWeightSwitch(!g_auto_weight);
      wpRefresh();
    }, LV_EVENT_CLICKED, NULL);
  }
}

static void wpShowOptions();

static void wpBuildBottom(lv_obj_t *box, int y) {
  const bool archive = !sm_archived;
  const int half_w = (WP_INNER_W - WP_GAP) / 2;
  int x = WP_X;
  if (archive) {
    // Quiet on purpose: rarely wanted, and the question behind it catches a
    // stray tap.
    lv_obj_t *b = wpButton(box, x, y, half_w, WP_BOTTOM_H);
    lv_obj_set_style_bg_color(b, lv_color_hex(UI_COL_SURFACE), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(UI_COL_ARCHIVE_BG_PRESSED), LV_STATE_PRESSED);
    // A 1 px outline in the faint tone read as no button at all on the panel.
    lv_obj_set_style_border_width(b, UI_ARCHIVE_BORDER_W, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(UI_COL_ARCHIVE_BG_PRESSED), 0);
    char buf[40];
    snprintf(buf, sizeof(buf), LV_SYMBOL_DIRECTORY "  %s", T(STR_WP_ARCHIVE));
    lv_obj_center(wpLabel(b, buf, UI_FONT_SMALL, UI_COL_ARCHIVE_TEXT));
    lv_obj_add_event_cb(b, [](lv_event_t *e) {
      closeWeightPopups();
      showConfirmPopup(T(STR_ARCHIVE_CONFIRM), 3);
    }, LV_EVENT_CLICKED, NULL);
    x += half_w + WP_GAP;
  }
  const int opt_w = archive ? (WP_INNER_W - half_w - WP_GAP) : WP_INNER_W;
  lv_obj_t *opt = wpButton(box, x, y, opt_w, WP_BOTTOM_H);
  char buf[40];
  snprintf(buf, sizeof(buf), LV_SYMBOL_SETTINGS "  %s", T(STR_WP_OPTIONS));
  lv_obj_center(wpLabel(opt, buf, UI_FONT_SMALL, UI_COL_INK_2));
  lv_obj_add_event_cb(opt, [](lv_event_t *e) { wpShowOptions(); }, LV_EVENT_CLICKED, NULL);
}

// fresh: a new look at the pad. Coming back from Options keeps the reading.
static void wpOpenLevel1(bool fresh) {
  if (fresh) {
    s_gross_g = scale_weight_g;
    s_bag_g = bag_weight_g > 0.0f ? bag_weight_g : 0.0f;
    s_spool_id = sm_id;
  }
  closeWeightPopups();
  // Room for both switch rows even when one is missing: the popup keeps its
  // height and the bottom row its place, and less of the screen behind it
  // shows through.
  const int bottom_y = WP_ROW_Y0 + WP_SWITCH_ROWS_MAX * WP_ROW_STEP;
  lv_obj_t *box = uiPopupBox(&s_popup, WP_BOX_W, bottom_y + WP_BOTTOM_H + WP_BOX_EXTRA);
  wpBuildHeaderAndPrimary(box);
  wpBuildSwitches(box);
  wpBuildBottom(box, bottom_y);
  wpRefresh();
}

void showWeightPopup() {
  logSDf("SHOW: WeightPopup (spool %d, %.0f g on the pad)", sm_id, scale_weight_g);
  wpOpenLevel1(true);
}

// ---------------------------------------------------------------------------
//  Level 2: Options
// ---------------------------------------------------------------------------

static lv_obj_t* wpOptionRow(lv_obj_t *box, int y, const char *icon, int title_id, const char *sub) {
  lv_obj_t *b = wpButton(box, WP_X, y, WP_INNER_W, WP_OPT_ROW_H);
  lv_obj_set_style_radius(b, UI_RADIUS_BOX, 0);
  lv_obj_align(wpLabel(b, icon, UI_FONT_HEADLINE, UI_COL_ACCENT), LV_ALIGN_LEFT_MID, 14, 0);
  lv_obj_align(wpLabel(b, T(title_id), UI_FONT_BODY, UI_COL_INK), LV_ALIGN_LEFT_MID, 50, -10);
  lv_obj_align(wpLabel(b, sub, UI_FONT_CAPTION, UI_COL_CAPTION), LV_ALIGN_LEFT_MID, 50, 12);
  lv_obj_align(wpLabel(b, LV_SYMBOL_RIGHT, UI_FONT_BODY, uiChevronColor(UI_COL_INK_FAINT)), LV_ALIGN_RIGHT_MID, -14, 0);
  return b;
}

// Where the spool's empty spool weight comes from, for Automatic.
static int wpTareFrom() {
  if (sm_tare_source == TARE_FILAMENT) return STR_SPICK_FROM_FILAMENT;
  if (sm_tare_source == TARE_VENDOR)   return STR_SPICK_FROM_VENDOR;
  return STR_SPICK_FROM_SPOOL;
}

// The lists are done, from the loop: a pick goes to this spool only, never to
// its filament or maker, so no scope is asked; then the weight popup again,
// with the new net weight.
static void wpSpoolListClosed(bool) {
  s_list_open = false;
  if (spoolChoiceActive(s_list_choice) && sm_id != s_spool_id) {
    logSDf("UI: empty spool pick for spool %d dropped, spool %d is loaded now", s_spool_id, sm_id);
  } else if (spoolChoiceActive(s_list_choice)) {
    logSDf("UI: weight options -> empty spool %u g picked for spool %d",
           (unsigned)s_list_choice.weight_g, sm_id);
    patchSpoolWeight((float)s_list_choice.weight_g);
  }
  closeWeightPopups();
  wpOpenLevel1(false);
}

// The close X on a list: the weight popup goes too, nothing was picked.
static void wpSpoolListDismissed() {
  s_list_open = false;
  logSD("UI: weight options -> empty spool lists closed by X");
  closeWeightPopups();
}

static void wpOpenSpoolList() {
  if (s_list_open) return;
  spoolChoiceClear(&s_list_choice);
  SpoolOptionsSpec spec = {};
  spec.card        = s_opts;
  spec.choice      = &s_list_choice;
  spec.auto_tare_g = sm_tare_source == TARE_NONE ? 0 : (int)lroundf(sm_spool_weight);
  spec.auto_from   = wpTareFrom();
  spec.maker       = sm_vendor_g;
  spec.on_close    = wpSpoolListClosed;
  spec.on_dismiss  = wpSpoolListDismissed;
  s_list_open = true;
  showSpoolPickList(spec);
}

static void wpBuildOptionRows(lv_obj_t *box, bool tare) {
  char sub[64];
  snprintf(sub, sizeof(sub), T(STR_WP_FULL_SUB), confirmNewSpoolShownG(newG()));
  lv_obj_t *full = wpOptionRow(box, WP_OPT_ROW_Y0, LV_SYMBOL_PLUS, STR_WP_FULL, sub);
  lv_obj_add_event_cb(full, [](lv_event_t *e) {
    const float g = newG();
    logSDf("UI: weight options -> full spool, %.0f g", g);
    closeWeightPopups();
    confirmNewSpool(g);
  }, LV_EVENT_CLICKED, NULL);
  // Not offered where no scope can take an empty spool weight: BamBuddy
  // behind Spoolman.
  if (!tare) return;

  snprintf(sub, sizeof(sub), T(STR_WP_WEIGH_EMPTY_SUB), scale_weight_g);
  lv_obj_t *weigh = wpOptionRow(box, WP_OPT_ROW_Y0 + WP_OPT_ROW_STEP, LV_SYMBOL_DOWNLOAD,
                                STR_WP_WEIGH_EMPTY, sub);
  lv_obj_add_event_cb(weigh, [](lv_event_t *e) {
    // The reading at the moment of the press.
    const float g = scale_weight_g;
    closeWeightPopups();
    showSpoolWeightScope(g, true);
  }, LV_EVENT_CLICKED, NULL);

  lv_obj_t *type = wpOptionRow(box, WP_OPT_ROW_Y0 + 2 * WP_OPT_ROW_STEP, LV_SYMBOL_KEYBOARD,
                               STR_WP_TYPE_EMPTY, T(STR_WP_TYPE_EMPTY_SUB));
  lv_obj_add_event_cb(type, [](lv_event_t *e) {
    closeWeightPopups();
    showTareEntryPad();
  }, LV_EVENT_CLICKED, NULL);

  lv_obj_t *pick = wpOptionRow(box, WP_OPT_ROW_Y0 + 3 * WP_OPT_ROW_STEP, LV_SYMBOL_LIST,
                               STR_WP_PICK_EMPTY, T(STR_WP_PICK_EMPTY_SUB));
  lv_obj_add_event_cb(pick, [](lv_event_t *e) { wpOpenSpoolList(); }, LV_EVENT_CLICKED, NULL);
}

static void wpShowOptions() {
  logSD("SHOW: WeightOptions");
  const bool tare = backendCanTareSpool() || backendCanTareFilamentOrVendor();
  const int back_y = WP_OPT_ROW_Y0 + (tare ? WP_OPT_ROWS_TARE : 1) * WP_OPT_ROW_STEP;
  releaseScreen(&s_popup);
  lv_obj_t *box = uiPopupBox(&s_opts, WP_BOX_W, back_y + WP_OPT_BACK_H + WP_OPT_BOX_EXTRA);

  lv_obj_set_pos(wpLabel(box, T(STR_WP_OPTIONS), UI_FONT_TITLE, UI_COL_INK), WP_X + 4, WP_OPT_TITLE_Y);
  char buf[48];
  snprintf(buf, sizeof(buf), "#%d  %s", sm_id, sm_filament_name);
  lv_obj_t *who = wpLabel(box, buf, UI_FONT_SMALL, UI_COL_INK_SOFT);
  lv_obj_align(who, LV_ALIGN_TOP_RIGHT, -WP_X_CLEAR, WP_OPT_TITLE_Y + 2);
  uiPopupCloseX(box, [](lv_event_t *e) { logSD("BTN: WeightOptions -> Close"); closeWeightPopups(); }, NULL);

  wpBuildOptionRows(box, tare);

  lv_obj_t *back = wpButton(box, WP_X, back_y, WP_INNER_W, WP_OPT_BACK_H);
  lv_obj_center(wpLabel(back, T(STR_BACK), UI_FONT_SMALL, UI_COL_INK_2));
  styleLeaveButton(back, LV_SYMBOL_LEFT);
  lv_obj_add_event_cb(back, [](lv_event_t *e) { wpOpenLevel1(false); }, LV_EVENT_CLICKED, NULL);
}
