// Settings, in four folded sections named like the device's settings tiles
// and opened one at a time: Connection (the WiFi, page_config_wifi.cpp, and
// the device name), Spools & scale (the settings table's section,
// page_config_scale.cpp, and the list limits), Display/Sound (waking, the
// display gain, the theme) and System (the time zone). Arranged by subject,
// not a copy of the device's menu: whatever has a tab of its own - drying,
// printer, labels, empty spools, backend - is not repeated here (Nikolai,
// 03.12.2026). Folded, because open the page ran to several screens before
// the setting someone came for.
//
// The device name came from a page of its own. It belongs here: it is a
// setting like the others, and the device has no way to type it - the address
// screen carries a twelve key numeric pad, so letters cannot be entered there
// at all. It takes a whole name, "scale" or "scale.home.arpa": ".local" is
// what mDNS answers to, not the only address a network can have.
#include "web/web_pages.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebServer.h>

#include "app/app_state.h"
#include "app/deferred_actions.h"
#include "app_config.h"
#include "hardware/climate_sensor.h"
#include "hardware/display.h"
#include "services/climate_units.h"
#include "hardware/fuel_gauge.h"
#include "hardware/sd_logger.h"
#include "hardware/sound.h"
#include "ui/main_screen.h"
#include "services/backend.h"
#include "services/device_name.h"
#include "services/list_limits.h"
#include "services/mdns_service.h"
#include "services/nfc_wake_test.h"
#include "services/prefs_store.h"
#include "services/tag_read_mode.h"
#include "hardware/scale_state.h"
#include "services/user_options.h"
#include "services/time_service.h"
#include "services/wifi_manager.h"
#include "web/pages/page_config_nfc.h"
#include "web/pages/page_config_scale.h"
#include "web/pages/page_config_wifi.h"
#include "web/pages/page_config_backup.h"
#include "web/pages/page_tags_opts.h"
#include "web/web_access.h"
#include "web/web_shell.h"
// Last on purpose: T() is a macro and ArduinoJson uses T as a template
// parameter, so lang.h has to come after anything that pulls it in.
#include "lang.h"

static const char* label() { return T(STR_W_NAV_SETTINGS); }


// The other addresses that reach the same scale, in the order someone would
// try them. Both are listed because neither always works: a .local name is
// lost on some Android builds, and a DNS name only exists where the network
// serves it.
static String altAddresses() {
  String a;
  if (deviceDomain()[0] && mdnsRunning()) {
    char m[DEVICE_FQDN_MAX + 1];
    deviceMdnsName(m, sizeof(m));
    a = m;
  }
  if (wifi_ok) {
    if (a.length()) a += " · ";
    a += wifiManagerLocalIP().toString();
  }
  return a;
}

// The verdict under the field, already translated and already filled in.
// Building it here rather than in the page keeps every user facing word on
// the T() side, the way the rest of the firmware does it.
static String dnsVerdict(bool &bad, bool &waiting) {
  bad = waiting = false;
  if (!deviceDomain()[0]) return String();
  switch (deviceDnsState()) {
    // UNKNOWN with a domain set means the verdict is still being worked out -
    // either the tick has not started the lookup yet or the answer is on its
    // way. Both read the same to someone waiting for it.
    case DEV_DNS_UNKNOWN:
    case DEV_DNS_CHECKING:
      waiting = true;
      return String(T(STR_W_DEVNAME_DNS_WAIT));
    case DEV_DNS_MATCH:
      return String(T(STR_W_DEVNAME_DNS_OK));
    case DEV_DNS_OTHER: {
      bad = true;
      char b[160];
      snprintf(b, sizeof(b), T(STR_W_DEVNAME_DNS_OTHER),
               deviceDnsIP().toString().c_str());
      return String(b);
    }
    case DEV_DNS_FAIL:
      bad = true;
      return String(T(STR_W_DEVNAME_DNS_NONE));
    default:
      return String();
  }
}

// One shape for the card, whether it is rendered into the page or fetched
// after a save. Two builders would drift.
static String nameStateJson() {
  bool bad = false, waiting = false;
  const String verdict = dnsVerdict(bad, waiting);
  String j = "{\"name\":\"" + jsonEsc(deviceFqdn()) + "\"";
  j += ",\"mdns\":"    + String(deviceMdnsEnabled() ? "true" : "false");
  j += ",\"mdnsRun\":" + String(mdnsRunning() ? "true" : "false");
  j += ",\"also\":\""   + jsonEsc(altAddresses().c_str()) + "\"";
  j += ",\"dnsMsg\":\"" + jsonEsc(verdict.c_str()) + "\"";
  j += ",\"dnsBad\":"  + String(bad ? "true" : "false");
  j += ",\"dnsWait\":" + String(waiting ? "true" : "false");
  j += "}";
  return j;
}

// One switch in the shape of every switch on this page: .switch/.check from
// the stylesheet, rendered with its state rather than filled in by the
// script - a control that arrives blank and then jumps is worse than one that
// is a frame late.
static void addSwitch(String &h, const char *id, bool on, int label, int hint) {
  h += F("<div class='field'><label class='check'><span class='switch'><input id='");
  h += id;
  h += F("' type='checkbox'");
  if (on) h += F(" checked");
  h += F("><i></i></span>");
  h += T(label);
  h += F("</label><span class='hint'>");
  h += T(hint);
  h += F("</span><span class='msg' id='");
  h += id;
  h += F("-s'></span>");
}

// The manual's page on moving the reset wire to RSTPDN, with the photo of
// the module. French readers get the English page, as the manual has no other.
static const __FlashStringHelper* nfcResetDocsUrl() {
  return F(DOCS_URL);
}

// Waking by tag needs pin 8 and, on a PN532, the reset wire verified on the
// device. Until then the switch is shown but cannot be moved, with the way to
// the check under it instead of the hint. The longer why folds away, since
// most people only need the first line (Notes, PN7160 6.11).
static void addNfcWakeSwitch(String &h) {
  const bool available = nfcWakeAvailable();
  h += F("<div class='field'><label class='check'><span class='switch'><input id='nw' type='checkbox'");
  if (available && nfcWakeTestEnabled()) h += F(" checked");
  if (!available) h += F(" disabled");
  h += F("><i></i></span>");
  h += T(STR_W_NFC_WAKE);
  h += F("</label><span class='hint'>");
  h += T(available ? STR_W_NFC_WAKE_HINT : STR_W_NFC_WAKE_LOCKED);
  // The check is on this page too now, in System: the link opens it there.
  if (!available) {
    h += F(" <a class='go' href='#system'>");
    h += T(STR_NFCRST_ROW);
    h += F(" &rarr;</a>");
  }
  h += F("</span><span class='msg' id='nw-s'></span><details class='more'><summary>");
  h += T(STR_BTN_MORE_INFO);
  h += F("</summary><p class='hint'>");
  h += T(STR_W_NFC_WAKE_DETAIL);
  h += F("</p><p class='hint'><a class='go' href='");
  h += nfcResetDocsUrl();
  h += F("' target='_blank' rel='noopener'>");
  h += T(STR_W_NFC_WAKE_DOCS);
  h += F(" &rarr;</a></p></details></div>");
}

// How the device wakes. Waking on load had been documented in user_options.h
// since it was written and was never switchable: loadPrefs() read it,
// display_power.cpp acted on it, and no line in the firmware ever wrote it.
// This is that missing half. The scale switch that shared the card moved to
// Spools & scale, where the device has it.
static void addWakeCard(String &h) {
  h += F("<div class='card'><h2>");
  h += T(STR_W_C_WAKE);
  h += F("</h2>");
  addSwitch(h, "wk", g_wake_on_load, STR_W_WAKE, STR_W_WAKE_HINT);
  h += F("</div>");
  addNfcWakeSwitch(h);
  h += F("</div>");
}

// One section: the summary row with the device tile's name and what the
// section holds, then its cards. `key` is the section's name in the address
// (/config#scale), which a reload and a link from another page open.
static void sectionOpen(String &h, const char *key, int title, int sub) {
  h += F("<details class='sec' data-sec='");
  h += key;
  h += F("'><summary><span><b>");
  h += T(title);
  h += F("</b><small>");
  h += T(sub);
  h += F("</small></span></summary><div class='grid'>");
}

static void sectionClose(String &h) { h += F("</div></details>"); }

static void addEmbedSection(String &h, const char *id, const char *url,
                            const char *title, const char *sub) {
  h += F("<details class='sec' id='sec-");
  h += id;
  h += F("' data-sec='sec-");
  h += id;
  h += F("' data-embed='");
  h += url;
  h += F("'><summary><span><b>");
  h += title;
  h += F("</b><small>");
  h += sub;
  h += F("</small></span></summary><div class='sec-wrap'></div></details>");
}

static void addNameCard(String &h) {
  h += F("<div class='card wide'><h2>");
  h += T(STR_W_C_DEVNAME);
  h += F("</h2><div class='field'><div class='inrow'>"
         "<input id='hn' type='text' maxlength='");
  h += String(DEVICE_FQDN_MAX);
  h += F("' spellcheck='false' placeholder='scale.home.arpa' value='");
  h += deviceFqdn();
  h += F("'><button id='hn-b' data-ic='ok'>");
  h += T(STR_W_SAVE);
  // One message line, not two. It carries the DNS verdict, and a save
  // overwrites it for a moment before the verdict comes back - the two are
  // never needed at the same time, and an empty .msg reserves a line whether
  // it says anything or not.
  //
  // Both lines are filled in here as well as by paint(). Everything this card
  // shows is known at render time, and a page that arrives blank and then
  // fills itself in reads as a page that is broken for a moment.
  bool bad = false, waiting = false;
  const String verdict = dnsVerdict(bad, waiting);
  const String also    = altAddresses();

  h += F("</button></div><span class='msg");
  if (bad) h += F(" bad");
  h += F("' id='hn-s'>");
  h += verdict;
  h += F("</span><span class='hint' id='hn-a'>");
  if (also.length()) { h += T(STR_W_DEVNAME_ALSO); h += ": "; h += also; }
  h += F("</span><span class='hint'>");
  h += T(STR_W_DEVNAME_HINT);
  h += F("</span></div>");

  // Second field rather than a second card: it is the same subject, and the
  // switch only makes sense next to the name it applies to.
  addSwitch(h, "md", deviceMdnsEnabled(), STR_W_MDNS, STR_W_MDNS_HINT);
  h += F("</div></div>");
}

static void addLimitsCard(String &h) {
  h += F("<div class='card'><h2>");
  h += T(STR_W_C_LIMITS);
  h += F("</h2><div class='field'><label>");
  h += T(STR_W_LIMIT_SPOOLS);
  h += F("</label><div class='inrow'><input id='ll' type='number' min='5' max='100' value='");
  h += String(spool_list_limit);
  h += F("'><span class='hint' style='flex:1'>");
  h += T(STR_W_LIMIT_HINT);
  h += F("</span></div></div><div class='field'><label>");
  h += T(STR_W_LIMIT_LOCS);
  h += F("</label><div class='inrow'><input id='lc' type='number' min='5' max='100' value='");
  h += String(location_list_limit);
  h += F("'><span class='hint' style='flex:1'>");
  h += T(STR_W_LIMIT_WARN);
  h += F("</span></div></div>"
         "<button id='ll-b' class='quiet block' data-ic='ok'>");
  h += T(STR_W_SAVE);
  h += F("</button><span class='msg' id='ll-s'></span></div>");
}

// The battery's switch only on a scale that has had a fuel gauge: on every
// other one it would be a setting for something that is not there.

static void addLayoutCard(String &h) {
  const bool slim = mainScreenSlim();
  const bool clk  = mainScreenClockEnabled();
  h += F("<style>"
         ".ly-tiles{display:grid;grid-template-columns:1fr 1fr;gap:12px;margin:10px 0 16px}"
         "@media(max-width:560px){.ly-tiles{grid-template-columns:1fr}}"
         ".ly-tile{display:flex;flex-direction:column;align-items:flex-start;gap:5px;padding:16px 18px;"
         "border-radius:12px;background:var(--surface-2);border:2px solid var(--line);color:var(--ink);"
         "text-align:left;cursor:pointer;transition:border-color .15s,background .15s;white-space:normal}"
         ".ly-tile:hover{border-color:var(--accent)}"
         ".ly-tile[aria-pressed=true]{border-color:var(--accent);background:var(--accent-dim)}"
         ".ly-tile b{font-size:16px;font-weight:700;color:var(--ink)}"
         ".ly-tile span{font-size:12.5px;line-height:1.4;color:var(--ink-soft)}"
         "</style>"
         "<div class='card wide'><h2>");
  h += T(STR_SLIM_LAYOUT_TAB);
  h += F("</h2><div class='ly-tiles'>"
         "<button type='button' class='ly-tile' id='ly-ng' aria-pressed='");
  h += slim ? F("true") : F("false");
  h += F("'><b>NG</b><span>");
  if (g_lang == LANG_DE)      h += F("2 Karten, OLED-Schwarz, großes Nettogewicht");
  else if (g_lang == LANG_FR) h += F("2 cartes, noir OLED, grand poids net");
  else                        h += F("2 cards, OLED black, large net weight");
  h += F("</span></button>"
         "<button type='button' class='ly-tile' id='ly-dt' aria-pressed='");
  h += slim ? F("false") : F("true");
  h += F("'><b>");
  h += T(STR_SLIM_MODE_DETAIL);
  h += F("</b><span>");
  if (g_lang == LANG_DE)      h += F("Klassische Detail-Ansicht mit Farb-Themes");
  else if (g_lang == LANG_FR) h += F("Vue détaillée classique avec thèmes");
  else                        h += F("Classic detailed view with colour themes");
  h += F("</span></button></div>"
         "<div class='field' style='margin-bottom:0'><label class='check'>"
         "<span class='switch'><input type='checkbox' id='ly-clk'");
  if (clk) h += F(" checked");
  h += F("><i></i></span><b>");
  h += T(STR_SLIM_CLOCK_TITLE);
  h += F("</b></label><span class='hint'>");
  h += T(STR_SLIM_CLOCK_SUB);
  h += F("</span><span class='msg' id='ly-msg'></span></div></div>");
}

static void addDisplayCard(String &h) {
  int br = bright_normal;
  if (br < 10) br = 10;
  if (br > 255) br = 255;
  const int br_pct = (br * 100 + 127) / 255;
  uint16_t gain = displayGetUiGain();
  if (gain < 100) gain = 100;
  if (gain > 300) gain = 300;

  h += F("<div class='card'><h2>");
  h += T(STR_W_C_DISPLAY);
  h += F("</h2>");
  h += F("<div class='field'><label>");
  h += T(STR_BRIGHT_LABEL);
  h += F("</label><div class='range'>"
         "<input id='br' type='range' min='10' max='255' step='5' value='");
  h += String(br);
  h += F("' oninput=\"$('br-o').textContent=Math.round(this.value*100/255)+' %'\">"
         "<output id='br-o'>");
  h += String(br_pct);
  h += F(" %</output></div><button id='br-b' class='quiet block' data-ic='ok'>");
  h += T(STR_W_SAVE);
  h += F("</button><span class='msg' id='br-s'></span></div>");

  h += F("<div class='field'><label class='check'>"
         "<span class='switch'><input type='checkbox' id='snd'");
  if (g_sound_on) h += F(" checked");
  h += F("><i></i></span><b>");
  h += T(STR_SOUND_TITLE);
  h += F("</b></label><span class='msg' id='snd-s'></span></div>");

  if (fuelGaugeSeen()) {
    addSwitch(h, "bp", g_bat_percent, STR_W_BAT_PCT, STR_W_BAT_PCT_HINT);
    h += F("</div>");
  }

  h += F("<div class='field'><label>");
  h += T(STR_W_GAIN);
  h += F("</label><div class='range'>"
         "<input id='gn' type='range' min='100' max='300' step='5' value='");
  h += String(gain);
  h += F("' oninput='this.nextElementSibling.value=this.value'><output>");
  h += String(gain);
  h += F("</output></div><span class='hint'>");
  h += T(STR_W_GAIN_HINT);
  h += F("</span></div>"
         "<button id='gn-b' class='quiet block' data-ic='ok'>");
  h += T(STR_W_SAVE);
  h += F("</button><span class='msg' id='gn-s'></span></div>");
}

static void addEnergyCard(String &h) {
  auto tmoPos = [](int ms, int mn, int mx) -> int {
    int m = ms / 60000;
    if (m <= 0) return mx + 1;
    if (m < mn) m = mn;
    if (m > mx) m = mx;
    return m;
  };
  const int pDim   = tmoPos(dim_timeout_ms,   1,  15);
  const int pOff   = tmoPos(off_timeout_ms,   2,  30);
  const int pSleep = tmoPos(sleep_timeout_ms, 3, 120);
  auto tmoLbl = [](int pos, int mx) -> String {
    if (pos > mx) return String(T(STR_SLIDER_OFF));
    return String(pos) + " min";
  };

  h += F("<div class='card wide'><h2>");
  h += T(STR_ENERGY_TITLE);
  h += F("</h2><div class='field'><label>");
  h += T(STR_DIM_LABEL);
  h += F("</label><div class='range'>"
         "<input id='en-dim' type='range' min='1' max='16' step='1' value='");
  h += String(pDim);
  h += F("' oninput='enLbl(this,15)'><output>");
  h += tmoLbl(pDim, 15);
  h += F("</output></div></div><div class='field'><label>");
  h += T(STR_SCREENOFF_LABEL);
  h += F("</label><div class='range'>"
         "<input id='en-off' type='range' min='2' max='31' step='1' value='");
  h += String(pOff);
  h += F("' oninput='enLbl(this,30)'><output>");
  h += tmoLbl(pOff, 30);
  h += F("</output></div></div><div class='field' id='deep-sleep-setting'><label>");
  h += T(STR_SLEEP_LABEL);
  h += F("</label><div class='range'>"
         "<input id='en-slp' type='range' min='3' max='121' step='1' value='");
  h += String(pSleep);
  h += F("' oninput='enLbl(this,120)'><output>");
  h += tmoLbl(pSleep, 120);
  h += F("</output></div><span class='hint'>");
  if (g_lang == LANG_DE)      h += F("Ganz rechts = Aus (kein automatischer Timeout).");
  else if (g_lang == LANG_FR) h += F("Tout à droite = Désactivé (aucun délai automatique).");
  else                        h += F("Rightmost position = Off (no automatic timeout).");
  h += F("</span></div><button id='en-b' class='quiet block' data-ic='ok'>");
  h += T(STR_W_SAVE);
  h += F("</button><span class='msg' id='en-s'></span></div>");
}

static void addLanguageCard(String &h) {
  h += F("<div class='card wide'><h2>");
  h += T(STR_LANG_TITLE);
  h += F("</h2><div class='grid'>"
         "<div class='field'><label>");
  h += T(STR_LANG_TITLE);
  h += F("</label><select id='lng'>"
         "<option value='0'");
  if (g_lang == LANG_DE) h += F(" selected");
  h += F(">Deutsch</option><option value='1'");
  if (g_lang == LANG_EN) h += F(" selected");
  h += F(">English</option><option value='2'");
  if (g_lang == LANG_FR) h += F(" selected");
  h += F(">Français</option></select><span class='hint'>");
  if (g_lang == LANG_DE)      h += F("Gilt für Display und Weboberfläche.");
  else if (g_lang == LANG_FR) h += F("S'applique à l'écran et à l'interface web.");
  else                        h += F("Applies to both the display and this WebUI.");
  h += F("</span></div>"
         "<div class='field'><label>");
  h += htmlEsc(T(STR_DATE_FMT_LABEL));
  h += F("</label><select id='dfmt'>"
         "<option value='0'");
  if (g_date_fmt == DATE_FMT_DMY) h += F(" selected");
  h += F(">DD.MM.YYYY</option><option value='1'");
  if (g_date_fmt == DATE_FMT_ISO) h += F(" selected");
  h += F(">YYYY-MM-DD</option><option value='2'");
  if (g_date_fmt == DATE_FMT_US) h += F(" selected");
  h += F(">MM/DD/YYYY</option></select><span class='msg' id='dfmt-s'></span></div>");
  if (climateSensorPresent()) {
    h += F("<div class='field'><label>");
    if (g_lang == LANG_DE)      h += F("Raumtemperatur-Einheit");
    else if (g_lang == LANG_FR) h += F("Unité de température ambiante");
    else                        h += F("Room temperature unit");
    h += F("</label><select id='tunit'>"
           "<option value='0'");
    if (!climateFahrenheit()) h += F(" selected");
    h += F(">°C (Celsius)</option><option value='1'");
    if (climateFahrenheit()) h += F(" selected");
    h += F(">°F (Fahrenheit)</option></select><span class='msg' id='tunit-s'></span></div>");
  }
  h += F("</div><span class='msg' id='lng-s'></span></div>");
}

static void addFactoryResetCard(String &h) {
  h += F("<div class='card wide'><h2>");
  h += htmlEsc(T(STR_BTN_FACTORY_RESET));
  h += F("</h2><p class='hint' style='margin-bottom:12px'>");
  char msg[256];
  backendText(T(STR_FACTORY_RESET_MSG), msg, sizeof(msg));
  h += htmlEsc(msg);
  h += F("</p><div class='inrow'><button class='danger' id='fr-b' type='button'>");
  h += htmlEsc(T(STR_FACTORY_RESET_CONFIRM));
  h += F("</button><span class='msg' id='fr-s'></span></div></div>");
}

// A section whose title is plain text rather than a string id.
static void sectionOpenText(String &h, const char *key, const char *title, const char *sub) {
  h += F("<details class='sec' data-sec='");
  h += key;
  h += F("'><summary><span><b>");
  h += title;
  h += F("</b><small>");
  h += sub;
  h += F("</small></span></summary><div class='grid'>");
}

// Reboot, in System. Same confirmation and restart overlay as the restart
// button on the device card (doRestart() from webShellRestartUi(), which
// posts /api/restart).
static void addRebootCard(String &h) {
  h += F("<div class='card wide'><h2>");
  h += (g_lang == LANG_DE ? "Neu starten" : g_lang == LANG_FR ? "Redémarrer" : "Reboot");
  h += F("</h2><p class='hint' style='margin-bottom:12px'>");
  if (g_lang == LANG_DE)      h += F("Startet die Waage neu. Einstellungen bleiben erhalten.");
  else if (g_lang == LANG_FR) h += F("Redémarre la balance. Les réglages sont conservés.");
  else                        h += F("Restarts the scale. Settings are kept.");
  h += F("</p><div class='inrow'><button class='quiet' id='rb-b' type='button' data-ic='pw'>");
  h += T(STR_W_RESTART);
  h += F("</button></div><p class='hint' style='margin-top:12px;margin-bottom:0'>");
  if (g_lang == LANG_DE) {
    h += F("Automatischer Tiefschlaf: Die Einstellung &bdquo;Tiefschlaf nach (Min.)&ldquo; befindet sich unter ");
  } else if (g_lang == LANG_FR) {
    h += F("Veille profonde automatique : le réglage &laquo; Veille profonde après (min) &raquo; se trouve sous ");
  } else {
    h += F("Automatic deep sleep: &quot;Deep sleep after (min.)&quot; is found under ");
  }
  h += F("<a href='/config#display' id='go-deep-sleep' style='color:var(--accent)'>");
  h += htmlEsc(T(STR_TILE_DISPLAY));
  h += F("</a>");
  h += F(".");
  h += F("</p></div>");
}

// Navigation Tabs, moved from the theme page into the WebUI section.
static void addNavTabsCard(String &h) {
  h += F("<div class='card wide'><h2>");
  if (g_lang == LANG_DE)      h += F("Navigations-Reiter");
  else if (g_lang == LANG_FR) h += F("Onglets de navigation");
  else                        h += F("Navigation Tabs");
  h += F("</h2><p class='hint' style='margin-bottom:12px'>");
  if (g_lang == LANG_DE)      h += F("Optionale Reiter in der oberen Navigationsleiste ein- oder ausblenden.");
  else if (g_lang == LANG_FR) h += F("Afficher ou masquer les onglets optionnels dans la barre supérieure.");
  else                        h += F("Show or hide optional tabs in the top navigation bar.");
  h += F("</p><div class='rows'>");
  struct NavRow { WebNavTab id; const char *key; StringID label; };
  const NavRow rows[NAV_TAB_COUNT] = {
    { NAV_TAB_TAGS,    "tags",    STR_W_NAV_TAGS    },
    { NAV_TAB_SPOOLS,  "spools",  STR_W_NAV_SPOOLS  },
    { NAV_TAB_PRINTER, "printer", STR_W_NAV_PRINTER },
    { NAV_TAB_LABELS,  "labels",  STR_W_NAV_LABEL   },
    { NAV_TAB_DRYING,  "drying",  STR_W_NAV_DRYING  },
  };
  for (int i = 0; i < NAV_TAB_COUNT; i++) {
    h += F("<div class='row' style='align-items:center'><span class='clbl'>");
    h += T(rows[i].label);
    h += F("</span><label class='switch'><input type='checkbox' class='navt' data-tab='");
    h += rows[i].key;
    h += F("'");
    if (webNavTabVisible(rows[i].id)) h += F(" checked");
    h += F("><i></i></label></div>");
  }
  h += F("</div><span class='msg' id='nav-msg'></span></div>");
}

static void addWebUiScript(String &h) {
  h += F("<script>"
         "if($('rb-b'))$('rb-b').addEventListener('click',()=>doRestart());"
         "document.querySelectorAll('.navt').forEach(cb=>{cb.addEventListener('change',()=>{"
         "const vis=cb.checked,tab=cb.dataset.tab;"
         "post('/api/nav-tab',JSON.stringify({tab:tab,visible:vis})).then(r=>{"
         "if(!r.ok){cb.checked=!vis;flash('nav-msg',WS.err,true,3500);return;}"
         "flash('nav-msg',WS.ok,false,2500);"
         "setTimeout(()=>{location.hash='#webui';location.reload();},350);});});});"
         "</script>");
}

static void addPasswordCard(String &h) {
  const bool has = webHasPassword();
  h += F("<div class='card wide'><h2>");
  h += T(STR_WEB_PASS_TITLE);
  h += F(" <span class='pill");
  h += has ? F(" ok") : F("");
  h += F("' id='pw-st'>");
  h += T(has ? STR_W_S_SET : STR_W_S_NOTSET);
  h += F("</span></h2><p class='hint' style='margin-bottom:12px'>");
  if (g_lang == LANG_DE) {
    h += F("Schützt Einstellungen, Tags und Firmware-Updates im Browser per HTTP Basic Auth (4–64 Zeichen: Buchstaben, Zahlen, Sonderzeichen). "
           "Das Display der Waage bleibt ohne Passwort bedienbar — dort kannst du es im Notfall unter <b>Einstellungen › System › Web-Oberfläche</b> deaktivieren.");
  } else if (g_lang == LANG_FR) {
    h += F("Protège Réglages, Tags et Firmware dans le navigateur (4 à 64 caractères : lettres, chiffres, symboles). "
           "L'écran de la balance reste accessible sans mot de passe pour le désactiver en cas d'oubli sous <b>Réglages › Système › Interface web</b>.");
  } else {
    h += F("Protects Settings, Tags and Firmware in the browser via HTTP Basic Auth (4–64 characters: letters, digits, symbols). "
           "The scale display stays unlocked — if forgotten, disable it directly on the device under <b>Settings › System › Web Interface</b>.");
  }
  h += F("</p>");
  if (has) {
    h += F("<div class='field'><label>");
    if (g_lang == LANG_DE)      h += F("Aktuelles Passwort");
    else if (g_lang == LANG_FR) h += F("Mot de passe actuel");
    else                        h += F("Current password");
    h += F("</label><input id='pw-cur' type='password' maxlength='64' autocomplete='current-password'></div>");
  }
  h += F("<div class='field'><label>");
  if (g_lang == LANG_DE)      h += F("Neues Passwort (4–64 Zeichen)");
  else if (g_lang == LANG_FR) h += F("Nouveau mot de passe (4–64 caractères)");
  else                        h += F("New password (4–64 characters)");
  h += F("</label><input id='pw-new' type='password' maxlength='64' autocomplete='new-password'></div>"
         "<div class='inrow' style='flex-wrap:wrap;gap:8px'>"
         "<button type='button' id='pw-save' data-ic='ok'>");
  if (g_lang == LANG_DE)      h += F("Passwort speichern");
  else if (g_lang == LANG_FR) h += F("Enregistrer le mot de passe");
  else                        h += F("Save password");
  h += F("</button>");
  if (has) {
    h += F("<button type='button' class='quiet' id='pw-off'>");
    if (g_lang == LANG_DE)      h += F("Passwort deaktivieren");
    else if (g_lang == LANG_FR) h += F("Désactiver le mot de passe");
    else                        h += F("Disable password");
    h += F("</button>");
  }
  h += F("</div><span class='msg' id='pw-s'></span></div>");
}

// The palette has its own page, reached from here rather than from a tab of
// its own (web_pages.cpp): same gate, and one tab fewer in the strip. A row
// among the sections and shaped like them, so it is found where the rest of
// the settings are; it opens that page instead of folding (Nikolai,
// 04.12.2026: a card inside "Display" was too hidden).


// The zone the device writes every timestamp in, the SD log and the drying
// day count included. It belongs here rather than next to the log: it
// changes behaviour, it is not a property of one page. Full width and one
// line, last on the page: set once, and a half card beside a taller one was
// stretched to three times its height.
//
// The value is the index, not the POSIX string. One of those is "<-03>3", and
// a value carrying angle brackets through an HTML attribute is a fight not
// worth having when the server has the table anyway.
static void addTimeZoneCard(String &h) {
  h += F("<div class='card wide'><h2>");
  h += T(STR_TZ_TITLE);
  h += F("</h2><div class='inrow'><select id='tz' style='flex:0 1 340px'>");
  const int cur = timeZoneIndex();
  if (cur < 0) {
    // A zone that is not in the table can only come from a hand written
    // preference. Shown so it is not silently replaced by the first entry,
    // and inert so it cannot be picked again.
    h += F("<option value='-1' selected disabled>");
    h += timeZoneName();
    h += F("</option>");
  }
  for (size_t i = 0; i < TZ_COUNT; i++) {
    h += F("<option value='");
    h += String((unsigned)i);
    h += F("'");
    if (cur == (int)i) h += F(" selected");
    h += F(">");
    h += TZ_LIST[i].name;
    h += F(" (");
    h += TZ_LIST[i].offset;
    h += F(")</option>");
  }
  h += F("</select><span class='hint' style='flex:1;margin:0'>");
  h += T(STR_TZ_HINT);
  h += F("</span></div><span class='msg' id='tz-s'></span></div>");
}

// The Settings accordions, in a <script> of their own and ahead of the
// settings script. A script is parsed as a whole: one syntax error anywhere
// in it (v0.9.3-ng.21 had a literal line break inside a JS string) drops
// every handler in that block, and when the accordion handlers lived in the
// settings block that left Status, Backend, Logs and Firmware empty. Kept
// apart, a fault in a settings control cannot take the sections down too.
static void addSectionScript(String &h) {
  h += F("<script>try{"
         // One section open at a time, and the open one in the address, so a
         // reload and a link from another page land in it. replaceState adds
         // no history entry: the back button leaves the page, as before.
         "const secs=document.querySelectorAll('details.sec');"
         "function fitFrame(fr){try{const b=fr.contentDocument&&fr.contentDocument.body;"
         "if(b&&b.scrollHeight>40)fr.style.height=(b.scrollHeight+8)+'px';}catch(e){}}"
         "function ensureEmbed(d){const u=d.dataset.embed;if(!u)return;"
         "const w=d.querySelector('.sec-wrap');if(!w||w.querySelector('iframe'))return;"
         "const fr=document.createElement('iframe');fr.className='sec-frame';fr.setAttribute('scrolling','no');fr.style.colorScheme='inherit';fr.src=u;"
         "fr.addEventListener('load',()=>{fitFrame(fr);lockSecrets(d,!d.open);"
         "try{if(window.ResizeObserver&&fr.contentDocument&&fr.contentDocument.body){"
         "new ResizeObserver(()=>fitFrame(fr)).observe(fr.contentDocument.body);}}catch(e){}"
         "setInterval(()=>{if(d.open)fitFrame(fr);},600);});"
         "w.appendChild(fr);}"
         "function blurIn(root){if(!root)return;"
         "const ae=root.ownerDocument&&root.ownerDocument.activeElement;"
         "if(ae&&root.contains(ae)&&ae.blur)ae.blur();"
         "root.querySelectorAll('iframe').forEach(fr=>{try{const doc=fr.contentDocument;const ia=doc&&doc.activeElement;if(ia&&ia!==doc.body&&ia.blur)ia.blur();}catch(e){}});}"
         "function lockSecrets(root,locked){if(!root)return;"
         "const apply=doc=>{if(!doc)return;doc.querySelectorAll('input[type=password]').forEach(inp=>{"
         "if(locked){if(doc.activeElement===inp&&inp.blur)inp.blur();inp.disabled=true;inp.setAttribute('tabindex','-1');if(inp.dataset.acWas===undefined)inp.dataset.acWas=inp.getAttribute('autocomplete')||'';inp.setAttribute('autocomplete','off');}"
         "else{inp.disabled=false;inp.removeAttribute('tabindex');if(inp.dataset.acWas)inp.setAttribute('autocomplete',inp.dataset.acWas);else inp.removeAttribute('autocomplete');delete inp.dataset.acWas;}});};"
         "apply(root.ownerDocument===document?root:root);"
         "root.querySelectorAll('iframe').forEach(fr=>{try{apply(fr.contentDocument);}catch(e){}});}"
         "secs.forEach(d=>{lockSecrets(d,!d.open);d.addEventListener('toggle',()=>{"
         "if(d.open){secs.forEach(o=>{if(o!==d){if(o.open){blurIn(o);lockSecrets(o,true);}o.open=false;}});"
         "ensureEmbed(d);lockSecrets(d,false);"
         "history.replaceState(null,'','#'+d.dataset.sec);}"
         "else{blurIn(d);lockSecrets(d,true);"
         "if(location.hash==='#'+d.dataset.sec)history.replaceState(null,'',location.pathname);}});});"
         "function openHash(){let h=location.hash.replace(/^#/,'');"
         "if(h==='ota')h='sec-firmware';else if(h==='status'||h==='backend'||h==='logs'||h==='firmware')h='sec-'+h;"
         "secs.forEach(d=>{if(h&&d.dataset.sec===h){d.open=true;ensureEmbed(d);setTimeout(()=>d.scrollIntoView({behavior:'smooth',block:'start'}),80);}});}"
         // A link inside the page (#system from the wake switch's lock) opens
         // its section as a reload does.
         "openHash();window.addEventListener('hashchange',openHash);"
         "const sleepLink=document.getElementById('go-deep-sleep');"
         "if(sleepLink)sleepLink.addEventListener('click',e=>{"
         "if(e.button||e.metaKey||e.ctrlKey||e.shiftKey||e.altKey)return;"
         "const d=document.querySelector('details.sec[data-sec=\"display\"]');if(!d)return;"
         "e.preventDefault();"
         "secs.forEach(o=>{if(o!==d&&o.open){blurIn(o);lockSecrets(o,true);o.open=false;}});"
         "d.open=true;lockSecrets(d,false);"
         "history.replaceState(null,'','#display');"
         "setTimeout(()=>{const f=document.getElementById('deep-sleep-setting');if(f)f.scrollIntoView({behavior:'smooth',block:'center'});},100);"
         "});"
         "}catch(e){console.error('sections',e);}"
         "</script>");
}

// Its own script. When the pages were split the shared block stayed behind
// on one of them and every Save button here called a function that was no
// longer on the page.
//
// Every handler is bound here rather than written into an onclick attribute:
// a page body is JavaScript inside a C++ string literal, and an attribute is
// the one place where the two levels of quoting collide.
// $, flash, post and postFlash come from /app.js. A save answer stands for
// four seconds and then gives the line back to whatever belongs there - for
// the name field that is the DNS verdict, which load() repaints, and the
// two share one line. That is what flash()'s after() argument is for.
static void addScript(String &h) {
  h += F("<script>");
  h += webShellJsStrings();
  h += F("const M={also:");
  h += jsStr(T(STR_W_DEVNAME_ALSO));
  h += F("};"
         // Repainting from one object keeps the verdict, the switch and the
         // fallback addresses from ever disagreeing with each other.
         "let poll=0;"
         // Never while the field has focus. paint() runs from a poll every
         // two seconds during a DNS check, and it would rewrite the name out
         // from under someone in the middle of typing the next one.
         "function paint(d){"
         "if(document.activeElement!==$('hn'))$('hn').value=d.name;"
         "$('hn-s').textContent=d.dnsMsg;"
         "$('hn-s').className='msg'+(d.dnsBad?' bad':'');"
         "$('hn-a').textContent=d.also?M.also+': '+d.also:'';"
         "$('md').checked=d.mdns;"
         "if(d.dnsWait&&poll<10){poll++;setTimeout(load,2000);}else if(!d.dnsWait){poll=0;}}"
         "function load(){getJson('/api/hostname').then(d=>{if(d)paint(d);});}"
         // A rejected name keeps its message: handing the line back would
         // paint the verdict of the name that is still stored, and that reads
         // as if the bad one had been taken.
         "if($('hn-b'))$('hn-b').addEventListener('click',()=>{"
         "post('/api/hostname',$('hn').value).then(r=>{poll=0;"
         "flash('hn-s',r.text||WS.err,!r.ok,4000,r.ok?load:null);});});"
         // The box already shows what the user asked for, so a failure has to
         // put it back. A checkbox claiming a state the scale is not in is
         // worse than no answer at all.
         "if($('md'))$('md').addEventListener('change',()=>{"
         "const want=$('md').checked;"
         "post('/api/mdns',want?'1':'0').then(r=>{"
         "if(!r.ok||!r.json){$('md').checked=!want;"
         "flash('md-s',WS.err,true,4000);return;}"
         "paint(r.json);flash('md-s',WS.ok,false,4000);});});"
         "function clamp(el){let v=parseInt(el.value)||5;"
         "if(v<5)v=5;if(v>100)v=100;el.value=v;return v;}"
         // Two values, one button: both go out together and the line reports
         // the pair, so a half success cannot read as a whole one.
         "function setLimits(){"
         "Promise.all([post('/api/listlimit',clamp($('ll'))),"
         "post('/api/loclimit',clamp($('lc')))])"
         ".then(rs=>{const ok=rs.every(r=>r.ok);"
         "flash('ll-s',ok?WS.ok:WS.err,!ok,4000);});}"
         "function setGain(){postFlash('/api/gain',$('gn').value,'gn-s',4000);}"
         // The zone applies the moment it is picked, so there is no Save
         // button to bind: the select is the control.
         "if($('tz'))$('tz').addEventListener('change',()=>{"
         "postFlash('/api/timezone',$('tz').value,'tz-s',4000);});"
         // Same shape as the mDNS switch for the four below: the box already
         // shows what was asked for, so a failure has to put it back.
         // doRestart() comes from webShellRestartUi().
         // `rows`: a switch of Spools & scale, whose rows follow it (scRows()).
         "function bindSwitch(id,url,rows){const el=$(id);if(!el)return;el.addEventListener('change',()=>{"
         "const want=el.checked;"
         "post(url,want?'1':'0').then(r=>{"
         "if(!r.ok)el.checked=!want;else if(rows)scRows();"
         "flash(id+'-s',r.ok?WS.ok:WS.err,!r.ok,4000);});});}"
         "bindSwitch('wk','/api/wakeload');"
         "if($('nw')&&!$('nw').disabled)bindSwitch('nw','/api/nfcwake');"
         "bindSwitch('sf','/api/scalefitted',1);"
         // The two tag families pick a mode; the select already shows the
         // one asked for, so a failure puts the previous one back.
         "function bindMode(id,url){const el=$(id);if(!el)return;let was=el.value;"
         "el.addEventListener('change',()=>{const want=el.value;"
         "post(url,want).then(r=>{if(r.ok){was=want;scRows();}else el.value=was;"
         "flash(id+'-s',r.ok?WS.ok:WS.err,!r.ok,4000);});});}"
         "bindMode('sn','/api/snapmaker');"
         "bindMode('cr','/api/creality');"
         "if($('bp'))bindSwitch('bp','/api/batpercent');"
         "if($('sf-rb'))$('sf-rb').addEventListener('click',doRestart);"
         "if($('ll-b'))$('ll-b').addEventListener('click',setLimits);"
         "if($('gn-b'))$('gn-b').addEventListener('click',setGain);"
         "const EN_OFF=");
  h += jsStr(T(STR_SLIDER_OFF));
  h += F(";"
         "function enLbl(el,mx){const v=+el.value;el.nextElementSibling.textContent=v>mx?EN_OFF:(v+' min');}"
         "if($('br-b'))$('br-b').addEventListener('click',()=>postFlash('/api/brightness',$('br').value,'br-s'));"
         "bindSwitch('snd','/api/sound');"
         "function setLay(isNg){post('/api/layout',isNg?'1':'0').then(r=>{"
         "if(r.ok){$('ly-ng').setAttribute('aria-pressed',isNg?'true':'false');"
         "$('ly-dt').setAttribute('aria-pressed',isNg?'false':'true');}"
         "flash('ly-msg',r.ok?WS.ok:WS.err,!r.ok,3500);});}"
         "if($('ly-ng'))$('ly-ng').addEventListener('click',()=>setLay(true));"
         "if($('ly-dt'))$('ly-dt').addEventListener('click',()=>setLay(false));"
         "if($('ly-clk'))$('ly-clk').addEventListener('change',()=>{"
         "const on=$('ly-clk').checked;"
         "post('/api/clock',on?'1':'0').then(r=>{"
         "if(!r.ok)$('ly-clk').checked=!on;"
         "flash('ly-msg',r.ok?WS.ok:WS.err,!r.ok,3500);});});"
         "if($('en-b'))$('en-b').addEventListener('click',()=>{"
         "const d=+$('en-dim').value,o=+$('en-off').value,s=+$('en-slp').value;"
         "postFlash('/api/energy',JSON.stringify({dim:d>15?0:d,off:o>30?0:o,sleep:s>120?0:s}),'en-s');});"
         "if($('lng'))$('lng').addEventListener('change',()=>{"
         "post('/api/language',$('lng').value).then(r=>{"
         "flash('lng-s',r.ok?WS.ok:WS.err,!r.ok,3000);if(r.ok)setTimeout(()=>location.reload(),350);});});"
         "function sendPw(dis){"
         "const cur=$('pw-cur')?$('pw-cur').value:'';"
         "const nxt=dis?'':($('pw-new')?$('pw-new').value:'');"
         "post('/api/web-password',JSON.stringify({current:cur,next:nxt,disable:!!dis})).then(r=>{"
         "if(r.ok){flash('pw-s',WS.ok,false,3000);setTimeout(()=>location.reload(),600);}"
         "else{flash('pw-s',r.d&&r.d.error?r.d.error:WS.err,true,5000);}});}"
         "if($('pw-save'))$('pw-save').addEventListener('click',()=>sendPw(false));"
         "if($('pw-off'))$('pw-off').addEventListener('click',()=>sendPw(true));"
         "if($('dfmt'))$('dfmt').addEventListener('change',()=>postFlash('/api/dateformat',$('dfmt').value,'dfmt-s'));"
         "if($('tunit'))$('tunit').addEventListener('change',()=>postFlash('/api/tempunit',$('tunit').value,'tunit-s'));"
         "const FR_ASK=");
  h += jsStr(T(STR_FACTORY_RESET_TITLE));
  h += F(",FR_MSG=");
  { char m[256]; backendText(T(STR_FACTORY_RESET_MSG), m, sizeof(m)); h += jsStr(m); }
  h += F(",FR_OK=");
  h += jsStr(g_lang == LANG_DE ? "Werkseinstellungen werden wiederhergestellt — Gerät startet neu…"
           : (g_lang == LANG_FR ? "Réinitialisation d'usine en cours — redémarrage…"
                                : "Factory reset started — device is restarting…"));
  h += F(";"
         "if($('fr-b'))$('fr-b').addEventListener('click',()=>{"
         "if(!confirm(FR_ASK+'\\n\\n'+FR_MSG))return;"
         "$('fr-b').disabled=true;"
         "post('/api/factory-reset','CONFIRM').then(r=>{"
         "if(r.ok)flash('fr-s',FR_OK,false,15000);"
         "else{$('fr-b').disabled=false;flash('fr-s',WS.err,true,5000);}});});"
         "load();"
         "</script>");
}

// The device's order of tiles. Inside a section the order is the device's
// where it has the setting, then what only the browser has.
static String body() {
  String h;
  // Measured in the sim: about 30 KB in German and in French. Reserved at
  // once rather than grown by doubling, which copies the page each time.
  h.reserve(32768);
  h += F("<div class='secs'>");
  addEmbedSection(h, "status", "/status?embed=1", T(STR_W_NAV_STATUS),
                  g_lang == LANG_DE ? "Netzwerk, IP, Speicher, Firmware-Status"
                  : g_lang == LANG_FR ? "Réseau, IP, stockage, état du firmware"
                                      : "Network, IP, storage, firmware status");
  if (webGateOpen(GATE_CONFIG)) {
    addEmbedSection(h, "backend", "/backend?embed=1", T(STR_W_NAV_BACKEND),
                    g_lang == LANG_DE ? "Spoolman / FilaMan / BamBuddy Verbindung & Einstellungen"
                    : g_lang == LANG_FR ? "Connexion et paramètres Spoolman / FilaMan / BamBuddy"
                                        : "Spoolman / FilaMan / BamBuddy connection & settings");
  }
  sectionOpen(h, "connection", STR_TILE_CONNECTION, STR_W_SEC_CONN_SUB);
  h += configWifiCard();
  addNameCard(h);
  sectionClose(h);
  sectionOpen(h, "scale", STR_TILE_SCALE, STR_W_SEC_SCALE_SUB);
  configScaleCard(h);
  addLimitsCard(h);
  sectionClose(h);
  sectionOpen(h, "display", STR_TILE_DISPLAY, STR_W_SEC_DISPLAY_SUB);
  addLayoutCard(h);
  addDisplayCard(h);
  addWakeCard(h);
  addEnergyCard(h);
  sectionClose(h);
  addEmbedSection(h, "themes", "/theme?embed=1",
                  g_lang == LANG_DE ? "Designs" : g_lang == LANG_FR ? "Thèmes" : "Themes",
                  g_lang == LANG_DE ? "Farbschema, eigene Farben & Vorschau"
                  : g_lang == LANG_FR ? "Palette, couleurs personnalisées et aperçu"
                                      : "Colour scheme, own colours & preview");
  sectionOpenText(h, "webui", "WebUI",
                  g_lang == LANG_DE ? "Web-Passwort & Navigations-Reiter"
                  : g_lang == LANG_FR ? "Mot de passe web et onglets de navigation"
                                      : "Web password & navigation tabs");
  addPasswordCard(h);
  addNavTabsCard(h);
  sectionClose(h);
  sectionOpen(h, "system", STR_TILE_SYSTEM, STR_W_SEC_SYSTEM_SUB);
  addLanguageCard(h);
  addTimeZoneCard(h);
  nfcResetCard(h);
  addRebootCard(h);
  addFactoryResetCard(h);
  sectionClose(h);
  sectionOpenText(h, "backup", "Backup & Restore",
                  g_lang == LANG_DE ? "Einstellungen sichern & wiederherstellen (JSON)"
                  : g_lang == LANG_FR ? "Sauvegarde et restauration des réglages (JSON)"
                                      : "Settings backup & restore (JSON)");
  configBackupCard(h);
  sectionClose(h);
  if (webGateOpen(GATE_MAINT)) {
    addEmbedSection(h, "logs", "/logs?embed=1", T(STR_W_NAV_LOGS),
                    g_lang == LANG_DE ? "Live-Protokoll, Filter & Download"
                    : g_lang == LANG_FR ? "Journal en direct, filtres et téléchargement"
                                        : "Live logs, filtering & download");
    addEmbedSection(h, "firmware", "/ota?embed=1", T(STR_W_NAV_FIRMWARE),
                    g_lang == LANG_DE ? "GitHub-OTA-Update & Datei-Upload (SpoolmanScale.bin)"
                    : g_lang == LANG_FR ? "Mise à jour OTA GitHub et téléversement (SpoolmanScale.bin)"
                                        : "GitHub OTA update & file upload (SpoolmanScale.bin)");
  }
  h += F("</div>");
  h += webShellLinks();
  h += webShellRestartUi();
  addSectionScript(h);
  addScript(h);
  tagOptsScript(h);
  configScaleScript(h);
  nfcResetScript(h);
  configBackupScript(h);
  addWebUiScript(h);
  return h;
}

// The body is the mode, 0 automatic, 1 on, 2 off. Anything else is refused
// and changes nothing.
static void sendTagReadMode(WebServer &srv, TagReadFamily family) {
  const String arg = srv.arg("plain");
  const bool digit = arg.length() == 1 && isdigit((unsigned char)arg[0]);
  if (!digit || !tagReadSetMode(family, (uint8_t)arg.toInt())) {
    srv.send(400, "application/json", "{\"ok\":false,\"error\":\"mode 0, 1 or 2\"}");
    return;
  }
  // The Read tags row of the scale menu says the mode in its subtitle.
  web_settings_refresh_pending = true;
  srv.send(200, "application/json",
           String("{\"ok\":true,\"v\":") + String((unsigned)tagReadModeOf(family)) + "}");
}

static void routes(WebServer &srv) {
  configWifiRoutes(srv);
  tagOptsRoutes(srv);
  configScaleRoutes(srv);
  nfcResetRoutes(srv);
  configBackupRoutes(srv);

  srv.on("/api/hostname", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    srv.send(200, "application/json", nameStateJson());
  });

  srv.on("/api/hostname", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    String name = srv.arg("plain");
    name.trim();
    if (!deviceSetName(name.c_str())) {
      // Named rather than a bare "invalid": the rule is not obvious and the
      // field has just been typed.
      srv.send(400, "text/plain", T(STR_W_DEVNAME_BAD));
      return;
    }
    logSDf("Web: device name set to %s", deviceFqdn());
    // The responder restarts on the next sync pass, so the URL named here is
    // the one that will answer a second from now rather than the one that
    // does this instant. The message also carries the note about the router,
    // which is the one moment it is worth reading - it used to sit under the
    // field for good.
    char url[DEVICE_FQDN_MAX + 16];
    snprintf(url, sizeof(url), "http://%s/", deviceFqdn());
    char msg[DEVICE_FQDN_MAX + 160];
    snprintf(msg, sizeof(msg), T(STR_W_DEVNAME_NOW), url);
    srv.send(200, "text/plain", msg);
  });

  // Takes the state it should be in, not a toggle. /api/verbose on the log
  // page toggles because a button has no state of its own, but this is a
  // checkbox: a request that arrives twice would flip twice and leave the box
  // disagreeing with the scale. The answer carries the whole card back, so
  // the page never has to work out what it now looks like.
  srv.on("/api/mdns", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    String want = srv.arg("plain");
    want.trim();
    deviceSetMdnsEnabled(want == "1");
    // Ask the one owner of the responder to act on it now, so the addresses
    // in the reply already tell the truth.
    mdnsSyncState();
    deviceNameTick();
    logSDf("Web: mDNS -> %s", deviceMdnsEnabled() ? "on" : "off");
    srv.send(200, "application/json", nameStateJson());
  });

  srv.on("/api/listlimit", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    srv.send(200, "application/json", String("{\"limit\":") + spool_list_limit + "}");
  });
  srv.on("/api/listlimit", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    int v = srv.arg("plain").toInt();
    if (v < 5) v = 5;
    if (v > 100) v = 100;
    spool_list_limit = v;
    // loadPrefs() reads "list_limit" as a uchar. This wrote a different key
    // as an int32, so the value looked saved and was gone after the next
    // boot - and nothing else in the firmware writes these two.
    prefsPutUChar("list_limit", (uint8_t)v);
    logSDf("Web: spool list limit -> %d", v);
    srv.send(200, "application/json", String("{\"limit\":") + v + "}");
  });

  srv.on("/api/loclimit", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    srv.send(200, "application/json", String("{\"limit\":") + location_list_limit + "}");
  });
  srv.on("/api/loclimit", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    int v = srv.arg("plain").toInt();
    if (v < 5) v = 5;
    if (v > 100) v = 100;
    location_list_limit = v;
    prefsPutUChar("loc_limit", (uint8_t)v);
    logSDf("Web: location list limit -> %d", v);
    srv.send(200, "application/json", String("{\"limit\":") + v + "}");
  });

  // Applied at once: timeZoneSet() hands the string to the C library, so the
  // next line written to the log is already in the new zone. No restart.
  srv.on("/api/timezone", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, "timezone")) return;
    if (!srv.hasArg("plain")) { srv.send(400, "text/plain", "no body"); return; }
    // An index into the table, so nothing that reaches setenv() comes from
    // the request. A malformed TZ string would silently mean UTC, which reads
    // as the setting having been lost.
    const long idx = strtol(srv.arg("plain").c_str(), nullptr, 10);
    if (idx < 0 || idx >= (long)TZ_COUNT) {
      srv.send(400, "text/plain", "unknown zone");
      return;
    }
    timeZoneSet(TZ_LIST[idx].tz);
    logSDf("Time zone set to %s (%s)", TZ_LIST[idx].name, TZ_LIST[idx].tz);
    srv.send(200, "text/plain", TZ_LIST[idx].name);
  });

  // State, not a toggle: the browser sends what it wants to be, so two tabs
  // open on the same page cannot talk past each other. Same choice /api/mdns
  // made for the same reason.
  // State, not a toggle, for the same reason as the two below. Takes effect on
  // the next start: the home screen and the menus read it while they are
  // built, so writing it here and rearranging nothing is the honest answer.
  srv.on("/api/scalefitted", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const bool on = (srv.arg("plain").toInt() != 0);
    // Same one writer as the row on the device, so the clean-up that drops the
    // readings happens whichever switch was used.
    setScaleFitted(on);
    // The scale menu shows or drops its load cell rows right away, as on a tap.
    web_settings_refresh_pending = true;
    logSDf("Web: scale fitted -> %s", on ? "ON" : "OFF");
    srv.send(200, "application/json", on ? "{\"ok\":true,\"v\":1}"
                                         : "{\"ok\":true,\"v\":0}");
  });

  srv.on("/api/wakeload", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const bool on = (srv.arg("plain").toInt() != 0);
    g_wake_on_load = on;
    prefsPutBool("wake_load", on);
    logSDf("Web: wake on load -> %s", on ? "ON" : "OFF");
    srv.send(200, "application/json", on ? "{\"ok\":true,\"v\":1}"
                                         : "{\"ok\":true,\"v\":0}");
  });

  // Refused while the page shows the switch locked: a request sent around it
  // would arm a PN532 whose reset wire has not been checked.
  srv.on("/api/nfcwake", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const bool on = (srv.arg("plain").toInt() != 0);
    if (on && !nfcWakeAvailable()) {
      srv.send(409, "application/json", "{\"ok\":false,\"error\":\"reset wire not verified\"}");
      return;
    }
    nfcWakeTestSet(on);
    srv.send(200, "application/json", on ? "{\"ok\":true,\"v\":1}"
                                         : "{\"ok\":true,\"v\":0}");
  });

  srv.on("/api/snapmaker", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    sendTagReadMode(srv, TAG_READ_SNAPMAKER);
  });

  srv.on("/api/creality", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    sendTagReadMode(srv, TAG_READ_CREALITY);
  });

  // The header is redrawn from the loop (header_redraw_pending), not from
  // inside this handler.
  srv.on("/api/batpercent", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const bool on = (srv.arg("plain").toInt() != 0);
    g_bat_percent = on;
    if (!prefsPutBool("bat_pct", on)) logSD("Web: saving the battery percent switch failed");
    header_redraw_pending = true;
    logSDf("Web: battery percent -> %s", on ? "ON" : "OFF");
    srv.send(200, "application/json", on ? "{\"ok\":true,\"v\":1}"
                                         : "{\"ok\":true,\"v\":0}");
  });

  srv.on("/api/gain", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    int v = srv.arg("plain").toInt();
    if (v < 100) v = 100;
    if (v > 300) v = 300;
    displaySetUiGain((uint16_t)v);
    prefsPutUInt("ui_gain", (uint32_t)v);
    logSDf("Web: UI gain -> %d", v);
    srv.send(200, "application/json", String("{\"gain\":") + v + "}");
  });

  srv.on("/api/brightness", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    int v = srv.arg("plain").toInt();
    if (v < 10) v = 10;
    if (v > 255) v = 255;
    bright_normal = v;
    displaySetBrightness((uint8_t)v);
    prefsPutUChar("bright", (uint8_t)v);
    logSDf("Web: brightness -> %d", v);
    srv.send(200, "application/json", String("{\"ok\":true,\"v\":") + v + "}");
  });

  srv.on("/api/sound", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const bool on = (srv.arg("plain").toInt() != 0);
    g_sound_on = on;
    prefsPutBool("snd_on", on);
    if (on) soundPlay(SND_TEST);
    logSDf("Web: sound -> %s", on ? "ON" : "OFF");
    srv.send(200, "application/json", on ? "{\"ok\":true,\"v\":1}" : "{\"ok\":true,\"v\":0}");
  });

  srv.on("/api/energy", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid json\"}");
      return;
    }
    auto clampMin = [](int v, int mn, int mx) -> int {
      if (v <= 0) return 0;
      if (v < mn) return mn;
      if (v > mx) return mx;
      return v;
    };
    const int d = clampMin(doc["dim"]   | 0, 1,  15);
    const int o = clampMin(doc["off"]   | 0, 2,  30);
    const int s = clampMin(doc["sleep"] | 0, 3, 120);
    dim_timeout_ms   = d * 60000;
    off_timeout_ms   = o * 60000;
    sleep_timeout_ms = s * 60000;
    prefsPutUInt("dim_min",   (uint32_t)d);
    prefsPutUInt("off_min",   (uint32_t)o);
    prefsPutUInt("sleep_min", (uint32_t)s);
    logSDf("Web: energy timeouts -> dim=%d off=%d sleep=%d min", d, o, s);
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/language", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const int v = srv.arg("plain").toInt();
    if (v < 0 || v >= LANG_COUNT) {
      srv.send(400, "application/json", "{\"ok\":false}");
      return;
    }
    g_lang = (Lang)v;
    prefsPutUChar("lang", (uint8_t)v);
    prefsPutBool("lang_set", true);
    cfg_lang_set = true;
    logSDf("Web: language -> %d", v);
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/web-password", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    JsonDocument doc;
    if (deserializeJson(doc, srv.arg("plain")) != DeserializationError::Ok) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid JSON\"}");
      return;
    }
    const char *cur = doc["current"] | "";
    const char *nxt = doc["next"]    | "";
    const bool dis  = doc["disable"] | false;
    if (webHasPassword() && !webVerifyPassword(cur)) {
      srv.send(403, "application/json", "{\"ok\":false,\"error\":\"Current password incorrect\"}");
      return;
    }
    if (dis) {
      webSetPassword("");
      srv.send(200, "application/json", "{\"ok\":true,\"set\":false}");
      return;
    }
    const size_t len = strlen(nxt);
    if (len < WEB_PASS_MIN || len > WEB_PASS_MAX) {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Password must be 4-64 characters\"}");
      return;
    }
    webSetPassword(nxt);
    srv.send(200, "application/json", "{\"ok\":true,\"set\":true}");
  });

  srv.on("/api/dateformat", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const int v = srv.arg("plain").toInt();
    if (v < 0 || v > 2) {
      srv.send(400, "application/json", "{\"ok\":false}");
      return;
    }
    g_date_fmt = (uint8_t)v;
    prefsPutUChar("date_fmt", (uint8_t)v);
    web_settings_refresh_pending = true;
    logSDf("Web: date format -> %d", v);
    srv.send(200, "application/json", "{\"ok\":true}");
  });

  srv.on("/api/tempunit", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    const bool f = (srv.arg("plain").toInt() != 0);
    climateSetFahrenheit(f);
    header_redraw_pending = true;
    web_settings_refresh_pending = true;
    logSDf("Web: temperature unit -> %s", f ? "F" : "C");
    srv.send(200, "application/json", f ? "{\"ok\":true,\"v\":1}" : "{\"ok\":true,\"v\":0}");
  });

  srv.on("/api/factory-reset", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_CONFIG, T(STR_W_NAV_SETTINGS))) return;
    if (srv.arg("plain") != "CONFIRM") {
      srv.send(400, "application/json", "{\"ok\":false,\"error\":\"Confirmation required\"}");
      return;
    }
    logSD("Web: Factory Reset scheduled");
    factory_reset_pending = true;
    factory_reset_at_ms = millis() + 450UL;
    srv.send(200, "application/json", "{\"ok\":true}");
  });
}

extern const WebPage PAGE_CONFIG;
const WebPage PAGE_CONFIG = {
  "/config", label,  GATE_CONFIG, nullptr,
  body, routes
};
