// The settings page's section Spools & scale: the rows of the settings table's
// section SEC_SCALE (services/settings_registry.cpp) in the table's order, so
// the browser shows what the device's screen of that name shows, where it
// shows it. A switch writes through /api/settings like the backend options; a
// row with a screen of its own on the device gets what the browser can offer
// instead - the tag settings folded out, the bag as a number, the last used
// mode as a choice - or says that it is set at the scale. A row the device
// alone shows (SIDES_DEVICE: drying, which has a tab of its own) is left out.
#include "web/pages/page_config_scale.h"

#include <Arduino.h>
#include <WebServer.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "app/app_state.h"
#include "app/deferred_actions.h"
#include <ArduinoJson.h>
#include "app/spool_hold.h"
#include "app_config.h"
#include "hardware/scale.h"
#include "hardware/scale_state.h"
#include "services/cal_factor_rules.h"
#include "hardware/sd_logger.h"
#include "services/backend.h"
#include "services/prefs_store.h"
#include "services/settings_registry.h"
#include "services/tag_read_mode.h"
#include "services/user_options.h"
#include "web/pages/page_tags_opts.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() is a macro and ArduinoJson uses T as a template
// parameter, so lang.h has to come after anything that pulls it in.
#include "lang.h"

// ---- Row parts -----------------------------------------------------------

// Marks what belongs to one row, so the script can find it again after a save
// (scRows in configScaleScript): its id, and hidden while the row does not
// apply - a row the scale switch takes away comes back without a reload.
static void rowMark(String& h, const SettingDesc& s) {
  h += F(" data-row='");
  h += s.id;
  h += '\'';
  if (!settingVisible(s)) h += F(" hidden");
}

// The left half of a row - its name and the line under it - and the opening
// of the right half, where the control goes. `cls` adds .w, which lets a wide
// control take a line of its own on a phone. A summary is marked on its
// <details> (foldRow), which has to go with it. The line under the name is
// always there, hidden while empty, so a save can fill it.
static void rowStart(String& h, const char* tag, const char* cls, const SettingDesc& s, const char* sub) {
  h += '<'; h += tag; h += F(" class='orow");
  if (cls) { h += ' '; h += cls; }
  h += '\'';
  if (strcmp(tag, "summary") != 0) rowMark(h, s);
  h += F("><div class='ol'><span class='on'>");
  h += htmlEsc(T((StringID)s.str_name));
  h += F("</span><span class='os'");
  if (!sub || !sub[0]) h += F(" hidden");
  h += '>';
  if (sub) h += htmlEsc(sub);
  h += F("</span></div><div class='ov'>");
}

static void rowEnd(String& h, const char* tag) { h += F("</div></"); h += tag; h += '>'; }

// The device's help circle as a button; the text folds open under the row
// (helpText), the way the backend options do it.
static void helpButton(String& h, const SettingDesc& s) {
  if (!s.str_info) return;
  h += F("<button class='quiet oq' type='button' data-oi='oi-");
  h += s.id;
  h += F("'>?</button>");
}

static void helpText(String& h, const SettingDesc& s) {
  if (!s.str_info) return;
  h += F("<p class='oi' id='oi-");
  h += s.id;
  h += '\'';
  rowMark(h, s);
  h += '>';
  h += htmlEsc(T((StringID)s.str_info));
  h += F("</p>");
}

static void switchInput(String& h, const char* attr, bool on) {
  h += F("<label class='switch'><input type='checkbox' ");
  h += attr;
  if (on) h += F(" checked");
  h += F("><i></i></label>");
}

// ---- Rows ----------------------------------------------------------------

// A plain switch of the table, written through /api/settings. Row and help
// text sit side by side in the card, unwrapped, so .orow:last-child finds
// only the card's true last row and every other row keeps its rule.
static void boolRow(String& h, const SettingDesc& s, const char* sub) {
  rowStart(h, "div", nullptr, s, sub);
  helpButton(h, s);
  switchInput(h, (String("data-set='") + s.id + "'").c_str(), settingGet(s) != 0);
  rowEnd(h, "div");
  helpText(h, s);
}

// The scale switch keeps its own route and the restart button beside it: the
// home screen reads it once while it is built, so it takes a restart to show.
// Marked wide (.w): beside the switch and the button the long hint would
// shrink to a few words a line on a phone.
static void scaleFittedRow(String& h, const SettingDesc& s, const char* sub) {
  rowStart(h, "div", "w", s, sub);
  helpButton(h, s);
  switchInput(h, "id='sf'", g_scale_fitted);
  h += F("<button class='quiet' id='sf-rb' type='button' data-ic='pw'>");
  h += T(STR_W_RESTART);
  h += F("</button>");
  rowEnd(h, "div");
  // The answer line of the switch's own script (bindSwitch in page_config.cpp).
  h += F("<span class='msg' id='sf-s'></span>");
  helpText(h, s);
}

// One foreign tag family: automatic, on or off (services/tag_read_rules.h),
// and whether a tag of it has opened on this scale, which is what moves
// automatic to the full path. Its route is /api/creality or /api/snapmaker
// (page_config.cpp).
static void tagReadMode(String& h, const char* id, TagReadFamily family, int label, int hint) {
  static const int OPTION_LABELS[] = {STR_W_TAGRD_AUTO, STR_W_TAGRD_ON, STR_W_TAGRD_OFF};
  const TagReadMode mode = tagReadModeOf(family);
  h += F("<div class='field'><label for='");
  h += id;
  h += F("'>");
  h += T(label);
  h += F("</label><select id='");
  h += id;
  h += F("'>");
  for (uint8_t m = TAG_READ_AUTO; m <= TAG_READ_OFF; m++) {
    h += F("<option value='");
    h += String((unsigned)m);
    h += m == mode ? F("' selected>") : F("'>");
    h += T(OPTION_LABELS[m]);
    h += F("</option>");
  }
  h += F("</select><span class='hint'>");
  h += T(hint);
  h += ' ';
  h += T(tagReadSeen(family) ? STR_W_TAGRD_SEEN : STR_W_TAGRD_UNSEEN);
  h += F("</span><span class='msg' id='");
  h += id;
  h += F("-s'></span></div>");
}

// A row whose screen on the device the browser shows folded in: the summary
// row stays the row, the settings open under it. Closed at first, like the
// device's row, which shows the summary and leads on.
static void foldRow(String& h, const SettingDesc& s, const char* sub) {
  h += F("<details class='fold'");
  rowMark(h, s);
  h += '>';
  rowStart(h, "summary", nullptr, s, sub);
  rowEnd(h, "summary");
  h += F("<div class='foldb'>");
  if (s.opens == OPEN_TAG_WRITE) {
    tagOptsBody(h);
  } else {
    // The device's names and order (tag_settings_screen.cpp): Creality first.
    tagReadMode(h, "cr", TAG_READ_CREALITY, STR_TR_ROW_CREALITY, STR_W_CREALITY_HINT);
    tagReadMode(h, "sn", TAG_READ_SNAPMAKER, STR_TR_ROW_SNAPMAKER, STR_W_SNAPMAKER_HINT);
  }
  h += F("</div></details>");
}

// Two sources for the last used date; the first is named after what keeps it
// in this backend, as on the device (last_used_screen.cpp).
static void lastUsedRow(String& h, const SettingDesc& s, const char* sub) {
  const int first = backendIsFilaMan()  ? STR_LASTUSED_OPT_FILAMAN
                  : backendIsBamBuddy() ? STR_LASTUSED_OPT_BAMBUDDY
                                        : STR_LASTUSED_OPT_OSM;
  rowStart(h, "div", "w", s, sub);
  h += F("<select id='lu'><option value='0'");
  if (last_used_mode == 0) h += F(" selected");
  h += '>';
  h += T(first);
  h += F("</option><option value='1'");
  if (last_used_mode == 1) h += F(" selected");
  h += '>';
  h += T(STR_LASTUSED_OPT_WEIGHED);
  h += F("</option></select>");
  rowEnd(h, "div");
}

static void bagRow(String& h, const SettingDesc& s, const char* sub) {
  rowStart(h, "div", "w", s, sub);
  h += F("<input id='bg' type='number' min='0' max='");
  h += String((int)BAG_MAX_G - 1);
  h += F("' step='1' style='width:84px' value='");
  h += String((int)lroundf(bag_weight_g));
  h += F("'><span class='hint'>g</span><button class='quiet' id='bg-b' type='button' data-ic='ok'>");
  h += T(STR_W_SAVE);
  h += F("</button>");
  rowEnd(h, "div");
}

// Calibrating needs a weight on the pad; its reset asks at the scale.
static void holdRow(String& h) {
  const uint16_t cur = spoolHoldSeconds();
  h += F("<div class='orow w' data-row='spool_hold'><div class='ol'><span class='on'>");
  h += htmlEsc(T(STR_SLIM_HOLD_TITLE));
  h += F("</span><span class='os'>");
  h += htmlEsc(T(STR_SLIM_HOLD_NOTE));
  h += F("</span></div><div class='ov' style='min-width:210px'><div class='range' style='flex:1'>"
         "<input id='sh-r' type='range' min='");
  h += String(SPOOL_HOLD_MIN_S);
  h += F("' max='");
  h += String(SPOOL_HOLD_MAX_S);
  h += F("' step='1' value='");
  h += String(cur);
  h += F("'><output id='sh-o' style='min-width:56px'>");
  if (cur == 0) h += htmlEsc(T(STR_SLIM_SECONDS_INSTANT));
  else          { h += String(cur); h += F(" s"); }
  h += F("</output></div></div></div>");
}

static void tareActionRow(String& h) {
  h += F("<div class='orow' data-row='cal_tare'");
  if (!g_scale_fitted) h += F(" hidden");
  h += F("><div class='ol'><span class='on'>");
  if (g_lang == LANG_DE)      h += F("Tara (0 g)");
  else if (g_lang == LANG_FR) h += F("Tare (0 g)");
  else                        h += F("Tare (0 g)");
  h += F("</span><span class='os'>");
  if (g_lang == LANG_DE)      h += F("Aktuelle Waage ohne Spule auf 0 g setzen");
  else if (g_lang == LANG_FR) h += F("Remettre la balance vide à 0 g");
  else                        h += F("Zero the empty scale to 0 g");
  h += F("</span></div><div class='ov'><button class='quiet' id='sc-tare-b' type='button'>");
  if (g_lang == LANG_DE)      h += F("Tarieren");
  else if (g_lang == LANG_FR) h += F("Tarer");
  else                        h += F("Tare");
  h += F("</button></div></div>");
}

static void calibrateRow(String& h, const SettingDesc& s, const char* sub) {
  h += F("<details class='orow-fold' id='cal-fold'");
  rowMark(h, s);
  h += '>';
  rowStart(h, "summary", nullptr, s, sub);
  rowEnd(h, "summary");
  h += F("<div class='cal-box'>"
         "<div class='cal-live'>"
         "<div><span class='cal-val'><b id='cal-wt'>---</b><small>g</small></span>"
         "<span class='cal-raw' id='cal-raw'>raw: ---</span></div>"
         "<span class='cal-stab' id='cal-stab' style='display:none'><i></i><span>");
  if (g_lang == LANG_DE)      h += F("Stabil");
  else                        h += F("Stable");
  h += F("</span></span></div>"
         "<div class='cal-steps'>"
         "<span class='cal-chip now' id='cal-c1'>1. ");
  h += htmlEsc(T(STR_CAL_STEP_EMPTY));
  h += F("</span><span class='cal-chip' id='cal-c2'>2. ");
  h += htmlEsc(T(STR_CAL_STEP_PLACE));
  h += F("</span><span class='cal-chip' id='cal-c3'>3. ");
  h += htmlEsc(T(STR_CAL_STEP_CHECK));
  h += F("</span></div>");

  // Step 1: Empty & Zero
  h += F("<div class='cal-step' id='cal-s1'><p class='hint' style='margin:0 0 10px'>");
  h += htmlEsc(T(STR_CAL_EMPTY_PAN));
  h += F("</p><div class='cal-actions'>"
         "<button id='cal-zero' type='button' disabled>");
  h += htmlEsc(T(STR_CAL_ZERO_BTN));
  h += F("</button><span class='cal-hint' id='cal-h1'>");
  if (g_lang == LANG_DE)      h += F("Warten bis Stabil");
  else if (g_lang == LANG_FR) h += F("Attendre Stable");
  else                        h += F("Wait until Stable");
  h += F("</span></div></div>");

  // Step 2: Reference weight & Calculate
  h += F("<div class='cal-step' id='cal-s2' hidden><p class='hint' style='margin:0 0 8px'>");
  h += htmlEsc(T(STR_CAL_PLACE_KNOWN));
  h += F(" (");
  h += htmlEsc(T(STR_CAL_ABOUT_1KG));
  h += F(")</p><div class='cal-actions'>"
         "<input id='cal-known' type='number' min='");
  h += String((int)CAL_KNOWN_MIN_G);
  h += F("' max='");
  h += String((int)CAL_KNOWN_MAX_G);
  h += F("' step='0.1' placeholder='1000' style='width:110px'>"
         "<span class='hint'>g</span>"
         "<button id='cal-calc' type='button' disabled>");
  if (g_lang == LANG_DE)      h += F("Kalibrierung speichern");
  else if (g_lang == LANG_FR) h += F("Enregistrer l'étalonnage");
  else                        h += F("Save calibration");
  h += F("</button><button class='quiet' id='cal-back' type='button'>");
  if (g_lang == LANG_DE)      h += F("Zurück");
  else if (g_lang == LANG_FR) h += F("Retour");
  else                        h += F("Back");
  h += F("</button><span class='cal-hint' id='cal-h2'>");
  if (g_lang == LANG_DE)      h += F("Warten bis Stabil");
  else if (g_lang == LANG_FR) h += F("Attendre Stable");
  else                        h += F("Wait until Stable");
  h += F("</span></div></div>");

  // Step 3: Verify
  h += F("<div class='cal-step' id='cal-s3' hidden>"
         "<p class='hint' id='cal-vinfo' style='margin:0 0 10px'></p>"
         "<div class='cal-actions'>"
         "<button id='cal-done' type='button'>");
  h += htmlEsc(T(STR_CAL_LOOKS_RIGHT));
  h += F("</button><button class='quiet' id='cal-again' type='button'>");
  h += htmlEsc(T(STR_CAL_AGAIN));
  h += F("</button></div></div>"
         "<span class='msg' id='cal-msg'></span></div></details>");
}

static void calResetRow(String& h, const SettingDesc& s, const char* sub) {
  rowStart(h, "div", nullptr, s, sub);
  h += F("<button class='danger' id='cal-rst-b' type='button'>");
  if (g_lang == LANG_DE)      h += F("Zurücksetzen");
  else if (g_lang == LANG_FR) h += F("Réinitialiser");
  else                        h += F("Reset");
  h += F("</button>");
  rowEnd(h, "div");
}

static void deviceRow(String& h, const SettingDesc& s, const char* sub) {
  rowStart(h, "div", nullptr, s, sub);
  h += F("<span class='od'>");
  h += T(STR_W_ON_DEVICE);
  h += F("</span>");
  rowEnd(h, "div");
}

// The line under a row's name: the device's subtitle, except on the two rows
// whose browser control needs a sentence of its own. `buf` holds the
// subtitle; a fixed sentence comes back as itself.
static const char* rowSub(const SettingDesc& s, char* buf, size_t n) {
  if (s.opens == OPEN_SCALE_FITTED) return T(STR_W_SCALE_FITTED_HINT);
  if (s.opens == OPEN_BAG)          return T(STR_BAG_DESC);
  settingSubtitle(s, buf, n);
  return buf;
}

static void scaleRow(String& h, const SettingDesc& s) {
  char buf[64];
  const char* sub = rowSub(s, buf, sizeof(buf));
  switch (s.opens) {
    case OPEN_SCALE_FITTED: scaleFittedRow(h, s, sub); return;
    case OPEN_TAG_WRITE:
    case OPEN_TAG_READ:     foldRow(h, s, sub); return;
    case OPEN_LAST_USED:    lastUsedRow(h, s, sub); return;
    case OPEN_BAG:          bagRow(h, s, sub); return;
    case OPEN_CALIBRATE:    calibrateRow(h, s, sub); return;
    case OPEN_CAL_RESET:    calResetRow(h, s, sub); return;
    default: break;
  }
  if (s.kind == SET_BOOL) boolRow(h, s, sub);
  else                    deviceRow(h, s, sub);
}

// Whether a row of the table belongs in this card at all. One that does not
// apply right now is still built, hidden (rowMark), so it can come back.
static bool inCard(const SettingDesc& s) {
  return s.section == SEC_SCALE && s.sides != SIDES_DEVICE;
}

void configScaleCard(String& h) {
  h += F("<style>"
         ".cal-box{padding:12px 14px 14px;background:var(--surface-2);border:1px solid var(--line-soft);"
         "border-radius:10px;margin:6px 0 12px}"
         ".cal-live{display:flex;align-items:center;justify-content:space-between;gap:12px;flex-wrap:wrap;"
         "padding:10px 12px;background:var(--surface);border:1px solid var(--line);border-radius:10px;margin-bottom:10px}"
         ".cal-val{font-size:26px;font-weight:700;color:var(--ink);font-family:var(--mono)}"
         ".cal-val small{font-size:14px;font-weight:500;color:var(--ink-soft);margin-left:4px}"
         ".cal-raw{display:block;font-size:12px;color:var(--ink-soft);font-family:var(--mono);margin-top:2px}"
         ".cal-stab{display:inline-flex;align-items:center;gap:6px;padding:3px 10px;border-radius:999px;"
         "font-size:12px;font-weight:600;color:var(--good);background:var(--ok-bg);border:1px solid var(--accent-line)}"
         ".cal-stab i{width:7px;height:7px;border-radius:50%;display:inline-block;background:var(--good)}"
         ".cal-steps{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:10px}"
         ".cal-chip{font-size:12px;padding:3px 9px;border-radius:999px;border:1px solid var(--line);"
         "color:var(--ink-soft);background:var(--surface)}"
         ".cal-chip.now{color:var(--ink);border-color:var(--accent);background:var(--accent-dim);font-weight:600}"
         ".cal-chip.done{color:var(--good);border-color:var(--accent-line);background:var(--ok-bg)}"
         ".cal-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}"
         ".cal-hint{font-size:12px;color:var(--ink-soft)}"
         "</style>");
  h += F("<div class='card wide'>");
  for (size_t i = 0; i < SETTINGS_COUNT; i++) {
    if (!inCard(SETTINGS[i])) continue;
    if (strcmp(SETTINGS[i].id, "cal_factor") == 0) tareActionRow(h);
    scaleRow(h, SETTINGS[i]);
    if (strcmp(SETTINGS[i].id, "auto_loc_popup") == 0) holdRow(h);
  }
  h += F("<span class='msg' id='sc-s'></span></div>");
}

// $, post, getJson and flash come from /app.js, WS from webShellJsStrings(),
// which the settings page's own script brings. The switch already shows what
// the user asked for, so a failure puts it back.
// scRows() reads every row's line and whether it applies after a save, here
// and from the tag settings and the scale switch (page_config.cpp,
// page_tags_opts.cpp): a fold's summary and the load cell rows follow without
// a reload. Global for that reason.
void configScaleScript(String& h) {
  h += F("<script>window.scRows=function(){getJson('/api/scalerows').then(rs=>{if(!rs)return;"
         "rs.forEach(r=>{document.querySelectorAll('[data-row='+r.id+']').forEach(e=>{e.hidden=!r.on;});"
         "const os=document.querySelector('[data-row='+r.id+'] .os');"
         "if(os){os.textContent=r.sub;os.hidden=!r.sub;}});});};"
         "(function(){"
         "const CL={inst:");
  h += jsStr(T(STR_SLIM_SECONDS_INSTANT));
  h += F(",rstAsk:");
  h += jsStr(T(STR_CAL_RESET_CONFIRM));
  h += F(",wait:");
  h += jsStr(g_lang == LANG_DE ? "Warten bis Stabil" : (g_lang == LANG_FR ? "Attendre Stable" : "Wait until Stable"));
  h += F(",tared:");
  h += jsStr(g_lang == LANG_DE ? "Waage auf 0 g tariert" : (g_lang == LANG_FR ? "Balance tarée à 0 g" : "Scale tared to 0 g"));
  h += F(",ver:");
  h += jsStr(g_lang == LANG_DE ? "Referenzgewicht: %s g · Neuer Faktor: %s — prüfe das Live-Gewicht oben."
           : (g_lang == LANG_FR ? "Poids de référence : %s g · Nouveau facteur : %s — vérifiez le poids ci-dessus."
                                : "Reference weight: %s g · New factor: %s — verify the live weight above."));
  h += F("};"
         "document.querySelectorAll('[data-set]').forEach(c=>{c.addEventListener('change',()=>{"
         "const want=c.checked;"
         "post('/api/settings',c.dataset.set+'='+(want?1:0)).then(r=>{if(!r.ok)c.checked=!want;else scRows();"
         "flash('sc-s',r.ok?WS.ok:WS.err,!r.ok,4000);});});});"
         "document.querySelectorAll('.oq[data-oi]').forEach(b=>{b.addEventListener('click',()=>{"
         "const p=$(b.dataset.oi);if(p)p.classList.toggle('open');});});"
         "const lu=$('lu');if(lu){let was=lu.value;lu.addEventListener('change',()=>{"
         "const want=lu.value;post('/api/lumode',want).then(r=>{if(r.ok){was=want;scRows();}else lu.value=was;"
         "flash('sc-s',r.ok?WS.ok:WS.err,!r.ok,4000);});});}"
         "const bb=$('bg-b');if(bb)bb.addEventListener('click',()=>{"
         "post('/api/bag',$('bg').value).then(r=>{if(r.ok&&r.json)$('bg').value=r.json.g;if(r.ok)scRows();"
         "flash('sc-s',r.ok?WS.ok:(r.text||WS.err),!r.ok,4000);});});"
         // Spool hold time slider (0..60 s)
         "const shr=$('sh-r'),sho=$('sh-o');if(shr&&sho){"
         "shr.addEventListener('input',()=>{const v=+shr.value;sho.textContent=v<=0?CL.inst:(v+' s');});"
         "shr.addEventListener('change',()=>{post('/api/spoolhold',shr.value).then(r=>{"
         "flash('sc-s',r.ok?WS.ok:WS.err,!r.ok,3500);});});}"
         // Dedicated Tare button
         "const tb=$('sc-tare-b');if(tb)tb.addEventListener('click',()=>{"
         "tb.disabled=true;post('/api/scale/tare','').then(r=>{tb.disabled=false;"
         "flash('sc-s',r.ok?CL.tared:(r.json&&r.json.error?r.json.error:WS.err),!r.ok,4000);});});"
         // Reset calibration & tare (with explicit confirmation)
         "const rb=$('cal-rst-b');if(rb)rb.addEventListener('click',()=>{"
         "if(!confirm(CL.rstAsk))return;"
         "rb.disabled=true;post('/api/scale/cal/reset','').then(r=>{rb.disabled=false;"
         "if(r.ok)scRows();flash('sc-s',r.ok?WS.ok:(r.text||WS.err),!r.ok,4000);});});"
         // Guided 3-step Calibration
         "const fold=$('cal-fold');if(fold){"
         "let step=1,timer=null,lastStab=false,busy=false;"
         "function setStep(n){step=n;"
         "[1,2,3].forEach(i=>{const s=$('cal-s'+i),c=$('cal-c'+i);"
         "if(s)s.hidden=(i!==n);"
         "if(c){c.className='cal-chip'+(i<n?' done':(i===n?' now':''));}});"
         "syncBtns();}"
         "function validKnown(){const k=parseFloat(($('cal-known')||{}).value||'');"
         "return isFinite(k)&&k>=10&&k<=20000;}"
         "function syncBtns(){"
         "const zb=$('cal-zero'),cb=$('cal-calc'),h1=$('cal-h1'),h2=$('cal-h2');"
         "if(zb)zb.disabled=busy||!lastStab;"
         "if(h1)h1.hidden=lastStab;"
         "if(cb)cb.disabled=busy||!lastStab||!validKnown();"
         "if(h2)h2.hidden=lastStab;}"
         "function pollCal(){if(!fold.open)return;"
         "getJson('/api/scale/cal/status').then(d=>{if(!d)return;"
         "const ok=!!d.scaleReady;"
         "const w=$('cal-wt'),r=$('cal-raw'),st=$('cal-stab');"
         "if(w)w.textContent=ok?Number(d.grossG).toFixed(1):'---';"
         "if(r)r.textContent='raw: '+(ok?d.raw:'---');"
         "lastStab=ok&&!!d.stable;"
         "if(st)st.style.display=lastStab?'inline-flex':'none';"
         "syncBtns();});}"
         "fold.addEventListener('toggle',()=>{"
         "if(fold.open){setStep(1);pollCal();if(!timer)timer=setInterval(pollCal,700);}"
         "else{if(timer){clearInterval(timer);timer=null;}}});"
         "const kn=$('cal-known');if(kn)kn.addEventListener('input',syncBtns);"
         "const zb=$('cal-zero');if(zb)zb.addEventListener('click',()=>{"
         "if(!lastStab||busy)return;busy=true;syncBtns();"
         "post('/api/scale/cal/tare','').then(r=>{busy=false;"
         "if(r.ok){lastStab=false;flash('cal-msg',CL.tared,false,3000);setStep(2);pollCal();}"
         "else{flash('cal-msg',(r.json&&r.json.error)||r.text||WS.err,true,4000);syncBtns();}});});"
         "const cb=$('cal-calc');if(cb)cb.addEventListener('click',()=>{"
         "if(!lastStab||busy||!validKnown())return;busy=true;syncBtns();"
         "const kg=parseFloat($('cal-known').value);"
         "post('/api/scale/cal/calc',JSON.stringify({knownG:kg})).then(r=>{busy=false;"
         "if(r.ok&&r.json){lastStab=false;scRows();"
         "const vi=$('cal-vinfo');if(vi)vi.textContent=CL.ver.replace('%s',kg).replace('%s',Number(r.json.calFactor).toFixed(2));"
         "flash('cal-msg',WS.ok,false,3500);setStep(3);pollCal();}"
         "else{flash('cal-msg',(r.json&&r.json.error)||r.text||WS.err,true,4500);syncBtns();}});});"
         "const bk=$('cal-back');if(bk)bk.addEventListener('click',()=>setStep(1));"
         "const ag=$('cal-again');if(ag)ag.addEventListener('click',()=>setStep(1));"
         "const dn=$('cal-done');if(dn)dn.addEventListener('click',()=>{fold.open=false;});"
         "}"
         "})();</script>");
}

// ---- Routes --------------------------------------------------------------

// Whole grams below BAG_MAX_G, 0 for no bag, as on the device's pad
// (ui/bag_screen.cpp). A value that crosses 0 swaps the main screen's weight
// zone between its layouts, from the loop, and an open scale menu or Last
// used screen shows the new value (web_settings_refresh_pending).
// Only a number the whole body is counts: toFloat() would read "abc" as 0,
// which clears the bag, and "nan" as NaN, which passes both bounds and
// would reach NVS and every net weight.
static void postBag(WebServer& srv) {
  const String arg = srv.arg("plain");
  char* end = nullptr;
  const float w = roundf(strtof(arg.c_str(), &end));
  const bool whole = arg.length() > 0 && end && *end == '\0';
  if (!whole || !isfinite(w) || w < 0.0f || w >= BAG_MAX_G) {
    srv.send(400, "text/plain", T(STR_BAG_INVALID));
    return;
  }
  const bool had_bag = bagInUse();
  saveBagWeight(w);
  if (had_bag != bagInUse()) live_zone_rebuild_pending = true;
  web_settings_refresh_pending = true;
  logSDf("Web: bag weight -> %.0f g", w);
  srv.send(200, "application/json", String("{\"g\":") + String((int)w) + "}");
}

// 0 the backend's own date (or OpenSpoolMan's), 1 the last weighing. The main
// screen's caption follows from the loop.
static void postLastUsed(WebServer& srv) {
  const String arg = srv.arg("plain");
  if (arg != "0" && arg != "1") { srv.send(400, "text/plain", T(STR_W_ERROR)); return; }
  last_used_mode = (uint8_t)arg.toInt();
  prefsPutUChar("lu_mode", last_used_mode);
  lu_caption_pending = true;
  web_settings_refresh_pending = true;
  logSDf("Web: last used mode -> %u", (unsigned)last_used_mode);
  srv.send(200, "text/plain", T(STR_W_SAVED));
}

// Every row of the card: its id, whether it applies right now and the line
// under its name, read by scRows() after a save. Built by hand like
// settingsJson() (page_backend.cpp): a dozen short fields.
static String scaleRowsJson() {
  String j;
  j.reserve(1024);
  j += '[';
  for (size_t i = 0; i < SETTINGS_COUNT; i++) {
    const SettingDesc& s = SETTINGS[i];
    if (!inCard(s)) continue;
    char buf[64];
    if (j.length() > 1) j += ',';
    j += F("{\"id\":\"");  j += s.id;
    j += F("\",\"on\":");   j += settingVisible(s) ? '1' : '0';
    j += F(",\"sub\":\""); j += jsonEsc(rowSub(s, buf, sizeof(buf)));
    j += F("\"}");
  }
  if (j.length() > 1) j += ',';
  j += F("{\"id\":\"cal_tare\",\"on\":");
  j += g_scale_fitted ? '1' : '0';
  j += F(",\"sub\":\"\"}");
  j += ']';
  return j;
}

// The settings gate, like every other route of this page: they change what
// the scale does or read it back, none writes a tag or firmware.
void configScaleRoutes(WebServer& srv) {
  srv.on("/api/scalerows", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    srv.send(200, "application/json", scaleRowsJson());
  });
  srv.on("/api/bag", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    postBag(srv);
  });
  srv.on("/api/lumode", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    postLastUsed(srv);
  });
  srv.on("/api/spoolhold", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    int v = srv.arg("plain").toInt();
    if (v < SPOOL_HOLD_MIN_S) v = SPOOL_HOLD_MIN_S;
    if (v > SPOOL_HOLD_MAX_S) v = SPOOL_HOLD_MAX_S;
    setSpoolHoldSeconds((uint16_t)v);
    web_settings_refresh_pending = true;
    logSDf("Web: spool hold time -> %d s", v);
    srv.send(200, "application/json", String("{\"ok\":true,\"s\":") + v + "}");
  });

  srv.on("/api/scale/cal/status", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    scaleWebCalTouch();
    JsonDocument doc;
    doc["ok"]         = true;
    doc["scaleReady"] = g_scale_fitted && scale_ready && scaleHardwarePresent();
    doc["stable"]     = scaleIsStable();
    doc["grossG"]     = roundf(scale_weight_g * 10.0f) / 10.0f;
    doc["raw"]        = (long)scaleLastRaw();
    doc["spreadG"]    = roundf(scaleSpreadG() * 100.0f) / 100.0f;
    doc["calFactor"]  = cal_factor;
    doc["zeroOffset"] = (long)zero_offset;
    doc["calibrated"] = (cal_factor != CAL_FACTOR_DEFAULT);
    String resp;
    serializeJson(doc, resp);
    srv.send(200, "application/json", resp);
  });

  srv.on("/api/scale/cal/tare", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    scaleWebCalTouch();
    if (!g_scale_fitted || !scale_ready || !scaleHardwarePresent()) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"Scale not ready\"}");
      return;
    }
    if (!scaleIsStable()) {
      const char* msg = (g_lang == LANG_DE) ? "Warten bis Stabil"
                      : (g_lang == LANG_FR) ? "Attendre Stable"
                                            : "Wait until Stable";
      srv.send(409, "application/json", String("{\"ok\":false,\"error\":\"") + msg + "\"}");
      return;
    }
    const int32_t raw = scaleHardwareReadRaw();
    saveTareOffset(raw, "web calibration");
    scale_weight_g = 0.0f;
    resetScaleFilter();
    logSDf("Web: Calibration tare applied (raw=%d)", (int)raw);
    srv.send(200, "application/json", String("{\"ok\":true,\"zeroOffset\":") + (long)raw + "}");
  });

  srv.on("/api/scale/cal/calc", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    scaleWebCalTouch();
    if (!g_scale_fitted || !scale_ready || !scaleHardwarePresent()) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"Scale not ready\"}");
      return;
    }
    if (!scaleIsStable()) {
      const char* msg = (g_lang == LANG_DE) ? "Warten bis Stabil"
                      : (g_lang == LANG_FR) ? "Attendre Stable"
                                            : "Wait until Stable";
      srv.send(409, "application/json", String("{\"ok\":false,\"error\":\"") + msg + "\"}");
      return;
    }
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const float known_g = doc["knownG"] | 0.0f;
    if (!isfinite(known_g) || known_g < CAL_KNOWN_MIN_G || known_g > CAL_KNOWN_MAX_G) {
      srv.send(400, "application/json", String("{\"ok\":false,\"error\":\"") + jsonEsc(T(STR_CAL_RANGE_ERR)) + "\"}");
      return;
    }
    const int32_t raw = scaleHardwareReadRaw();
    const float factor = (float)(raw - zero_offset) / known_g;
    if (!isfinite(factor) || fabsf(factor) < CAL_FACTOR_MIN || fabsf(factor) > CAL_FACTOR_MAX) {
      logSDf("Web calibration refused: raw=%d zero=%d known=%.1f factor=%.6f", (int)raw, (int)zero_offset, known_g, factor);
      srv.send(422, "application/json", String("{\"ok\":false,\"error\":\"") + jsonEsc(T(STR_CAL_IMPLAUSIBLE)) + "\"}");
      return;
    }
    saveCalFactor(calFactorFromMeasured(factor));
    resetScaleFilter();
    scale_weight_g = 0.0f;
    scale_sub_rebuild_pending = true;
    web_settings_refresh_pending = true;
    logSDf("Web: Calibration saved (known=%.1fg raw=%d zero=%d factor=%.4f)", known_g, (int)raw, (int)zero_offset, cal_factor);
    srv.send(200, "application/json",
             String("{\"ok\":true,\"calFactor\":") + String(cal_factor, 4) +
             ",\"knownG\":" + String(known_g, 1) + "}");
  });

  srv.on("/api/scale/cal/reset", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    saveTareOffset(0, "web calibration reset");
    saveCalFactor(CAL_FACTOR_DEFAULT);
    resetScaleFilter();
    scale_weight_g = 0.0f;
    scale_sub_rebuild_pending = true;
    web_settings_refresh_pending = true;
    logSD("Web: Calibration reset to defaults");
    srv.send(200, "application/json", String("{\"ok\":true,\"calFactor\":") + String(cal_factor, 4) + "}");
  });
}
